// SPDX-License-Identifier: Apache-2.0
// CoreS3 修改：ESP-IDF 6.1 的哈希与公钥接口使用 PSA Crypto。
#include "cubee_ota_verify.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbedtls/base64.h"
#include "mbedtls/pk.h"
// ESP-IDF 6.1 使用 PSA Crypto，摘要仍为 SHA-256。
#include "psa/crypto.h"
static psa_status_t hash_sha256(const unsigned char *src, size_t size, unsigned char *digest)
{
    size_t written = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, src, size, digest, 32, &written);
}


/** @brief 协议 Int 字段必须为 JSON 整数；仅 Long 身份、时间和大小字段兼容十进制字符串。 */
static bool read_number(const cJSON *object, const char *key, int64_t minimum, int64_t maximum, int64_t *value)
{
    return cJSON_IsRaw(cJSON_GetObjectItemCaseSensitive(object, key)) &&
        cubee_ota_json_integer(object, key, minimum, maximum, value);
}

/** @brief 读取有界非空字符串；避免协议字段截断后误绑定任务或安装对象。 */
static bool copy_text(const cJSON *object, const char *key, char *output, size_t capacity)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(item) || item->valuestring == NULL || item->valuestring[0] == '\0' || strlen(item->valuestring) >= capacity) return false;
    memcpy(output, item->valuestring, strlen(item->valuestring) + 1); return true;
}

/** @brief 检查对象中的字符串是否与协议要求完全一致。 */
static bool text_equals(const cJSON *object, const char *key, const char *expected)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != NULL && strcmp(item->valuestring, expected) == 0;
}

/** @brief 检查 64 位十六进制摘要，并规范化为平台约定的小写格式。 */
static bool copy_digest(const cJSON *object, const char *key, char output[65])
{
    if (!copy_text(object, key, output, 65) || strlen(output) != 64) return false;
    for (size_t i = 0; i < 64; ++i) {
        if (!isxdigit((unsigned char)output[i])) return false;
        output[i] = (char)tolower((unsigned char)output[i]);
    }
    return true;
}

/** @brief 判断清单摘要是否等于已规范化的命令摘要。 */
static bool digest_equals(const cJSON *object, const char *key, const char *expected)
{
    char digest[65]; return copy_digest(object, key, digest) && strcmp(digest, expected) == 0;
}

/** @brief 将摘要字节编码为小写十六进制，不涉及签名原文的重新编码。 */
static void hex_digest(const unsigned char digest[32], char output[65])
{
    for (size_t i = 0; i < 32; ++i) snprintf(output + i * 2, 3, "%02x", digest[i]);
}

/** @brief 解析 UTC 秒级或带小数的 ISO 时间；检查真实日历日期，按秒向下取整截止时间。 */
static bool parse_deadline(const cJSON *item, int64_t *deadline)
{
    *deadline = 0;
    if (cJSON_IsNull(item)) return true;
    if (!cJSON_IsString(item)) return false;
    const char *text = item->valuestring; size_t length = strlen(text);
    if (length < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':' || text[length - 1] != 'Z') return false;
    for (size_t i = 0; i < 19; ++i)
        if (i != 4 && i != 7 && i != 10 && i != 13 && i != 16 && !isdigit((unsigned char)text[i])) return false;
    if (length != 20) {
        if (length < 22 || length > 30 || text[19] != '.') return false;
        for (size_t i = 20; i < length - 1; ++i) if (!isdigit((unsigned char)text[i])) return false;
    }
    int y, m, d, h, min, sec;
    if (sscanf(text, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &m, &d, &h, &min, &sec) != 6 || y < 2020 || y > 2100 || m < 1 || m > 12 || h > 23 || min > 59 || sec > 59) return false;
    const int month_days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    if (d < 1 || d > month_days[m - 1] + (m == 2 && leap)) return false;
    // 使用公历日期到 Unix 日数的整数算法，不依赖设备本地时区或尚未设置的 libc 时区。
    y -= m <= 2;
    int era = y / 400, year = y - era * 400;
    int day = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int days = era * 146097 + year * 365 + year / 4 - year / 100 + day - 719468;
    *deadline = (int64_t)days * 86400 + h * 3600 + min * 60 + sec; return true;
}

