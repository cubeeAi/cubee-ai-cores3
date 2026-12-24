#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CUBEE_LOG_BYTES 2048
#define CUBEE_LOG_SYSTEM 1
#define CUBEE_LOG_NETWORK 2
#define CUBEE_LOG_SENSOR 4
#define CUBEE_LOG_AUDIO 8

typedef enum { CUBEE_LOG_INFO, CUBEE_LOG_WARN, CUBEE_LOG_ERROR } cubee_log_level_t;
typedef struct {
    bool enabled;
    unsigned categories;
    int64_t issued_sec;
} cubee_log_config_t;

/** 单条已编码记录。时钟与序号属于产生该行的启动周期，补发不能重算。 */
typedef struct {
    int64_t at, utc_seconds;
    cubee_log_level_t level;
    char json[513];
} cubee_log_line_t;

/** 由产品串行保护，预取的队首在发送或落盘返回前不能被新日志挤掉。 */
typedef struct {
    cubee_log_config_t config;
    char session[129];
    int64_t next_send_ms;
    uint32_t seq, dropped;
    unsigned count, pinned, offline;
    cubee_log_line_t lines[14];
} cubee_log_t;

/** 校验完整属性命令，支持的类别由产品按位指定。 */
bool cubee_log_parse(const cJSON *root, unsigned supported, cubee_log_config_t *config);
/** 断线时将队内未发送行转交持久化任务，保留原会话。 */
void cubee_log_offline(cubee_log_t *log);
/** 固定一条尚未落盘的队首，返回的指针只在 finish 之前有效。无待写记录时返回 NULL。 */
const cubee_log_line_t *cubee_log_pin_offline(cubee_log_t *log);
/** 添加完整的 diagnosticLogging 实际值，未收到命令时使用产品默认类别。 */
bool cubee_log_report(const cubee_log_t *log, cJSON *root, unsigned defaults);
/** 输入必须来自安全模板，不传入原始网络报文、凭据或用户内容。
 * now_ms 为启动后毫秒数，utc_seconds 为采集时可信的 Unix 秒，未校时传 0。 */
void cubee_log_write(cubee_log_t *log, int64_t now_ms, int64_t utc_seconds, unsigned category,
                     cubee_log_level_t level, const char *tag, const char *message);
/** 预取至多八行。调用方在锁外发送，随后必须调用 finish，不可并行预取。 */
unsigned cubee_log_peek(cubee_log_t *log, const char *boot, int64_t now_ms, char out[CUBEE_LOG_BYTES + 1]);
/** 仅发送成功或落盘成功时消费已锁定行，失败保留原身份。 */
void cubee_log_finish(cubee_log_t *log, bool success);

#ifdef __cplusplus
}
#endif
