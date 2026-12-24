#pragma once
#include <cubee_device.h>
#include <array>

namespace cubee {
// 只由语音后台推进。保留未到达目标的句柄，接单、去重和终态补报归 SDK。
class VoiceRoomControl {
public:
    cubee_result_t Request(uint64_t handle, bool joined);
    void Begin() { busy_ = true; }
    void Observe(bool joined);
    void Finish(bool joined, bool failed);
    void Poll(bool desired);

private:
    struct Pending {
        uint64_t handle = 0;
        bool target = false;
    };
    std::array<Pending, CUBEE_PENDING> pending_{};
    bool busy_ = false, joined_ = false;
    void Complete(Pending& command, cubee_result_t result);
};
}  // namespace cubee
