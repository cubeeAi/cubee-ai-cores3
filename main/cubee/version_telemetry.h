#pragma once

#include <mqtt_client.h>
#include <cstdint>
#include <string>

namespace cubee {

// Cubee 主固件版本快照；独立于诊断开关，共用现有 MQTT 和后台任务。
class VersionTelemetry {
public:
    static const char* BootId();
    // MQTT 连接前读取一次本次启动的真实镜像、启动身份和硬件信息。
    void Initialize(const std::string& device_id);
    // 订阅确认后报告完整快照；同一次启动重连保留 bootId 和镜像事实。
    void Connect();
    void Disconnect();
    // 仅有待报快照时入队一次；入队失败每秒最多重试一次并保留原始正文。
    void Poll(esp_mqtt_client_handle_t client);
    uint32_t NextDelayMs() const;

private:
    std::string topic_, body_;
    bool connected_ = false, pending_ = false;
    int64_t retry_after_us_ = 0;
};

}  // namespace cubee
