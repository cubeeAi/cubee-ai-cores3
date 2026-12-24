#include "livekit_uplink.h"
#include "audio_runtime_trace.h"
#include "voice_session_control.h"

#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <sys/time.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include "audio/audio_service.h"
#include "audio_render.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_capture.h"
#include "esp_capture_advance.h"
#include "esp_capture_audio_src_if.h"
#include "esp_gmf_audio_enc.h"
#include "esp_opus_enc.h"
#include "livekit.h"

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeLiveKit";

// 在自动管线池内注册明确的 Opus 配置；仅改变应用模式，保留现有 20 ms 帧与码率。
static bool ConfigureOpusCapture(esp_capture_handle_t capture) {
    esp_opus_enc_config_t opus = ESP_OPUS_ENC_CONFIG_DEFAULT();
    opus.sample_rate = 16000;
    opus.channel = 1;
    opus.bits_per_sample = 16;
    opus.bitrate = 64000;
    opus.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS;
    opus.application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO;
    opus.complexity = 0;
    esp_audio_enc_config_t config{};
    config.type = ESP_AUDIO_TYPE_OPUS;
    config.cfg = &opus;
    config.cfg_sz = sizeof(opus);
    esp_gmf_element_handle_t encoder = nullptr;
    if (esp_gmf_audio_enc_init(&config, &encoder) != ESP_GMF_ERR_OK) {
        ESP_LOGE(kTag, "OPUS_CAPTURE_CONFIG_FAILED phase=create");
        return false;
    }
    // 注册成功后 capture 拥有元素；失败时仍由本层释放，不能默默退回未验证的配置。
    if (esp_capture_register_element(capture, ESP_CAPTURE_STREAM_TYPE_AUDIO, encoder) !=
        ESP_CAPTURE_ERR_OK) {
        esp_gmf_obj_delete(encoder);
        ESP_LOGE(kTag, "OPUS_CAPTURE_CONFIG_FAILED phase=register");
        return false;
    }
    return true;
}

// SDK 拉取 PCM 时只消费有界队列；源对象自身不创建硬件或采集任务。
struct PcmSource : esp_capture_audio_src_if_t {
    AudioService& audio;
    std::atomic<bool> active{false};
    std::atomic<bool> failed{false};
    bool trace_enabled = false, full_duplex = false;
    std::function<bool()> downlink_busy;
    std::function<void()> on_failure;
    std::atomic<uint32_t> delivered_samples{0};
    AudioService::PcmUplinkFrame pending{};
    size_t offset = sizeof(pending.samples);

    explicit PcmSource(AudioService& service) : audio(service) {
        open = Open;
        get_support_codecs = GetCodecs;
        set_fixed_caps = SetFixedCaps;
        negotiate_caps = Negotiate;
        start = Start;
        read_frame = Read;
        stop = Stop;
        close = Close;
    }

    // PCM 的采样率、声道和位宽固定，避免 SDK 误用板级原生双通道格式。
    static bool Matches(const esp_capture_audio_info_t& caps) {
        return caps.format_id == ESP_CAPTURE_FMT_ID_PCM && caps.sample_rate == 16000 &&
               caps.channel == 1 && caps.bits_per_sample == 16;
    }

    // 打开源只准备内存状态，设备由 AudioService 独占。
    static esp_capture_err_t Open(esp_capture_audio_src_if_t*) { return ESP_CAPTURE_ERR_OK; }

    // 编码由 esp_capture 的现有 Opus 管线承担，源仅声明真实 PCM。
    static esp_capture_err_t GetCodecs(esp_capture_audio_src_if_t*,
                                       const esp_capture_format_id_t** codecs, uint8_t* count) {
        static const esp_capture_format_id_t kCodecs[] = {ESP_CAPTURE_FMT_ID_PCM};
        *codecs = kCodecs;
        *count = 1;
        return ESP_CAPTURE_ERR_OK;
    }

    // 固定能力只能匹配已经验证的 16 kHz 单声道 PCM。
    static esp_capture_err_t SetFixedCaps(esp_capture_audio_src_if_t*,
                                          const esp_capture_audio_info_t* caps) {
        return caps && Matches(*caps) ? ESP_CAPTURE_ERR_OK : ESP_CAPTURE_ERR_NOT_SUPPORTED;
    }

    // SDK 可以询问任意采样格式，但该源始终返回真实采集格式。
    static esp_capture_err_t Negotiate(esp_capture_audio_src_if_t*,
                                       esp_capture_audio_info_t* requested,
                                       esp_capture_audio_info_t* result) {
        if (requested->format_id != ESP_CAPTURE_FMT_ID_PCM) {
            return ESP_CAPTURE_ERR_NOT_SUPPORTED;
        }
        *result = {};
        result->format_id = ESP_CAPTURE_FMT_ID_PCM;
        result->sample_rate = 16000;
        result->channel = 1;
        result->bits_per_sample = 16;
        return ESP_CAPTURE_ERR_OK;
    }

