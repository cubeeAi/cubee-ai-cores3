// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// 单主固件的启动快照。由调用方持有，初始化后多次上报不重新读取 Flash。
typedef struct {
    char model[65], chip[33];
    char boot_id[37], boot_reason[32], slot[20];
    char version[32], build_id[64], sha256[65];
    bool secure_boot;
} cubee_version_t;

// 在启动任务调用一次。要求完整包摘要时，镜像验证或读取失败会返回 false。
// 传 false 可跳过扫描，普通上报省略 sha256。重连时复用已有快照。
bool cubee_version_init(cubee_version_t *out, const char *model, const char *chip, bool with_digest);

// 将 versionInfo 添加到已有 telemetry 对象。utc 是已校时的 Unix 秒。
// 失败不修改目标对象，调用方继续拥有 telemetry。
bool cubee_version_append(const cubee_version_t *info, int64_t utc, cJSON *telemetry);

// 构造独立的 telemetry 信封。调用方以 QoS 1 入队后用 cJSON_free 释放，失败返回 NULL。
char *cubee_version_report(const cubee_version_t *info, int64_t utc);

#ifdef __cplusplus
}
#endif
