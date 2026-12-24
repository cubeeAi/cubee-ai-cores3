// SPDX-License-Identifier: Apache-2.0
#ifndef CUBEE_OTA_VERIFY_H
#define CUBEE_OTA_VERIFY_H
#include "cubee_ota_protocol.h"
#include "cubee_ota.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校验单模块手动升级或降级命令、可信 P-256 签名和对应安装许可；不操作 Flash。
 * @param config 产品定义的身份、公钥与最大升级包大小。
 * @param current_version 当前实际镜像版本；current_sha256 是完整运行包的摘要。
 * @param now_seconds 当前已同步 UTC 秒；用于检查截止时间。
 * @param plan 成功时写入可执行计划；code/message 返回静态中文拒绝说明。
 * @return true 表示全部预检通过；任何不支持或不安全条件均返回 false。
 */
bool cubee_ota_verify_command(const char *command, size_t length, const cubee_ota_config_t *config,
                                   const char *current_version, const char *current_sha256, int64_t now_seconds,
                                   cubee_ota_plan_t *plan, const char **code, const char **message);
// 仅限已通过 cubee_ota_json_parse 的命令树。调用方持有 root，返回后可立即释放。
bool cubee_ota_verify_parsed(const cJSON *root, const cubee_ota_config_t *config,
                                   const char *current_version, const char *current_sha256, int64_t now_seconds,
                                   cubee_ota_plan_t *plan, const char **code, const char **message);
#ifdef __cplusplus
}
#endif

#endif
