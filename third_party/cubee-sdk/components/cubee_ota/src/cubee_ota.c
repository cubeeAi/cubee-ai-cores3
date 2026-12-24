// SPDX-License-Identifier: Apache-2.0
// CoreS3 修改：ESP-IDF 6.1 的哈希与公钥接口使用 PSA Crypto。
#include "cubee_ota.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_efuse.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
// ESP-IDF 6.1 使用 PSA Crypto，摘要仍为 SHA-256。
#include "psa/crypto.h"
static psa_status_t hash_sha256(const unsigned char *src, size_t size, unsigned char *digest)
{
    size_t written = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, src, size, digest, 32, &written);
}

#include "nvs.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "cubee_ota_protocol.h"
#include "cubee_ota_verify.h"


#define OTA_EVENT_BYTES 2048
#define OTA_ACK_BYTES 1024
#define OTA_OUTBOX_SIZE 4
#define OTA_RECORD_FORMAT 1

/** @brief 设备本地执行阶段；终态记录保留到下一项合法任务接受，避免重投再次刷写。 */
typedef enum { OTA_QUEUED, OTA_DOWNLOADING, OTA_VERIFYING, OTA_INSTALLING, OTA_REBOOTING, OTA_TERMINAL } ota_phase_t;

/** @brief 单次任务的持久化记录；操作方向保存在原始命令中，事件发送前原子提交。 */
typedef struct {
    uint32_t format;
    uint8_t used;  // 格式 1 原 bool 占一字节，按整数读取以便拒绝损坏的标志。
    ota_phase_t phase;
    int64_t task_id;
    int64_t device_task_id;
    int64_t package_id;
    uint32_t attempt;
    uint32_t event_seq;
    uint32_t progress;
    uint32_t file_size;
    int64_t expires_at;
    char req_id[128];
    char source_version[101];
    char source_sha[65];
    char target_version[101];
    char target_sha[65];
    char source_slot[20];
    char target_slot[20];
    char command[CUBEE_OTA_COMMAND_BYTES + 1];
    char accepted_ack[OTA_ACK_BYTES];
    char terminal_event[OTA_EVENT_BYTES];
    char events[OTA_OUTBOX_SIZE][OTA_EVENT_BYTES];
    uint32_t event_count;
} ota_record_t;

static const char *TAG = "cubee_ota";
// 格式 1 与在役固件双向兼容，两侧共用 execution。只有初始化和工作任务接触记录。
// 空闲只保留重连补报所需的终态，下一次接单再从 NVS 取回原合同核对。
_Static_assert(sizeof(ota_record_t) == 20032, "OTA format 1 layout changed");
static ota_record_t *g_ota;
static char g_last_terminal[OTA_EVENT_BYTES];
static nvs_handle_t g_ota_nvs;
// 持久化记录由 OTA 任务独占。收包任务只传递拷贝，发布回调只投递票据。
static QueueHandle_t g_requests;
// 只在提交原文和最终切换启动槽之间互斥。MQTT 路径始终零等待。
static SemaphoreHandle_t g_submit_gate;
enum { REQUEST_LIMIT = 2 };
static cubee_ota_config_t g_config;
static cubee_version_t g_version;
static uint32_t g_ticket;
static bool g_reserved;
typedef struct { uint64_t session; uint32_t ticket; } receipt_t;
static receipt_t g_acceptance;
// 空闲版本报告不占用安装确认流程，断线后仅追踪新会话的票据。
static receipt_t g_snapshot;
static int64_t g_snapshot_retry;
static uint64_t g_report_session;
// 关闭接单后只处理最后两条已交接原文，回执确认共用一个有限预算。
static int64_t g_final_ack_until;
static void process_waiting_requests(void);
typedef struct { size_t length; char data[]; } request_t;
static QueueHandle_t g_publish_acks;
static atomic_bool g_ota_ready;
static atomic_bool g_ota_busy;
static atomic_bool g_version_pending;
static atomic_bool g_replay_terminal;
static atomic_bool g_storage_failed;
// 单调时间限制本地等待，UTC 完全交由产品判断是否已校时。
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static int64_t utc_ms(void) { return g_config.utc_ms(g_config.ctx); }
static int64_t utc_seconds(void) { return utc_ms() / 1000; }
static bool time_ready(void) { return utc_seconds() >= 1700000000; }
static uint64_t session_id(void) { return g_config.session(g_config.ctx); }

// 票据先分配再入队，快速 PUBACK 也能被捕获。拒绝和已结算的重放不占票据。
static receipt_t publish(const char *text, cubee_ota_kind_t kind, bool tracked)
{
    receipt_t r = {.session = session_id()};
    if (tracked) {
        if (!++g_ticket) ++g_ticket;
        r.ticket = g_ticket;
    }
    if (!r.session || !text || !g_config.publish(g_config.ctx, r.session, kind, text, r.ticket))
        return (receipt_t){0};
    return r;
}

// 重连、启动恢复和终态确认共用同一个真实快照。
static receipt_t publish_version(void)
{
    char *text = cubee_version_report(&g_version, utc_seconds());
    receipt_t r = publish(text, CUBEE_OTA_VERSION, true);
    cJSON_free(text);
    return r;
}

/** @brief 保存整个上下文；失败后禁止继续激活，保留旧镜像和诊断现场。只在 OTA 任务执行。 */
static bool save_record(void)
{
    // 同一次启动的写入故障不可通过后续失败上报覆盖，留待重启按最后的快照恢复。
    if (g_storage_failed) return false;
    if (nvs_set_blob(g_ota_nvs, "execution", g_ota, sizeof(*g_ota)) != ESP_OK || nvs_commit(g_ota_nvs) != ESP_OK) {
        g_storage_failed = true;
        ESP_LOGE(TAG, "OTA context commit failed; activation disabled"); return false;
    }
    return true;
}

/** @brief 验证镜像并读取其完整长度，仅接受 ESP-IDF 标准 app 产物。 */
static uint32_t image_length(const esp_partition_t *partition)
{
    if (partition == NULL) return 0;
    esp_image_metadata_t metadata = {0};
    esp_partition_pos_t position = {.offset = partition->address, .size = partition->size};
    return esp_image_verify(ESP_IMAGE_VERIFY, &position, &metadata) == ESP_OK ? metadata.image_len : 0;
}

