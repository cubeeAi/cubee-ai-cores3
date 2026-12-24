// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// 第一版只接管协议核心。每个实例绑定一个设备身份和一条 MQTT 数据流。
// 调用方持有网络驱动与 MQTT 客户端，组件不创建线程，不存储设备密钥。
typedef struct cubee_device cubee_device_t;
enum {
    CUBEE_MESSAGE_BYTES = 8192,
    CUBEE_PENDING = 4,
    CUBEE_RECORDS = 12,
    CUBEE_ROUTES = 16
};

// 返回值描述本地交接状态。INCOMPLETE 仍需后续分片，REPLAY 不会再次执行。
// AGAIN 表示没有可领取任务或预留尚未完成，不能据此宣告业务失败。
typedef enum {
    CUBEE_OK, CUBEE_INCOMPLETE, CUBEE_REPLAY, CUBEE_AGAIN, CUBEE_INVALID,
    CUBEE_STALE, CUBEE_FULL, CUBEE_REJECTED, CUBEE_SEND_FAILED, CUBEE_NO_MEMORY
} cubee_status_t;

// 校验回调只允许返回 DONE（可接单）或失败原因。
// 执行回调返回 DEFERRED 时，产品需要保留 handle 并最终调用 complete。
typedef enum {
    CUBEE_DONE, CUBEE_BAD_PAYLOAD, CUBEE_BUSY, CUBEE_UNSUPPORTED_TYPE,
    CUBEE_SAFETY_LIMIT, CUBEE_INTERNAL_ERROR, CUBEE_CANCELLED, CUBEE_DEFERRED
} cubee_result_t;

// 以下所有指针仅在所属回调中有效。原始数据保留数字精度，禁止记录敏感扩展。
// 普通命令可省略 payload，业务校验器按物模型决定是否合法。
typedef struct {
    const char *req_id;
    const char *type;
    const cJSON *payload;
    const cJSON *extensions;
    const char *wire;
    size_t size;
    const cJSON *root; // CoreS3：透传已校验的完整信封给日志解析器。
} cubee_message_t;

// 传输回调必须同步复制到当前会话的 QoS 1 outbox，禁止等待 PUBACK。
// ticket 非零时由适配器关联对应客户端和 packet ID，用于结束该次交接。
// 同一条消息的重复投递可能产生不同传输票据，但业务身份、时间及序号不变。
typedef bool (*cubee_enqueue_fn)(void *ctx, uint64_t session, const char *topic,
                                 const char *json, size_t len, uint64_t ticket);

// on_response 和接管路由仅在接收线程快速交接，true 表示产品已接管。
// 不在 MQTT 回调中执行硬件、存储、网络请求或长时间等待。
typedef bool (*cubee_handoff_fn)(void *ctx, const cubee_message_t *message);
typedef cubee_result_t (*cubee_validate_fn)(void *ctx, const cubee_message_t *message);
typedef cubee_result_t (*cubee_execute_fn)(void *ctx, uint64_t handle,
                                          const cubee_message_t *message);

typedef struct {
    // 身份复制到实例内，其余上下文由产品保留到 destroy 返回。
    const char *device_id;
    void *ctx;
    cubee_enqueue_fn enqueue;
    // 应返回 Unix 毫秒，未校时时可返回 0，不可伪造同步状态。
    uint64_t (*clock_ms)(void *ctx);
    // 可选。仅唤醒 worker，不在回调中直接执行 poll。
    void (*wake)(void *ctx);
    // 仅在 DONE 首次成功入队之后通知。产品可据此触发实际变化属性上报。
    void (*after_done)(void *ctx, const char *req_id);
    cubee_handoff_fn on_response;
} cubee_config_t;

// 普通路由注册 validate + execute，SDK 负责去重和回执。
// 专项路由只注册 handoff，持久接单、拒绝、重放与完成均由产品独占。
typedef struct {
    const char *type;
    void *ctx;
    cubee_validate_fn validate;
    cubee_execute_fn execute;
    cubee_handoff_fn handoff;
    // CoreS3 适配：可选的属性语义标识。仅在本次启动内比较，不保留敏感原文。
    uint64_t (*intent)(const cubee_message_t *message);
} cubee_route_t;

