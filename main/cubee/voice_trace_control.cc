#include "voice_trace_control.h"
#include "diagnostics.h"
#include "maintenance.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <nvs.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string_view>

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeVoiceTrace";
constexpr char kKey[] = "voice_trace";
constexpr int64_t kRetryUs = 1000000;
// 高位区分属性，低八位保存校验后的值；重投时不把发送时间纳入比较。
constexpr uint64_t kLogging = 0x100, kVolume = 0x200, kTrace = 0x300, kJoined = 0x400;
constexpr uint64_t kValueMask = 0xff, kLoggingEnabled = 0x80;
static_assert(maintenance::kCategories < kLoggingEnabled);

}  // namespace

void VoiceTraceControl::Load() {
    state_ = {};
    nvs_handle_t handle = 0;
    auto error = nvs_open("cubee", NVS_READONLY, &handle);
    if (error == ESP_ERR_NVS_NOT_FOUND)
        return;
    if (error == ESP_OK) {
        State saved{};
        size_t size = sizeof(saved);
        error = nvs_get_blob(handle, kKey, &saved, &size);
        nvs_close(handle);
        if (error == ESP_ERR_NVS_NOT_FOUND)
            return;
        bool valid = error == ESP_OK && size == sizeof(saved) && saved.version == 1 &&
                     saved.enabled <= 1 && saved.next < saved.entries.size();
        for (const auto& entry : saved.entries) {
            valid = valid && entry.enabled <= 1 &&
                    std::memchr(entry.req_id, '\0', sizeof(entry.req_id));
        }
        if (valid) {
            state_ = saved;
            return;
        }
    }
    ESP_LOGW(kTag, "CONFIG_READ_FAILED diagnostics=disabled");
}

void VoiceTraceControl::Connect() {
    connected_ = actual_pending_ = true;
    volume_actual_pending_ = static_cast<bool>(read_volume_);
    retry_after_us_ = 0;
}

void VoiceTraceControl::Disconnect() { connected_ = false; }

void VoiceTraceControl::SetSpeakerVolumeHandlers(
    const std::function<int()>& read, const std::function<std::optional<int>(int)>& apply) {
    read_volume_ = read;
    apply_volume_ = apply;
}

// 语义键只包含受支持的属性和值。相同 reqId 重投会忽略发送时间的变化。
uint64_t VoiceTraceControl::Intent(const cubee_message_t* m) {
    const auto* id =
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m->payload, "identifier"));
    const auto* value = cJSON_GetObjectItemCaseSensitive(m->payload, "value");
    if (!id || m->size > 1024)
        return 0;
    if (!strcmp(id, "diagnosticLogging")) {
        cubee_log_config_t config{};
        if (!cubee_log_parse(m->root, maintenance::kCategories, &config))
            return 0;
        return kLogging | (config.enabled ? kLoggingEnabled : 0) | config.categories;
    }
    if (!strcmp(id, "speakerVolume"))
        return cJSON_IsNumber(value) && value->valuedouble == value->valueint &&
                       value->valueint >= 0 && value->valueint <= 100
                   ? kVolume + value->valueint
                   : 0;
    if (!strcmp(id, "voiceTraceEnabled"))
        return cJSON_IsBool(value) ? kTrace + cJSON_IsTrue(value) : 0;
    if (!strcmp(id, "voiceRoomJoined"))
        return cJSON_IsBool(value) ? kJoined + cJSON_IsTrue(value) : 0;
    return UINT64_MAX;
}

cubee_result_t VoiceTraceControl::Validate(void*, const cubee_message_t* m) {
    maintenance::Activity guard;
    if (!guard)
        return CUBEE_BUSY;
    const uint64_t key = m->intent;
    if (key == UINT64_MAX)
        return CUBEE_UNSUPPORTED_TYPE;
    return key ? CUBEE_DONE : CUBEE_BAD_PAYLOAD;
}

cubee_status_t VoiceTraceControl::Register(cubee_device_t* device, VoiceRoomControl& room) {
    room_ = &room;
    const cubee_route_t route{"writeProperty", this, Validate, Execute, nullptr};
    return cubee_device_register_command_with_intent(device, &route, Intent);
}

// 只有先前已通过 SDK 接单的消息才会到达这里。异步写入在实际完成时交回句柄。
cubee_result_t VoiceTraceControl::Execute(void* ctx, uint64_t handle, const cubee_message_t* m) {
    auto& self = *static_cast<VoiceTraceControl*>(ctx);
    const unsigned value = m->intent & kValueMask;
    switch (m->intent & ~kValueMask) {
        case kJoined:
            return self.room_->Request(handle, value != 0);
        case kTrace:
            return self.Apply(m->req_id, value != 0);
        case kLogging: {
            // cubee_log_parse 已验证时间戳。保留原始下发时间，用于离线重放判断。
            const auto issued =
                cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(m->root, "ts"));
            const cubee_log_config_t cfg{(value & kLoggingEnabled) != 0,
                                         value & maintenance::kCategories,
                                         static_cast<int64_t>(issued)};
            return maintenance::QueueDiagnostics(handle, m->req_id, cfg);
        }
        case kVolume:
            if (!self.apply_volume_ || !self.read_volume_)
                return CUBEE_UNSUPPORTED_TYPE;
            self.volume_handle_ = handle;
            self.target_volume_ = static_cast<int>(value);
            break;
        default:
            return CUBEE_UNSUPPORTED_TYPE;
    }
    self.CheckVolume();
    return CUBEE_DEFERRED;
}

