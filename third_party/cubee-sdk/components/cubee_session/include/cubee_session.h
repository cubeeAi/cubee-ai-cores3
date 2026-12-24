// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "cubee_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cubee_session cubee_session_t;

// 主动发布只接受本机固定路径。专项接管的 ACK 仍由产品或 OTA 生成。
typedef enum {
    CUBEE_CHANNEL_REQUEST, CUBEE_CHANNEL_TELEMETRY, CUBEE_CHANNEL_EVENT, CUBEE_CHANNEL_ACK,
    CUBEE_CHANNEL_LOG
} cubee_channel_t;

typedef struct {
    // 指针和回调上下文借用至 destroy 成功，期间不可更换身份、地址或密钥。
    const char *device_id, *secret, *host;
    uint16_t port;
    void *ctx;
    // 可信 Unix 毫秒。尚未校准返回 0，禁止在回调中发起校时或阻塞。
    uint64_t (*clock_ms)(void *ctx);
    // 仅通知业务任务调度 poll。不要在 MQTT 事件里执行硬件、回收客户端或等待网络。
    void (*wake)(void *ctx);
    void (*after_done)(void *ctx, const char *req_id);
    cubee_handoff_fn on_response;
    // 仅接收主动发布的非零票据。可能在 send 返回前触发，不确认普通命令的业务结果。
    void (*published)(void *ctx, uint64_t session, uint64_t ticket);
} cubee_session_config_t;

// 创建唯一协议核心，不启动网络。通过借用的核心注册路由、输入 Wi-Fi 事件并调用
// poll / complete。连接代次、MQTT 事件、恢复调度和核心销毁由本组件独占。
cubee_status_t cubee_session_create(const cubee_session_config_t *config, cubee_session_t **out);
cubee_device_t *cubee_session_device(cubee_session_t *session);

// CoreS3 适配：永久鉴权或订阅拒绝在客户端回收后返回一次 CUBEE_REJECTED。
// 在同一个网络任务定期调用，不可从 MQTT 回调执行。产品执行返回的 Wi-Fi 动作，
// 按真实顺序回送事件。inhibit_wifi_reset 在配网、升级等不宜重启驱动的窗口置位。
cubee_status_t cubee_session_service(cubee_session_t *session, bool inhibit_wifi_reset,
                                     cubee_action_t *wifi_action);
// 仅双订阅就绪时返回非零代次。重连后上次代次不再授权发布。
uint64_t cubee_session_ready(cubee_session_t *session);

// LOG 仅在发件箱为空时同步 QoS 0 直发，调用方应放在低优先级任务中，不能在回调执行。
// 其他通道非 retained 入队。QoS 0 只能使用零票据，QoS 1 的非零票据在同一会话内须唯一。
// 断开后主动上报的重试由发送方负责。成功仅表示客户端已接受或本地发送完成。
cubee_status_t cubee_session_send(cubee_session_t *session, uint64_t generation,
                                 cubee_channel_t channel, const char *json,
                                 size_t length, int qos, uint64_t ticket);

// 先暂停外部调用并排空业务。停止和回收只能从网络任务调用。
// 非 OK 时实例仍归调用方，可继续 service / poll 排空回执，之后再销毁。
cubee_status_t cubee_session_destroy(cubee_session_t *session);

#ifdef __cplusplus
}
#endif
