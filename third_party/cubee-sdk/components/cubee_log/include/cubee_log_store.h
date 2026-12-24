// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "cubee_log.h"
#include "esp_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 仅在日志任务和命令任务中串行操作分区，不能从网络回调调用。 */
typedef struct {
    // 每次配置或块游标提交一个新版本。first..end 为待发的逻辑块区间。
    uint32_t revision, blocks, first, end, dropped, issued, categories, enabled;
    // 关闭后仍保留上一次开启身份，防止重启后收到旧开启命令又恢复采集。
    char device[129], session[129], command[129];
} cubee_log_state_t;

/** 不持有动态内存，分区由 IDF 管理。读写偏移量只在当前启动内使用。 */
typedef struct {
    const esp_partition_t *partition;
    cubee_log_state_t state;
    size_t slot, read_at, write_at, pending_at;
} cubee_log_store_t;

typedef enum {
    CUBEE_LOG_APPLIED, CUBEE_LOG_DUPLICATE, CUBEE_LOG_INVALID, CUBEE_LOG_IO_ERROR
} cubee_log_result_t;

/** 打开专用 data/0x40 分区。budget 是产品允许使用的总字节数，至少四个擦除块。 */
bool cubee_log_store_open(cubee_log_store_t *store, const char *device, size_t budget);
/** 恢复开关和计数，清空 RAM 队列。只在启动或确实切换会话后调用。 */
void cubee_log_restore(const cubee_log_store_t *store, cubee_log_t *log);
/** 仅完整提交成功后切换会话。重复命令不写 Flash、不重置游标。 */
cubee_log_result_t cubee_log_apply(cubee_log_store_t *store, const cubee_log_config_t *config,
                                   const char *request);
/** 归档调用期间须固定 RAM 队首。返回本次覆盖行数，负值表示存储失败。 */
int cubee_log_archive(cubee_log_store_t *store, const char *boot, const cubee_log_line_t *line,
                      uint32_t dropped);
/** 仅 replay 返回 -2 才可跳过损坏块尾，并将 RAM 的丢弃计数加一。 */
bool cubee_log_skip_corrupt(cubee_log_store_t *store, uint32_t dropped);
/** 预读一个原启动周期中的一包，返回行数、无积压时的零、-1 读取失败或 -2 块损坏。 */
int cubee_log_replay(cubee_log_store_t *store, uint32_t dropped, char out[CUBEE_LOG_BYTES + 1]);
/** 仅在当前连接、会话发送成功后推进。失败或断线时直接保留原读位置。 */
bool cubee_log_advance(cubee_log_store_t *store, uint32_t dropped);

#ifdef __cplusplus
}
#endif
