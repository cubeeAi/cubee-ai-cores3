#include "audio_service.h"
#include <esp_log.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include "cubee/audio_runtime_trace.h"
#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                     \
    (esp_ae_rate_cvt_cfg_t) {                                                             \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),           \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AE_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                     \
    }

constexpr EventBits_t AS_EVENT_PCM_UPLINK_RUNNING = BIT0;
constexpr EventBits_t AS_EVENT_PCM_UPLINK_STOPPED = BIT1;
constexpr EventBits_t kWakeRunning = BIT2;
constexpr EventBits_t kWakeStopped = BIT3;
#define TAG "AudioService"
AudioService::AudioService() {
    event_group_ = xEventGroupCreate();
    xEventGroupSetBits(event_group_, AS_EVENT_PCM_UPLINK_STOPPED | kWakeStopped);
}
void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg =
            RATE_CVT_CFG(codec->input_sample_rate(), 16000, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

    audio_engine_.OnOutput([this](std::vector<int16_t>&& data) {
        // AFE 已输出消回声的单声道 PCM。
        QueuePcmUplink(data);
    });
    audio_engine_.OnVadStateChange([this](bool speaking) {
        voice_detected_.store(speaking);
        if (pcm_uplink_enabled_.load())
            pcm_last_speech_us_.store(esp_timer_get_time());
    });
}

