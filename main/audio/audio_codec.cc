#include "audio_codec.h"
#include <nvs.h>

#include <driver/i2s_common.h>
#include <esp_log.h>
#include <cstring>

#define TAG "AudioCodec"

AudioCodec::AudioCodec() {}

AudioCodec::~AudioCodec() {}

// 保留原有虚方法分派，只保存驱动返回的真实样本数供当前输出线程观测。
void AudioCodec::OutputData(std::vector<int16_t>& data) {
    last_output_write_samples_ = Write(data.data(), data.size());
}

bool AudioCodec::InputData(std::vector<int16_t>& data) {
    return Read(data.data(), data.size()) == static_cast<int>(data.size());
}

void AudioCodec::EnableInput(bool enable) {
    if (enable == input_enabled_) {
        return;
    }
    input_enabled_ = enable;
    ESP_LOGI(TAG, "Set input enable to %s", enable ? "true" : "false");
}

void AudioCodec::EnableOutput(bool enable) {
    if (enable == output_enabled_) {
        return;
    }
    output_enabled_ = enable;
    ESP_LOGI(TAG, "Set output enable to %s", enable ? "true" : "false");
}

// 只在音频任务启动前恢复一次，0 是有效的静音设置。
void AudioCodec::RestoreVolume() {
    nvs_handle_t handle = 0;
    auto err = nvs_open("audio", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND)
        return;
    if (err == ESP_OK) {
        int32_t volume;
        err = nvs_get_i32(handle, "output_volume", &volume);
        nvs_close(handle);
        if (err == ESP_OK) {
            output_volume_ = volume >= 0 && volume <= 100 ? volume : 10;
            return;
        }
    }
    if (err != ESP_ERR_NVS_NOT_FOUND)
        ESP_LOGW(TAG, "Volume restore failed: %d", err);
}
