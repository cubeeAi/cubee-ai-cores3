#pragma once
#include <cubee_session.h>

namespace cubee {
// 单设备，绑定一次后与 app 同寿命。后台发送需要传入原始连接代次。
void BindSession(cubee_session_t* session);
uint64_t Session();
cubee_device_t* Device();
cubee_status_t Send(uint64_t epoch, cubee_channel_t channel, const char* json, int qos = 1,
                    uint64_t ticket = 0);
}  // namespace cubee
