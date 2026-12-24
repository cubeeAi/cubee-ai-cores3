#pragma once
#include <cstdint>

namespace cubee {

// 单个 MQTT 后台流程的退避预算；短连接不清零，避免网络抖动时密集认证。
class MqttReconnectPolicy {
public:
    // 仅稳定在线至少 120 秒才恢复最小窗口；离线等待不算在线时长。
    void ConnectionClosed(int64_t online_ms) {
        if (online_ms >= 120000)
            window_ms_ = 2000;
    }

    // 每次在窗口后半段取随机值；2/4/8/16/32/64 秒后封顶 120 秒。
    uint32_t NextDelayMs(uint32_t random) {
        const uint32_t delay = window_ms_ / 2 + random % (window_ms_ / 2 + 1);
        window_ms_ = window_ms_ >= 64000 ? 120000 : window_ms_ * 2;
        return delay;
    }

private:
    uint32_t window_ms_ = 2000;
};

}  // namespace cubee
