#pragma once
#include <cJSON.h>
#include <mqtt_client.h>
#include <cstdint>

namespace cubee::maintenance {
// 日志任务仅持有本次启动的标识和接单代次，不缓存 MQTT 句柄。
void StartDiagnostics(const char* device, const char* boot);
const char* QueueDiagnostics(const cJSON* root, const char* req);
uint32_t Session();
int64_t UtcMs();
bool Send(uint32_t epoch, const char* topic, const char* json, int qos);
void Reply(esp_mqtt_client_handle_t source, uint32_t epoch, const char* req, const char* code);
}  // namespace cubee::maintenance
