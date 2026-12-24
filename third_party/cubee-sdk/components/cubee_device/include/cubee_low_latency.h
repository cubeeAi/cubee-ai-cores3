// SPDX-License-Identifier: Apache-2.0
#pragma once

// 常供电桌面设备的可选配置。应用显式依赖 mqtt、esp_wifi 并调用本头文件。
// 协议核心不持有 Wi-Fi 或 MQTT 客户端，也不替电池产品决定功耗策略。
#include "sdkconfig.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include <limits.h>

#if !CONFIG_CUBEE_DEVICE_LOW_LATENCY || !CONFIG_MQTT_USE_CUSTOM_CONFIG || CONFIG_MQTT_POLL_READ_TIMEOUT_MS != 50
#error "Apply the Cubee low latency profile to the consumer sdkconfig first"
#endif

// 在创建 MQTT 客户端前设置。保留调用方的 TLS、身份和其他传输选项。
// 单轮读等待由构建配置控制，keepalive 只负责连接保活和发现半开连接。
static inline esp_err_t cubee_low_latency_configure(esp_mqtt_client_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    cfg->network.disable_auto_reconnect = true;
    cfg->session.keepalive = 60;
    cfg->outbox.limit = 16 * 1024;
    return ESP_OK;
}

// 由产品在 STA 驱动初始化后、启动前调用，驱动重建后再应用一次。
// 失败由产品记录并处理，不能把设置失败误判成连接已经建立。
static inline esp_err_t cubee_low_latency_apply_sta(void)
{
    return esp_wifi_set_ps(WIFI_PS_NONE);
}

// 可在 enqueue 回调中使用。成功返回正的 MQTT packet ID，
// 适配器必须将其与当前客户端、会话及 SDK 票据关联，不能立即确认业务完成。
// 失败保留 ESP-MQTT 错误码，调用方应向核心返回 false。
static inline int cubee_low_latency_enqueue_ack(esp_mqtt_client_handle_t client,
                                               const char *topic, const char *json, size_t len)
{
    if (!client || !topic || !json || len == 0 || len > INT_MAX) return -1;
    return esp_mqtt_client_enqueue(client, topic, json, (int)len, 1, 0, true);
}
