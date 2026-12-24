#pragma once
#include <cubee_device.h>
#include <cubee_log.h>

namespace cubee::maintenance {
constexpr unsigned kCategories = CUBEE_LOG_SYSTEM | CUBEE_LOG_NETWORK | CUBEE_LOG_AUDIO;
void StartDiagnostics(const char* device, const char* boot);
// SDK 持有接单与重投记录，日志任务只接收已校验的配置与异步句柄。
cubee_result_t QueueDiagnostics(uint64_t handle, const char* req, const cubee_log_config_t& config);
}  // namespace cubee::maintenance
