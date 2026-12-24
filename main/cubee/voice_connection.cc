#include "voice_connection.h"
#include <cJSON.h>
#include <charconv>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>

namespace cubee {
namespace {

// 字符串必须有界且不含控制字符，错误路径不回显含凭据的原报文。
bool ReadString(const cJSON* object, const char* key, size_t max, std::string& value) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(item) || !item->valuestring)
        return false;
    std::string_view text(item->valuestring);
    if (text.empty() || text.size() > max)
        return false;
    for (unsigned char ch : text) {
        if (ch < 0x20 || ch == 0x7f)
            return false;
    }
    value.assign(text);
    return true;
}

// 拒绝重复字段及过大的对象，避免多解析器选取不同身份字段。
bool UniqueObject(const cJSON* object) {
    if (!cJSON_IsObject(object))
        return false;
    size_t count = 0;
    for (const cJSON* item = object->child; item; item = item->next) {
        if (++count > 32 || !item->string)
            return false;
        for (const cJSON* prior = object->child; prior != item; prior = prior->next) {
            if (std::strcmp(prior->string, item->string) == 0)
                return false;
        }
    }
    return true;
}

// 解析 Java Instant 的 UTC 日期，允许 1 至 9 位小数，比较时向下取整到秒。
int64_t ParseInstant(std::string_view value) {
    if (value.size() < 20 || value.size() > 30 || value[4] != '-' || value[7] != '-' ||
        value[10] != 'T' || value[13] != ':' || value[16] != ':' || value.back() != 'Z')
        return 0;
    if (value.size() > 20) {
        if (value[19] != '.' || value.size() < 22)
            return 0;
        for (size_t i = 20; i + 1 < value.size(); ++i) {
            if (value[i] < '0' || value[i] > '9')
                return 0;
        }
    }
    auto number = [value](size_t offset, size_t length) {
        int result = -1;
        auto text = value.substr(offset, length);
        for (char ch : text)
            if (ch < '0' || ch > '9')
                return -1;
        auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        return parsed.ec == std::errc{} ? result : -1;
    };
    int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    int hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
    std::chrono::year_month_day date{std::chrono::year{year},
                                     std::chrono::month{static_cast<unsigned>(month)},
                                     std::chrono::day{static_cast<unsigned>(day)}};
    if (year < 2024 || !date.ok() || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59)
        return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::sys_days{date}.time_since_epoch())
               .count() +
           hour * 3600 + minute * 60 + second;
}
}  // namespace

