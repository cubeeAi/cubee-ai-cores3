#pragma once
#include <stddef.h>
#include "cubee_log.h"

// 为带原发生时间或启动后毫秒数的中文补发前缀预留字节，避免二次截断破坏 JSON。
#define CUBEE_LOG_NOTE 56
bool cubee_log_identifier(const char *s, size_t max);
size_t cubee_log_begin(const char *session, const char *boot, uint32_t dropped, char *out);