// 创建后、首次连接前注册，禁止重复类型。销毁前停止所有并发调用。
// 仍有在途动作或未确认结果时 destroy 返回 FULL，不释放实例。
cubee_status_t cubee_device_create(const cubee_config_t *config, cubee_device_t **out);
cubee_status_t cubee_device_register_command(cubee_device_t *d, const cubee_route_t *route);
cubee_status_t cubee_device_destroy(cubee_device_t *d);

// Wi-Fi 回调按事件顺序输入。换网、重建后需过滤旧驱动事件。
// 单纯 LOST_IP 保留关联态，断开 AP 必须输入 WIFI_DOWN。
typedef enum {
    CUBEE_WIFI_STARTED, CUBEE_WIFI_ASSOCIATED, CUBEE_WIFI_GOT_IP,
    CUBEE_WIFI_LOST_IP, CUBEE_WIFI_DOWN, CUBEE_WIFI_STOPPED
} cubee_wifi_event_t;
cubee_status_t cubee_device_wifi(cubee_device_t *d, cubee_wifi_event_t event);

// 产品在取得 IP 并完成必要校时后首次调用 begin，后续 MQTT 重连由 recover 领取。
// session 在每次尝试前生成，适配器要把原代次随事件交回，拒绝旧客户端回调。
uint64_t cubee_device_begin(cubee_device_t *d);
cubee_status_t cubee_device_connected(cubee_device_t *d, uint64_t session,
                                      int cmd_mid, int resp_mid);
cubee_status_t cubee_device_suback(cubee_device_t *d, uint64_t session,
                                   int mid, int granted_qos);
bool cubee_device_ready(cubee_device_t *d);
cubee_status_t cubee_device_disconnected(cubee_device_t *d, uint64_t session);

// 传入单调毫秒、独立随机数和当前禁止无线重启的标志。一次只领取一个动作。
// DISCONNECT 由产品断开原客户端。重启或重建后输入 STARTED / STOPPED。
// CONNECT_WIFI 同步失败输入 WIFI_DOWN，MQTT 启动失败输入 disconnected。
typedef enum {
    CUBEE_IDLE, CUBEE_CONNECT_WIFI, CUBEE_RECONNECT_MQTT, CUBEE_DISCONNECT_MQTT,
    CUBEE_RESTART_WIFI, CUBEE_REBUILD_WIFI
} cubee_action_t;
typedef struct {
    cubee_action_t action;
    uint64_t session;
} cubee_decision_t;
cubee_decision_t cubee_device_recover(cubee_device_t *d, uint64_t now_ms,
                                      uint32_t random, bool inhibit_wifi_reset);

// 从 ESP-MQTT 转发 DATA 分片。负数长度、乱序、跨会话和错误 Topic 都会被拒绝。
// 首片须携带本机 cmd 或 resp，续片允许省略。每个实例只接收一条有序分片流。
typedef struct {
    const char *topic;
    int topic_len;
    const char *data;
    int data_len;
    int offset;
    int total;
} cubee_fragment_t;
cubee_status_t cubee_device_receive(cubee_device_t *d, uint64_t session,
                                   const cubee_fragment_t *fragment);

// 由一个业务 worker 调用。每次最多补发一条回执或执行一条命令。
// SEND_FAILED 时按发送额度恢复后再 poll，已执行的操作绝不因发送失败而重做。
// CoreS3 适配：升级前检查是否仍有已接单的动作或待确认的终态。
bool cubee_device_pending(cubee_device_t *d);
cubee_status_t cubee_device_poll(cubee_device_t *d);
cubee_status_t cubee_device_complete(cubee_device_t *d, uint64_t handle,
                                     cubee_result_t result);
// 传输确认只影响回执的可回收性，不完成业务。必须回传 enqueue 的原票据。
// 仅在原 outbox 确认已被销毁时调用 outbox_lost，普通掉线仍由 MQTT 自行重传。
cubee_status_t cubee_device_puback(cubee_device_t *d, uint64_t ticket);
void cubee_device_outbox_lost(cubee_device_t *d);

#ifdef __cplusplus
}
#endif