    // 每轮重连都清除残帧，音源启动失败必须传回 SDK。
    static esp_capture_err_t Start(esp_capture_audio_src_if_t* base) {
        auto& self = *static_cast<PcmSource*>(base);
        self.offset = sizeof(self.pending.samples);
        self.delivered_samples.store(0);
        self.failed.store(false);
        if (!self.audio.StartPcmUplink(self.trace_enabled, self.full_duplex)) {
            ESP_LOGE(kTag, "PCM_SOURCE_START_FAILED");
            return ESP_CAPTURE_ERR_INVALID_STATE;
        }
        self.active.store(true);
        ESP_LOGI(kTag, "PCM_SOURCE_STARTED source=AudioService");
        return ESP_CAPTURE_ERR_OK;
    }

    // 适配 SDK 可变帧长；音频暂未到达由队列继续等待，停止或输入失败才结束读取。
    static esp_capture_err_t Read(esp_capture_audio_src_if_t* base,
                                  esp_capture_stream_frame_t* frame) {
        AudioWorkScope timing(AudioWorkStage::kPcmRead);
        auto& self = *static_cast<PcmSource*>(base);
        if (!frame->data || frame->size <= 0 || frame->size % sizeof(int16_t)) {
            return ESP_CAPTURE_ERR_INVALID_ARG;
        }
        size_t written = 0;
        const uint32_t before = self.delivered_samples.load();
        while (written < static_cast<size_t>(frame->size) && self.active.load()) {
            if (self.offset == sizeof(self.pending.samples)) {
                if (!self.audio.ReadPcmUplink(self.pending)) {
                    if (self.active.exchange(false)) {
                        self.failed.store(true);
                        ESP_LOGE(kTag, "PCM_SOURCE_READ_FAILED reason=input_stopped");
                        if (self.on_failure) {
                            self.on_failure();
                        }
                    }
                    return ESP_CAPTURE_ERR_INVALID_STATE;
                }
                self.offset = 0;
            }
            const size_t count = std::min(static_cast<size_t>(frame->size) - written,
                                          sizeof(self.pending.samples) - self.offset);
            if (!self.full_duplex && self.downlink_busy && self.downlink_busy()) {
                memset(frame->data + written, 0, count);
            } else {
                memcpy(frame->data + written,
                       reinterpret_cast<const uint8_t*>(self.pending.samples) + self.offset, count);
            }
            written += count;
            self.offset += count;
        }
        if (written != static_cast<size_t>(frame->size)) {
            return ESP_CAPTURE_ERR_INVALID_STATE;
        }
        frame->pts = before / 16;
        const uint32_t after = before + written / sizeof(int16_t);
        self.delivered_samples.store(after);
        if (self.trace_enabled && after / 16000 != before / 16000) {
            // 只在已有按秒诊断中采样当前发送帧，定位 AEC 后的音量，不保留音频正文。
            uint64_t squares = 0;
            for (size_t offset = 0; offset < written; offset += sizeof(int16_t)) {
                int16_t sample;
                memcpy(&sample, frame->data + offset, sizeof(sample));
                squares += static_cast<int64_t>(sample) * sample;
            }
            ESP_LOGI(
                kTag,
                "PCM_SOURCE_READ samples=%lu audio_ms=%lu processed_rms=%.1f timer_stack_free=%lu",
                static_cast<unsigned long>(after), static_cast<unsigned long>(after / 16),
                std::sqrt(static_cast<double>(squares) / (written / sizeof(int16_t))),
                static_cast<unsigned long>(
                    uxTaskGetStackHighWaterMark(xTimerGetTimerDaemonTaskHandle())));
        }
        return ESP_CAPTURE_ERR_OK;
    }

    // 先中断 SDK 消费，再等待输入任务结束本轮采集。
    static esp_capture_err_t Stop(esp_capture_audio_src_if_t* base) {
        auto& self = *static_cast<PcmSource*>(base);
        self.active.store(false);
        return self.audio.StopPcmUplink() ? ESP_CAPTURE_ERR_OK : ESP_CAPTURE_ERR_TIMEOUT;
    }

