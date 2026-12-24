#include "voice_room_control.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <memory>

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeVoiceRoom";
constexpr int64_t kRetryUs = 1000000;
}  // namespace

void VoiceRoomControl::Initialize(const std::string& device_id,
                                  const std::function<void(bool)>& request) {
    ack_topic_ = "cubee/" + device_id + "/cmd/ack";
    request_ = request;
}

std::string VoiceRoomControl::Ack(const std::string& req_id, const char* code) {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root)
        return {};
    cJSON_AddNumberToObject(root.get(), "schemaVersion", 1);
    cJSON_AddStringToObject(root.get(), "reqId", req_id.c_str());
    cJSON_AddBoolToObject(root.get(), "ok", !strcmp(code, "ACCEPTED") || !strcmp(code, "DONE"));
    cJSON_AddStringToObject(root.get(), "code", code);
    cJSON_AddNumberToObject(root.get(), "ts", static_cast<double>(time(nullptr)));
    char body[384];
    return cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) ? body : "";
}

void VoiceRoomControl::ResetPackets() {
    for (auto& command : commands_) {
        for (auto* report : {&command.accepted, &command.final}) {
            if (report->packet_id > 0)
                report->packet_id = -1;
        }
    }
    if (rejection_.packet_id > 0)
        rejection_.packet_id = -1;
}

void VoiceRoomControl::Connect() {
    std::lock_guard lock(mutex_);
    ResetPackets();
    connected_ = true;
    event_pending_ = false;
    retry_after_us_ = 0;
}

void VoiceRoomControl::Disconnect() {
    std::lock_guard lock(mutex_);
    connected_ = event_pending_ = false;
    ResetPackets();  // 保留完整原报文、reqId、原时间，不复用旧连接 packetId。
}

bool VoiceRoomControl::Submit(const std::string& req_id, bool joined) {
    std::lock_guard lock(mutex_);
    for (const auto& command : commands_) {
        if (command.req_id == req_id && command.target == joined)
            return true;  // 已受理命令由原回执恢复流程处理，不重新执行。
    }
    const History* previous = nullptr;
    bool conflict = false;
    for (const auto& command : commands_)
        conflict |= command.req_id == req_id && command.target != joined;
    for (const auto& entry : history_) {
        if (entry.req_id == req_id) {
            previous = &entry;
            conflict |= entry.target != joined;
            break;
        }
    }
    for (auto& command : commands_) {
        if (!command.req_id.empty())
            continue;
        command.req_id = req_id;
        command.target = joined;
        command.order = ++order_;
        if (conflict || previous) {
            command.dispatched = command.done = true;
            command.code = conflict ? "BAD_PAYLOAD" : nullptr;
            command.final.body = conflict ? Ack(req_id, "BAD_PAYLOAD") : previous->final_body;
        } else {
            command.accepted.body = Ack(req_id, "ACCEPTED");
        }
        if ((!command.done && command.accepted.body.empty()) ||
            (command.done && command.final.body.empty())) {
            command = {};
            return false;
        }
        retry_after_us_ = 0;
        ESP_LOGI(kTag, "ROOM_COMMAND_QUEUED reqId=%s target=%d replay=%d", req_id.c_str(), joined,
                 conflict || previous);
        return true;
    }
    // 不覆盖既有结果；额外只保留一份过载拒绝，绝不执行被拒绝的动作。
    if (rejection_.body.empty()) {
        rejection_.body = Ack(req_id, "BUSY");
        rejection_.packet_id = -1;
    }
    ESP_LOGW(kTag, "COMMAND_CACHE_FULL action=rejected");
    return true;
}

void VoiceRoomControl::Begin() {
    std::lock_guard lock(mutex_);
    busy_ = true;
}

void VoiceRoomControl::Observe(bool joined) {
    std::lock_guard lock(mutex_);
    if (joined_ != joined)
        ESP_LOGI(kTag, "ROOM_ACTUAL joined=%d", joined);
    joined_ = joined;
    // CONNECTED 就是入房成功，不等待 PCM 开始消费或 AI 回复。
    if (joined)
        for (auto& command : commands_)
            if (!command.req_id.empty() && command.dispatched && !command.done && command.target)
                Complete(command, "DONE");
}

void VoiceRoomControl::Complete(Command& command, const char* code) {
    auto body = Ack(command.req_id, code);
    if (body.empty())
        return;
    command.code = code;
    command.final.body = std::move(body);
    command.done = true;
    ESP_LOGI(kTag, "ROOM_COMMAND_RESULT reqId=%s code=%s", command.req_id.c_str(), code);
    retry_after_us_ = 0;  // 新结果立即异步发送，不继承上一包的失败/额度等待。
}

void VoiceRoomControl::Finish(bool joined, bool failed) {
    std::lock_guard lock(mutex_);
    joined_ = joined;
    busy_ = false;
    for (auto& command : commands_) {
        if (!command.req_id.empty() && command.dispatched && !command.done) {
            if (command.target == joined_)
                Complete(command, "DONE");
            else if (failed)
                Complete(command, "INTERNAL_ERROR");
        }
    }
}

