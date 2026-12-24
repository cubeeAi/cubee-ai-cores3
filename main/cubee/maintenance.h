#pragma once

#include <cubee_session.h>
#include <cstdint>
#include <string>

class AudioService;

namespace cubee::maintenance {
// 启动自检在联网前执行，固件确认不依赖路由器和云端。
void Start(AudioService& audio);
// 仅填充借用的身份和 MQTT 端点，凭据由启动模块保管到重启。
bool ConfigureSession(cubee_session_config_t& config);
bool Ready();
int64_t UtcMs();
bool OnOta(void*, const cubee_message_t* message);
void Published(void*, uint64_t session, uint64_t ticket);

// 控制处理期间排斥 OTA。进入后必须在同一作用域内释放。
class Activity {
public:
    Activity();
    ~Activity();
    Activity(const Activity&) = delete;
    Activity& operator=(const Activity&) = delete;
    explicit operator bool() const { return active_; }

private:
    bool active_;
};
}  // namespace cubee::maintenance