// SDK 的普通回执只在本次启动内去重。保留原 NVS 记录，防止重启后旧命令重新开启跟踪。
cubee_result_t VoiceTraceControl::Apply(const char* req, bool enabled) {
    for (const auto& item : state_.entries) {
        if (!strcmp(req, item.req_id)) {
            actual_pending_ = true;
            return enabled == (item.enabled != 0) ? CUBEE_DONE : CUBEE_BAD_PAYLOAD;
        }
    }
    State saved = state_;
    saved.enabled = enabled;
    auto& entry = saved.entries[saved.next];
    std::memset(entry.req_id, 0, sizeof(entry.req_id));
    std::memcpy(entry.req_id, req, strlen(req));
    entry.enabled = enabled;
    saved.next = (saved.next + 1) % saved.entries.size();
    nvs_handle_t handle = 0;
    auto error = nvs_open("cubee", NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_blob(handle, kKey, &saved, sizeof(saved));
        if (error == ESP_OK)
            error = nvs_commit(handle);
        nvs_close(handle);
    }
    if (error != ESP_OK) {
        ESP_LOGW(kTag, "CONFIG_SAVE_FAILED actual_value_unchanged");
        return CUBEE_INTERNAL_ERROR;
    }
    state_ = saved;
    actual_pending_ = true;
    return CUBEE_DONE;
}

void VoiceTraceControl::CheckVolume() {
    if (!volume_handle_)
        return;
    auto value = apply_volume_(target_volume_);
    if (!value)
        return;
    auto status = cubee_device_complete(
        Device(), volume_handle_, *value == target_volume_ ? CUBEE_DONE : CUBEE_INTERNAL_ERROR);
    if (status != CUBEE_OK && status != CUBEE_SEND_FAILED)
        ESP_LOGE(kTag, "volume completion failed: %d", status);
    volume_handle_ = 0;
    volume_actual_pending_ = true;
}

void VoiceTraceControl::Poll(uint64_t epoch) {
    if (!connected_ || !epoch)
        return;
    CheckVolume();
    if (esp_timer_get_time() < retry_after_us_)
        return;
    // 先补未确认结果，再按顺序处理命令。音量只有一个主任务执行槽。
    for (int i = 0; i < CUBEE_PENDING + 2 * CUBEE_RECORDS && !volume_handle_; ++i) {
        const auto rc = cubee_device_poll(Device());
        if (rc == CUBEE_AGAIN)
            break;
        if (rc != CUBEE_OK) {
            retry_after_us_ = esp_timer_get_time() + kRetryUs;
            return;
        }
    }
    retry_after_us_ = 0;
    if (actual_pending_) {
        char body[128];
        const int length = snprintf(
            body, sizeof(body), "{\"schemaVersion\":1,\"ts\":%lld,\"voiceTraceEnabled\":%s}",
            static_cast<long long>(time(nullptr)), enabled() ? "true" : "false");
        if (length < 0 || length >= static_cast<int>(sizeof(body)) ||
            Send(epoch, CUBEE_CHANNEL_TELEMETRY, body) != CUBEE_OK) {
            retry_after_us_ = esp_timer_get_time() + kRetryUs;
            return;
        }
        actual_pending_ = false;
    }
    if (read_volume_) {
        const int volume = read_volume_();
        if (volume >= 0 && volume <= 100 &&
            (volume_actual_pending_ || volume != reported_volume_)) {
            char body[128];
            const int length = snprintf(body, sizeof(body),
                                        "{\"schemaVersion\":1,\"ts\":%lld,\"speakerVolume\":%d}",
                                        static_cast<long long>(time(nullptr)), volume);
            if (length < 0 || length >= static_cast<int>(sizeof(body)) ||
                Send(epoch, CUBEE_CHANNEL_TELEMETRY, body) != CUBEE_OK) {
                retry_after_us_ = esp_timer_get_time() + kRetryUs;
                return;
            }
            reported_volume_ = volume;
            volume_actual_pending_ = false;
        }
    }
}

uint32_t VoiceTraceControl::NextDelayMs() const {
    if (!connected_)
        return 60000;
    if (volume_handle_)
        return 100;
    if (!retry_after_us_ && !actual_pending_ && !volume_actual_pending_)
        return 60000;
    return static_cast<uint32_t>(
        std::max<int64_t>(1, (retry_after_us_ - esp_timer_get_time() + 999) / 1000));
}
}  // namespace cubee
