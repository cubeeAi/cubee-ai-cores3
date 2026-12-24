#include "rssi_telemetry.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeTelemetry";
constexpr int64_t kSampleUs = 10000000;
}  // namespace

void RssiTelemetry::Connect(esp_mqtt_client_handle_t client, const std::string& device_id) {
    client_ = client;
    topic_ = "cubee/" + device_id + "/telemetry";
    next_sample_us_ = esp_timer_get_time();
    next_full_us_ = next_sample_us_ + static_cast<int64_t>(esp_random() % 60001) * 1000;
    retry_after_us_ = 0;
    valid_sample_ = have_baseline_ = room_dirty_ = false;
}

void RssiTelemetry::Disconnect() {
    client_ = nullptr;
    valid_sample_ = have_baseline_ = room_dirty_ = false;
}

void RssiTelemetry::Poll() {
    if (!client_) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now >= next_sample_us_) {
        next_sample_us_ = now + kSampleUs;
        wifi_ap_record_t ap{};
        valid_sample_ = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        if (valid_sample_) {
            rssi_ = ap.rssi;
            // 初次读取建立比较基线，不能以“变化”名义绕过首包错峰。
            if (!have_baseline_) {
                reported_rssi_ = rssi_;
                have_baseline_ = true;
            }
        }
    }
    const bool full = now >= next_full_us_;
    const bool include_rssi = valid_sample_ && (full || rssi_ != reported_rssi_);
    const bool include_trace = full && have_voice_trace_;
    const bool include_room = have_voice_room_ && (full || room_dirty_);
    const bool include_volume = full && speaker_volume_ >= 0;
    if (now < retry_after_us_ ||
        (!include_rssi && !include_trace && !include_room && !include_volume)) {
        return;
    }
    char body[160], rssi_field[24] = {}, trace_field[32] = {}, room_field[32] = {},
                    volume_field[32] = {};
    if (include_rssi)
        snprintf(rssi_field, sizeof(rssi_field), ",\"rssi\":%d", rssi_);
    if (include_trace)
        snprintf(trace_field, sizeof(trace_field), ",\"voiceTraceEnabled\":%s",
                 voice_trace_enabled_ ? "true" : "false");
    if (include_room)
        snprintf(room_field, sizeof(room_field), ",\"voiceRoomJoined\":%s",
                 voice_room_joined_ ? "true" : "false");
    if (include_volume)
        snprintf(volume_field, sizeof(volume_field), ",\"speakerVolume\":%d", speaker_volume_);
    const int length = snprintf(body, sizeof(body), "{\"schemaVersion\":1,\"ts\":%lld%s%s%s%s}",
                                static_cast<long long>(time(nullptr)), rssi_field, trace_field,
                                room_field, volume_field);
    // 普通采样采用 QoS 0；store=true 才能非阻塞入有界 MQTT outbox。
    if (length < 0 || length >= static_cast<int>(sizeof(body)) ||
        esp_mqtt_client_enqueue(client_, topic_.c_str(), body, length, 0, 0, true) < 0) {
        // 只保留最新值；房间变化最早一秒重试，普通 RSSI 故障仍保留十秒预算。
        const int64_t retry_us = room_dirty_ ? 1000000 : kSampleUs;
        retry_after_us_ = now + retry_us;
        ESP_LOGW(kTag, "TELEMETRY_QUEUE_UNAVAILABLE retry_after_ms=%lld",
                 static_cast<long long>(retry_us / 1000));
        return;
    }
    if (include_rssi)
        reported_rssi_ = rssi_;
    if (include_room)
        room_dirty_ = false;
    retry_after_us_ = 0;
    if (full) {
        next_full_us_ = now + static_cast<int64_t>(48000 + esp_random() % 24001) * 1000;
    }
    ESP_LOGI(kTag,
             "TELEMETRY_QUEUED kind=%s rssi_included=%d trace_included=%d room_included=%d qos=0",
             full ? "full" : "delta", include_rssi, include_trace, include_room);
}

uint32_t RssiTelemetry::NextDelayMs() const {
    if (!client_) {
        return 10000;
    }
    int64_t deadline = next_sample_us_;
    if (room_dirty_)
        deadline = std::min(deadline, retry_after_us_);
    if (valid_sample_ || have_voice_trace_ || have_voice_room_ || speaker_volume_ >= 0) {
        deadline = std::min(deadline, std::max(next_full_us_, retry_after_us_));
    }
    return static_cast<uint32_t>(
        std::clamp<int64_t>((deadline - esp_timer_get_time() + 999) / 1000, 1, 10000));
}

}  // namespace cubee