/** @brief 获取同步 UTC 字符串，时间不可用时不生成业务事件。 */
static bool report_time(char output[21])
{
    if (!time_ready()) return false;
    time_t now = (time_t)utc_seconds(); struct tm utc;
    return gmtime_r(&now, &utc) != NULL && strftime(output, 21, "%Y-%m-%dT%H:%M:%SZ", &utc) != 0;
}

/** @brief 将任务身份、阶段和错误生成稳定信封；原始 64 位整数不经浮点序列化。只在 OTA 任务执行。 */
static bool queue_report(const char *status, uint32_t progress, const char *error, const char *message)
{
    if (g_ota->event_count == OTA_OUTBOX_SIZE || g_ota->event_seq == UINT32_MAX || progress < g_ota->progress) return false;
    char reported_at[21]; if (!report_time(reported_at)) return false;
    unsigned char device_digest[32];
    const char *device_id = g_config.device_id;
    if (hash_sha256((const unsigned char *)device_id, strlen(device_id), device_digest) != 0) return false;
    char report_id[100];
    snprintf(report_id, sizeof(report_id), "ota-%02x%02x%02x%02x-%" PRId64 "-%u-%u", device_digest[0], device_digest[1], device_digest[2], device_digest[3],
             g_ota->device_task_id, (unsigned)g_ota->attempt, (unsigned)(g_ota->event_seq + 1));
    cJSON *root = cJSON_CreateObject();
    cJSON *params = cJSON_AddObjectToObject(root, "params");
    cJSON *modules = cJSON_AddArrayToObject(params, "modules");
    cJSON *module = cJSON_CreateObject();
    bool valid = root && params && modules && module;
    if (valid && !cJSON_AddItemToArray(modules, module)) { cJSON_Delete(module); valid = false; }
    if (valid) valid =
        cJSON_AddStringToObject(root, "eventId", "otaProgress") && cJSON_AddStringToObject(root, "messageId", report_id) &&
        cJSON_AddStringToObject(root, "eventType", error ? "error" : "info") &&
        cJSON_AddNumberToObject(root, "timestamp", (double)utc_ms()) &&
        cJSON_AddNumberToObject(params, "schemaVersion", 1) && cJSON_AddStringToObject(params, "reportId", report_id) &&
        cJSON_AddNumberToObject(params, "eventSeq", g_ota->event_seq + 1) && cJSON_AddStringToObject(params, "reqId", g_ota->req_id) &&
        cJSON_AddStringToObject(params, "productKey", g_config.product_key) && cJSON_AddStringToObject(params, "deviceId", device_id) &&
        cubee_ota_json_add_integer(params, "taskId", g_ota->task_id) && cubee_ota_json_add_integer(params, "deviceTaskId", g_ota->device_task_id) &&
        cJSON_AddNumberToObject(params, "attempt", g_ota->attempt) && cJSON_AddStringToObject(params, "reportedAt", reported_at) &&
        cJSON_AddStringToObject(module, "moduleCode", "MAIN") && cJSON_AddStringToObject(module, "artifactType", "FIRMWARE") &&
        cubee_ota_json_add_integer(module, "packageId", g_ota->package_id) && cJSON_AddStringToObject(module, "status", status) &&
        cJSON_AddNumberToObject(module, "progress", progress) && cJSON_AddStringToObject(module, "installedVersion", g_version.version) &&
        (error ? cJSON_AddStringToObject(module, "errorCode", error) : cJSON_AddNullToObject(module, "errorCode")) &&
        (message ? cJSON_AddStringToObject(module, "errorMessage", message) : cJSON_AddNullToObject(module, "errorMessage"));
    char *serialized = valid ? cJSON_PrintUnformatted(root) : NULL;
    valid = serialized && strlen(serialized) < OTA_EVENT_BYTES;
    if (valid) {
        memcpy(g_ota->events[g_ota->event_count], serialized, strlen(serialized) + 1);
        ++g_ota->event_count; ++g_ota->event_seq; g_ota->progress = progress;
        if (strcmp(status, "SUCCESS") == 0 || strcmp(status, "FAILED") == 0 || strcmp(status, "ROLLED_BACK") == 0 || strcmp(status, "ROLLBACK_FAILED") == 0)
            memcpy(g_ota->terminal_event, serialized, strlen(serialized) + 1);
        valid = save_record();
    }
    if (module && !modules) cJSON_Delete(module);
    cJSON_free(serialized); cJSON_Delete(root); return valid;
}

