#pragma once

#include <mqtt_client.h>
#include <cstdint>
#include <string>

namespace cubee {

// 由建会后台任务推进普通属性遥测，RSSI 与房间共用全量周期，不积压离线历史。
class RssiTelemetry {
public:
    // 两个订阅确认后开始，每次 MQTT 重连重新选择首包延迟。
    void Connect(esp_mqtt_client_handle_t client, const std::string& device_id);

    // 在 MQTT 客户端销毁前解除引用，不补发离线期间的历史采样。
    void Disconnect();

    // 每十秒最多读取一次当前 AP；变化增量不重置随机全量期限。
    void Poll();

    // 完整普通属性快照复用原全量定时器；命令后的可靠增量由控制模块负责。
    void SetVoiceTraceEnabled(bool enabled) {
        have_voice_trace_ = true;
        voice_trace_enabled_ = enabled;
    }

    // 音量即时可靠增量由属性控制器发送，普通全量复用原周期，不新增采样或定时器。
    void SetSpeakerVolume(int volume) {
        if (volume >= 0 && volume <= 100)
            speaker_volume_ = volume;
    }

    // 仅在实际入房/离房后调用；变化增量立即调度，不重置全量定时器。
    void SetVoiceRoomJoined(bool joined) {
        if (have_voice_room_ && voice_room_joined_ != joined && client_) {
            room_dirty_ = true;
            retry_after_us_ = 0;
        }
        have_voice_room_ = true;
        voice_room_joined_ = joined;
    }

    // 返回下一次采样、房间变化或全量期限的等待时间，供现有事件等待复用。
    uint32_t NextDelayMs() const;

private:
    esp_mqtt_client_handle_t client_ = nullptr;
    std::string topic_;
    int64_t next_sample_us_ = 0, next_full_us_ = 0, retry_after_us_ = 0;
    int rssi_ = 0, reported_rssi_ = 0;
    bool valid_sample_ = false, have_baseline_ = false;
    bool have_voice_trace_ = false, voice_trace_enabled_ = false;
    int speaker_volume_ = -1;
    bool have_voice_room_ = false, voice_room_joined_ = false, room_dirty_ = false;
};

}  // namespace cubee
