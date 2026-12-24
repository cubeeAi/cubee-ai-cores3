// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>

// 额外一个字节仅用于 C 终止符，Wi-Fi 驱动字段允许恰好填满。
typedef struct { char ssid[33]; char pass[65]; } cubee_credentials_t;
bool cubee_parse_credentials(const char *body, size_t len, cubee_credentials_t *result);

// 试连标识仅用于关联页面和异步结果，不是鉴权凭据。
#define CUBEE_TRIAL_ID_SIZE 33
bool cubee_trial_id_valid(const char *id);
const char *cubee_trial_status(const char *state, const char *owner, const char *viewer);