/** @brief 等待指定发布的 Broker PUBACK，断线或超时返回 false，不把 PUBACK 当成业务提交。 */
static bool wait_published(receipt_t expected, int64_t until_ms)
{
    if (!expected.ticket) return false;
    while (now_ms() < until_ms && session_id() == expected.session) {
        receipt_t r;
        if (xQueueReceive(g_publish_acks, &r, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (r.session == expected.session && r.ticket == expected.ticket &&
                session_id() == expected.session) return true;
        } else if (g_reserved && !g_storage_failed && !g_final_ack_until) {
            // 网络慢时也要答复并发投递。新 reqId 的接单必须等待自己的确认。
            process_waiting_requests();
            if (g_storage_failed || (g_ota->phase == OTA_QUEUED && g_acceptance.ticket != expected.ticket))
                return false;
        }
    }
    return false;
}

/** @brief 串行重发完整待发信封，Broker 确认后才从持久化队列删除，掉电重发保留内容和身份。 */
static bool drain_reports(int64_t until_ms)
{
    // 单写者可以直接借用队首，publish 返回前已复制。确认后才移动后续事件。
    while (g_ota && g_ota->event_count) {
        if (g_storage_failed || now_ms() >= until_ms ||
            !wait_published(publish(g_ota->events[0], CUBEE_OTA_EVENT, true), until_ms)) return false;
        --g_ota->event_count;
        memmove(g_ota->events[0], g_ota->events[1], g_ota->event_count * OTA_EVENT_BYTES);
        // 本次安装的中间进度只在 RAM 出队。下一阶段会先持久化再发布，
        // 期间掉电最多重放刚确认的同一信封，原 reportId、序号与内容不变。
        // 切换启动槽、恢复补报或终态必须独立确认落盘，旧版启动时也能直接读取。
        bool intermediate = g_reserved && !g_ota->event_count &&
            (g_ota->phase == OTA_DOWNLOADING || g_ota->phase == OTA_VERIFYING || g_ota->phase == OTA_INSTALLING);
        if (!intermediate && !save_record()) return false;
    }
    return !g_storage_failed;
}

/** @brief 保存阶段后按预算发送，进度只能递增；发送失败由任务错误路径保留并补报。 */
static bool enter_phase(ota_phase_t phase, const char *status, uint32_t progress, int64_t until_ms)
{
    g_ota->phase = phase;
    bool saved = queue_report(status, progress, NULL, NULL);
    return saved && drain_reports(until_ms);
}

/** @brief 标记失败并持久化报告；不发送失败 ACK，避免提前结束平台的回滚状态。 */
static void fail_execution(const char *code, const char *message)
{
    g_ota->phase = OTA_TERMINAL;
    bool saved = queue_report("FAILED", g_ota->progress, code, message);
    if (!saved) g_storage_failed = true;
    g_version_pending = true; g_ota_busy = !saved;
    if (saved && g_reserved) {
        g_config.release(g_config.ctx);
        g_reserved = false;
    }
}

/** @brief 判断任务预算与 UTC 截止，重试不能延长平台授权时间。 */
static bool time_allowed(const cubee_ota_plan_t *plan, int64_t until_ms)
{
    return !g_storage_failed && now_ms() < until_ms &&
        (plan->deadline == 0 || utc_seconds() < plan->deadline);
}

/** @brief 下载到非活动槽位并流式计算完整包摘要；失败取消写入，任何重定向都不自动跟随。 */
static bool download_image(const cubee_ota_plan_t *plan, const esp_partition_t *target, int64_t until_ms,
                           const char **error, const char **message)
{
    *error = "DOWNLOAD_FAILED"; *message = "固件下载失败";
    unsigned char *buffer = malloc(4096); if (buffer == NULL) { *message = "OTA 下载内存不足"; return false; }
    esp_http_client_config_t config = {.url = plan->download_url, .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 5000, .disable_auto_redirect = true, .buffer_size = 4096};
    esp_http_client_handle_t http = esp_http_client_init(&config);
    esp_ota_handle_t handle = 0; bool opened = false, writing = false, valid = false;
    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT; size_t digest_len = 0;
    if (http == NULL || esp_http_client_open(http, 0) != ESP_OK) goto cleanup;
    opened = true;
    int64_t content_size = esp_http_client_fetch_headers(http);
    int status = esp_http_client_get_status_code(http);
    if (status != 200) {
        if (status == 401 || status == 403) { *error = "DOWNLOAD_URL_EXPIRED"; *message = "下载凭证无效或已过期"; }
        goto cleanup;
    }
    if (content_size >= 0 && content_size != plan->file_size) { *error = "SIZE_MISMATCH"; *message = "HTTP 文件大小与清单不一致"; goto cleanup; }
    if (!time_allowed(plan, until_ms)) { *error = "DOWNLOAD_TIMEOUT"; *message = "OTA 下载预算已耗尽"; goto cleanup; }
    if (esp_ota_begin(target, plan->file_size, &handle) != ESP_OK) { *error = "INSTALL_FAILED"; *message = "目标槽位擦除失败"; goto cleanup; }
    writing = true;
    if (psa_hash_setup(&sha, PSA_ALG_SHA_256) != 0) goto cleanup;
    uint32_t received = 0, reported_progress = 0;
    while (time_allowed(plan, until_ms)) {
        process_waiting_requests();
        if (g_storage_failed) goto cleanup;
        int64_t remaining = until_ms - now_ms();
        if (remaining <= 0 || esp_http_client_set_timeout_ms(http, (int)(remaining < 5000 ? remaining : 5000)) != ESP_OK) goto cleanup;
        int bytes = esp_http_client_read(http, (char *)buffer, 4096);
        if (bytes < 0) goto cleanup;
        if (bytes == 0) {
            if (!esp_http_client_is_complete_data_received(http)) goto cleanup;
            break;
        }
        if ((uint32_t)bytes > plan->file_size - received) { *error = "SIZE_MISMATCH"; *message = "下载字节数超出签名清单"; goto cleanup; }
        if (esp_ota_write(handle, buffer, (size_t)bytes) != ESP_OK) { *error = "INSTALL_FAILED"; *message = "非活动槽位写入失败"; goto cleanup; }
        if (psa_hash_update(&sha, buffer, (size_t)bytes) != 0) goto cleanup;
        received += (uint32_t)bytes;
        uint32_t progress = (uint32_t)((uint64_t)received * 60 / plan->file_size);
        if (progress >= reported_progress + 20) {
            if (!enter_phase(OTA_DOWNLOADING, "DOWNLOADING", progress, until_ms)) goto cleanup;
            reported_progress = progress;
        }
    }
    if (!time_allowed(plan, until_ms)) { *error = "DOWNLOAD_TIMEOUT"; *message = "OTA 下载超过执行预算或截止时间"; goto cleanup; }
    if (received != plan->file_size) { *error = "SIZE_MISMATCH"; *message = "下载未得到完整固件"; goto cleanup; }
    if (!enter_phase(OTA_VERIFYING, "VERIFYING", 70, until_ms)) goto cleanup;
    unsigned char digest[32]; char actual_sha[65];
    if (psa_hash_finish(&sha, digest, sizeof(digest), &digest_len) != 0) goto cleanup;
    for (size_t i = 0; i < 32; ++i) snprintf(actual_sha + i * 2, 3, "%02x", digest[i]);
    if (strcmp(actual_sha, plan->sha256) != 0) { *error = "SHA256_MISMATCH"; *message = "固件完整包 SHA-256 校验失败"; goto cleanup; }
    esp_err_t end_result = esp_ota_end(handle); writing = false;
    if (end_result != ESP_OK) { *error = "INSTALL_FAILED"; *message = "ESP-IDF 镜像验证失败"; goto cleanup; }
    esp_app_desc_t description;
    if (esp_ota_get_partition_description(target, &description) != ESP_OK || !memchr(description.version, 0, sizeof(description.version)) || strcmp(description.version, plan->target_version) != 0 ||
        image_length(target) != plan->file_size) { *error = "IMAGE_METADATA_MISMATCH"; *message = "实际镜像版本或长度与签名清单不一致"; goto cleanup; }
#ifdef CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK
    if (!esp_efuse_check_secure_version(description.secure_version)) { *error = "ANTI_ROLLBACK_REJECTED"; *message = "目标安全版本低于 eFuse 限制"; goto cleanup; }
#endif
    valid = true;
cleanup:
    if (writing) esp_ota_abort(handle);
    if (opened) esp_http_client_close(http);
    if (http) esp_http_client_cleanup(http);
    psa_hash_abort(&sha); free(buffer); return valid;
}

/** @brief 消费已保存任务；ACK 和阶段先获得 Broker 发布确认，再下载、设置启动槽位及重启。 */
static void execute_install(void)
{
    cubee_ota_plan_t *plan = calloc(1, sizeof(*plan));
    if (!plan) { fail_execution("OUT_OF_MEMORY", "OTA worker 内存不足"); return; }
    // 任务记录只有这个工作任务能修改，下载期间不额外复制 8 KiB 的报文。
    const char *command = g_ota->command;
    const char *ack = g_ota->accepted_ack;
    const char *error, *message;
    if (!cubee_ota_verify_command(command, strlen(command), &g_config,
                                       g_version.version, g_version.sha256, utc_seconds(), plan, &error, &message)) {
        fail_execution(error, message); goto cleanup;
    }
    int64_t remaining_seconds = g_ota->expires_at - utc_seconds();
    if (remaining_seconds <= 0) { fail_execution("EXECUTION_TIMEOUT", "任务接受后的执行预算已耗尽"); goto cleanup; }
    if (remaining_seconds > plan->timeout_seconds) remaining_seconds = plan->timeout_seconds;
    int64_t until_ms = now_ms() + remaining_seconds * 1000;
    if (plan->deadline != 0) {
        int64_t deadline_ms = now_ms() + (plan->deadline - utc_seconds()) * 1000;
        if (deadline_ms < until_ms) until_ms = deadline_ms;
    }
    // 已保存接单不能因发件箱满被丢弃。未确认前不擦写，断线后按原字节补发。
    while (time_allowed(plan, until_ms)) {
        if (!g_acceptance.ticket || g_acceptance.session != session_id())
            g_acceptance = publish(ack, CUBEE_OTA_ACK, true);
        receipt_t expected = g_acceptance;
        if (wait_published(expected, until_ms)) break;
        if (g_acceptance.ticket != expected.ticket) continue;
        g_acceptance = (receipt_t){0};
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!g_acceptance.ticket || !time_allowed(plan, until_ms)) {
        fail_execution("ACK_DELIVERY_FAILED", "接单尚未确认，禁止安装"); goto cleanup;
    }
    // 等待确认期间可能换绑请求并刷新 URL，仍须重新验证完整合同。
    if (strcmp(plan->req_id, g_ota->req_id) &&
        !cubee_ota_verify_command(command, strlen(command), &g_config, g_version.version, g_version.sha256,
                                  utc_seconds(), plan, &error, &message)) {
        fail_execution(error, message); goto cleanup;
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL || target == esp_ota_get_running_partition() || strcmp(g_ota->target_slot, target->label) || plan->file_size > target->size) { fail_execution("INSUFFICIENT_SPACE", "没有足够的非活动升级槽位"); goto cleanup; }
    error = "PROGRESS_DELIVERY_FAILED"; message = "下载阶段未能持久化或送达 Broker";
    if (!enter_phase(OTA_DOWNLOADING, "DOWNLOADING", 0, until_ms) || !download_image(plan, target, until_ms, &error, &message)) {
        if (!g_storage_failed) fail_execution(error, message);
        goto cleanup;
    }
    if (!time_allowed(plan, until_ms) || !enter_phase(OTA_INSTALLING, "INSTALLING", 80, until_ms) ||
        !enter_phase(OTA_REBOOTING, "REBOOTING", 90, until_ms) || !time_allowed(plan, until_ms)) {
        fail_execution("INSTALL_TIMEOUT", "激活前执行预算已耗尽或进度无法送达"); goto cleanup;
    }
    // 先关闭入口，再答复已经成功交接的所有请求，避免检查空队列与重启之间漏单。
    // 此后 submit 立即返回 false，产品按专项路由的约定回复 BUSY。
    if (xSemaphoreTake(g_submit_gate, pdMS_TO_TICKS(200)) != pdTRUE) {
        fail_execution("INSTALL_FAILED", "无法关闭升级接单入口"); goto cleanup;
    }
    g_final_ack_until = now_ms() + 5000;
    if (g_final_ack_until > until_ms) g_final_ack_until = until_ms;
    process_waiting_requests();
    g_final_ack_until = 0;
    if (!time_allowed(plan, until_ms) || esp_ota_set_boot_partition(target) != ESP_OK) {
        xSemaphoreGive(g_submit_gate);
        if (!g_storage_failed) fail_execution("INSTALL_FAILED", "无法激活已验证的目标槽位");
        goto cleanup;
    }
    ESP_LOGI(TAG, "OTA verified; rebooting into %s", target->label);
    free(plan);
    esp_restart();
    xSemaphoreGive(g_submit_gate);
    return;
cleanup:
    free(plan);
}

static void receive_command(const char *command, size_t length);

// 在升级任务的安全边界处理最多一轮队列。相同合同复用接单结果，
// 冲突任务在切换分区之前明确拒绝，不启动第二个下载或扩大原执行预算。
static void process_waiting_requests(void)
{
    request_t *r;
    for (unsigned i = 0; i < REQUEST_LIMIT && xQueueReceive(g_requests, &r, 0) == pdTRUE; ++i) {
        receive_command(r->data, r->length);
        free(r);
    }
}

// 仅在没有安装或进度等待时调用，此时发布队列里只可能有版本确认及失效票据。
// 先检查迟到确认，再按 5 秒预算重发，避免把已到达的确认误判成超时。
static bool snapshot_confirmed(void)
{
    receipt_t ack;
    while (g_snapshot.ticket && xQueueReceive(g_publish_acks, &ack, 0) == pdTRUE) {
        if (ack.ticket == g_snapshot.ticket && ack.session == g_snapshot.session &&
            session_id() == ack.session) return true;
    }
    return false;
}

// 版本确认与升级命令共用工作任务，检查票据时始终零等待。
// 上次真实升级尚未结算时，admit 仍会保留原任务的进度和关键版本屏障。
static void service_version(void)
{
    uint64_t session = session_id();
    if (!session) return;
    if (g_snapshot.session != session) g_snapshot_retry = 0;
    if (snapshot_confirmed()) g_version_pending = false;
    else if (now_ms() >= g_snapshot_retry) {
        g_snapshot = publish_version();
        if (!g_snapshot.session) g_snapshot.session = session;
        g_snapshot_retry = now_ms() + 5000;
        if (snapshot_confirmed()) g_version_pending = false;
    }
}

// 仅在没有调用者借用记录字段时释放。未结算任务或尚有进度待发必须保留完整记录，
// 避免断线重试重复分配。已完成任务的命令和下载链接不随重连常驻。
static void release_settled_record(void)
{
    if (!g_ota || g_storage_failed || g_ota->phase != OTA_TERMINAL || g_ota->event_count) return;
    memcpy(g_last_terminal, g_ota->terminal_event, strlen(g_ota->terminal_event) + 1);
    free(g_ota);
    g_ota = NULL;
}

// 仅从工作任务调用。首次同步、重连、终态重投均先清空持久化进度再报告版本。
static void service_reports(void)
{
    if (!drain_reports(now_ms() + 5000)) return;
    release_settled_record();
    if (g_replay_terminal) {
        if (!wait_published(publish(g_last_terminal, CUBEE_OTA_EVENT, true), now_ms() + 5000)) return;
        g_replay_terminal = false;
        g_snapshot = (receipt_t){0};
    }
    if (g_version_pending) service_version();
}

// 最多两份原文。阻塞等队列会在收到命令时立即唤醒，不给普通控制引入轮询延时。
static void ota_worker(void *arg)
{
    (void)arg;
    while (true) {
        uint64_t session = session_id();
        if (!g_ota_ready || g_storage_failed || !session || !time_ready()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (session != g_report_session) {
            g_report_session = session;
            g_replay_terminal = g_last_terminal[0] != 0;
            g_version_pending = true;
        }
        if ((g_ota && g_ota->event_count) || g_replay_terminal || g_version_pending) service_reports();
        if (g_storage_failed || session != session_id()) continue;
        request_t *r;
        if (xQueueReceive(g_requests, &r, pdMS_TO_TICKS(200)) == pdTRUE) {
            receive_command(r->data, r->length);
            free(r);
        }
        if (!g_storage_failed && g_ota && g_ota->phase == OTA_QUEUED) {
            process_waiting_requests();
            if (!g_storage_failed) execute_install();
        }
    }
}

/** @brief 在同步 UTC 后生成恢复终态；恢复判断已在本地自检完成，报告序号继续旧任务。 */
static bool complete_recovery(const char *status, const char *error, const char *message)
{
    ota_phase_t previous_phase = g_ota->phase;
    bool saved = strcmp(status, "ROLLED_BACK") != 0 || queue_report("ROLLBACKING", g_ota->progress, error, message);
    if (saved) {
        g_ota->phase = OTA_TERMINAL;
        saved = queue_report(status, strcmp(status, "SUCCESS") == 0 ? 100 : g_ota->progress, error, message);
    }
    if (!saved) g_ota->phase = previous_phase;
    g_version_pending = true; g_ota_busy = !saved; return saved;
}

static char g_recovery_status[24];
static const char *g_recovery_error;
static const char *g_recovery_message;

/** @brief 恢复报告生成前等待真实 UTC；本地镜像健康确认不依赖云端可达性。 */
static void recovery_worker(void *arg)
{
    (void)arg;
    // 先补发已有阶段再生成恢复事件，反复掉电也不会把持久化发件箱堆满或抢先发送版本。
    while (true) {
        if (g_ota_ready && !g_storage_failed && time_ready() && session_id() &&
            drain_reports(now_ms() + 5000) && complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ota_worker(NULL);
}

/** @brief 验证持久化记录的边界与 NUL 终止，格式未知或损坏时禁止升级而不擦除恢复现场。 */
static bool valid_record(void)
{
    if (g_ota->used != 1 || g_ota->event_count > OTA_OUTBOX_SIZE ||
        (g_ota->phase == OTA_TERMINAL && !g_ota->terminal_event[0])) return false;
    for (uint32_t i = 0; i < g_ota->event_count; ++i)
        if (!memchr(g_ota->events[i], '\0', OTA_EVENT_BYTES)) return false;
    return g_ota->format == OTA_RECORD_FORMAT && (uint32_t)g_ota->phase <= OTA_TERMINAL &&
        memchr(g_ota->command, '\0', sizeof(g_ota->command)) && memchr(g_ota->req_id, '\0', sizeof(g_ota->req_id)) &&
        memchr(g_ota->source_version, '\0', sizeof(g_ota->source_version)) && memchr(g_ota->target_version, '\0', sizeof(g_ota->target_version)) &&
        memchr(g_ota->source_sha, '\0', sizeof(g_ota->source_sha)) && memchr(g_ota->target_sha, '\0', sizeof(g_ota->target_sha)) &&
        memchr(g_ota->source_slot, '\0', sizeof(g_ota->source_slot)) && memchr(g_ota->target_slot, '\0', sizeof(g_ota->target_slot)) &&
        memchr(g_ota->accepted_ack, '\0', sizeof(g_ota->accepted_ack)) && memchr(g_ota->terminal_event, '\0', sizeof(g_ota->terminal_event));
}

// 只在首次启动允许缺少记录。已缓存的任务在运行中丢失或损坏时，不能当作首次接单。
// 内存不足不覆盖旧记录，调用方可以在资源恢复后重试。
static bool load_record(bool boot)
{
    size_t bytes = 0;
    if (boot) {
        esp_err_t result = nvs_get_blob(g_ota_nvs, "execution", NULL, &bytes);
        if (result == ESP_ERR_NVS_NOT_FOUND) return true;
        if (result != ESP_OK || bytes != sizeof(*g_ota)) goto corrupt;
    }
    g_ota = malloc(sizeof(*g_ota));
    if (!g_ota) return false;
    bytes = sizeof(*g_ota);
    if (nvs_get_blob(g_ota_nvs, "execution", g_ota, &bytes) != ESP_OK ||
        bytes != sizeof(*g_ota) || !valid_record()) goto corrupt;
    if (!boot && (g_ota->phase != OTA_TERMINAL || g_ota->event_count ||
                  strcmp(g_ota->terminal_event, g_last_terminal))) goto corrupt;
    return true;
corrupt:
    free(g_ota);
    g_ota = NULL;
    g_storage_failed = true;
    ESP_LOGE(TAG, "OTA context invalid; preserve storage for maintenance");
    return false;
}

/** @brief 初始化实际镜像信息并恢复跨重启任务，健康检查失败时由 ESP-IDF 回退旧槽位。 */
static bool restore(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    g_last_terminal[0] = 0;
    if (!running || !load_record(true)) return false;
    void (*worker)(void *) = ota_worker;
    if (g_ota && g_ota->phase != OTA_TERMINAL) {
        g_ota_busy = true; g_version_pending = true;
        // 本地镜像安全与平台补报分开处理。未校时、掉线时原记录保持不变，
        // 但确认可用的镜像允许恢复配网，不能要求用户先联网才能修复联网。
        bool source_running = strcmp(g_version.slot, g_ota->source_slot) == 0 &&
            strcmp(g_version.version, g_ota->source_version) == 0 &&
            strcmp(g_version.sha256, g_ota->source_sha) == 0;
        bool target_running = strcmp(g_version.slot, g_ota->target_slot) == 0;
        bool target_healthy = target_running && strcmp(g_version.version, g_ota->target_version) == 0 && strcmp(g_version.sha256, g_ota->target_sha) == 0 && g_config.self_test(g_config.ctx);
        esp_ota_img_states_t image_state;
        if (target_running && !target_healthy) {
            ESP_LOGE(TAG, "target boot self-check failed; requesting rollback");
            esp_err_t rollback = esp_ota_mark_app_invalid_rollback_and_reboot();
            (void)rollback;
            snprintf(g_recovery_status, sizeof(g_recovery_status), "ROLLBACK_FAILED");
            g_recovery_error = "ROLLBACK_FAILED"; g_recovery_message = "新镜像自检失败且无法启动旧槽位";
        } else if (target_healthy && esp_ota_get_state_partition(running, &image_state) == ESP_OK &&
                   (image_state == ESP_OTA_IMG_VALID || (image_state == ESP_OTA_IMG_PENDING_VERIFY && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK))) {
            g_ota_busy = false;
            snprintf(g_recovery_status, sizeof(g_recovery_status), "SUCCESS"); snprintf(g_version.boot_reason, sizeof(g_version.boot_reason), "OTA_REBOOT");
        } else {
            const esp_partition_t *target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, g_ota->target_slot);
            bool rolled_back = g_ota->phase == OTA_REBOOTING && target && esp_ota_get_state_partition(target, &image_state) == ESP_OK &&
                (image_state == ESP_OTA_IMG_ABORTED || image_state == ESP_OTA_IMG_INVALID) &&
                source_running;
            if (source_running) g_ota_busy = false;
            snprintf(g_recovery_status, sizeof(g_recovery_status), "%s", rolled_back ? "ROLLED_BACK" : "FAILED");
            g_recovery_error = rolled_back ? "BOOT_VERIFY_FAILED" : "INTERRUPTED";
            g_recovery_message = rolled_back ? "新版本未通过启动确认，实际运行旧槽位" : "任务被断电或重启中断，保留实际运行版本";
            if (rolled_back) snprintf(g_version.boot_reason, sizeof(g_version.boot_reason), "OTA_ROLLBACK");
        }
        worker = recovery_worker;
    } else {
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
            if (!g_config.self_test(g_config.ctx)) {
                (void)esp_ota_mark_app_invalid_rollback_and_reboot();
                return false;
            }
            if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return false;
        }
        g_version_pending = g_ota != NULL;
        release_settled_record();
    }
    if (xTaskCreate(worker, "cubee_ota", 12288, NULL, 4, NULL) != pdPASS) return false;
    return true;
}

// 引用的产品配置在整个启动周期有效。只在所有资源就绪后开放收包。
bool cubee_ota_init(const cubee_ota_config_t *cfg)
{
    if (g_ota_ready || g_storage_failed || !cfg || !cfg->device_id || !*cfg->device_id || strlen(cfg->device_id) > 128 ||
        !cfg->product_key || !*cfg->product_key || strlen(cfg->product_key) > 64 ||
        !cfg->public_key_pem || !*cfg->public_key_pem || !cfg->slot_limit ||
        !cfg->session || !cfg->utc_ms || !cfg->publish || !cfg->acquire || !cfg->release || !cfg->self_test)
        return false;
    g_config = *cfg;
    if (!cubee_version_init(&g_version, cfg->hardware_model, cfg->chip_model, true) ||
        nvs_flash_init_partition("ota_state") != ESP_OK ||
        nvs_open_from_partition("ota_state", "ota", NVS_READWRITE, &g_ota_nvs) != ESP_OK) return false;
    g_publish_acks = xQueueCreate(8, sizeof(receipt_t));
    g_requests = xQueueCreate(REQUEST_LIMIT, sizeof(request_t *));
    g_submit_gate = xSemaphoreCreateMutex();
    g_snapshot = (receipt_t){0};
    g_snapshot_retry = 0;
    g_report_session = 0;
    if (!g_publish_acks || !g_requests || !g_submit_gate || !restore()) {
        free(g_ota);
        g_ota = NULL;
        if (g_submit_gate) vSemaphoreDelete(g_submit_gate);
        if (g_publish_acks) vQueueDelete(g_publish_acks);
        if (g_requests) vQueueDelete(g_requests);
        nvs_close(g_ota_nvs);
        return false;
    }
    g_ota_ready = true;
    return true;
}

/** @brief 删除可刷新投递字段后比较任务合同，新的 reqId 或下载 URL 不得改变安装计划。 */
static bool same_execution(const char *left, const char *right)
{
    cJSON *a = cubee_ota_json_parse(left, strlen(left)), *b = cubee_ota_json_parse(right, strlen(right));
    cJSON *roots[] = {a, b};
    for (size_t i = 0; i < 2; ++i) {
        cJSON_DeleteItemFromObjectCaseSensitive(roots[i], "reqId"); cJSON_DeleteItemFromObjectCaseSensitive(roots[i], "ts");
        cJSON *payload = cJSON_GetObjectItemCaseSensitive(roots[i], "payload");
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "reqId");
        cJSON *module = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(payload, "modules"), 0);
        cJSON_DeleteItemFromObjectCaseSensitive(module, "downloadUrl");
    }
    bool equal = a && b && cJSON_Compare(a, b, true); cJSON_Delete(a); cJSON_Delete(b); return equal;
}

