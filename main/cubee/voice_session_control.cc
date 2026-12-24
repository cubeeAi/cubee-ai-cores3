#include "voice_session_control.h"

#include <cJSON.h>
#include <cmath>
#include <cstring>
#include <memory>

namespace cubee {
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

// 拒绝重复键和过深的网络对象，避免校验与执行读取不同值。
bool UniqueKeys(const cJSON* value, unsigned depth = 0) {
    if (depth > 8)
        return false;
    for (auto* child = value->child; child; child = child->next) {
        if (cJSON_IsObject(value)) {
            for (auto* other = child->next; other; other = other->next) {
                if (child->string && other->string && !strcmp(child->string, other->string))
                    return false;
            }
        }
        if (!UniqueKeys(child, depth + 1))
            return false;
    }
    return true;
}

std::string Text(const cJSON* root, const char* key) {
    const auto* v = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

bool Id(const std::string& id, size_t max) { return !id.empty() && id.size() <= max; }

bool Prefix(std::string_view value, std::string_view prefix) {
    return value.size() > prefix.size() && value.substr(0, prefix.size()) == prefix;
}
}  // namespace

// 新房间清除全部旧请求与序号；旧会话绝不继承执行资格。
void VoiceSessionControl::Start(const std::string& session_id, const std::string& device_id) {
    Stop();
    session_id_ = session_id;
    device_id_ = device_id;
}

void VoiceSessionControl::Stop() {
    session_id_.clear();
    device_id_.clear();
    active_output_id_.clear();
    active_output_sender_.clear();
    results_ = {};
    next_ = 0;
    seq_ = 0;
    has_seq_ = ending_ = false;
    output_seq_ = 0;
    has_output_seq_ = false;
    ack_number_ = 0;
}

// 复用同一严格 JSON 边界，ACK 不参与输出事实或退出状态机。
int VoiceSessionControl::InterruptAck(std::string_view sender, std::string_view body,
                                      std::string_view expected_sender, std::string_view request,
                                      std::string_view output, std::string* ack_code) const {
    if (ack_code)
        ack_code->clear();
    if (request.empty() || sender != expected_sender || body.size() > 1024)
        return 0;
    const std::string input(body);
    Json root(cJSON_ParseWithLengthOpts(input.c_str(), input.size() + 1, nullptr, true),
              cJSON_Delete);
    if (!cJSON_IsObject(root.get()) || !UniqueKeys(root.get()))
        return 0;
    const auto* version = cJSON_GetObjectItemCaseSensitive(root.get(), "schemaVersion");
    const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
    const auto* ok = cJSON_GetObjectItemCaseSensitive(payload, "ok");
    if (!cJSON_IsNumber(version) || version->valuedouble != 1 || !cJSON_IsObject(payload) ||
        !cJSON_IsBool(ok) || Text(root.get(), "topic") != kVoiceControlTopic ||
        Text(root.get(), "type") != "ack" || Text(root.get(), "ackOf") != request ||
        Text(root.get(), "sessionId") != session_id_ ||
        Text(root.get(), "deviceId") != device_id_ || Text(root.get(), "source") != "agent" ||
        Text(root.get(), "target") != "device" || Text(payload, "outputSegmentId") != output)
        return 0;
    if (ack_code) {
        const auto code = Text(payload, "code");
        // 不把自由文本或控制字符写入日志，只保留短错误枚举。
        const bool safe =
            !code.empty() && code.size() <= 40 &&
            code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == code.npos;
        *ack_code = safe ? std::string(code) : "UNKNOWN";
    }
    return cJSON_IsTrue(ok) && Text(payload, "code") == "ACCEPTED" ? 1 : -1;
}

// 先确认真实身份和可关联信封，再处理幂等、有效期及退出参数。
VoiceControlResult VoiceSessionControl::Handle(std::string_view topic, std::string_view sender,
                                               std::string_view body, double now, int64_t mono_ms) {
    if (session_id_.empty() || topic != kVoiceControlTopic || body.empty() || body.size() > 1024 ||
        sender.size() > 128 || body.find('\0') != body.npos || body.find("\\u0000") != body.npos)
        return {};
    const bool agent = Prefix(sender, "agent:") || Prefix(sender, "agent-");
    const bool server = Prefix(sender, "server:") || Prefix(sender, "server-");
    if (!agent && !server)
        return {};
    const std::string input(body);
    Json root(cJSON_ParseWithLengthOpts(input.c_str(), input.size() + 1, nullptr, true),
              cJSON_Delete);
    if (!cJSON_IsObject(root.get()) || !UniqueKeys(root.get()))
        return {};
    const auto* version = cJSON_GetObjectItemCaseSensitive(root.get(), "schemaVersion");
    const auto type = Text(root.get(), "type");
    const auto request = Text(root.get(), "reqId");
    if (!cJSON_IsNumber(version) || version->valuedouble != 1 ||
        Text(root.get(), "topic") != kVoiceControlTopic ||
        Text(root.get(), "source") != (agent ? "agent" : "server") ||
        Text(root.get(), "target") != "device" || type.empty() || type == "ack")
        return {};
    const bool matches =
        Text(root.get(), "sessionId") == session_id_ && Text(root.get(), "deviceId") == device_id_;
    const bool output_fact = type == "output.intent" || type == "output.ended";
    // 输出事实不产生 ACK；匹配当前原生输出的 interrupted 才允许丢弃旧播放。
    if (output_fact) {
        const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
        const auto* sequence = cJSON_GetObjectItemCaseSensitive(root.get(), "seq");
        const auto* timestamp = cJSON_GetObjectItemCaseSensitive(root.get(), "ts");
        const auto output_id = Text(payload, "outputSegmentId");
        if (!agent || !matches || !cJSON_IsObject(payload) || !Id(output_id, 99) ||
            !cJSON_IsNumber(sequence) || !std::isfinite(sequence->valuedouble) ||
            sequence->valuedouble < 1 || sequence->valuedouble > 9007199254740991.0 ||
            std::floor(sequence->valuedouble) != sequence->valuedouble ||
            (has_output_seq_ && sequence->valuedouble <= static_cast<double>(output_seq_)) ||
            !cJSON_IsNumber(timestamp) || !std::isfinite(timestamp->valuedouble) ||
            timestamp->valuedouble < 0 || timestamp->valuedouble > 253402300799.0)
            return {};
        if (type == "output.ended") {
            const auto status = Text(payload, "status");
            if (status != "completed" && status != "interrupted" && status != "failed")
                return {};
        }
        output_seq_ = static_cast<uint64_t>(sequence->valuedouble);
        has_output_seq_ = true;
        VoiceControlResult result;
        result.output_id = output_id;
        result.output_started = type == "output.intent";
        result.output_ended = type == "output.ended";
        if (result.output_started) {
            active_output_id_ = output_id;
            active_output_sender_ = sender;
        } else if (output_id == active_output_id_ && sender == active_output_sender_) {
            result.output_interrupted = Text(payload, "status") == "interrupted";
            active_output_id_.clear();
            active_output_sender_.clear();
        }
        return result;
    }
    if (!Id(request, 39))
        return {};
    const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
    const auto native_input = Text(payload, "inputMessageId");
    const auto native_output = Text(payload, "outputSegmentId");
    auto reply = [&](const char* code, bool end = false) -> VoiceControlResult {
        Json ack(cJSON_CreateObject(), cJSON_Delete);
        if (!ack)
            return {};
        const auto ack_id = "ack-" + std::to_string(++ack_number_);
        cJSON_AddNumberToObject(ack.get(), "schemaVersion", 1);
        cJSON_AddStringToObject(ack.get(), "topic", kVoiceControlTopic);
        cJSON_AddStringToObject(ack.get(), "type", "ack");
        cJSON_AddStringToObject(ack.get(), "reqId", ack_id.c_str());
        cJSON_AddStringToObject(ack.get(), "ackOf", request.c_str());
        cJSON_AddStringToObject(ack.get(), "sessionId", session_id_.c_str());
        cJSON_AddStringToObject(ack.get(), "deviceId", device_id_.c_str());
        cJSON_AddStringToObject(ack.get(), "source", "device");
        cJSON_AddStringToObject(ack.get(), "target", agent ? "agent" : "server");
        cJSON_AddNumberToObject(ack.get(), "ts", now);
        auto* out = cJSON_AddObjectToObject(ack.get(), "payload");
        if (!out)
            return {};
        cJSON_AddBoolToObject(out, "ok", end);
        cJSON_AddStringToObject(out, "code", code);
        if (Id(native_input, 99))
            cJSON_AddStringToObject(out, "inputMessageId", native_input.c_str());
        if (Id(native_output, 99))
            cJSON_AddStringToObject(out, "outputSegmentId", native_output.c_str());
        char buffer[1025];
        if (!cJSON_PrintPreallocated(ack.get(), buffer, sizeof(buffer), false))
            return {};
        return {buffer, end, request};
    };
    if (!matches)
        return reply("SESSION_MISMATCH");
    for (auto& saved : results_) {
        if (saved.request_id == request && saved.sender == sender &&
            mono_ms - saved.saved_ms < 60000) {
            Json original(cJSON_Parse(saved.body.c_str()), cJSON_Delete);
            if (!cJSON_Compare(root.get(), original.get(), true))
                return reply("BAD_PAYLOAD");
            return {saved.ack, saved.end_session, request};
        }
    }
    const auto* ts = cJSON_GetObjectItemCaseSensitive(root.get(), "ts");
    const auto* expires = cJSON_GetObjectItemCaseSensitive(root.get(), "expiresAt");
    const auto* seq = cJSON_GetObjectItemCaseSensitive(root.get(), "seq");
    const bool valid_seq =
        !seq || (cJSON_IsNumber(seq) && std::isfinite(seq->valuedouble) && seq->valuedouble >= 0 &&
                 seq->valuedouble <= 9007199254740991.0 &&
                 std::floor(seq->valuedouble) == seq->valuedouble);
    VoiceControlResult result;
    if (!cJSON_IsObject(payload) || !cJSON_IsNumber(ts) || !std::isfinite(ts->valuedouble) ||
        !cJSON_IsNumber(expires) || !std::isfinite(expires->valuedouble) || ts->valuedouble < 0 ||
        ts->valuedouble > 253402300799.0 || expires->valuedouble > 253402300799.0 ||
        expires->valuedouble < ts->valuedouble || !valid_seq) {
        result = reply("BAD_PAYLOAD");
    } else if (now >= 1704067200 && now >= expires->valuedouble) {
        result = reply("EXPIRED");
    } else if (seq && has_seq_ && seq->valuedouble <= static_cast<double>(seq_)) {
        result = reply("BAD_PAYLOAD");
    } else if (type != "session.end") {
        result = reply("UNSUPPORTED_TYPE");
    } else if (ending_) {
        result = reply("BUSY");
    } else {
        const auto reason = Text(payload, "reason");
        const auto mode = Text(payload, "mode");
        const bool valid_reason = reason == "user_farewell" || reason == "agent_timeout" ||
                                  reason == "server_end" || reason == "user_cancel" ||
                                  reason == "error";
        const auto invalid_id = [payload](const char* key) {
            return cJSON_HasObjectItem(payload, key) && !Id(Text(payload, key), 99);
        };
        const bool bad_ids = invalid_id("inputMessageId") || invalid_id("outputSegmentId");
        const auto correlation = mode == "immediate" ? native_input : native_output;
        if (!valid_reason || (mode != "immediate" && mode != "drain") || bad_ids ||
            correlation.empty()) {
            result = reply("BAD_PAYLOAD");
        } else if (mode == "drain") {
            result = reply("DRAIN_UNAVAILABLE");
        } else {
            result = reply("ACCEPTED", true);
            ending_ = !result.ack.empty();
        }
    }
    if (!result.ack.empty()) {
        // 缓存满时保留现有请求至少 60 秒，拒绝新请求，不逐条申请无界存储。
        auto& slot = results_[next_];
        if (!slot.request_id.empty() && mono_ms - slot.saved_ms < 60000) {
            if (result.end_session)
                ending_ = false;
            return reply("BUSY");
        }
        slot = {std::string(sender), request, input, result.ack, mono_ms, result.end_session};
        next_ = (next_ + 1) % results_.size();
        if (seq && valid_seq && result.end_session) {
            seq_ = static_cast<uint64_t>(seq->valuedouble);
            has_seq_ = true;
        }
    }
    return result;
}
}  // namespace cubee
