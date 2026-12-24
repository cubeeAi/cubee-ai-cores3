#include "voice_room_control.h"
#include <esp_log.h>
#include "device_bootstrap.h"
#include "transport.h"

namespace cubee {
void VoiceRoomControl::Complete(Pending& command, cubee_result_t result) {
    // 即使离线返回 SEND_FAILED，SDK 也已冻结结果，不能重复执行动作。
    auto rc = cubee_device_complete(Device(), command.handle, result);
    if (rc != CUBEE_OK && rc != CUBEE_SEND_FAILED)
        ESP_LOGE("CubeeRoom", "completion failed: %d", rc);
    command = {};
}

cubee_result_t VoiceRoomControl::Request(uint64_t handle, bool joined) {
    for (auto& cmd : pending_)
        if (cmd.handle && cmd.target != joined)
            Complete(cmd, CUBEE_CANCELLED);
    SetCubeeVoiceRoomDesired(joined);
    if (!busy_ && joined_ == joined)
        return CUBEE_DONE;
    for (auto& cmd : pending_) {
        if (cmd.handle)
            continue;
        cmd = {handle, joined};
        return CUBEE_DEFERRED;
    }
    return CUBEE_BUSY;
}

// 入房以 LiveKit 连接为准；退出必须等 Stop 彻底完成。
void VoiceRoomControl::Observe(bool joined) {
    joined_ = joined;
    if (joined)
        for (auto& cmd : pending_)
            if (cmd.handle && cmd.target)
                Complete(cmd, CUBEE_DONE);
}

void VoiceRoomControl::Finish(bool joined, bool failed) {
    joined_ = joined;
    busy_ = false;
    for (auto& cmd : pending_) {
        if (!cmd.handle)
            continue;
        if (cmd.target == joined)
            Complete(cmd, CUBEE_DONE);
        else if (failed)
            Complete(cmd, CUBEE_INTERNAL_ERROR);
    }
}

void VoiceRoomControl::Poll(bool desired) {
    for (auto& cmd : pending_) {
        if (!cmd.handle)
            continue;
        if (cmd.target != desired)
            Complete(cmd, CUBEE_CANCELLED);
        else if (!busy_ && joined_ == desired)
            Complete(cmd, CUBEE_DONE);
    }
}
}  // namespace cubee