    // 源由房间持有者管理，capture 关闭时只停止，不释放外部 AudioService。
    static esp_capture_err_t Close(esp_capture_audio_src_if_t* base) { return Stop(base); }
};
// AVRender 的输出端只向现有服务投递 PCM，不创建 I2S 或设备驱动。
struct PcmSink {
    AudioService& audio;
    std::atomic<bool> active{false};
    std::atomic<bool> failed{false};
    bool trace_enabled = false;
    explicit PcmSink(AudioService& service) : audio(service) {}
    static audio_render_handle_t Init(void* cfg, int) { return cfg; }
    static int Open(audio_render_handle_t, av_render_audio_frame_info_t* info) {
        return info && info->sample_rate == 24000 && info->channel == 1 &&
                       info->bits_per_sample == 16
                   ? 0
                   : -1;
    }
    static int Write(audio_render_handle_t ctx, av_render_audio_frame_t* frame) {
        AudioWorkScope timing(AudioWorkStage::kPcmSink);
        auto& self = *static_cast<PcmSink*>(ctx);
        if (!self.active.load())
            return 0;  // 取消后的旧回调不得重新入队。
        if (frame->size == 0)
            return 0;
        const int64_t ready_us = self.trace_enabled ? esp_timer_get_time() : 0;
        if (frame->size < 0 || frame->size % 2 || !frame->data ||
            !self.audio.PushPcmPlayback(reinterpret_cast<const int16_t*>(frame->data),
                                        frame->size / 2, ready_us)) {
            if (self.active.load()) {
                ESP_LOGE(kTag, "DOWNLINK_ENQUEUE_FAILED bytes=%d", frame->size);
                self.failed.store(true);
            }
            return -1;
        }
        return 0;
    }
    static int Latency(audio_render_handle_t, uint32_t* latency) {
        // 不提供虚构的硬件排空时刻；AVRender 采用无音视频同步模式。
        *latency = 0;
        return 0;
    }
    static int Info(audio_render_handle_t, av_render_audio_frame_info_t* info) {
        *info = {1, 16, 24000};
        return 0;
    }
    static int Speed(audio_render_handle_t, float speed) { return speed == 1.0f ? 0 : -1; }
    // AVRender 会为首包格式重新 open/close，硬件会话由外部 Stop 统一收口。
    static int Close(audio_render_handle_t) { return 0; }
    static void Deinit(audio_render_handle_t) {}
};
}  // namespace

// 只有建会后台任务创建和销毁资源，SDK 回调只记录连接事实。
struct LivekitUplink::Impl {
    PcmSource source;
    PcmSink sink;
    av_render_handle_t renderer = nullptr;
    audio_render_handle_t audio_render = nullptr;
    VoiceSessionControl control;
    struct ControlPacket {
        char sender[129];
        char body[1025];
        size_t size;
        int64_t received_us = 0;
    };
    QueueHandle_t control_queue = nullptr;
    std::function<void()> on_control_pending;
    bool end_requested = false;
    std::string end_request_id;
    struct OutputObservation {
        uint32_t token = 0;
        std::string output_id, sender;
    };
    std::array<OutputObservation, 8> outputs{};
    std::string session_id, device_id;
    std::string latest_output, latest_sender;
    bool touch_interrupt = false, button_interrupt = false;
    bool output_generating = false;
    uint64_t interrupt_sequence = 0;
    struct PendingInterrupt {
        std::string request, output, sender, body;
        int64_t started_ms = 0;
        bool retried = false;
    } interrupt;
    uint32_t playback_sequence = 0;
    esp_capture_handle_t capture = nullptr;
    livekit_room_handle_t room = nullptr;
    std::atomic<livekit_connection_state_t> state{LIVEKIT_CONNECTION_STATE_DISCONNECTED};
    std::atomic<bool> stopping{true}, joined{false};
    int64_t last_downlink_stats_us = 0;
    av_render_audio_stats_t downlink_stats{};

    // 先关压缩入口，停止 PCM 唤醒 Adec，再确认旧队列与在途解码均已结束。
    bool StopDownlink() {
        if (renderer)
            av_render_close_audio_input(renderer);
        sink.active.store(false);
        const bool stopped = source.audio.StopPcmPlayback();
        const bool flushed = !renderer || av_render_flush_audio_timeout(renderer, 1000) == 0;
        if (!stopped || !flushed) {
            ESP_LOGE(kTag, "DOWNLINK_STOP_FAILED pcm_stopped=%d flushed=%d", stopped, flushed);
            sink.failed.store(true);
        }
        return stopped && flushed;
    }

    // 统计在会话后台每五秒汇总；媒体回调不查询队列或输出日志。
    void PublishDownlinkStats() {
        av_render_audio_stats_t stats{};
        if (!renderer || av_render_get_audio_stats(renderer, &stats) != 0)
            return;
        if (stats.state != downlink_stats.state || stats.config != downlink_stats.config)
            sink.failed.store(true);
        if (!source.trace_enabled || esp_timer_get_time() - last_downlink_stats_us < 5000000)
            return;
        uint32_t count = 0;
        for (unsigned i = 0; i < AV_RENDER_AUDIO_HIST_BUCKETS; ++i)
            count += stats.callback_hist[i] - downlink_stats.callback_hist[i];
        auto percentile = [&](uint32_t percentage) -> uint32_t {
            uint32_t seen = 0;
            for (unsigned i = 0; i < AV_RENDER_AUDIO_HIST_BUCKETS; ++i) {
                seen += stats.callback_hist[i] - downlink_stats.callback_hist[i];
                if (count &&
                    static_cast<uint64_t>(seen) * 100 >= static_cast<uint64_t>(count) * percentage)
                    return i + 1 == AV_RENDER_AUDIO_HIST_BUCKETS ? UINT32_MAX : 16U << i;
            }
            return 0U;
        };
        ESP_LOGI(kTag,
                 "DOWNLINK_RX accepted=%lu full=%lu busy=%lu closed=%lu stale=%lu invalid=%lu "
                 "state=%lu config=%lu high_bytes=%lu residence_max_us=%lu callback_p95_us=%lu "
                 "callback_p99_us=%lu callback_max_us=%lu flush_ok=%lu flush_timeout=%lu "
                 "init_max_us=%lu",
                 (unsigned long)(stats.accepted - downlink_stats.accepted),
                 (unsigned long)(stats.full - downlink_stats.full),
                 (unsigned long)(stats.busy - downlink_stats.busy),
                 (unsigned long)(stats.closed - downlink_stats.closed),
                 (unsigned long)(stats.stale - downlink_stats.stale),
                 (unsigned long)(stats.invalid - downlink_stats.invalid),
                 (unsigned long)stats.state, (unsigned long)stats.config,
                 (unsigned long)stats.queue_high_water, (unsigned long)stats.residence_max_us,
                 (unsigned long)percentile(95), (unsigned long)percentile(99),
                 (unsigned long)stats.callback_max_us, (unsigned long)stats.flush_ok,
                 (unsigned long)stats.flush_timeout, (unsigned long)stats.stream_init_max_us);
        PublishAudioRuntimeTrace();
        downlink_stats = stats;
        last_downlink_stats_us = esp_timer_get_time();
    }

