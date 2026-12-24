#pragma once
#include <cubee_device.h>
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

// SDK 已完成信封校验。回调内只提取本次语音房间需要的字段，不保留 SDK 的指针。
ResponseResult ParseVoiceConnection(const cubee_message_t& message, const std::string& device_id,
                                    const std::string& request_id, int64_t now,
                                    VoiceConnection& result);
}  // namespace cubee
