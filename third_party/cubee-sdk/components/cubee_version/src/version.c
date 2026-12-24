// SPDX-License-Identifier: Apache-2.0
// CoreS3 修改：ESP-IDF 6.1 的哈希与公钥接口使用 PSA Crypto。
#include "cubee_version.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_secure_boot.h"
#include "esp_system.h"
// ESP-IDF 6.1 使用 PSA Crypto，摘要仍为 SHA-256。
#include "psa/crypto.h"

/** @brief 计算指定镜像原始包的完整 SHA-256，包括镜像末尾摘要；不使用 ELF 或分区摘要 API。 */
static bool hash_image(const esp_partition_t *partition, uint32_t file_size, char output[65])
{
    if (partition == NULL || file_size == 0 || file_size > partition->size) return false;
    unsigned char *buffer = malloc(4096), digest[32];
    if (buffer == NULL) return false;
    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT; size_t digest_len = 0;
    bool valid = psa_hash_setup(&sha, PSA_ALG_SHA_256) == 0;
    for (uint32_t offset = 0; valid && offset < file_size;) {
        uint32_t bytes = file_size - offset; if (bytes > 4096) bytes = 4096;
        valid = esp_partition_read(partition, offset, buffer, bytes) == ESP_OK && psa_hash_update(&sha, buffer, bytes) == 0;
        offset += bytes;
    }
    valid = valid && psa_hash_finish(&sha, digest, sizeof(digest), &digest_len) == 0;
    psa_hash_abort(&sha); free(buffer);
    if (valid) for (size_t i = 0; i < 32; ++i) snprintf(output + i * 2, 3, "%02x", digest[i]);
    return valid;
}

/** @brief 验证镜像并读取其完整长度，仅接受 ESP-IDF 标准 app 产物。 */
static uint32_t image_length(const esp_partition_t *partition)
{
    if (partition == NULL) return 0;
    esp_image_metadata_t metadata = {0};
    esp_partition_pos_t position = {.offset = partition->address, .size = partition->size};
    return esp_image_verify(ESP_IMAGE_VERIFY, &position, &metadata) == ESP_OK ? metadata.image_len : 0;
}

// UUID 只标识本次启动，无需把设备身份或网络地址放进快照。
bool cubee_version_init(cubee_version_t *out, const char *model, const char *chip, bool with_digest)
{
    if (!out || !model || !*model || strlen(model) >= sizeof(out->model) ||
        !chip || !*chip || strlen(chip) >= sizeof(out->chip)) return false;
    const esp_partition_t *part = esp_ota_get_running_partition();
    esp_app_desc_t app;
    if (!part || esp_ota_get_partition_description(part, &app) != ESP_OK ||
        !app.version[0] || !memchr(app.version, 0, sizeof(app.version)) ||
        !memchr(part->label, 0, sizeof(part->label))) return false;
    cubee_version_t info = {0};
    if (with_digest && !hash_image(part, image_length(part), info.sha256)) return false;
    strcpy(info.model, model);
    strcpy(info.chip, chip);
    strcpy(info.slot, part->label);
    strcpy(info.version, app.version);
    snprintf(info.build_id, sizeof(info.build_id), "%.*s %.*s", (int)sizeof(app.date), app.date,
             (int)sizeof(app.time), app.time);
    strcpy(info.boot_reason, esp_reset_reason() == ESP_RST_POWERON ? "POWER_ON" : "RESET");
    info.secure_boot = esp_secure_boot_enabled();
    uint8_t id[16];
    esp_fill_random(id, sizeof(id));
    id[6] = (id[6] & 15) | 64;
    id[8] = (id[8] & 63) | 128;
    snprintf(info.boot_id, sizeof(info.boot_id),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7],
        id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);
    *out = info;
    return true;
}

// 整个对象在挂到调用方之前构造完成，避免低内存留下半份版本报告。
bool cubee_version_append(const cubee_version_t *info, int64_t utc, cJSON *telemetry)
{
    if (!info || !info->boot_id[0] || !info->version[0] || utc < 1700000000 ||
        !cJSON_IsObject(telemetry) || cJSON_HasObjectItem(telemetry, "versionInfo")) return false;
    time_t now = (time_t)utc;
    struct tm tm;
    char at[21];
    if (!gmtime_r(&now, &tm) || !strftime(at, sizeof(at), "%Y-%m-%dT%H:%M:%SZ", &tm)) return false;
    cJSON *v = cJSON_CreateObject();
    if (!v) return false;
    cJSON *hardware = cJSON_AddObjectToObject(v, "hardware");
    cJSON *boot = cJSON_AddObjectToObject(v, "boot");
    cJSON *modules = cJSON_AddArrayToObject(v, "modules");
    cJSON *m = cJSON_CreateObject();
    if (!hardware || !boot || !modules || !m || !cJSON_AddItemToArray(modules, m)) {
        cJSON_Delete(m);
        cJSON_Delete(v);
        return false;
    }
    bool ok = cJSON_AddNumberToObject(v, "schemaVersion", 1) &&
        cJSON_AddStringToObject(v, "reportedAt", at) &&
        cJSON_AddStringToObject(hardware, "model", info->model) &&
        cJSON_AddStringToObject(hardware, "chipModel", info->chip) &&
        cJSON_AddStringToObject(boot, "bootId", info->boot_id) &&
        cJSON_AddStringToObject(boot, "bootReason", info->boot_reason) &&
        cJSON_AddStringToObject(boot, "appSlot", info->slot) &&
        cJSON_AddBoolToObject(boot, "secureBoot", info->secure_boot) &&
        cJSON_AddStringToObject(m, "moduleCode", "MAIN") &&
        cJSON_AddStringToObject(m, "artifactType", "FIRMWARE") &&
        cJSON_AddStringToObject(m, "version", info->version) &&
        cJSON_AddStringToObject(m, "buildId", info->build_id) &&
        (!info->sha256[0] || cJSON_AddStringToObject(m, "sha256", info->sha256)) &&
        cJSON_AddItemToObject(telemetry, "versionInfo", v);
    if (!ok) cJSON_Delete(v);
    return ok;
}

// 使用同一时刻生成信封与 UTC 字段，传输和重试由唯一的会话所有者处理。
char *cubee_version_report(const cubee_version_t *info, int64_t utc)
{
    cJSON *root = cJSON_CreateObject();
    bool ok = cubee_version_append(info, utc, root) &&
        cJSON_AddNumberToObject(root, "schemaVersion", 1) &&
        cJSON_AddNumberToObject(root, "ts", (double)utc) &&
        cJSON_AddStringToObject(root, "firmwareVersion", info->version);
    char *out = ok ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return out;
}