    explicit Impl(AudioService& audio) : source(audio), sink(audio) {}
    ~Impl() {
        if (control_queue)
            vQueueDelete(control_queue);
    }

    // 原输出 ID 只在控制线程绑定一次；音频队列携带不可变 token，不读取“最新 ID”。
    void ObserveOutput(const VoiceControlResult& result, const ControlPacket& packet) {
        if (!source.trace_enabled || result.output_id.empty())
            return;
        auto previous = std::find_if(outputs.begin(), outputs.end(), [&](const auto& item) {
            return item.token && item.output_id == result.output_id;
        });
        if (result.output_started && previous == outputs.end()) {
            const auto token = source.audio.BeginPcmPlaybackObservation(packet.received_us);
            if (token)
                outputs[(token - 1) % outputs.size()] = {token, result.output_id, packet.sender};
        } else if (result.output_ended && previous != outputs.end()) {
            source.audio.EndPcmPlaybackObservation(previous->token);
        }
    }

    // 复用已有 100 ms 后台轮询；每次最多发送两条事实，绝不阻塞音频线程。
    void PublishPlaybackMetrics() {
        if (!source.trace_enabled)
            return;
        PcmPlaybackMetric metric;
        for (unsigned count = 0; count < 2 && source.audio.TakePcmPlaybackMetric(metric); ++count) {
            const auto& binding = outputs[(metric.token - 1) % outputs.size()];
            if (binding.token != metric.token)
                continue;
            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(),
                                                                 cJSON_Delete);
            if (!root)
                continue;
            const bool started = metric.write_completed_us > 0 && !metric.ambiguous;
            const char* type = started ? "output.playback.started" : "output.playback.unavailable";
            timeval wall{};
            gettimeofday(&wall, nullptr);
            const auto mono_us = esp_timer_get_time();
            cJSON_AddNumberToObject(root.get(), "schemaVersion", 1);
            cJSON_AddStringToObject(root.get(), "topic", kVoiceControlTopic);
            cJSON_AddStringToObject(root.get(), "type", type);
            cJSON_AddStringToObject(root.get(), "sessionId", session_id.c_str());
            cJSON_AddStringToObject(root.get(), "deviceId", device_id.c_str());
            cJSON_AddStringToObject(root.get(), "source", "device");
            cJSON_AddStringToObject(root.get(), "target", "agent");
            cJSON_AddNumberToObject(root.get(), "seq", ++playback_sequence);
            cJSON_AddNumberToObject(root.get(), "ts", wall.tv_sec + wall.tv_usec / 1000000.0);
            auto* payload = cJSON_AddObjectToObject(root.get(), "payload");
            if (!payload)
                continue;
            cJSON_AddStringToObject(payload, "outputSegmentId", binding.output_id.c_str());
            cJSON_AddNumberToObject(payload, "observationId", metric.token);
            cJSON_AddStringToObject(payload, "boundary", "codec_write_returned_success");
            cJSON_AddStringToObject(payload, "correlation",
                                    metric.ambiguous ? "unavailable" : "control_window");
            cJSON_AddNumberToObject(payload, "codecWriteErrors", metric.write_errors);
            const auto stamp = [payload](const char* key, int64_t value) {
                if (value > 0)
                    cJSON_AddNumberToObject(payload, key, static_cast<double>(value));
            };
            stamp("outputIntentReceivedMonoUs", metric.marker_us);
            stamp("firstPcmReadyMonoUs", metric.first_pcm_us);
            stamp("firstAudiblePcmReadyMonoUs", metric.first_audible_pcm_us);
            if (started) {
                stamp("playbackPcmReadyMonoUs", metric.playback_pcm_us);
                stamp("codecWriteStartedMonoUs", metric.write_started_us);
                stamp("codecWriteCompletedMonoUs", metric.write_completed_us);
            }
            stamp("reportedMonoUs", mono_us);
            // UTC 仅为设备当前墙钟回推估计，不能当作已知误差的跨机时钟同步。
            if (started && wall.tv_sec >= 1704067200 && metric.write_completed_us <= mono_us) {
                stamp("deviceObservedAtUtcEpochMs", (wall.tv_sec * 1000000LL + wall.tv_usec -
                                                     (mono_us - metric.write_completed_us)) /
                                                        1000);
            }
            if (!started)
                cJSON_AddStringToObject(
                    payload, "reason",
                    metric.ambiguous ? "ambiguous_audio_boundary" : "not_observed_before_deadline");
            char body[1025];
            if (!cJSON_PrintPreallocated(root.get(), body, sizeof(body), false)) {
                ESP_LOGW(kTag, "PLAYBACK_METRIC_DROPPED reason=message_too_large");
                continue;
            }
            livekit_data_payload_t data{reinterpret_cast<uint8_t*>(body), strlen(body)};
            char* destination = const_cast<char*>(binding.sender.c_str());
            livekit_data_publish_options_t options{};
            options.payload = &data;
            options.topic = const_cast<char*>(kVoiceControlTopic);
            options.destination_identities = &destination;
            options.destination_identities_count = 1;
            ESP_LOGI(kTag, "PLAYBACK_METRIC_SEND type=%s stack_free_min=%lu", type,
                     static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
            const bool sent = livekit_room_publish_data(room, &options) == LIVEKIT_ERR_NONE;
            ESP_LOGI(kTag, "PLAYBACK_METRIC outputId=%s type=%s sent=%d stack_free_min=%lu",
                     binding.output_id.c_str(), type, sent,
                     static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
        }
    }

    // SDK 回调只复制受限长度的当前房间数据，网络发送与退出由后台负责。
    static void OnData(const livekit_data_received_t* data, void* context) {
        auto& self = *static_cast<Impl*>(context);
        if (self.stopping.load() || !self.control_queue || !data || !data->topic ||
            strcmp(data->topic, kVoiceControlTopic) || !data->sender_identity ||
            !data->payload.bytes || data->payload.size == 0 || data->payload.size > 1024 ||
            strlen(data->sender_identity) > 128)
            return;
        ControlPacket packet{};
        strcpy(packet.sender, data->sender_identity);
        packet.size = data->payload.size;
        packet.received_us = self.source.trace_enabled ? esp_timer_get_time() : 0;
        memcpy(packet.body, data->payload.bytes, packet.size);
        if (xQueueSend(self.control_queue, &packet, 0) != pdTRUE) {
            ESP_LOGW(kTag, "CONTROL_DROPPED reason=queue_full");
            return;
        }
        if (self.on_control_pending)
            self.on_control_pending();
    }

    // 解码错误转换为原媒体故障事件，避免保持一轮永远无声的会话。
    static int OnRender(av_render_event_t event, void* context) {
        auto& self = *static_cast<Impl*>(context);
        if (!self.stopping.load() && event == AV_RENDER_EVENT_AUDIO_DECODE_ERR &&
            self.source.on_failure)
            self.source.on_failure();
        return 0;
    }

    // 不在 SDK 回调内停止房间或修改 Application，避免跨线程重入。
    static void OnState(livekit_connection_state_t state, void* context) {
        auto& self = *static_cast<Impl*>(context);
        self.state.store(state);
        if (state == LIVEKIT_CONNECTION_STATE_CONNECTED)
            self.joined.store(true);
        else if (state == LIVEKIT_CONNECTION_STATE_DISCONNECTED ||
                 state == LIVEKIT_CONNECTION_STATE_FAILED)
            self.joined.store(false);
        ESP_LOGI(kTag, "ROOM_STATE state=%s", livekit_connection_state_str(state));
        if (!self.stopping.load() &&
            (state == LIVEKIT_CONNECTION_STATE_FAILED ||
             state == LIVEKIT_CONNECTION_STATE_DISCONNECTED) &&
            self.source.on_failure) {
            self.source.on_failure();
        }
    }

    // 服务器返回的房间信息作为实际信令入房证据，不输出凭据。
    static void OnRoom(const livekit_room_info_t* info, void* context) {
        if (!static_cast<Impl*>(context)->source.trace_enabled)
            return;
        ESP_LOGI(kTag, "ROOM_INFO participants=%lu",
                 static_cast<unsigned long>(info->participant_count));
    }
};

LivekitUplink::LivekitUplink(AudioService& audio) : impl_(std::make_unique<Impl>(audio)) {}
LivekitUplink::~LivekitUplink() { Stop(); }

// 保留 capture 上行，并使用同版本 AVRender 解码、转为原扬声器格式。
bool LivekitUplink::Start(const VoiceConnection& connection, bool trace_enabled,
                          const std::function<void()>& on_failure,
                          const std::function<bool()>& should_connect,
                          const std::function<void()>& on_control_pending) {
    Stop();
    auto& self = *impl_;
    if (time(nullptr) + 35 >= connection.expires_epoch) {
        ESP_LOGE(kTag, "ROOM_START_FAILED reason=credentials_expiring");
        return false;
    }
    if (livekit_system_init() != LIVEKIT_ERR_NONE) {
        return false;
    }
    static const auto kEncoderResult = esp_audio_enc_register_default();
    if (kEncoderResult != ESP_OK) {
        return false;
    }
    static const auto kDecoderResult = esp_audio_dec_register_default();
    if (kDecoderResult != ESP_OK || !InitializeAudioRuntimeTrace(trace_enabled) ||
        !self.source.audio.StartPcmPlayback(trace_enabled))
        return false;
    if (!self.control_queue)
        self.control_queue = xQueueCreate(4, sizeof(Impl::ControlPacket));
    if (!self.control_queue) {
        Stop();
        return false;
    }
    xQueueReset(self.control_queue);
    self.control.Start(connection.session_id, connection.identity.substr(7));
    self.source.full_duplex = connection.full_duplex;
    self.touch_interrupt = connection.touch_interrupt;
    self.button_interrupt = connection.button_interrupt;
    self.interrupt_sequence = 0;
    self.source.downlink_busy = [&self]() {
        av_render_fifo_stat_t fifo{};
        return self.source.audio.IsPcmPlaybackActive() ||
               (self.renderer && (av_render_get_audio_fifo_level(self.renderer, &fifo) != 0 ||
                                  fifo.q_num > 0 || fifo.render_q_num > 0));
    };
    self.session_id = connection.session_id;
    self.device_id = connection.identity.substr(7);
    self.outputs = {};
    self.playback_sequence = 0;
    self.end_requested = false;
    self.end_request_id.clear();
    self.on_control_pending = on_control_pending;
    self.sink.failed.store(false);
    self.sink.active.store(true);
    audio_render_cfg_t sink_config{};
    sink_config.cfg = &self.sink;
    sink_config.cfg_size = sizeof(self.sink);
    sink_config.ops = {PcmSink::Init, PcmSink::Open,  PcmSink::Write, PcmSink::Latency,
                       PcmSink::Info, PcmSink::Speed, PcmSink::Close, PcmSink::Deinit};
    self.audio_render = audio_render_alloc_handle(&sink_config);
    av_render_cfg_t render_config{};
    render_config.audio_render = self.audio_render;
    render_config.sync_mode = AV_RENDER_SYNC_NONE;
    render_config.audio_raw_fifo_size = 8192;
    render_config.allow_drop_data = true;
    render_config.nonblocking_audio = true;
    render_config.opus_decode_to_fixed_output = true;
    render_config.audio_stats_enabled = trace_enabled;
    render_config.audio_max_residence_ms = 200;
    self.last_downlink_stats_us = esp_timer_get_time();
    self.downlink_stats = {};
    if (self.audio_render)
        self.renderer = av_render_open(&render_config);
    if (!self.renderer) {
        Stop();
        return false;
    }
    av_render_audio_frame_info_t output_info{1, 16, 24000};
    // 此固定版本总是返回 WRONG_STATE，但已在源码确认其保存 aud_fix_info。
    av_render_set_fixed_frame_info(self.renderer, &output_info);
    av_render_set_event_cb(self.renderer, Impl::OnRender, &self);
    esp_capture_cfg_t capture_config{};
    capture_config.sync_mode = ESP_CAPTURE_SYNC_MODE_AUDIO;
    capture_config.audio_src = &self.source;
    if (esp_capture_open(&capture_config, &self.capture) != ESP_CAPTURE_ERR_OK ||
        !ConfigureOpusCapture(self.capture)) {
        Stop();
        return false;
    }
    livekit_room_options_t options{};
    options.publish.kind = LIVEKIT_MEDIA_TYPE_AUDIO;
    options.publish.audio_encode.codec = LIVEKIT_AUDIO_CODEC_OPUS;
    options.publish.audio_encode.sample_rate = 16000;
    options.publish.audio_encode.channel_count = 1;
    options.publish.capturer = self.capture;
    options.subscribe.kind = LIVEKIT_MEDIA_TYPE_AUDIO;
    options.subscribe.renderer = self.renderer;
    options.on_data_received = Impl::OnData;
    options.on_state_changed = Impl::OnState;
    options.on_room_info = Impl::OnRoom;
    options.ctx = &self;
    self.source.trace_enabled = trace_enabled;
    self.sink.trace_enabled = trace_enabled;
    self.source.on_failure = on_failure;
    self.source.failed.store(false);
    self.stopping.store(false);
    self.state.store(LIVEKIT_CONNECTION_STATE_DISCONNECTED);
    if (livekit_room_create(&self.room, &options) != LIVEKIT_ERR_NONE ||
        livekit_room_connect(self.room, connection.livekit_url.c_str(), connection.token.c_str()) !=
            LIVEKIT_ERR_NONE) {
        Stop();
        return false;
    }
    const int64_t deadline = esp_timer_get_time() + 30000000;
    while (esp_timer_get_time() < deadline) {
        const auto state = self.state.load();
        if (state == LIVEKIT_CONNECTION_STATE_CONNECTED) {
            ESP_LOGI(kTag, "ROOM_CONNECTED");
            return true;
        }
        if (!should_connect() || state == LIVEKIT_CONNECTION_STATE_FAILED ||
            self.source.failed.load() || self.sink.failed.load() || self.end_requested) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGE(kTag, "ROOM_START_FAILED reason=%s",
             livekit_failure_reason_str(livekit_room_get_failure_reason(self.room)));
    Stop();
    return false;
}

// 先关采集，再销毁 SDK，最后关闭 capture，保证源与上下文活到回调结束。
void LivekitUplink::Stop() {
    auto& self = *impl_;
    self.stopping.store(true);
    if (self.renderer)
        av_render_close_audio_input(self.renderer);
    self.sink.active.store(false);
    self.source.active.store(false);
    self.source.audio.StopPcmUplink();
    if (!self.source.audio.StopPcmPlayback()) {
        ESP_LOGE(kTag, "DOWNLINK_STOP_FAILED reason=output_in_flight");
    }
    if (self.room) {
        livekit_room_close(self.room);
        livekit_room_destroy(self.room);
        self.room = nullptr;
    }
    if (self.capture) {
        esp_capture_close(self.capture);
        self.capture = nullptr;
    }
    if (self.renderer) {
        if (av_render_close(self.renderer) != 0)
            esp_system_abort("downlink decoder did not stop");
        self.renderer = nullptr;
    }
    if (self.audio_render) {
        audio_render_free_handle(self.audio_render);
        self.audio_render = nullptr;
    }
    if (self.control_queue)
        xQueueReset(self.control_queue);
    self.control.Stop();
    self.outputs = {};
    self.interrupt = {};
    self.output_generating = false;
    self.latest_output.clear();
    self.latest_sender.clear();
    self.source.downlink_busy = {};
    self.session_id.clear();
    self.device_id.clear();
    self.end_requested = false;
    self.end_request_id.clear();
    self.on_control_pending = {};
    self.joined.store(false);
}

// 房间回眠或 SDK 重连中保留已加入事实，明确断开或停止后才变为 false。
bool LivekitUplink::IsJoined() const { return impl_->joined.load(); }

// 与 SDK 回调分开：ACK 同 topic 定向可靠发送，成功后才允许后台退房。
void LivekitUplink::Poll() {
    auto& self = *impl_;
    if (!self.room || self.stopping.load())
        return;
    self.PublishDownlinkStats();
    if (self.sink.failed.exchange(false) && self.source.on_failure) {
        ESP_LOGE(kTag, "ROOM_MEDIA_FAILURE source=downlink");
        self.source.on_failure();
    }
    Impl::ControlPacket packet{};
    for (unsigned count = 0; count < 4 && xQueueReceive(self.control_queue, &packet, 0) == pdTRUE;
         ++count) {
        timeval now{};
        gettimeofday(&now, nullptr);
        std::string ack_code;
        const auto ack = self.control.InterruptAck(
            packet.sender, std::string_view(packet.body, packet.size), self.interrupt.sender,
            self.interrupt.request, self.interrupt.output, &ack_code);
        if (ack) {
            ESP_LOGI(kTag, "INTERRUPT_ACK reqId=%s outputId=%s result=%d code=%s",
                     self.interrupt.request.c_str(), self.interrupt.output.c_str(), ack,
                     ack_code.c_str());
            self.interrupt = {};
            if (ack < 0)
                self.sink.failed.store(true);
            continue;
        }
        auto result = self.control.Handle(
            kVoiceControlTopic, packet.sender, std::string_view(packet.body, packet.size),
            now.tv_sec + now.tv_usec / 1000000.0, esp_timer_get_time() / 1000);
        if (result.output_started) {
            // 新输出已取代旧输出，旧打断的迟到 ACK 或超时不能终止新回复。
            if (self.interrupt.output != result.output_id)
                self.interrupt = {};
            self.output_generating = true;
            self.latest_output = result.output_id;
            self.latest_sender = packet.sender;
        }
        if (result.output_ended && result.output_id == self.latest_output)
            self.output_generating = false;
        if (result.output_interrupted) {
            // 先拒收旧回调，再清硬件待播队列和 SDK 解码 FIFO；上行与房间保持。
            self.StopDownlink();
        } else if (result.output_started && !self.sink.active.load()) {
            // 下一条已确认输出意图才恢复播放；旧结束包不能恢复或取消新回复。
            if (!self.sink.failed.load() &&
                self.source.audio.StartPcmPlayback(self.source.trace_enabled)) {
                self.sink.active.store(true);
                if (av_render_open_audio_input(self.renderer) != 0) {
                    self.StopDownlink();
                    self.sink.failed.store(true);
                }
            } else {
                ESP_LOGE(kTag, "DOWNLINK_RESTART_FAILED outputId=%s", self.latest_output.c_str());
                self.sink.failed.store(true);
            }
        }
        // 恢复播放会重置观测，必须随后绑定本条输出的固定 token。
        self.ObserveOutput(result, packet);
        if (result.ack.empty())
            continue;
        livekit_data_payload_t payload{reinterpret_cast<uint8_t*>(result.ack.data()),
                                       result.ack.size()};
        char* destination = packet.sender;
        livekit_data_publish_options_t options{};
        options.payload = &payload;
        options.topic = const_cast<char*>(kVoiceControlTopic);
        options.destination_identities = &destination;
        options.destination_identities_count = 1;
        const bool sent = livekit_room_publish_data(self.room, &options) == LIVEKIT_ERR_NONE;
        ESP_LOGI(kTag, "CONTROL_ACK reqId=%s sent=%d accepted_end=%d", result.request_id.c_str(),
                 sent, result.end_session);
        if (sent && result.end_session) {
            self.end_requested = true;
            self.end_request_id = result.request_id;
        }
    }
    if (!self.interrupt.request.empty()) {
        const auto elapsed = esp_timer_get_time() / 1000 - self.interrupt.started_ms;
        if (elapsed >= 1500) {
            ESP_LOGE(kTag, "INTERRUPT_ACK_TIMEOUT reqId=%s outputId=%s",
                     self.interrupt.request.c_str(), self.interrupt.output.c_str());
            self.interrupt = {};
            self.sink.failed.store(true);
        } else if (elapsed >= 750 && !self.interrupt.retried) {
            self.interrupt.retried = true;
            PublishInterrupt();
        }
    }
    self.PublishPlaybackMetrics();
}

// 在原会话后台可靠发送同一请求，不阻塞输入/输出任务。
bool LivekitUplink::PublishInterrupt() {
    auto& self = *impl_;
    livekit_data_payload_t payload{reinterpret_cast<uint8_t*>(self.interrupt.body.data()),
                                   self.interrupt.body.size()};
    char* destination = self.interrupt.sender.data();
    livekit_data_publish_options_t options{};
    options.payload = &payload;
    options.topic = const_cast<char*>(kVoiceControlTopic);
    options.destination_identities = &destination;
    options.destination_identities_count = 1;
    return self.room && livekit_room_publish_data(self.room, &options) == LIVEKIT_ERR_NONE;
}

// 显式打断先清本地旧输出，只有匹配 ACK 才收口请求，下一意图才允许新音频入队。
bool LivekitUplink::RequestInterrupt(bool touch) {
    auto& self = *impl_;
    if (!self.room || self.stopping.load() || !self.joined.load() ||
        !self.interrupt.request.empty() ||
        !(touch ? self.touch_interrupt : self.button_interrupt) || self.latest_output.empty() ||
        !self.source.downlink_busy || (!self.output_generating && !self.source.downlink_busy()))
        return false;
    if (!self.StopDownlink())
        return false;
    const auto request = "int-" + std::to_string(esp_timer_get_time());
    const auto sequence = ++self.interrupt_sequence;
    timeval now{};
    gettimeofday(&now, nullptr);
    const double seconds = now.tv_sec + now.tv_usec / 1000000.0;
    auto* root = cJSON_CreateObject();
    if (!root) {
        self.sink.failed.store(true);
        return false;
    }
    cJSON_AddNumberToObject(root, "schemaVersion", 1);
    cJSON_AddStringToObject(root, "topic", kVoiceControlTopic);
    cJSON_AddStringToObject(root, "type", "output.interrupt");
    cJSON_AddStringToObject(root, "reqId", request.c_str());
    cJSON_AddStringToObject(root, "sessionId", self.session_id.c_str());
    cJSON_AddStringToObject(root, "deviceId", self.device_id.c_str());
    cJSON_AddStringToObject(root, "source", "device");
    cJSON_AddStringToObject(root, "target", "agent");
    cJSON_AddNumberToObject(root, "seq", sequence);
    cJSON_AddNumberToObject(root, "ts", seconds);
    cJSON_AddNumberToObject(root, "expiresAt", seconds + 1.5);
    auto* body = cJSON_AddObjectToObject(root, "payload");
    if (body) {
        cJSON_AddStringToObject(body, "outputSegmentId", self.latest_output.c_str());
        cJSON_AddStringToObject(body, "interruptSource", touch ? "TOUCH" : "BUTTON");
    }
    char buffer[1025];
    const bool encoded = body && cJSON_PrintPreallocated(root, buffer, sizeof(buffer), false);
    cJSON_Delete(root);
    if (!encoded) {
        self.sink.failed.store(true);
        return false;
    }
    self.interrupt = {request, self.latest_output,          self.latest_sender,
                      buffer,  esp_timer_get_time() / 1000, false};
    const bool sent = PublishInterrupt();
    ESP_LOGI(kTag, "INTERRUPT_SENT reqId=%s outputId=%s source=%s sent=%d",
             self.interrupt.request.c_str(), self.interrupt.output.c_str(),
             touch ? "TOUCH" : "BUTTON", sent);
    return true;
}

bool LivekitUplink::EndRequested() const { return impl_->end_requested; }
const std::string& LivekitUplink::EndRequestId() const { return impl_->end_request_id; }
bool LivekitUplink::IsSpeaking() { return impl_->source.audio.IsPcmPlaybackActive(); }

// 活动来自本机 VAD 与实际播放，静音 PCM、诊断控制包和连接心跳不刷新空闲时间。
int64_t LivekitUplink::LastDialogueActivityUs() {
    return IsSpeaking() ? esp_timer_get_time() : impl_->source.audio.PcmSpeechActivityUs();
}

}  // namespace cubee