bool VoiceRoomControl::HasUnsent() const {
    if (!rejection_.body.empty() && rejection_.packet_id < 0)
        return true;
    for (const auto& command : commands_)
        for (const auto* report : {&command.accepted, &command.final})
            if (!report->body.empty() && report->packet_id < 0)
                return true;
    return false;
}

void VoiceRoomControl::Poll(esp_mqtt_client_handle_t client, bool desired) {
    {
        std::lock_guard lock(mutex_);
        if (!connected_ || !client)
            return;
        // 接单顺序有界推进；false 可取消仍在等待入房的 true，不被其完成回执挡住。
        for (size_t index = 0; index < commands_.size(); ++index) {
            Command* next = nullptr;
            for (auto& command : commands_)
                if (!command.req_id.empty() && !command.dispatched &&
                    (!next || command.order < next->order))
                    next = &command;
            if (!next)
                break;
            next->dispatched = true;
            desired = next->target;
            request_(desired);
            for (auto& command : commands_)
                if (!command.req_id.empty() && command.dispatched && !command.done &&
                    command.target != desired)
                    Complete(command, "CANCELLED");
        }
        for (auto& command : commands_) {
            if (command.req_id.empty() || !command.dispatched || command.done)
                continue;
            if (command.target != desired)
                Complete(command, "CANCELLED");  // 屏幕或 WebRTC 后来的退出同样收敛。
            else if (!busy_ && command.target == joined_)
                Complete(command, "DONE");
        }
    }
    Schedule(client);
}

// 接单即异步安排回执，网络发送与 PUBACK 都不阻塞入房控制。
void VoiceRoomControl::Schedule(esp_mqtt_client_handle_t client) {
    {
        std::lock_guard lock(mutex_);
        if (!connected_ || !client || event_pending_ || !HasUnsent() ||
            esp_timer_get_time() < retry_after_us_)
            return;
        event_pending_ = true;
    }
    // 释放业务锁再调用 SDK；MQTT 任务只处理复制后的固定上下文。
    esp_mqtt_event_t event{};
    event.client = client;
    event.data = reinterpret_cast<char*>(this);  // 自定义事件只借用对象地址，不携带报文。
    if (esp_mqtt_dispatch_custom_event(client, &event) != ESP_OK) {
        std::lock_guard lock(mutex_);
        event_pending_ = false;
        retry_after_us_ = esp_timer_get_time() + kRetryUs;
    }
}

void VoiceRoomControl::Flush(esp_mqtt_client_handle_t client) {
    std::lock_guard lock(mutex_);
    event_pending_ = false;
    if (!connected_)
        return;
    size_t in_flight = rejection_.packet_id > 0 ? 1 : 0;
    for (const auto& command : commands_)
        for (const auto* report : {&command.accepted, &command.final})
            in_flight += report->packet_id > 0;
    const auto send = [&](Report& report) {
        if (report.body.empty() || report.packet_id >= 0 || in_flight >= 4)
            return;
        const int id = esp_mqtt_client_enqueue(client, ack_topic_.c_str(), report.body.c_str(),
                                               report.body.size(), 1, 0, true);
        if (id > 0) {
            report.packet_id = id;
            ++in_flight;
        }
    };
    // 每条命令先 ACCEPTED 后最终结果，不等待普通属性全量定时器。
    for (auto& command : commands_) {
        send(command.accepted);
        if (command.accepted.body.empty() || command.accepted.packet_id >= 0)
            send(command.final);
    }
    send(rejection_);
    retry_after_us_ = esp_timer_get_time() + kRetryUs;
}

void VoiceRoomControl::Published(int msg_id, bool deleted) {
    if (msg_id <= 0)
        return;
    std::lock_guard lock(mutex_);
    const auto update = [&](Report& report) {
        if (report.packet_id == msg_id)
            report.packet_id = deleted ? -1 : 0;
    };
    update(rejection_);
    if (rejection_.Complete())
        rejection_ = {};
    for (auto& command : commands_) {
        update(command.accepted);
        update(command.final);
        if (!command.req_id.empty() && command.done && command.accepted.Complete() &&
            command.final.Complete()) {
            // 错误重投不能覆盖原 reqId 的成功身份，最近八个结果仅保留在 RAM。
            if (!command.code || strcmp(command.code, "BAD_PAYLOAD")) {
                history_[next_history_] = {command.req_id, command.target, command.final.body};
                next_history_ = (next_history_ + 1) % history_.size();
            }
            command = {};
        }
    }
    retry_after_us_ = 0;
}

// 仅由消费命令的后台任务在 Poll 之后检查，避免升级打断在途操作。
bool VoiceRoomControl::HasPendingCommand() const {
    std::lock_guard lock(mutex_);
    for (const auto& command : commands_)
        if (!command.req_id.empty() && !command.done)
            return true;
    return false;
}

uint32_t VoiceRoomControl::NextDelayMs() const {
    std::lock_guard lock(mutex_);
    if (!connected_)
        return 60000;
    if (HasUnsent() && !event_pending_)
        return static_cast<uint32_t>(
            std::clamp<int64_t>((retry_after_us_ - esp_timer_get_time() + 999) / 1000, 1, 1000));
    for (const auto& command : commands_)
        if (!command.req_id.empty() && !command.done)
            return 100;
    return 60000;
}

}  // namespace cubee
