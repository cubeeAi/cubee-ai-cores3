#pragma once

#include <mqtt_client.h>
#include <cstdint>
#include <string>

class AudioService;

namespace cubee::maintenance {
// 启动自检在联网前执行，固件确认不依赖路由器和云端。
void Start(AudioService& audio);
bool Ready();
void Attach(esp_mqtt_client_handle_t client);
void Offline();
void Detach();
void Published(int packet, bool deleted);
void Dispatch(esp_mqtt_event_t* event);

// 先分流 OTA 与持续日志。返回 true 表示命令已处理或已拒绝。
class Activity;
bool Route(const std::string& wire, esp_mqtt_client_handle_t client, Activity& guard);
void Stopped();
void Submitted();
uint32_t Snapshot();
void Drained(uint32_t snapshot);

// 控制处理期间排斥 OTA。进入后必须在同一作用域内释放。
class Activity {
public:
    Activity();
    ~Activity();
    void Release();
    Activity(const Activity&) = delete;
    Activity& operator=(const Activity&) = delete;
    explicit operator bool() const { return active_; }

private:
    bool active_;
};
}  // namespace cubee::maintenance