// 普通拒绝或重复接单由原有 outbox 负责。即将切换启动槽时已无下个报告阶段，
// 在工作任务内限时等最后回执，避免刚入队就重启。断线时不伪造送达。
static void publish_reply(const char *text)
{
    receipt_t reply = publish(text, CUBEE_OTA_ACK, g_final_ack_until != 0);
    if (!reply.session || (g_final_ack_until && !wait_published(reply, g_final_ack_until)))
        ESP_LOGE(TAG, "OTA reply delivery unavailable");
}

/** @brief 生成接受或拒绝回执；拒绝不改变已接收任务的阶段和恢复记录。 */
static void send_ack(const char *req_id, bool ok, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject(); if (root == NULL) return;
    cJSON_AddNumberToObject(root, "schemaVersion", 1); cJSON_AddStringToObject(root, "reqId", req_id);
    cJSON_AddBoolToObject(root, "ok", ok); cJSON_AddStringToObject(root, "code", code); cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "ts", (double)utc_seconds());
    cJSON_AddNumberToObject(root, "timestamp", (double)utc_ms());
    cJSON_AddNumberToObject(root, "seq", (double)now_ms());
    char *text = cJSON_PrintUnformatted(root);
    if (text) publish_reply(text);
    cJSON_free(text); cJSON_Delete(root);
}

