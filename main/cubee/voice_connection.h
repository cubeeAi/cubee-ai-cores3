#pragma once
#include <cstdint>
#include <string>

namespace cubee {

// 连接上下文仅驻留内存，token 不得写入日志或持久化。
struct VoiceConnection {
    std::string session_id, room, livekit_url, token, identity, expires_at, identity_version;
    int64_t expires_epoch = 0;
    std::string capability_revision;
    bool full_duplex = false, speech_interrupt = false, button_interrupt = false,
         touch_interrupt = false;
};

enum class ResponseResult { kUnrelated, kRejected, kInvalid, kValid };

// 校验完整响应、请求关联、设备身份、USER_CONFIRMED 与有效期；仅成功时替换上下文。
ResponseResult ParseVoiceConnection(const std::string& json, const std::string& device_id,
                                    const std::string& request_id, int64_t now,
                                    VoiceConnection& result);
}  // namespace cubee