ResponseResult ParseVoiceConnection(const std::string& json, const std::string& device_id,
                                    const std::string& request_id, int64_t now,
                                    VoiceConnection& result) {
    if (json.empty() || json.size() > 8192 || json.find('\0') != std::string::npos ||
        json.find("\\u0000") != std::string::npos)
        return ResponseResult::kInvalid;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithOpts(json.c_str(), nullptr, true), cJSON_Delete);
    if (!UniqueObject(root.get()))
        return ResponseResult::kInvalid;
    std::string req, type;
    if (!ReadString(root.get(), "reqId", 128, req) || !ReadString(root.get(), "type", 64, type) ||
        req != request_id || type != "startVoiceSession")
        return ResponseResult::kUnrelated;
    const auto* schema = cJSON_GetObjectItemCaseSensitive(root.get(), "schemaVersion");
    const auto* ok = cJSON_GetObjectItemCaseSensitive(root.get(), "ok");
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 || !cJSON_IsBool(ok))
        return ResponseResult::kInvalid;
    if (!cJSON_IsTrue(ok))
        return ResponseResult::kRejected;
    std::string code;
    if (!ReadString(root.get(), "code", 64, code) || code != "DONE")
        return ResponseResult::kInvalid;
    const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
    const auto* capabilities = cJSON_GetObjectItemCaseSensitive(payload, "webrtc");
    if (!UniqueObject(payload) || !UniqueObject(capabilities))
        return ResponseResult::kInvalid;
    VoiceConnection candidate;
    std::string scope;
    if (!ReadString(payload, "sessionId", 128, candidate.session_id) ||
        !ReadString(payload, "room", 512, candidate.room) ||
        !ReadString(payload, "livekitUrl", 512, candidate.livekit_url) ||
        !ReadString(payload, "token", 4096, candidate.token) ||
        !ReadString(payload, "identity", 256, candidate.identity) ||
        !ReadString(payload, "expiresAt", 30, candidate.expires_at) ||
        !ReadString(payload, "identityVersion", 19, candidate.identity_version) ||
        !ReadString(payload, "scope", 64, scope))
        return ResponseResult::kInvalid;
    uint64_t version = 0;
    const auto& text = candidate.identity_version;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), version);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || version == 0 ||
        version > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        std::to_string(version) != text)
        return ResponseResult::kInvalid;
    // Core 已核验当前机主与授权；新建会话只接受确认态，不接纳撤销后的受限状态。
    candidate.expires_epoch = ParseInstant(candidate.expires_at);
    if (now < 1704067200 || candidate.expires_epoch <= now + 5 ||
        !candidate.session_id.starts_with("vs_") || candidate.identity != "device:" + device_id ||
        candidate.room != "default/" + device_id + "/" + candidate.session_id ||
        !candidate.livekit_url.starts_with("wss://") || candidate.livekit_url.size() <= 6 ||
        candidate.livekit_url.find('@') != std::string::npos || scope != "USER_CONFIRMED" ||
        !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(payload, "prepared")))
        return ResponseResult::kInvalid;
    for (const char* key : {"publishAudio", "subscribeAudio", "publishData", "subscribeData"}) {
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(capabilities, key)))
            return ResponseResult::kInvalid;
    }
    const auto* interaction = cJSON_GetObjectItemCaseSensitive(payload, "interaction");
    if (!UniqueObject(interaction) ||
        !ReadString(payload, "capabilityRevision", 19, candidate.capability_revision))
        return ResponseResult::kInvalid;
    uint64_t capability_version = 0;
    auto capability_parsed =
        std::from_chars(candidate.capability_revision.data(),
                        candidate.capability_revision.data() + candidate.capability_revision.size(),
                        capability_version);
    if (capability_parsed.ec != std::errc{} ||
        capability_parsed.ptr !=
            candidate.capability_revision.data() + candidate.capability_revision.size() ||
        capability_version == 0 ||
        capability_version > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        std::to_string(capability_version) != candidate.capability_revision)
        return ResponseResult::kInvalid;
    std::string mode;
    if (!ReadString(interaction, "duplexMode", 32, mode) ||
        (mode != "FULL_DUPLEX" && mode != "HALF_DUPLEX"))
        return ResponseResult::kInvalid;
    candidate.full_duplex = mode == "FULL_DUPLEX";
    const auto* sources = cJSON_GetObjectItemCaseSensitive(interaction, "interruptSources");
    if (!cJSON_IsArray(sources) || cJSON_GetArraySize(sources) > 3)
        return ResponseResult::kInvalid;
    const cJSON* source = nullptr;
    cJSON_ArrayForEach (source, sources) {
        if (!cJSON_IsString(source) || !source->valuestring)
            return ResponseResult::kInvalid;
        bool* enabled = !strcmp(source->valuestring, "SPEECH")   ? &candidate.speech_interrupt
                        : !strcmp(source->valuestring, "BUTTON") ? &candidate.button_interrupt
                        : !strcmp(source->valuestring, "TOUCH")  ? &candidate.touch_interrupt
                                                                 : nullptr;
        if (!enabled || *enabled)
            return ResponseResult::kInvalid;
        *enabled = true;
    }
    // 当前 CoreS3 Cubee 接入了触屏，未将物理启动键接入会话，不能提升能力。
    if ((!candidate.full_duplex && candidate.speech_interrupt) || candidate.button_interrupt)
        return ResponseResult::kInvalid;
    result = std::move(candidate);
    return ResponseResult::kValid;
}
}  // namespace cubee