// 两个阻塞式 I2S 操作分开运行，音频任务跟随整机生命周期。
void AudioService::Start() {
    auto input = [](void* self) { static_cast<AudioService*>(self)->AudioInputTask(); };
    auto output = [](void* self) { static_cast<AudioService*>(self)->AudioOutputTask(); };
    if (xTaskCreatePinnedToCore(input, "audio_input", 6144, this, 8, nullptr, 0) != pdPASS ||
        xTaskCreate(output, "audio_output", 6144, this, 8, nullptr) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
}

// 会话后台是唯一调用者。切到通话前等待采集任务放下唤醒帧，保证 I2S 单读者。
bool AudioService::EnableWakeWordDetection(bool enable) {
    if (!enable) {
        wake_requested_.store(false);
        return xEventGroupWaitBits(event_group_, kWakeStopped, pdFALSE, pdTRUE,
                                   pdMS_TO_TICKS(1000)) &
               kWakeStopped;
    }
    if (wake_requested_.load())
        return true;
    const auto bits = xEventGroupGetBits(event_group_);
    if (!(bits & AS_EVENT_PCM_UPLINK_STOPPED) || !(bits & kWakeStopped) ||
        (!input_resampler_ && codec_->input_sample_rate() != 16000) || !InitializeAudioEngine())
        return false;
    xEventGroupClearBits(event_group_, kWakeStopped);
    wake_requested_.store(true);
    xEventGroupSetBits(event_group_, kWakeRunning);
    return true;
}

void AudioService::AudioInputTask() {
    std::vector<int16_t> frame;
    for (;;) {
        auto bits = xEventGroupWaitBits(event_group_, AS_EVENT_PCM_UPLINK_RUNNING | kWakeRunning,
                                        pdFALSE, pdFALSE, portMAX_DELAY);
        if (bits & kWakeRunning) {
            audio_engine_.EnableWake(true);
            while (wake_requested_.load()) {
                if (ReadAudioData(frame, 16000, 320)) {
                    audio_engine_.Feed(std::move(frame));
                } else {
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
            }
            audio_engine_.EnableWake(false);
            if (codec_->input_enabled())
                codec_->EnableInput(false);
            xEventGroupClearBits(event_group_, kWakeRunning);
            xEventGroupSetBits(event_group_, kWakeStopped);
        } else {
            RunPcmUplink();
        }
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (input_resampler_ != nullptr) {
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num,
                                                   &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                    (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }
    return true;
}
// SDK 只取得队列数据，硬件读写仍在已有 AudioInputTask 内执行。
bool AudioService::StartPcmUplink(bool trace_enabled, bool full_duplex) {
    if (!codec_ || !(xEventGroupGetBits(event_group_) & kWakeStopped) ||
        !(xEventGroupGetBits(event_group_) & AS_EVENT_PCM_UPLINK_STOPPED) ||
        (codec_->input_sample_rate() != 16000 && !input_resampler_)) {
        return false;
    }
    if (!pcm_uplink_queue_) {
        pcm_uplink_queue_ = xQueueCreate(8, sizeof(PcmUplinkFrame));
    }
    if (!pcm_uplink_queue_) {
        return false;
    }
    if (full_duplex && (!codec_->input_reference() || !InitializeAudioEngine())) {
        ESP_LOGE(TAG, "UPLINK_PCM_FAILED reason=aec_reference_or_engine_unavailable");
        return false;
    }
    pcm_uplink_dropped_.store(0);
    voice_detected_.store(false);
    pcm_last_speech_us_.store(0);
    pcm_uplink_full_duplex_ = full_duplex;
    if (full_duplex)
        audio_engine_.EnableDeviceAec(true);
    xQueueReset(pcm_uplink_queue_);
    xEventGroupClearBits(event_group_, AS_EVENT_PCM_UPLINK_STOPPED);
    pcm_uplink_trace_enabled_.store(trace_enabled);
    pcm_uplink_enabled_.store(true);

    if (full_duplex)
        audio_engine_.EnableVoiceProcessing(true);
    xEventGroupSetBits(event_group_, AS_EVENT_PCM_UPLINK_RUNNING);
    return true;
}

// 先撤销采集意图，再等待输入任务确认；跨会话复用队列前必须经过此屏障。
bool AudioService::StopPcmUplink() {
    pcm_uplink_enabled_.store(false);
    return xEventGroupWaitBits(event_group_, AS_EVENT_PCM_UPLINK_STOPPED, pdFALSE, pdTRUE,
                               pdMS_TO_TICKS(1000)) &
           AS_EVENT_PCM_UPLINK_STOPPED;
}

// 仅 SDK 消费任务等待队列；100 ms 用于观察停止，暂时无数据不构成输入失败。
bool AudioService::ReadPcmUplink(PcmUplinkFrame& frame) {
    if (!pcm_uplink_queue_)
        return false;
    while (pcm_uplink_enabled_.load()) {
        if (xQueueReceive(pcm_uplink_queue_, &frame, pdMS_TO_TICKS(100)) == pdTRUE)
            return pcm_uplink_enabled_.load();
    }
    return false;
}

// 连续说话期间返回当前时刻，结束事件保留时间戳，短于后台调度周期的语音也不会遗漏。
int64_t AudioService::PcmSpeechActivityUs() const {
    return pcm_uplink_enabled_.load() && voice_detected_.load() ? esp_timer_get_time()
                                                                : pcm_last_speech_us_.load();
}

// 只接受原扬声器格式；SDK 的 AVRender 负责解码、混声道和重采样。
bool AudioService::StartPcmPlayback(bool trace_enabled) {
    std::lock_guard lock(audio_queue_mutex_);
    if (!codec_ || codec_->output_sample_rate() != 24000 || codec_->output_channels() != 1 ||
        !IsPlaybackDrainedLocked()) {
        return false;
    }
    ++playback_generation_;
    pcm_playback_samples_ = 0;
    pcm_audible_blocks_ = 0;
    pcm_playback_until_us_ = 0;
    pcm_playback_enabled_ = true;
    pcm_playback_metrics_.Reset(trace_enabled);
    return true;
}

// 单帧最多 120 ms，拆成 20 ms；仅解码线程等待，主任务和输入任务不等待播放。
bool AudioService::PushPcmPlayback(const int16_t* samples, size_t count, int64_t ready_us) {
    if (!samples || count == 0 || count > 2880) {
        return false;
    }
    std::unique_lock lock(audio_queue_mutex_);
    if (pcm_playback_metrics_.enabled() && !ready_us)
        ready_us = esp_timer_get_time();
    const auto generation = playback_generation_;
    for (size_t offset = 0; offset < count; offset += 480) {
        // 背压只暂停 SDK 解码任务；停止、打断或新会话会唤醒等待，不能把队列满判成断房。
        audio_queue_cv_.wait(lock, [this, generation]() {
            return !pcm_playback_enabled_ || generation != playback_generation_ ||
                   !audio_playback_queue_.full();
        });
        if (!pcm_playback_enabled_ || generation != playback_generation_) {
            return false;
        }
        AudioTask task;

        task.pcm.assign(samples + offset, samples + std::min(count, offset + 480));
        uint64_t energy = 0;
        for (const int sample : task.pcm)
            energy += static_cast<int64_t>(sample) * sample;
        // RMS 低于 32 LSB（约 -60 dBFS）视为静音/舒适噪声，不驱动说话态。
        task.pcm_audible = energy >= task.pcm.size() * 32U * 32U;
        task.pcm_ready_us = ready_us;
        task.pcm_observation_token = pcm_playback_metrics_.Enqueued(ready_us, task.pcm_audible);
        if (task.pcm_audible) {
            ++pcm_audible_blocks_;
            pcm_playback_until_us_ = esp_timer_get_time() + 200000;
        }
        audio_playback_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }
    return true;
}

// 在途写入不可撤回；最多等一秒，禁止其跨入下一次会话。
bool AudioService::StopPcmPlayback() {
    std::unique_lock lock(audio_queue_mutex_);
    pcm_playback_enabled_ = false;
    pcm_playback_metrics_.Reset(false);
    ++playback_generation_;
    audio_playback_queue_.clear();
    pcm_audible_blocks_ = 0;
    pcm_playback_until_us_ = 0;
    audio_queue_cv_.notify_all();
    return audio_queue_cv_.wait_for(lock, std::chrono::seconds(1),
                                    [this]() { return !output_in_flight_; });
}

// 此状态只用于说话表情；200 ms 尾部不是上行门控或 drain 完成依据。
bool AudioService::IsPcmPlaybackActive() {
    std::lock_guard lock(audio_queue_mutex_);
    return pcm_playback_enabled_ &&
           (pcm_audible_blocks_ > 0 || esp_timer_get_time() < pcm_playback_until_us_);
}

// 控制消息和音频不能假设同序；尚有旧有效 PCM 时拒绝绑定新输出。
uint32_t AudioService::BeginPcmPlaybackObservation(int64_t received_us) {
    std::lock_guard lock(audio_queue_mutex_);
    const bool quiet = pcm_audible_blocks_ == 0 && esp_timer_get_time() >= pcm_playback_until_us_;
    return pcm_playback_metrics_.Begin(received_us, quiet);
}

void AudioService::EndPcmPlaybackObservation(uint32_t token) {
    std::lock_guard lock(audio_queue_mutex_);
    pcm_playback_metrics_.End(token, esp_timer_get_time());
}

// 原建会后台每 100 ms 读取，首播事实只交付一次，关闭诊断时不新增计时工作。
bool AudioService::TakePcmPlaybackMetric(PcmPlaybackMetric& result) {
    std::lock_guard lock(audio_queue_mutex_);
    return pcm_playback_metrics_.enabled() &&
           pcm_playback_metrics_.Take(esp_timer_get_time(), result);
}

// 每 20 ms 读取 MR 并复用原 AFE；只发送消回声后的 PCM，入队不等待网络。
void AudioService::RunPcmUplink() {
    std::vector<int16_t> data;
    data.reserve(320 * codec_->input_channels());
    uint32_t frames = 0, dropped = 0;
    uint64_t squares = 0, reference_squares = 0;
    // 关闭时在逐样本能量统计之前跳过，音频采集、拷贝与入队照常执行。
    const bool trace_enabled = pcm_uplink_trace_enabled_.load();
    const int64_t started = trace_enabled ? esp_timer_get_time() : 0;
    ESP_LOGI(TAG, "UPLINK_PCM_START rate=16000 channels=1 bits=16 frame_ms=20 queue_frames=8");
    while (pcm_uplink_enabled_.load()) {
        if (!ReadAudioData(data, 16000, 320) || data.size() != 320 * codec_->input_channels()) {
            ESP_LOGE(TAG, "UPLINK_PCM_FAILED reason=input_busy_or_read_failed");
            break;
        }
        if (trace_enabled) {
            for (size_t i = 0; i < 320; ++i) {
                const int sample = data[i * codec_->input_channels()];
                squares += static_cast<int64_t>(sample) * sample;
                if (codec_->input_channels() > 1) {
                    const int reference = data[i * codec_->input_channels() + 1];
                    reference_squares += static_cast<int64_t>(reference) * reference;
                }
            }
        }
        // 同一采集任务读取 MR，既有 AFE 处理线程回调交付消回声后的 PCM。
        if (pcm_uplink_full_duplex_) {
            cubee::AudioWorkScope timing(cubee::AudioWorkStage::kAfeFeed);
            audio_engine_.Feed(std::move(data));
        } else {
            // 半双工是 Core 明确选择的模式；本地播放期间不能采入扬声器回声。
            PcmUplinkFrame frame{};
            if (!IsPcmPlaybackActive()) {
                for (size_t index = 0; index < 320; ++index)
                    frame.samples[index] = data[index * codec_->input_channels()];
            }
            if (xQueueSend(pcm_uplink_queue_, &frame, 0) != pdTRUE)
                pcm_uplink_dropped_.fetch_add(1);
        }
        dropped = pcm_uplink_dropped_.load();
        ++frames;
        if (trace_enabled && frames % 50 == 0) {
            ESP_LOGI(TAG,
                     "UPLINK_PCM_WINDOW frames=%lu dropped=%lu queued=%u raw_mic_rms=%.1f "
                     "reference_rms=%.1f elapsed_ms=%lld",
                     static_cast<unsigned long>(frames), static_cast<unsigned long>(dropped),
                     static_cast<unsigned>(uxQueueMessagesWaiting(pcm_uplink_queue_)),
                     std::sqrt(static_cast<double>(squares) / 16000),
                     std::sqrt(static_cast<double>(reference_squares) / 16000),
                     static_cast<long long>((esp_timer_get_time() - started) / 1000));
            squares = reference_squares = 0;
        }
    }
    pcm_uplink_enabled_.store(false);
    // 引擎停止与输出回调互斥，STOPPED 后旧 AFE 结果不能进入新会话。
    if (pcm_uplink_full_duplex_)
        audio_engine_.EnableVoiceProcessing(false);
    dropped = pcm_uplink_dropped_.load();
    xEventGroupClearBits(event_group_, AS_EVENT_PCM_UPLINK_RUNNING);
    if (codec_->input_enabled()) {
        codec_->EnableInput(false);
    }
    ESP_LOGI(TAG, "UPLINK_PCM_STOP frames=%lu dropped=%lu", static_cast<unsigned long>(frames),
             static_cast<unsigned long>(dropped));
    xEventGroupSetBits(event_group_, AS_EVENT_PCM_UPLINK_STOPPED);
}

// AFE 交付完整的 20 ms PCM 帧；零等待入队，积压不超过八帧。
void AudioService::QueuePcmUplink(const std::vector<int16_t>& data) {
    PcmUplinkFrame frame{};
    for (size_t offset = 0; offset + 320 <= data.size() && pcm_uplink_enabled_.load();
         offset += 320) {
        std::copy_n(data.data() + offset, 320, frame.samples);
        if (xQueueSend(pcm_uplink_queue_, &frame, 0) != pdTRUE) {
            pcm_uplink_dropped_.fetch_add(1);
        }
    }
}
void AudioService::AudioOutputTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() { return !audio_playback_queue_.empty(); });

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();
        if (!codec_->output_enabled())
            codec_->EnableOutput(true);

        const int64_t write_started_us = task.pcm_observation_token ? esp_timer_get_time() : 0;
        codec_->OutputData(task.pcm);
        const int64_t write_completed_us = task.pcm_observation_token ? esp_timer_get_time() : 0;
        lock.lock();
        pcm_playback_metrics_.Written(
            task.pcm_observation_token, task.pcm_ready_us, write_started_us, write_completed_us,
            task.pcm_audible,
            codec_->last_output_write_samples() == static_cast<int>(task.pcm.size()));
        if (pcm_playback_enabled_) {
            if (pcm_playback_samples_ == 0) {
                ESP_LOGI(TAG,
                         "DOWNLINK_OUTPUT_WRITE rate=24000 channels=1 bits=16 samples=%u "
                         "evidence=codec_call_returned",
                         static_cast<unsigned>(task.pcm.size()));
            }
            // 每秒音频只抽样一帧，不记录语音内容；区分静音下行、有效 PCM 与驱动写入失败。
            if (pcm_playback_samples_ / 24000 !=
                (pcm_playback_samples_ + task.pcm.size()) / 24000) {
                uint64_t squares = 0;
                for (const int32_t sample : task.pcm) {
                    squares += static_cast<int64_t>(sample) * sample;
                }
                ESP_LOGI(
                    TAG, "DOWNLINK_PCM samples=%lu frame_rms=%.1f written=%d queued=%u volume=%d",
                    static_cast<unsigned long>(pcm_playback_samples_ + task.pcm.size()),
                    std::sqrt(static_cast<double>(squares) / task.pcm.size()),
                    codec_->last_output_write_samples(),
                    static_cast<unsigned>(audio_playback_queue_.size()), codec_->output_volume());
            }
            pcm_playback_samples_ += task.pcm.size();
            if (task.pcm_audible) {
                if (pcm_audible_blocks_ > 0)
                    --pcm_audible_blocks_;
                pcm_playback_until_us_ = esp_timer_get_time() + 200000;
            }
        }
        output_in_flight_ = false;
        audio_queue_cv_.notify_all();
    }
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_initialized_)
        audio_engine_initialized_ = audio_engine_.Initialize(codec_, 20);
    return audio_engine_initialized_;
}
