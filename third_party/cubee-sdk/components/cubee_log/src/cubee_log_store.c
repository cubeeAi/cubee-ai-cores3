// SPDX-License-Identifier: Apache-2.0
#include "cubee_log_store.h"
#include "log_internal.h"
#include "esp_crc.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

// 两个元数据扇区交替追加。其余扇区循环使用，始终保留一块供写入成功后再淘汰旧块。
// 所有写入均以 16 字节对齐，记录先写正文再写提交头。CRC 用于识别掉电半写。
enum { META_BYTES = 512, BOOT_BYTES = 112, BLOCK_START = 128 };
#define META_V1 0x434c4d01u
#define BLOCK_V1 0x434c4201u
#define LINE_V1 0x434c4c01u

typedef struct {
    uint32_t type, length, crc, number;
} marker_t;

_Static_assert(sizeof(marker_t) == 16, "invalid journal marker");
_Static_assert(sizeof(cubee_log_state_t) <= META_BYTES - sizeof(marker_t), "invalid metadata size");

/** 数据块号独立于物理下标，元数据只引用已完整写入的块。 */
static size_t block_at(const cubee_log_store_t *s, uint32_t id)
{
    return (2 + id % s->state.blocks) * s->partition->erase_size;
}

/** 记录长度包含对齐填充，长度和块号一起参与校验。 */
static uint32_t checksum(const marker_t *m, const void *body)
{
    uint32_t crc = esp_crc32_le(0, (const uint8_t *)&m->number, sizeof(m->number));
    return esp_crc32_le(crc, body, m->length);
}

/** 提交标志单独写入，失败时原状态仍指向上一个已提交版本。 */
static bool append(const esp_partition_t *p, size_t at, uint32_t type, uint32_t number,
                   const void *body, size_t bytes)
{
    marker_t m = {type, (uint32_t)bytes, 0, number};
    m.crc = checksum(&m, body);
    return esp_partition_write(p, at + sizeof(m), body, bytes) == ESP_OK &&
           esp_partition_write(p, at, &m, sizeof(m)) == ESP_OK;
}

/** 在另一个扇区保留有效版本，写到新扇区或需要跳过半写槽时才擦除。 */
static bool save(cubee_log_store_t *s, cubee_log_state_t *next)
{
    const esp_partition_t *p = s->partition;
    if (!p || s->state.revision == UINT32_MAX) return false;
    size_t at = (s->slot + META_BYTES) % (2 * p->erase_size);
    // 上次写入中途掉电时不再往残留字节上复写，直接切换到备用扇区。
    uint8_t page[META_BYTES];
    if (at % p->erase_size) {
        if (esp_partition_read(p, at, page, sizeof(page)) != ESP_OK) return false;
        for (size_t i = 0; i < sizeof(page); ++i) {
            if (page[i] != 0xff) {
                at = at < p->erase_size ? p->erase_size : 0;
                break;
            }
        }
    }
    if (!(at % p->erase_size) && esp_partition_erase_range(p, at, p->erase_size) != ESP_OK) return false;
    next->revision = s->state.revision + 1;
    memset(page, 0, sizeof(page));
    memcpy(page, next, sizeof(*next));
    if (!append(p, at, META_V1, next->revision, page, sizeof(page) - sizeof(marker_t))) return false;
    s->state = *next;
    s->slot = at;
    return true;
}

/** 恢复时只扫描两个元数据扇区，不把整个离线分区读入 RAM。 */
bool cubee_log_store_open(cubee_log_store_t *s, const char *device, size_t budget)
{
    memset(s, 0, sizeof(*s));
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "diag_log");
    if (!p || p->readonly || !cubee_log_identifier(device, 128) ||
        p->erase_size < 1024 || p->erase_size % META_BYTES) return false;
    uint32_t blocks = (uint32_t)((budget < p->size ? budget : p->size) / p->erase_size);
    if (blocks < 4) return false;
    s->slot = 2 * p->erase_size - META_BYTES;
    for (size_t at = 0; at < 2 * p->erase_size; at += META_BYTES) {
        marker_t m;
        uint8_t page[META_BYTES - sizeof(m)];
        if (esp_partition_read(p, at, &m, sizeof(m)) != ESP_OK) return false;
        if (m.type != META_V1 || m.length != sizeof(page) || m.number <= s->state.revision) continue;
        if (esp_partition_read(p, at + sizeof(m), page, sizeof(page)) != ESP_OK) return false;
        if (m.crc != checksum(&m, page)) continue;
        memcpy(&s->state, page, sizeof(s->state));
        s->slot = at;
    }
    cubee_log_state_t *v = &s->state;
    s->partition = p;
    if (!v->revision || v->blocks != blocks - 2 || strncmp(v->device, device, sizeof(v->device))) {
        // 更换身份或布局时先撤销旧块引用，禁止将旧设备内容改标上传。
        cubee_log_state_t empty = {.blocks = blocks - 2};
        strcpy(empty.device, device);
        if (v->revision) return save(s, &empty);
        *v = empty;
    }
    return memchr(v->command, 0, sizeof(v->command)) && memchr(v->session, 0, sizeof(v->session)) &&
           v->end >= v->first && v->end - v->first < v->blocks && v->enabled <= 1 &&
           !(v->categories & ~15u) && (!v->enabled || (v->categories && cubee_log_identifier(v->session, 128)));
}

