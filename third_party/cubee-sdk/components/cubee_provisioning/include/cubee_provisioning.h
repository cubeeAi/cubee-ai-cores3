// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 单设备配网窗口。调用方控制热点名称、密码和开放时间，配网期间暂停自动重连与 OTA。
// 进入时已启动受保护的 APSTA，STA 空闲，使用默认 Wi-Fi netif 和 WIFI_STORAGE_RAM。
typedef struct {
    void *ctx;
    // 在工作任务获取 IP 后调用一次，须原子保存，失败时保留旧凭据。
    // 参数仅回调期间有效。禁止在此处重启、停止 HTTP 或记录明文。
    bool (*save)(void *ctx, const char *ssid, const char *password);
    // 可选。已有网络任务的产品用自己的限时试连，成功须已取得本次 STA 的 IP。
    // 留空使用内置 IDF 试连。回调负责清理试连现场并保留热点。
    bool (*trial)(void *ctx, const char *ssid, const char *password, uint32_t timeout_ms);
} cubee_provisioning_config_t;

typedef enum {
    CUBEE_WIFI_IDLE, CUBEE_WIFI_CONNECTING, CUBEE_WIFI_FAILED,
    CUBEE_WIFI_SAVE_FAILED, CUBEE_WIFI_SAVED, CUBEE_WIFI_CLOSING
} cubee_provisioning_state_t;

// 以下生命周期操作由单一产品任务串行调用。关闭后再恢复网络或重启。
// 内置页自动关联试连编号。自定义页面须在 POST /save 和后续状态查询使用同一 X-Cubee-Trial。
esp_err_t cubee_provisioning_start(const cubee_provisioning_config_t *config);
cubee_provisioning_state_t cubee_provisioning_state(void);
// 试连尚未收尾时返回 ESP_ERR_INVALID_STATE，稍后重试。仅停止配网服务，热点由产品关闭。
esp_err_t cubee_provisioning_stop(void);

#ifdef __cplusplus
}
#endif
