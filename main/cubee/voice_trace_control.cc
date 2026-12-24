#include "voice_trace_control.h"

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

// 属性包只有信封和 payload 两层；解析前限制嵌套，保护 MQTT 回调的有限栈。
bool WithinNestingBudget(std::string_view json) {
    bool quoted = false, escaped = false;
    int depth = 0;
    for (char ch : json) {
        if (quoted) {
            if (escaped)
                escaped = false;
            else if (ch == '\\')
                escaped = true;
            else if (ch == '"')
                quoted = false;
        } else if (ch == '"')
            quoted = true;
        else if (ch == '{' || ch == '[') {
            if (++depth > 4)
                return false;
        } else if (ch == '}' || ch == ']')
            --depth;
    }
    return true;  // 其余 JSON 语法仍由 cJSON 统一判定。
}

// 拒绝同一对象的重复字段，保持与现有建会响应解析器相同的身份边界。
bool UniqueObject(const cJSON* object) {
    if (!cJSON_IsObject(object))
        return false;
    size_t count = 0;
    for (auto* item = object->child; item; item = item->next) {
        if (++count > 32 || !item->string)
            return false;
        for (auto* prior = object->child; prior != item; prior = prior->next) {
            if (std::strcmp(prior->string, item->string) == 0)
                return false;
        }
    }
    return true;
}

// 请求身份只用于原样回执与去重，不从命令读取设备、租户或权限。
bool ReadRequestId(const cJSON* root, std::string& value) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, "reqId");
    if (!cJSON_IsString(item) || !item->valuestring)
        return false;
    const std::string_view text(item->valuestring);
    if (text.empty() || text.size() > 128)
        return false;
    for (unsigned char ch : text) {
        if (ch < 0x20 || ch == 0x7f)
            return false;
    }
    value.assign(text);
    return true;
}
}  // namespace

void VoiceTraceControl::Load(const std::string& device_id) {
    ack_topic_ = "cubee/" + device_id + "/cmd/ack";
    telemetry_topic_ = "cubee/" + device_id + "/telemetry";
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

std::optional<VoiceTraceControl::Command> VoiceTraceControl::Parse(const std::string& json) {
    if (json.empty() || json.size() > kMaxCommandBytes || json.find('\0') != std::string::npos ||
        json.find("\\u0000") != std::string::npos || !WithinNestingBudget(json))
        return std::nullopt;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithOpts(json.c_str(), nullptr, true), cJSON_Delete);
    Command command;
    if (!UniqueObject(root.get()) || !ReadRequestId(root.get(), command.req_id))
        return std::nullopt;
    command.result = "BAD_PAYLOAD";
    const auto* schema = cJSON_GetObjectItemCaseSensitive(root.get(), "schemaVersion");
    const auto* type = cJSON_GetObjectItemCaseSensitive(root.get(), "type");
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 || !cJSON_IsString(type))
        return command;
    if (std::strcmp(type->valuestring, "writeProperty") != 0) {
        command.result = "UNSUPPORTED";
        return command;
    }
    const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
    if (!UniqueObject(payload))
        return command;
    const auto* identifier = cJSON_GetObjectItemCaseSensitive(payload, "identifier");
    const auto* value = cJSON_GetObjectItemCaseSensitive(payload, "value");
    if (!cJSON_IsString(identifier))
        return command;
    command.speaker_volume = std::strcmp(identifier->valuestring, "speakerVolume") == 0;
    if (command.speaker_volume) {
        // JSON 布尔、数字字符串、小数、非有限数与越界值均不能成为音量设置。
        if (!cJSON_IsNumber(value) || !(value->valuedouble >= 0 && value->valuedouble <= 100) ||
            value->valuedouble != value->valueint)
            return command;
        command.volume = value->valueint;
        command.result = nullptr;
        return command;
    }
    command.room = std::strcmp(identifier->valuestring, "voiceRoomJoined") == 0;
    if (!command.room && std::strcmp(identifier->valuestring, "voiceTraceEnabled") != 0) {
        command.result = "UNSUPPORTED";
        return command;
    }
    if (!cJSON_IsBool(value))
        return command;
    command.enabled = cJSON_IsTrue(value);
    command.result = nullptr;
    return command;
}

bool VoiceTraceControl::Submit(const std::string& json, esp_mqtt_client_handle_t client) {
    auto command = Parse(json);
    if (!command)
        return false;  // 无可靠 reqId 的坏包不能伪造业务回执。
    if (command->room && !command->result) {
        if (room_handler_)
            return room_handler_(command->req_id, command->enabled);
        command->result = "UNSUPPORTED";
    }
    {
        std::lock_guard lock(mutex_);
        if (pending_.size() < 4) {
            pending_.push_back(std::move(*command));
            return true;
        }
    }
    // 不持队列锁进入 MQTT；队列已满的命令没有受理，不写 NVS。
    if (!PublishAck(client, *command, "BUSY")) {
        ESP_LOGW(kTag, "BUSY_ACK_QUEUE_UNAVAILABLE");
    }
    return false;
}