/** 同一启动内的重连不调用本函数。新启动重新从 1 分配序号，旧块保留原 bootId。 */
void cubee_log_restore(const cubee_log_store_t *s, cubee_log_t *log)
{
    memset(log, 0, sizeof(*log));
    const cubee_log_state_t *v = &s->state;
    log->config = (cubee_log_config_t){v->enabled != 0, v->categories, v->issued};
    memcpy(log->session, v->session, sizeof(log->session));
    log->dropped = v->dropped;
}

/** 关闭也提交命令身份和原开启身份，旧命令迟到不能复活已停收的缓存。 */
cubee_log_result_t cubee_log_apply(cubee_log_store_t *s, const cubee_log_config_t *cfg, const char *req)
{
    const cubee_log_state_t *v = &s->state;
    if (!cfg || !cubee_log_identifier(req, 128) || !cfg->categories || (cfg->categories & ~15u) ||
        cfg->issued_sec <= 0 || cfg->issued_sec > UINT32_MAX) return CUBEE_LOG_INVALID;
    if (!strcmp(v->command, req) || (cfg->enabled && !strcmp(v->session, req))) {
        bool opening = !strcmp(v->session, req);
        return cfg->enabled == opening && cfg->categories == v->categories ?
               CUBEE_LOG_DUPLICATE : CUBEE_LOG_INVALID;
    }
    if (cfg->issued_sec < v->issued || (!cfg->enabled && v->enabled && cfg->categories != v->categories))
        return CUBEE_LOG_INVALID;
    cubee_log_state_t next = *v;
    next.enabled = cfg->enabled;
    next.categories = cfg->categories;
    next.issued = (uint32_t)cfg->issued_sec;
    strcpy(next.command, req);
    if (cfg->enabled) strcpy(next.session, req);
    next.first = next.end;
    next.dropped = 0;
    if (!save(s, &next)) return CUBEE_LOG_IO_ERROR;
    s->read_at = s->write_at = s->pending_at = 0;
    return CUBEE_LOG_APPLIED;
}

/** 读取一行。零表示块尾，负值分别表示读取错误或未完成提交的尾部。 */
static int read_line(const cubee_log_store_t *s, size_t offset, char line[513], size_t *after)
{
    const esp_partition_t *p = s->partition;
    if (offset + sizeof(marker_t) > p->erase_size) return 0;
    size_t at = block_at(s, s->state.first) + offset;
    marker_t m;
    if (esp_partition_read(p, at, &m, sizeof(m)) != ESP_OK) return -1;
    if (m.type == UINT32_MAX && m.length == UINT32_MAX) {
        // 提交头尚未写时，通过正文首字节区分空白与中断写入。
        if (offset + sizeof(m) == p->erase_size) return 0;
        uint8_t byte;
        if (esp_partition_read(p, at + sizeof(m), &byte, 1) != ESP_OK) return -1;
        return byte == 0xff ? 0 : -2;
    }
    if (m.type != LINE_V1 || m.number != s->state.first || !m.length || m.length % 16 ||
        m.length > 512 || m.length + sizeof(m) > p->erase_size - offset) return -2;
    if (esp_partition_read(p, at + sizeof(m), line, m.length) != ESP_OK) return -1;
    if (m.crc != checksum(&m, line)) return -2;
    line[m.length] = '\0';
    *after = offset + sizeof(m) + m.length;
    return (int)strlen(line);
}

/** 覆盖时只统计队首块中尚未发出的行，至多扫描一个擦除块。 */
static int remaining(const cubee_log_store_t *s)
{
    size_t pos = s->read_at ? s->read_at : BLOCK_START;
    char line[513];
    int count = 0, n;
    while ((n = read_line(s, pos, line, &pos)) > 0) ++count;
    return n == -1 ? -1 : count + (n == -2);
}

/** 补发前缀在落盘时生成。原正文已安全转义，预留空间保证不会折断 UTF-8。 */
static size_t annotated(const cubee_log_line_t *line, char out[513])
{
    const char *msg = strstr(line->json, "\"msg\":\"");
    if (!msg) return 0;
    msg += 7;
    size_t prefix = (size_t)(msg - line->json);
    memcpy(out, line->json, prefix);
    // 采集时有可信 UTC 才标注原日期。固定东八区，避免修改产品或进程时区。
    char stamp[40] = {0};
    if (line->utc_seconds > 0 && line->utc_seconds <= UINT32_MAX) {
        time_t local = (time_t)(line->utc_seconds + 8 * 3600);
        struct tm tm;
#ifdef _WIN32
        bool valid = gmtime_s(&tm, &local) == 0;
#else
        bool valid = gmtime_r(&local, &tm) != NULL;
#endif
        if (valid) strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S +08:00", &tm);
    }
    if (!stamp[0]) snprintf(stamp, sizeof(stamp), "原启动后 %lldms", (long long)line->at);
    int n = snprintf(out + prefix, 513 - prefix, "[补发 %s] %s", stamp, msg);
    return n > 0 && prefix + n <= 512 ? (prefix + n + 15) & ~(size_t)15 : 0;
}