/** @brief 解码平台的原始清单并验证 DER ECDSA 签名；仅接受预置信任 SPKI 的 P-256 公钥。 */
// 通过公开属性验证 P-256，避免访问 mbedTLS 私有结构。
static bool trusted_curve(const mbedtls_pk_context *key)
{
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    bool valid = mbedtls_pk_get_psa_attributes(key, PSA_KEY_USAGE_VERIFY_HASH, &attrs) == 0 &&
        psa_get_key_type(&attrs) == PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1) &&
        psa_get_key_bits(&attrs) == 256;
    psa_reset_key_attributes(&attrs);
    return valid;
}

static cJSON *verify_manifest(const cubee_ota_plan_t *plan, const char *pem,
                              const char *encoded, const char *sig, const char **message)
{
    *message = "OTA 签名无效";
    if (pem == NULL || pem[0] == '\0') { *message = "尚未配置 OTA 信任公钥"; return NULL; }
    mbedtls_pk_context key; mbedtls_pk_init(&key);
    unsigned char der[256], digest[32], signature[96];
    // 已检查编码长度上限，解码后的数据不长于输入。后续按实际字节数验签和解析。
    const size_t capacity = strlen(encoded);
    unsigned char *payload = malloc(capacity);
    cJSON *manifest = NULL; size_t payload_length = 0, signature_length = 0;
    if (payload == NULL) { *message = "OTA 验签内存不足"; goto cleanup; }
    if (mbedtls_pk_parse_public_key(&key, (const unsigned char *)pem, strlen(pem) + 1) != 0 ||
        !trusted_curve(&key)) {
        *message = "OTA 公钥必须为 SPKI P-256 公钥"; goto cleanup;
    }
    int der_length = mbedtls_pk_write_pubkey_der(&key, der, sizeof(der));
    char key_id[65];
    if (der_length <= 0 || hash_sha256(der + sizeof(der) - der_length, (size_t)der_length, digest) != 0) goto cleanup;
    hex_digest(digest, key_id);
    if (strcmp(plan->signing_key_id, key_id) != 0) { *message = "OTA signingKeyId 不属于预置信任公钥"; goto cleanup; }
    if (mbedtls_base64_decode(payload, capacity, &payload_length, (const unsigned char *)encoded, capacity) != 0 || payload_length == 0 ||
        mbedtls_base64_decode(signature, sizeof(signature), &signature_length,
                              (const unsigned char *)sig, strlen(sig)) != 0 || signature_length == 0 ||
        hash_sha256(payload, payload_length, digest) != 0 ||
        mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, digest, sizeof(digest), signature, signature_length) != 0) goto cleanup;
    manifest = cubee_ota_json_parse((const char *)payload, payload_length);
    if (!cJSON_IsObject(manifest)) { cJSON_Delete(manifest); manifest = NULL; *message = "签名清单 JSON 非法"; }
cleanup:
    free(payload); mbedtls_pk_free(&key); return manifest;
}

/** @brief 检查签名清单是否绑定当前计划及本机硬件，并校验对应升降级方向的全部生产许可。 */
static bool check_manifest(const cubee_ota_config_t *config, const cJSON *manifest, const cubee_ota_plan_t *plan, const char **code, const char **message)
{
    int64_t number;
    if (!read_number(manifest, "schemaVersion", 1, 1, &number) ||
        !cubee_ota_json_integer(manifest, "packageId", plan->package_id, plan->package_id, &number) ||
        !cubee_ota_json_integer(manifest, "fileSize", plan->file_size, plan->file_size, &number) ||
        !text_equals(manifest, "productKey", config->product_key) || !text_equals(manifest, "moduleCode", "MAIN") ||
        !text_equals(manifest, "artifactType", "FIRMWARE") || !text_equals(manifest, "version", plan->target_version) ||
        !digest_equals(manifest, "sha256", plan->sha256) || !digest_equals(manifest, "signingKeyId", plan->signing_key_id)) {
        *code = "BAD_PAYLOAD"; *message = "签名清单与 OTA 命令不一致"; return false;
    }
    if (!text_equals(manifest, "hardwareModel", config->hardware_model)) {
        *code = "HARDWARE_MISMATCH"; *message = "签名清单硬件型号与本机不匹配"; return false;
    }
    if (!text_equals(manifest, "installHandler", "firmware")) {
        *code = "UNSUPPORTED"; *message = "不支持清单指定的安装处理器"; return false;
    }
    char range[513];
    if (!copy_text(manifest, "compatibleFrom", range, sizeof(range)) || !cubee_ota_version_in_range(plan->from_version, range)) {
        *code = "VERSION_DIRECTION_MISMATCH"; *message = "当前版本不满足签名清单兼容范围"; return false;
    }
    const cJSON *dependencies = cJSON_GetObjectItemCaseSensitive(manifest, "dependencies");
    if (!cJSON_IsArray(dependencies) || cJSON_GetArraySize(dependencies) != 0) {
        *code = "UNSUPPORTED"; *message = "首期主固件升级不支持依赖模块"; return false;
    }
    const cJSON *operations = cJSON_GetObjectItemCaseSensitive(manifest, "allowedOperations");
    const char *operation = plan->operation == CUBEE_OTA_DOWNGRADE ? "DOWNGRADE" : "UPGRADE";
    bool operation_allowed = false;
    if (cJSON_IsArray(operations)) for (const cJSON *item = operations->child; item != NULL; item = item->next) {
        if (!cJSON_IsString(item)) { *message = "签名清单 allowedOperations 非法"; return false; }
        if (strcmp(item->valuestring, operation) == 0) operation_allowed = true;
    }
    if (!operation_allowed || !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(manifest, "productionAllowed")) ||
        !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(manifest, "factoryOnly")) ||
        !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(manifest, "credentialSensitive"))) {
        *code = "SAFETY_LIMIT"; *message = "签名清单未授权本次生产安装方向"; return false;
    }
    return true;
}

