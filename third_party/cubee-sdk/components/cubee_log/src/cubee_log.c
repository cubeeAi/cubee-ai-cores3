#include "log_internal.h"

#include <stdio.h>
#include <string.h>

static const char *const categories[] = {"system", "network", "sensor", "audio"};
static const char *const levels[] = {"INFO", "WARN", "ERROR"};

/** 仅允许可直接用于协议身份和模块名的短标识，禁止注入 JSON 控制字符。 */
bool cubee_log_identifier(const char *s, size_t max)
{
    if (!s || !*s) return false;
    for (size_t i = 0; s[i]; ++i) {
        char c = s[i];
        if (i >= max || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

static const cJSON *get(const cJSON *obj, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

bool cubee_log_parse(const cJSON *root, unsigned supported, cubee_log_config_t *config)
{
    const cJSON *payload = get(root, "payload"), *type = get(root, "type"), *id = get(payload, "identifier");
    const cJSON *v = get(payload, "value"), *enabled = get(v, "enabled"), *items = get(v, "categories");
    const cJSON *ts = get(root, "ts");
    if (!config || !cJSON_IsString(type) || strcmp(type->valuestring, "writeProperty") ||
        !cJSON_IsString(id) || strcmp(id->valuestring, "diagnosticLogging") ||
        !cJSON_IsObject(v) || cJSON_GetArraySize(v) != 2 || !cJSON_IsBool(enabled) ||
        !cJSON_IsNumber(ts) || !(ts->valuedouble > 0 && ts->valuedouble <= 4294967295.0) ||
        (int64_t)ts->valuedouble != ts->valuedouble || !cJSON_IsArray(items)) return false;
    unsigned mask = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, items) {
        if (!cJSON_IsString(item)) return false;
        unsigned i = 0;
        while (i < 4 && strcmp(item->valuestring, categories[i])) ++i;
        if (i == 4 || !(supported & (1u << i)) || (mask & (1u << i))) return false;
        mask |= 1u << i;
    }
    if (!mask) return false;
    *config = (cubee_log_config_t){cJSON_IsTrue(enabled), mask, (int64_t)ts->valuedouble};
    return true;
}

/** 事件回调只冻结待归档的范围，实际写入由低优先级任务完成。 */
void cubee_log_offline(cubee_log_t *log)
{
    log->offline = log->count;
}

/** 固定的队首不参加满队列淘汰，写 Flash 期间允许生产者继续向后追加。 */
const cubee_log_line_t *cubee_log_pin_offline(cubee_log_t *log)
{
    if (!log->offline || log->pinned) return NULL;
    log->pinned = 1;
    return &log->lines[0];
}

bool cubee_log_report(const cubee_log_t *log, cJSON *root, unsigned defaults)
{
    const cubee_log_config_t *cfg = &log->config;
    cJSON *v = cJSON_CreateObject();
    cJSON *items = v ? cJSON_AddArrayToObject(v, "categories") : NULL;
    unsigned mask = cfg->categories ? cfg->categories : defaults;
    if (!items || !cJSON_AddBoolToObject(v, "enabled", cfg->enabled)) goto fail;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(mask & (1u << i))) continue;
        cJSON *name = cJSON_CreateString(categories[i]);
        if (!name || !cJSON_AddItemToArray(items, name)) { cJSON_Delete(name); goto fail; }
    }
    if (cJSON_AddItemToObject(root, "diagnosticLogging", v)) return true;
fail:
    cJSON_Delete(v);
    return false;
}

/** 满队列先淘汰最旧的低级别记录，高优先级记录不能被新 INFO 挤出。 */
static void remove_lines(cubee_log_t *log, unsigned start, unsigned count)
{
    if (start < log->offline) log->offline -= count;
    log->count -= count;
    memmove(log->lines + start, log->lines + start + count, (log->count - start) * sizeof(log->lines[0]));
}

/** 按完整 UTF-8 字符输出，预留截断标记空间。原始控制字符不会跨行。 */
static bool message_json(char *out, size_t left, const char *text)
{
    while (*text && left >= 26) {
        unsigned char c = (unsigned char)*text;
        if (c < 32 || c == '\\' || c == '"') {
            int size = snprintf(out, left, "\\u%04x", (unsigned)c);
            out += size; left -= (size_t)size; ++text;
        } else {
            unsigned n = c < 128 ? 1 : c >= 194 && c < 224 ? 2 : c >= 224 && c < 240 ? 3 :
                         c >= 240 && c <= 244 ? 4 : 0;
            if (!n) return false;
            for (unsigned i = 1; i < n; ++i) if ((text[i] & 0xc0) != 0x80) return false;
            if ((c == 224 && (unsigned char)text[1] < 160) || (c == 237 && (unsigned char)text[1] >= 160) ||
                (c == 240 && (unsigned char)text[1] < 144) || (c == 244 && (unsigned char)text[1] >= 144)) return false;
            memcpy(out, text, n);
            out += n; left -= n; text += n;
        }
    }
    const char *end = *text ? "\",\"truncated\":true}" : "\"}";
    if (left <= strlen(end)) return false;
    strcpy(out, end);
    return true;
}

void cubee_log_write(cubee_log_t *log, int64_t now, int64_t utc_seconds, unsigned category, cubee_log_level_t level,
                     const char *tag, const char *message)
{
    if (!log->config.enabled || now < 0 || !(log->config.categories & category)) return;
    unsigned i = 0;
    while (i < 4 && category != (1u << i)) ++i;
    if (i == 4 || (unsigned)level > CUBEE_LOG_ERROR || !cubee_log_identifier(tag, 32) || !message || !*message) return;
    // 单次启动达到序号上限时避免从零重用去重键。
    if (log->seq == UINT32_MAX) { ++log->dropped; return; }
    ++log->seq;
    if (log->count == sizeof(log->lines) / sizeof(log->lines[0])) {
        unsigned victim = log->pinned;
        for (unsigned k = victim + 1; k < log->count; ++k)
            if (log->lines[k].level < log->lines[victim].level) victim = k;
        ++log->dropped;
        if (level < log->lines[victim].level) return;
        remove_lines(log, victim, 1);
    }
    char *dst = log->lines[log->count].json;
    int n = snprintf(dst, 513, "{\"seq\":%lu,\"uptimeMs\":%lld,\"level\":\"%s\",\"category\":\"%s\",\"tag\":\"%s\",\"msg\":\"",
                     (unsigned long)log->seq, (long long)now, levels[level], categories[i], tag);
    if (n < 0 || n >= 513 - CUBEE_LOG_NOTE || !message_json(dst + n, 513 - n - CUBEE_LOG_NOTE, message)) { ++log->dropped; return; }
    log->lines[log->count].utc_seconds = utc_seconds;
    log->lines[log->count].level = level;
    log->lines[log->count++].at = now;
}

/** 实时和补发共用包头。每包的启动身份取自该批记录。 */
size_t cubee_log_begin(const char *session, const char *boot, uint32_t dropped, char *out)
{
    if (!cubee_log_identifier(boot, 100) || !cubee_log_identifier(session, 128)) return 0;
    int n = snprintf(out, CUBEE_LOG_BYTES + 1,
                     "{\"schemaVersion\":1,\"sessionId\":\"%s\",\"bootId\":\"%s\",\"dropped\":%lu,\"lines\":[",
                     session, boot, (unsigned long)dropped);
    return n > 0 && n < CUBEE_LOG_BYTES ? (size_t)n : 0;
}

/** 两种来源共用发送预算，失败也占用本轮额度，避免弱网连续重试。 */
unsigned cubee_log_peek(cubee_log_t *log, const char *boot, int64_t now, char out[CUBEE_LOG_BYTES + 1])
{
    if (!log->config.enabled || !log->count || log->pinned || log->offline || now < log->next_send_ms) return 0;
    size_t size = cubee_log_begin(log->session, boot, log->dropped, out);
    if (!size) return 0;
    unsigned count = 0;
    while (count < log->count && count < 8) {
        const char *line = log->lines[count].json;
        size_t len = strlen(line);
        if (size + (count ? 1 : 0) + len + 2 > CUBEE_LOG_BYTES) break;
        if (count) out[size++] = ',';
        memcpy(out + size, line, len);
        size += len;
        ++count;
    }
    if (!count || (count == log->count && count < 8 && now - log->lines[0].at < 500)) return 0;
    strcpy(out + size, "]}");
    log->pinned = count;
    // 每发一包按实际字节计算下一次机会，持续不超过 4 KiB/s。
    log->next_send_ms = now + ((size + 2) * 1000 + 4095) / 4096;
    return count;
}

/** 失败时解除借用，队首继续参与后续重试或断网归档。 */
void cubee_log_finish(cubee_log_t *log, bool success)
{
    if (success && log->pinned) remove_lines(log, 0, log->pinned);
    log->pinned = 0;
}
