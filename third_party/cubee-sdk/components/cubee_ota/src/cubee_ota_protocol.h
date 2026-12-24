// SPDX-License-Identifier: Apache-2.0
#ifndef CUBEE_OTA_PROTOCOL_H
#define CUBEE_OTA_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

#define CUBEE_OTA_COMMAND_BYTES 8192
#define CUBEE_OTA_URL_BYTES 2048
#define CUBEE_OTA_PAYLOAD_BYTES 4096

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 主固件允许的主动安装方向；同版本重刷和启动失败回退不作为安装命令。 */
typedef enum { CUBEE_OTA_UPGRADE, CUBEE_OTA_DOWNGRADE } cubee_ota_operation_t;

/** @brief 单模块 OTA 的已验证计划；整数身份不经过浮点转换，签名原文只在验签时借用，不随计划驻留。 */
typedef struct {
    char req_id[128];
    int64_t task_id;
    int64_t device_task_id;
    int64_t package_id;
    uint32_t attempt;
    uint32_t file_size;
    uint32_t timeout_seconds;
    int64_t deadline;
    bool allow_rollback;
    cubee_ota_operation_t operation;
    char from_version[101];
    char from_sha256[65];
    char target_version[101];
    char sha256[65];
    char download_url[CUBEE_OTA_URL_BYTES + 1];
    char signing_key_id[65];
} cubee_ota_plan_t;

/** @brief 严格解析 JSON 并保留数字原始文本；拒绝重复键、嵌入 NUL 和超深结构，返回值由调用方释放。 */
cJSON *cubee_ota_json_parse(const char *text, size_t length);
/** @brief 在普通 cJSON 解析之前检查报文长度、NUL 和嵌套边界，防止 MQTT 路由阶段先耗尽栈。 */
bool cubee_ota_json_is_bounded(const char *text, size_t length);
/** @brief 读取 JSON 整数或平台 Long 十进制字符串并检查边界；拒绝前导零、浮点和指数，成功时写入 value。 */
bool cubee_ota_json_integer(const cJSON *object, const char *key, int64_t minimum, int64_t maximum, int64_t *value);
/** @brief 向 JSON 添加原始整数 token，避免 64 位任务身份序列化时丢失精度。 */
bool cubee_ota_json_add_integer(cJSON *object, const char *key, int64_t value);
/** @brief 比较严格 SemVer 2.0；有效时 comparison 为负、零或正，build 元数据不影响方向。 */
bool cubee_ota_version_compare(const char *left, const char *right, int *comparison);
/** @brief 检查空格或逗号分隔的版本条件交集；未知运算符、通配符和非法版本均返回 false。 */
bool cubee_ota_version_in_range(const char *version, const char *range);

#ifdef __cplusplus
}
#endif

#endif