/** @brief 使用 JSON 编码保存稳定接单回执，任意合法 reqId 不会造成引号注入。只在 OTA 任务执行。 */
static bool save_accepted_ack(const char *req_id)
{
    cJSON *ack = cJSON_CreateObject();
    bool valid = ack && cJSON_AddNumberToObject(ack, "schemaVersion", 1) && cJSON_AddStringToObject(ack, "reqId", req_id) &&
        cJSON_AddBoolToObject(ack, "ok", true) && cJSON_AddStringToObject(ack, "code", "ACCEPTED") &&
        cJSON_AddStringToObject(ack, "message", "OTA 任务已保存") && cJSON_AddNumberToObject(ack, "ts", (double)utc_seconds()) &&
        cJSON_AddNumberToObject(ack, "timestamp", (double)utc_ms()) &&
        cJSON_AddNumberToObject(ack, "seq", (double)now_ms());
    char *text = valid ? cJSON_PrintUnformatted(ack) : NULL;
    valid = text && strlen(text) < sizeof(g_ota->accepted_ack);
    if (valid) memcpy(g_ota->accepted_ack, text, strlen(text) + 1);
    cJSON_free(text); cJSON_Delete(ack); return valid;
}

/** @brief 预检、持久化并接单；同执行身份重投只更新投递绑定，绝不启动第二个刷写 worker。 */
static void admit(const char *command, size_t length, cJSON *root)
{
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(root, "reqId");
    char req_id[129] = "";
    if (cJSON_IsString(req) && strlen(req->valuestring) < sizeof(req_id)) snprintf(req_id, sizeof(req_id), "%s", req->valuestring);
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    const cJSON *inner_req = cJSON_GetObjectItemCaseSensitive(payload, "reqId");
    int64_t created_at;
    bool envelope_valid = req_id[0] && cJSON_IsString(inner_req) && strcmp(req_id, inner_req->valuestring) == 0 &&
        cubee_ota_json_integer(root, "ts", 1, INT64_MAX, &created_at);
    if (strlen(req_id) >= sizeof(g_ota->req_id)) { send_ack(req_id, false, "BAD_PAYLOAD", "请求标识超过持久记录容量"); return; }
    if (!envelope_valid) { send_ack(req_id, false, "BAD_PAYLOAD", "OTA 请求身份或创建时间非法"); return; }
    if (!g_ota_ready || g_storage_failed) { send_ack(req_id, false, "SAFETY_LIMIT", "OTA 存储或运行镜像尚未就绪"); return; }
    // 终态已补报才会释放原合同。出现故障时保留 NVS，不能将旧任务当作新任务。
    if (!g_ota && g_last_terminal[0] && !load_record(false)) {
        send_ack(req_id, false, "SAFETY_LIMIT", "无法读取上一升级记录");
        return;
    }
    bool unchanged = g_ota && !strcmp(command, g_ota->command);
    bool identical = unchanged || (g_ota && same_execution(command, g_ota->command));
    if (!identical && g_ota && g_ota_busy) {
        int64_t task, attempt;
        bool conflict = cubee_ota_json_integer(payload, "deviceTaskId", 1, INT64_MAX, &task) &&
            cubee_ota_json_integer(payload, "attempt", 1, INT32_MAX, &attempt) &&
            task == g_ota->device_task_id && attempt == g_ota->attempt;
        send_ack(req_id, false, conflict ? "BAD_PAYLOAD" : "BUSY",
                 conflict ? "同执行身份的安装计划发生冲突" : "已有 OTA 任务正在执行");
        return;
    }
    // 相同合同只重放或更新投递身份，不再分配一份安装计划。
    cubee_ota_plan_t *plan = identical ? NULL : malloc(sizeof(*plan));
    if (!identical && !plan) { send_ack(req_id, false, "SAFETY_LIMIT", "OTA 预检内存不足"); return; }
    const char *code, *message;
    // 已持久化的相同执行合同直接重放接受结果；截止时间已过也不能用失败 ACK 终结原任务。
    if (!identical && !cubee_ota_verify_parsed(root, &g_config, g_version.version, g_version.sha256,
                                       utc_seconds(), plan, &code, &message)) {
        send_ack(req_id, false, code, message); goto cleanup;
    }
    if (!identical && g_ota && (g_ota->event_count || g_version_pending)) {
        send_ack(req_id, false, "BUSY", "已有 OTA 任务或终态报告尚未安全完成"); goto cleanup;
    }
    if (!identical && g_ota && plan->device_task_id == g_ota->device_task_id && plan->attempt <= g_ota->attempt) {
        send_ack(req_id, false, "BAD_PAYLOAD", "旧尝试或同执行身份的安装计划发生冲突"); goto cleanup;
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!identical && (!target || target == esp_ota_get_running_partition() || plan->file_size > target->size || strcmp(plan->target_version, g_version.version) == 0)) {
        send_ack(req_id, false, "SAFETY_LIMIT", "目标槽位空间不足或目标版本与实际版本相同"); goto cleanup;
    }
    if (!identical) {
        // 首次升级在完成预检后才申请整条记录。不能占用产品窗口后再因分配失败泄漏互斥。
        ota_record_t *record = g_ota ? g_ota : malloc(sizeof(*record));
        if (!record) {
            send_ack(req_id, false, "SAFETY_LIMIT", "OTA 记录内存不足"); goto cleanup;
        }
        if (!g_config.acquire(g_config.ctx)) {
            if (!g_ota) free(record);
            send_ack(req_id, false, "BUSY", "设备正在配网、重启或执行控制"); goto cleanup;
        }
        g_ota = record;
        g_last_terminal[0] = 0;
        g_reserved = true;
        g_ota_busy = true;
        g_version_pending = false;
        g_snapshot = (receipt_t){0};
        memset(g_ota, 0, sizeof(*g_ota)); g_ota->format = OTA_RECORD_FORMAT; g_ota->used = true; g_ota->phase = OTA_QUEUED;
        g_ota->task_id = plan->task_id; g_ota->device_task_id = plan->device_task_id; g_ota->package_id = plan->package_id;
        g_ota->attempt = plan->attempt; g_ota->file_size = plan->file_size;
        g_ota->expires_at = utc_seconds() + plan->timeout_seconds;
        snprintf(g_ota->source_version, sizeof(g_ota->source_version), "%s", g_version.version); snprintf(g_ota->source_sha, sizeof(g_ota->source_sha), "%s", g_version.sha256);
        snprintf(g_ota->source_slot, sizeof(g_ota->source_slot), "%s", g_version.slot); snprintf(g_ota->target_slot, sizeof(g_ota->target_slot), "%s", target->label);
        snprintf(g_ota->target_version, sizeof(g_ota->target_version), "%s", plan->target_version); snprintf(g_ota->target_sha, sizeof(g_ota->target_sha), "%s", plan->sha256);
    }
    bool new_request = strcmp(g_ota->req_id, req_id) != 0;
    memcpy(g_ota->req_id, req_id, strlen(req_id) + 1);
    // 完全相同的重投直接重发稳定回执，不重复改写整个状态分区。
    if (!unchanged) {
        memset(g_ota->command, 0, sizeof(g_ota->command));
        memcpy(g_ota->command, command, length);
    }
    bool saved = unchanged || ((!new_request || save_accepted_ack(req_id)) && save_record());
    if (!saved) g_storage_failed = true;
    bool replay_terminal = identical && g_ota->phase == OTA_TERMINAL;
    const char *ack = g_ota->accepted_ack;
    if (saved) {
        if (replay_terminal) { g_replay_terminal = true; g_version_pending = true; }
        if (g_ota->phase == OTA_QUEUED && (new_request || !g_acceptance.ticket))
            g_acceptance = publish(ack, CUBEE_OTA_ACK, true);
        else publish_reply(ack);
    }
    else send_ack(req_id, false, "SAFETY_LIMIT", "OTA 持久化失败，禁止安装");
cleanup:
    free(plan);
}

