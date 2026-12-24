// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 由产品持有，仅在内存中使用。没有出厂端点或时间源时相应字段为零。
typedef struct {
    char device_id[129];
    char secret[257];
    char product_key[101];
    char mqtt_host[254];
    char ntp_host[254];
    uint16_t mqtt_port;
} cubee_identity_t;

// 启动任务调用，精确匹配预期产品。只读 factory_nvs/factory_cfg，失败清空整个输出。
// 产品负责历史身份兼容及缺省端点，不自动切换设备、擦除分区或打印凭据。
esp_err_t cubee_identity_load(const char *expected_product, cubee_identity_t *out);

// 所有借用凭据的会话销毁后调用。不能清除业务代码自行创建的其他副本。
void cubee_identity_clear(cubee_identity_t *identity);

#ifdef __cplusplus
}
#endif