// 工作任务完成严格解析和临时扩展清理后直接借用该树，避免预检时重复复制整份命令。
bool cubee_ota_verify_parsed(const cJSON *root, const cubee_ota_config_t *config,
                                   const char *current_version, const char *current_sha256, int64_t now_seconds,
                                   cubee_ota_plan_t *plan, const char **code, const char **message)
{
    *code = "BAD_PAYLOAD"; *message = "OTA 命令字段非法";
    memset(plan, 0, sizeof(*plan));
    cJSON *manifest = NULL;
    bool valid = false; int64_t number;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    const cJSON *modules = cJSON_GetObjectItemCaseSensitive(payload, "modules");
    const cJSON *policy = cJSON_GetObjectItemCaseSensitive(payload, "policy");
    if (!cJSON_IsObject(root) || !cJSON_IsObject(payload) || !cJSON_IsObject(policy) ||
        !read_number(root, "schemaVersion", 1, 1, &number) || !text_equals(root, "type", "ota.switch") ||
        !cubee_ota_json_integer(root, "ts", 1, INT64_MAX, &number) ||
        !read_number(payload, "schemaVersion", 1, 1, &number) ||
        !copy_text(root, "reqId", plan->req_id, sizeof(plan->req_id)) || !text_equals(payload, "reqId", plan->req_id) ||
        !text_equals(payload, "productKey", config->product_key) ||
        !cubee_ota_json_integer(payload, "taskId", 1, INT64_MAX, &plan->task_id) ||
        !cubee_ota_json_integer(payload, "deviceTaskId", 1, INT64_MAX, &plan->device_task_id) ||
        !read_number(payload, "attempt", 1, INT32_MAX, &number)) goto cleanup;
    plan->attempt = (uint32_t)number;
    if (!cJSON_IsArray(modules) || cJSON_GetArraySize(modules) != 1 || !text_equals(policy, "triggerMode", "MANUAL") ||
        !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(policy, "rebootAfterInstall"))) {
        *code = "UNSUPPORTED"; *message = "仅支持安装后重启的 MANUAL 单模块安装"; goto cleanup;
    }
    const cJSON *module = cJSON_GetArrayItem(modules, 0);
    if (!text_equals(module, "moduleCode", "MAIN") || !text_equals(module, "artifactType", "FIRMWARE") ||
        !text_equals(module, "signAlg", "SHA256withECDSA")) {
        *code = "UNSUPPORTED"; *message = "仅支持 MAIN/FIRMWARE 的签名安装"; goto cleanup;
    }
    if (text_equals(module, "operationType", "UPGRADE")) plan->operation = CUBEE_OTA_UPGRADE;
    else if (text_equals(module, "operationType", "DOWNGRADE")) plan->operation = CUBEE_OTA_DOWNGRADE;
    else { *code = "UNSUPPORTED"; *message = "仅支持 UPGRADE 或 DOWNGRADE 操作"; goto cleanup; }
    if (!cubee_ota_json_integer(module, "packageId", 1, INT64_MAX, &plan->package_id) ||
        !read_number(module, "sequenceNo", 0, INT32_MAX, &number) ||
        !cubee_ota_json_integer(module, "fileSize", 1, config->slot_limit, &number)) goto cleanup;
    plan->file_size = (uint32_t)number;
    // 签名字段只在本次校验期间使用，plan 不保留任何指向命令树的指针。
    const char *encoded = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(module, "signingPayload"));
    const char *sig = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(module, "signature"));
    if (!copy_text(module, "fromVersion", plan->from_version, sizeof(plan->from_version)) ||
        !copy_text(module, "targetVersion", plan->target_version, sizeof(plan->target_version)) ||
        !copy_digest(module, "sha256", plan->sha256) || !copy_digest(module, "signingKeyId", plan->signing_key_id) ||
        !copy_text(module, "downloadUrl", plan->download_url, sizeof(plan->download_url)) ||
        !encoded || !*encoded || strlen(encoded) > CUBEE_OTA_PAYLOAD_BYTES ||
        !sig || !*sig || strlen(sig) > 128) goto cleanup;
    if (strlen(plan->target_version) >= 32) { *message = "目标版本超出 ESP-IDF 镜像版本字段容量"; goto cleanup; }
    const cJSON *source_sha = cJSON_GetObjectItemCaseSensitive(module, "fromSha256");
    if (source_sha != NULL && !cJSON_IsNull(source_sha) && !(cJSON_IsString(source_sha) && source_sha->valuestring[0] == '\0')) {
        if (!copy_digest(module, "fromSha256", plan->from_sha256)) goto cleanup;
    }
    if (strncmp(plan->download_url, "https://", 8) != 0 || plan->download_url[8] == '\0' || strchr(plan->download_url + 8, '@') != NULL ||
        strchr(plan->download_url, '\r') != NULL || strchr(plan->download_url, '\n') != NULL) {
        *code = "SAFETY_LIMIT"; *message = "OTA 下载只允许无内嵌身份的 HTTPS 地址"; goto cleanup;
    }
    if (strcmp(plan->from_version, current_version) != 0 ||
        (plan->from_sha256[0] != '\0' && strcmp(plan->from_sha256, current_sha256) != 0)) {
        *code = "VERSION_DIRECTION_MISMATCH"; *message = "当前固件与冻结来源版本或摘要不一致"; goto cleanup;
    }
    int compared;
    if (!cubee_ota_version_compare(plan->target_version, current_version, &compared) ||
        (plan->operation == CUBEE_OTA_UPGRADE ? compared <= 0 : compared >= 0)) {
        *code = "VERSION_DIRECTION_MISMATCH";
        *message = plan->operation == CUBEE_OTA_UPGRADE ? "UPGRADE 目标版本必须高于当前版本" : "DOWNGRADE 目标版本必须低于当前版本";
        goto cleanup;
    }
    const cJSON *rollback = cJSON_GetObjectItemCaseSensitive(policy, "allowRollback");
    if (!cJSON_IsBool(rollback) || !read_number(policy, "timeoutSeconds", 30, 3600, &number) ||
        !parse_deadline(cJSON_GetObjectItemCaseSensitive(policy, "deadline"), &plan->deadline)) goto cleanup;
    plan->allow_rollback = cJSON_IsTrue(rollback); plan->timeout_seconds = (uint32_t)number;
    if (!plan->allow_rollback) {
        *code = "UNSUPPORTED"; *message = "首期主固件升级要求允许启动失败恢复"; goto cleanup;
    }
    if (now_seconds < 1700000000LL || (plan->deadline != 0 && now_seconds >= plan->deadline)) {
        *code = "SAFETY_LIMIT"; *message = "UTC 未校准或任务截止时间已过"; goto cleanup;
    }
    *code = "SAFETY_LIMIT";
    manifest = verify_manifest(plan, config->public_key_pem, encoded, sig, message);
    if (manifest == NULL || !check_manifest(config, manifest, plan, code, message)) goto cleanup;
    valid = true; *code = "ACCEPTED"; *message = "OTA 预检通过";
cleanup:
    cJSON_Delete(manifest); return valid;
}

/** @brief 将完整 OTA v1 命令转为安全的单模块升降级计划；所有检查在擦写目标槽位之前完成。 */
bool cubee_ota_verify_command(const char *command, size_t length, const cubee_ota_config_t *config,
                                   const char *current_version, const char *current_sha256, int64_t now_seconds,
                                   cubee_ota_plan_t *plan, const char **code, const char **message)
{
    cJSON *root = cubee_ota_json_parse(command, length);
    bool valid = cubee_ota_verify_parsed(root, config, current_version, current_sha256, now_seconds, plan, code, message);
    cJSON_Delete(root);
    return valid;
}
