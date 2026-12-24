#pragma once
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/queue.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include "engines/afe_audio_engine.h"
#include "esp_ae_rate_cvt.h"
#include "fixed_queue.h"
#include "pcm_playback_metrics.h"

// 一条采集链和一条播放链。编解码由 LiveKit 处理，这里仅传输 PCM。
class AudioService {
public:
    AudioService();
    void Initialize(AudioCodec* codec);
    void Start();
    // 待确认镜像在启动音频任务前验证重采样器和本地唤醒模型。
    bool SelfTest() {
        return codec_ && (codec_->input_sample_rate() == 16000 || input_resampler_) && InitializeAudioEngine();
    }
    bool EnableWakeWordDetection(bool enable);
    bool TakeWake() { return audio_engine_.TakeWake(); }
    // LiveKit 的输入适配帧：20 ms、16 kHz、单声道、有符号 16 位 PCM。
    struct PcmUplinkFrame {
        int16_t samples[320];
    };
    // 开始采集时固定诊断选择；复用输入任务，队列最多保存八帧。
    bool StartPcmUplink(bool trace_enabled, bool full_duplex);
    // 后台停止并等待输入任务释放本轮采集；不在输入任务或主循环内调用。
    bool StopPcmUplink();
    // SDK 消费任务等待一帧，每 100 ms 检查停止；停止或输入失败时返回 false。
    bool ReadPcmUplink(PcmUplinkFrame& frame);
    // 固件后台读取本轮本地语音活动的单调时刻，不统计静音帧或网络流量。
    int64_t PcmSpeechActivityUs() const;
    // LiveKit 解码后的 PCM 走原输出任务；固定 24 kHz 单声道，最长 120 ms。
    bool StartPcmPlayback(bool trace_enabled = false);
    bool PushPcmPlayback(const int16_t* samples, size_t count, int64_t ready_us = 0);
    // 控制线程登记输出边界，音频线程只记录时间；不在播放路径发送网络。
    uint32_t BeginPcmPlaybackObservation(int64_t received_us);
    void EndPcmPlaybackObservation(uint32_t token);
    bool TakePcmPlaybackMetric(PcmPlaybackMetric& result);
    // 先拒绝新帧、清队列，再有界等待在途写入；新房间须经过此屏障。
    bool StopPcmPlayback();
    // 有声 PCM、在途输出及 200 ms 尾部状态，供说话表情与半双工本地采播门控使用。
    bool IsPcmPlaybackActive();

private:
    struct AudioTask {
        std::vector<int16_t> pcm;
        uint32_t pcm_observation_token = 0;
        int64_t pcm_ready_us = 0;
        bool pcm_audible = false;
    };
    AudioCodec* codec_ = nullptr;
    AfeAudioEngine audio_engine_;
    bool audio_engine_initialized_ = false;
    std::atomic<bool> voice_detected_{false};
    std::atomic<int64_t> pcm_last_speech_us_{0};
    EventGroupHandle_t event_group_ = nullptr;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    FixedQueue<AudioTask, 2> audio_playback_queue_;
    bool output_in_flight_ = false;
    uint32_t playback_generation_ = 0;
    bool IsPlaybackDrainedLocked() const {
        return audio_playback_queue_.empty() && !output_in_flight_;
    }
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    std::atomic<bool> pcm_uplink_enabled_{false};
    std::atomic<bool> pcm_uplink_trace_enabled_{false};
    QueueHandle_t pcm_uplink_queue_ = nullptr;
    bool pcm_playback_enabled_ = false;  // 由 audio_queue_mutex_ 保护。
    int64_t pcm_playback_until_us_ = 0;
    uint32_t pcm_playback_samples_ = 0;
    uint32_t pcm_audible_blocks_ = 0;
    PcmPlaybackMetrics pcm_playback_metrics_;
    // 单一输入任务负责采集、降采样和入队；队列满时丢弃新帧并统计。
    void RunPcmUplink();
    bool pcm_uplink_full_duplex_ = false;
    void QueuePcmUplink(const std::vector<int16_t>& data);
    std::atomic<uint32_t> pcm_uplink_dropped_{0};
    std::atomic<bool> wake_requested_{false};
    void AudioInputTask();
    void AudioOutputTask();
    bool InitializeAudioEngine();
};
