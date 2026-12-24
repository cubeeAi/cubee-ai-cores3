#include "audio_runtime_trace.h"

#include <esp_audio_dec_reg.h>
#include <esp_audio_enc_reg.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_opus_enc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <array>
#include <atomic>
#include <cstring>

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeAudioBudget";
constexpr size_t kStages = static_cast<size_t>(AudioWorkStage::kCount);
constexpr const char* kNames[] = {"afe_feed", "opus_encode", "opus_decode", "pcm_read", "pcm_sink"};
struct Timing {
    std::atomic<uint32_t> count{0}, total_us{0}, max_us{0}, over_20ms{0};
};
struct PreviousTiming {
    uint32_t count = 0, total_us = 0, over_20ms = 0;
};
struct TaskSample {
    const char* name;
    UBaseType_t number = 0;
    configRUN_TIME_COUNTER_TYPE runtime = 0;
};
std::array<TaskSample, 13> tasks{{
    {"audio_input"},
    {"audio_output"},
    {"audio_afe"},
    {"aenc_0"},
    {"Adec"},
    {"AUD_SRC"},
    {"buffer_in"},
    {"lk_peer_sub"},
    {"lk_peer_pub"},
    {"lk_eng_stream"},
    {"IDLE0"},
    {"IDLE1"},
    {"wifi"},
}};
std::array<Timing, kStages> timings;
std::array<PreviousTiming, kStages> previous_timings;
std::atomic<bool> enabled{false};
int64_t previous_sample_us = 0;
esp_audio_enc_ops_t original_encoder{}, traced_encoder{};
esp_audio_dec_ops_t original_decoder{}, traced_decoder{};
bool installed = false;

// 代理保持 SDK 原配置、句柄、输出和错误码，只在创建时记录最终 Opus 配置。
esp_audio_err_t OpenEncoder(void* cfg, uint32_t size, void** handle) {
    const auto ret = original_encoder.open(cfg, size, handle);
    if (enabled.load(std::memory_order_relaxed) && cfg && size == sizeof(esp_opus_enc_config_t)) {
        const auto& c = *static_cast<const esp_opus_enc_config_t*>(cfg);
        ESP_LOGI(kTag,
                 "OPUS_CONFIG rate=%d channels=%d frame_enum=%d application=%d complexity=%d "
                 "bitrate=%d fec=%d dtx=%d vbr=%d result=%d",
                 c.sample_rate, c.channel, c.frame_duration, c.application_mode, c.complexity,
                 c.bitrate, c.enable_fec, c.enable_dtx, c.enable_vbr, ret);
    }
    return ret;
}

// 直接测量 SDK 已注册的 Opus process，不把 PCM 等待并入编码计算。
esp_audio_err_t Encode(void* handle, esp_audio_enc_in_frame_t* in, esp_audio_enc_out_frame_t* out) {
    AudioWorkScope timing(AudioWorkStage::kOpusEncode);
    return original_encoder.process(handle, in, out);
}

// 解码代理在 PCM 输出回调之前返回，排除播放背压。
esp_audio_err_t Decode(void* handle, esp_audio_dec_in_raw_t* raw, esp_audio_dec_out_frame_t* frame,
                       esp_audio_dec_info_t* info) {
    AudioWorkScope timing(AudioWorkStage::kOpusDecode);
    return original_decoder.decode(handle, raw, frame, info);
}

}  // namespace

// 上一房间完全停止后重置统计；注册表只安装一次，避免代理递归或在途更换。
bool InitializeAudioRuntimeTrace(bool trace_enabled) {
    enabled.store(false, std::memory_order_relaxed);
    if (!installed) {
        const auto* enc = esp_audio_enc_get_ops(ESP_AUDIO_TYPE_OPUS);
        const auto* dec = esp_audio_dec_get_ops(ESP_AUDIO_TYPE_OPUS);
        if (!enc || !dec)
            return false;
        original_encoder = traced_encoder = *enc;
        original_decoder = traced_decoder = *dec;
        traced_encoder.open = OpenEncoder;
        traced_encoder.process = Encode;
        traced_decoder.decode = Decode;
        if (esp_audio_enc_register(ESP_AUDIO_TYPE_OPUS, &traced_encoder) != ESP_AUDIO_ERR_OK)
            return false;
        if (esp_audio_dec_register(ESP_AUDIO_TYPE_OPUS, &traced_decoder) != ESP_AUDIO_ERR_OK) {
            esp_audio_enc_register(ESP_AUDIO_TYPE_OPUS, &original_encoder);
            return false;
        }
        installed = true;
    }
    for (auto& stat : timings) {
        stat.count = 0;
        stat.total_us = 0;
        stat.max_us = 0;
        stat.over_20ms = 0;
    }
    previous_timings = {};
    previous_sample_us = 0;
    for (auto& task : tasks) {
        task.number = 0;
        task.runtime = 0;
    }
    enabled.store(trace_enabled, std::memory_order_relaxed);
    return true;
}