/** 块内只追加当前启动的记录。新块写完整后再移动两个逻辑边界，掉电不会先丢队首。 */
int cubee_log_archive(cubee_log_store_t *s, const char *boot, const cubee_log_line_t *line, uint32_t dropped)
{
    const esp_partition_t *p = s->partition;
    if (!p || !s->state.enabled || !cubee_log_identifier(boot, 100)) return -1;
    char body[513] = {0};
    size_t bytes = annotated(line, body);
    if (!bytes) return -1;
    size_t step = sizeof(marker_t) + bytes;
    if (s->write_at && s->write_at + step <= p->erase_size) {
        uint32_t id = s->state.end - 1;
        if (!append(p, block_at(s, id) + s->write_at, LINE_V1, id, body, bytes)) {
            // 失败位置可能已写入部分位，下次从备用块开始。
            s->write_at = 0;
            return -1;
        }
        s->write_at += step;
        return 0;
    }
    cubee_log_state_t next = s->state;
    if (next.end == UINT32_MAX) return -1;
    uint32_t id = next.end++;
    size_t base = block_at(s, id);
    char name[BOOT_BYTES] = {0};
    strcpy(name, boot);
    int lost = 0;
    bool overwrite = next.end - next.first == next.blocks;
    if (overwrite) {
        lost = remaining(s);
        if (lost < 0) return -1;
        ++next.first;
    }
    next.dropped = dropped + (uint32_t)lost;
    if (esp_partition_erase_range(p, base, p->erase_size) != ESP_OK ||
        !append(p, base, BLOCK_V1, id, name, sizeof(name)) ||
        !append(p, base + BLOCK_START, LINE_V1, id, body, bytes) || !save(s, &next)) return -1;
    if (overwrite) s->read_at = 0;
    s->write_at = BLOCK_START + step;
    return lost;
}

/** 整块发完才提交游标。掉电至多重发尚未结算的块，设备、会话、启动和序号不变。 */
bool cubee_log_advance(cubee_log_store_t *s, uint32_t dropped)
{
    if (s->state.first == s->state.end || !s->pending_at) return false;
    if (s->pending_at >= s->partition->erase_size) {
        cubee_log_state_t next = s->state;
        next.first++;
        next.dropped = dropped;
        if (!save(s, &next)) return false;
        if (next.first == next.end) s->write_at = 0;
        s->read_at = 0;
    } else {
        s->read_at = s->pending_at;
    }
    s->pending_at = 0;
    return true;
}

/** 一包绝不越过块边界。读错误保留游标，损坏的尾部只在前面所有有效行发完后跳过。 */
int cubee_log_replay(cubee_log_store_t *s, uint32_t dropped, char out[CUBEE_LOG_BYTES + 1])
{
    s->pending_at = 0;
    if (s->state.first == s->state.end) return 0;
    const esp_partition_t *p = s->partition;
    size_t base = block_at(s, s->state.first);
    marker_t m;
    char boot[BOOT_BYTES];
    if (esp_partition_read(p, base, &m, sizeof(m)) != ESP_OK ||
        esp_partition_read(p, base + sizeof(m), boot, sizeof(boot)) != ESP_OK) return -1;
    if (m.type != BLOCK_V1 || m.length != sizeof(boot) || m.number != s->state.first ||
        m.crc != checksum(&m, boot)) return -2;
    size_t used = cubee_log_begin(s->state.session, boot, dropped, out);
    if (!used) return -2;
    size_t pos = s->read_at ? s->read_at : BLOCK_START;
    int count = 0;
    for (;;) {
        char line[513];
        size_t after;
        int n = read_line(s, pos, line, &after);
        if (n == -1) return -1;
        if (n == -2) {
            if (!count) return -2;
            break;
        }
        if (!n) { pos = p->erase_size; break; }
        if (count == 8 || used + (count > 0) + n + 2 > CUBEE_LOG_BYTES) break;
        if (count++) out[used++] = ',';
        memcpy(out + used, line, (size_t)n);
        used += (size_t)n;
        pos = after;
    }
    strcpy(out + used, "]}");
    s->pending_at = pos;
    return count;
}

/** 跳过不可恢复的块尾或块头。调用方仅在 replay 明确报告损坏时调用，至少计损一次。 */
bool cubee_log_skip_corrupt(cubee_log_store_t *s, uint32_t dropped)
{
    s->pending_at = s->partition->erase_size;
    return cubee_log_advance(s, dropped + 1);
}