bool VoiceTraceControl::PublishAck(esp_mqtt_client_handle_t client, const Command& command,
                                   const char* code) const {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root)
        return false;
    cJSON_AddNumberToObject(root.get(), "schemaVersion", 1);
    cJSON_AddStringToObject(root.get(), "reqId", command.req_id.c_str());
    cJSON_AddBoolToObject(root.get(), "ok",
                          std::strcmp(code, "ACCEPTED") == 0 || std::strcmp(code, "DONE") == 0);
    cJSON_AddStringToObject(root.get(), "code", code);
    cJSON_AddNumberToObject(root.get(), "ts", static_cast<double>(time(nullptr)));
    char body[512];
    return client && cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) &&
           esp_mqtt_client_enqueue(client, ack_topic_.c_str(), body, 0, 1, 0, true) >= 0;
}

// 最近八个成功命令跨 MQTT 重连和重启去重；同身份换值拒绝，旧命令不覆盖较新值。
const char* VoiceTraceControl::Apply(const Command& command) {
    State saved = state_;
    saved.enabled = command.enabled;
    auto& entry = saved.entries[saved.next];
    std::memset(entry.req_id, 0, sizeof(entry.req_id));
    std::memcpy(entry.req_id, command.req_id.data(), command.req_id.size());
    entry.enabled = command.enabled;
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
        return "INTERNAL_ERROR";
    }
    state_ = saved;
    actual_pending_ = true;
    return "DONE";
}

void VoiceTraceControl::RememberSpeakerVolume(const Command& command) {
    auto& entry = volume_history_[next_volume_history_];
    entry = {};
    std::memcpy(entry.req_id, command.req_id.data(), command.req_id.size());
    entry.volume = static_cast<uint8_t>(command.volume);
    next_volume_history_ = (next_volume_history_ + 1) % volume_history_.size();
}

void VoiceTraceControl::Poll(esp_mqtt_client_handle_t client) {
    if (!connected_ || !client || esp_timer_get_time() < retry_after_us_)
        return;
    if (!active_) {
        std::lock_guard lock(mutex_);
        if (!pending_.empty()) {
            active_ = std::move(pending_.front());
            pending_.pop_front();
        }
    }
    if (active_) {
        auto& command = *active_;
        if (!command.result && command.speaker_volume && !command.started) {
            for (const auto& entry : volume_history_) {
                if (command.req_id == entry.req_id) {
                    command.result = command.volume == entry.volume ? "DONE" : "BAD_PAYLOAD";
                    volume_actual_pending_ = true;
                    break;
                }
            }
            if (!read_volume_ || !apply_volume_)
                command.result = "UNSUPPORTED";
        }
        if (!command.result && !command.speaker_volume) {
            for (const auto& entry : state_.entries) {
                if (command.req_id == entry.req_id) {
                    command.result =
                        command.enabled == (entry.enabled != 0) ? "DONE" : "BAD_PAYLOAD";
                    actual_pending_ = true;
                    break;
                }
            }
        }
        if (!command.result) {
            if (!command.started) {
                if (!PublishAck(client, command, "ACCEPTED")) {
                    retry_after_us_ = esp_timer_get_time() + kRetryUs;
                    return;
                }
                command.started = true;
            }
            if (command.speaker_volume) {
                const auto actual = apply_volume_(command.volume);
                if (!actual)
                    return;  // 主任务未完成；不等待、不提前 DONE，下轮最多 100ms 后观察。
                command.result = *actual == command.volume ? "DONE" : "INTERNAL_ERROR";
                if (*actual == command.volume)
                    RememberSpeakerVolume(command);
                volume_actual_pending_ = true;
            } else {
                command.result = Apply(command);
            }
        }
        if (!PublishAck(client, command, command.result)) {
            retry_after_us_ = esp_timer_get_time() + kRetryUs;
            return;
        }
        active_.reset();
    }
    if (actual_pending_) {
        char body[128];
        const int length = snprintf(
            body, sizeof(body), "{\"schemaVersion\":1,\"ts\":%lld,\"voiceTraceEnabled\":%s}",
            static_cast<long long>(time(nullptr)), enabled() ? "true" : "false");
        if (length < 0 || length >= static_cast<int>(sizeof(body)) ||
            esp_mqtt_client_enqueue(client, telemetry_topic_.c_str(), body, length, 1, 0, true) <
                0) {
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
                esp_mqtt_client_enqueue(client, telemetry_topic_.c_str(), body, length, 1, 0,
                                        true) < 0) {
                retry_after_us_ = esp_timer_get_time() + kRetryUs;
                return;
            }
            reported_volume_ = volume;
            volume_actual_pending_ = false;
        }
    }
}

uint32_t VoiceTraceControl::NextDelayMs() const {
    std::lock_guard lock(mutex_);
    if (!connected_ ||
        (!active_ && pending_.empty() && !actual_pending_ && !volume_actual_pending_))
        return 60000;
    if (active_ && active_->speaker_volume && active_->started && !active_->result &&
        retry_after_us_ <= esp_timer_get_time())
        return 100;
    return static_cast<uint32_t>(
        std::max<int64_t>(1, (retry_after_us_ - esp_timer_get_time() + 999) / 1000));
}

}  // namespace cubee