AudioWorkScope::AudioWorkScope(AudioWorkStage stage)
    : stage_(stage),
      started_us_(enabled.load(std::memory_order_relaxed) ? esp_timer_get_time() : 0) {}

AudioWorkScope::~AudioWorkScope() {
    if (!started_us_)
        return;
    const auto elapsed = static_cast<uint32_t>(esp_timer_get_time() - started_us_);
    auto& stat = timings[static_cast<size_t>(stage_)];
    stat.count.fetch_add(1, std::memory_order_relaxed);
    stat.total_us.fetch_add(elapsed, std::memory_order_relaxed);
    if (elapsed > 20000)
        stat.over_20ms.fetch_add(1, std::memory_order_relaxed);
    auto old = stat.max_us.load(std::memory_order_relaxed);
    while (old < elapsed &&
           !stat.max_us.compare_exchange_weak(old, elapsed, std::memory_order_relaxed)) {
    }
}

// 五秒采样已知且在房间存活期间稳定的媒体任务，不扫描任务栈或增加采样任务。
void PublishAudioRuntimeTrace() {
    if (!enabled.load(std::memory_order_relaxed))
        return;
    for (size_t i = 0; i < kStages; ++i) {
        const auto count = timings[i].count.load(std::memory_order_relaxed);
        const auto total = timings[i].total_us.load(std::memory_order_relaxed);
        const auto over = timings[i].over_20ms.load(std::memory_order_relaxed);
        const auto n = count - previous_timings[i].count;
        ESP_LOGI(kTag,
                 "AUDIO_WORK stage=%s calls=%lu wall_avg_us=%lu wall_max_us=%lu over_20ms=%lu",
                 kNames[i], (unsigned long)n,
                 (unsigned long)(n ? (total - previous_timings[i].total_us) / n : 0),
                 (unsigned long)timings[i].max_us.load(std::memory_order_relaxed),
                 (unsigned long)(over - previous_timings[i].over_20ms));
        previous_timings[i] = {count, total, over};
    }
#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    const int64_t started = esp_timer_get_time();
    const auto elapsed = started - previous_sample_us;
    for (auto& sample : tasks) {
        const auto handle = xTaskGetHandle(sample.name);
        if (!handle) {
            sample.number = 0;
            continue;
        }
        TaskStatus_t task{};
        // pdFALSE 不扫描大块 PSRAM 栈；房间后台拥有 capture/renderer 的销毁顺序。
        vTaskGetInfo(handle, &task, pdFALSE, eInvalid);
        if (previous_sample_us && elapsed > 0 && sample.number == task.xTaskNumber) {
            const auto runtime = task.ulRunTimeCounter - sample.runtime;
            ESP_LOGI(kTag, "AUDIO_TASK name=%s priority=%u cpu_permille=%lu", sample.name,
                     (unsigned)task.uxCurrentPriority,
                     (unsigned long)(static_cast<uint64_t>(runtime) * 1000 / elapsed));
        }
        sample.number = task.xTaskNumber;
        sample.runtime = task.ulRunTimeCounter;
    }
    previous_sample_us = started;
    ESP_LOGI(kTag,
             "AUDIO_TASK_WINDOW elapsed_us=%lld snapshot_us=%lld internal_free=%u "
             "internal_min=%u internal_largest=%u",
             (long long)elapsed, (long long)(esp_timer_get_time() - started),
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#endif
}
}  // namespace cubee