// 顶层临时扩展不属于持久化合同。原始数字已变为 Raw，移除扩展不会舍入任务 ID。
// 内部命令总以 NUL 结尾，外部 submit 拷贝时补齐。非专项路由不得直接调用此入口。
static void receive_command(const char *command, size_t length)
{
    cJSON *root = cubee_ota_json_parse(command, length);
    if (!root) return;
    char *clean = NULL;
    cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (cJSON_GetObjectItemCaseSensitive(root, "extensions") ||
        cJSON_GetObjectItemCaseSensitive(payload, "extensions")) {
        cJSON_DeleteItemFromObjectCaseSensitive(root, "extensions");
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "extensions");
        clean = cJSON_PrintUnformatted(root);
        if (!clean || strlen(clean) > CUBEE_OTA_COMMAND_BYTES) {
            const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "reqId"));
            if (id && strlen(id) <= 128) send_ack(id, false, "SAFETY_LIMIT", "无法保存升级合同");
            cJSON_free(clean);
            cJSON_Delete(root);
            return;
        }
        command = clean;
        length = strlen(clean);
    }
    admit(command, length, root);
    release_settled_record();
    cJSON_free(clean);
    cJSON_Delete(root);
}

// 单一收包路径。队满不等工作任务，不运行解析、验签、NVS 或下载。
bool cubee_ota_submit(const char *wire, size_t length)
{
    if (!g_ota_ready || g_storage_failed || !wire || !length || length > CUBEE_OTA_COMMAND_BYTES ||
        memchr(wire, 0, length))
        return false;
    request_t *r = malloc(sizeof(*r) + length + 1);
    if (!r) return false;
    r->length = length;
    memcpy(r->data, wire, length);
    r->data[length] = 0;
    if (xSemaphoreTake(g_submit_gate, 0) == pdTRUE) {
        bool queued = xQueueSend(g_requests, &r, 0) == pdTRUE;
        xSemaphoreGive(g_submit_gate);
        if (queued) return true;
    }
    free(r);
    return false;
}

// 票据带连接代次，迟到通知不会授权新会话的安装。队满时由等待方按超时处理。
void cubee_ota_puback(uint64_t session, uint32_t ticket)
{
    if (!g_ota_ready || !ticket || !session || session != session_id()) return;
    receipt_t receipt = {session, ticket};
    (void)xQueueSend(g_publish_acks, &receipt, 0);
}

bool cubee_ota_busy(void) { return g_ota_busy || g_storage_failed; }
bool cubee_ota_version_report_ready(void) { return g_ota_ready && !g_version_pending && !cubee_ota_busy(); }
const cubee_version_t *cubee_ota_version(void) { return g_ota_ready ? &g_version : NULL; }
