// SPDX-License-Identifier: Apache-2.0
#include "cubee_identity.h"
#include <stdbool.h>
#include <string.h>
#include "nvs.h"
#include "nvs_flash.h"

// 覆盖操作不可因调用方不再读取该变量而被优化掉。
void cubee_identity_clear(cubee_identity_t *id)
{
    if (!id) return;
    volatile unsigned char *p = (volatile unsigned char *)id;
    for (size_t i = 0; i < sizeof(*id); ++i) p[i] = 0;
}

// 只有缺键允许省略。已写入但为空、类型错误、超长和内嵌 NUL 均需显式报错。
static esp_err_t field(nvs_handle_t h, const char *key, char *dst, size_t capacity, bool optional_host)
{
    size_t size = capacity;
    esp_err_t err = nvs_get_str(h, key, dst, &size);
    if (optional_host && err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (size < 2 || size > capacity || dst[size - 1] || memchr(dst, 0, size - 1) ||
        !strncmp(dst, "REPLACE_WITH_", 13)) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < size - 1; ++i) {
        unsigned char c = (unsigned char)dst[i];
        if (c <= 32 || c == 127) return ESP_ERR_INVALID_ARG;
        if (optional_host && !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '-')) return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

// 先验证产品，再读取凭据。命名空间始终只读，禁止回退到默认分区。
esp_err_t cubee_identity_load(const char *expected, cubee_identity_t *id)
{
    if (!id) return ESP_ERR_INVALID_ARG;
    cubee_identity_clear(id);
    if (!expected || !*expected || strlen(expected) >= sizeof(id->product_key)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = nvs_flash_init_partition("factory_nvs");
    if (err != ESP_OK) return err;
    nvs_handle_t h;
    err = nvs_open_from_partition("factory_nvs", "factory_cfg", NVS_READONLY, &h);
    if (err != ESP_OK) return err;

    err = field(h, "product_key", id->product_key, sizeof(id->product_key), false);
    if (!err && strcmp(expected, id->product_key)) err = ESP_ERR_INVALID_STATE;
    if (!err) err = field(h, "mqtt_device_id", id->device_id, sizeof(id->device_id), false);
    if (!err && strpbrk(id->device_id, "/+#")) err = ESP_ERR_INVALID_ARG;
    if (!err) err = field(h, "mqtt_secret", id->secret, sizeof(id->secret), false);
    if (!err) err = field(h, "mqtt_host", id->mqtt_host, sizeof(id->mqtt_host), true);
    if (!err) err = field(h, "ntp_host", id->ntp_host, sizeof(id->ntp_host), true);
    if (!err) {
        uint32_t port;
        err = nvs_get_u32(h, "mqtt_port", &port);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        else if (!err) {
            if (!port || port > UINT16_MAX || port == 1883) err = ESP_ERR_INVALID_ARG;
            else id->mqtt_port = (uint16_t)port;
        }
    }
    nvs_close(h);
    if (err != ESP_OK) cubee_identity_clear(id);
    return err;
}
