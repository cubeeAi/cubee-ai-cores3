// SPDX-License-Identifier: Apache-2.0
#include "form.h"
#include <ctype.h>
#include <string.h>

// 只允许完整的百分号编码。禁止 NUL、控制符或超长值在驱动边界被悄悄截断。
static int hex(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode(const char *p, const char *end, char *out, size_t capacity)
{
    size_t n = 0;
    while (p < end) {
        unsigned char c = *p++;
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (end - p < 2) return false;
            int a = hex(p[0]), b = hex(p[1]);
            if (a < 0 || b < 0) return false;
            c = a * 16 + b;
            p += 2;
        }
        if (c < 32 || c == 127 || n + 1 >= capacity) return false;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return true;
}

// 固定字段各出现一次，不从 URL 或重复字段合并凭据。空密码仅用于开放网络。
bool cubee_parse_credentials(const char *body, size_t len, cubee_credentials_t *result)
{
    if (!body || !result || !len || len > 320) return false;
    const char *end = body + len;
    bool ssid = false, pass = false;
    while (body < end) {
        const char *next = memchr(body, '&', end - body);
        if (!next) next = end;
        if (next - body < 5) return false;
        if (!ssid && !memcmp(body, "ssid=", 5)) {
            if (!decode(body + 5, next, result->ssid, sizeof(result->ssid))) return false;
            ssid = true;
        } else if (!pass && !memcmp(body, "pass=", 5)) {
            if (!decode(body + 5, next, result->pass, sizeof(result->pass))) return false;
            pass = true;
        } else return false;
        if (next == end) break;
        body = next + 1;
        if (body == end) return false;
    }
    if (!ssid || !pass || !result->ssid[0]) return false;
    size_t size = strlen(result->pass);
    if (size == 64) {
        for (size_t i = 0; i < size; ++i)
            if (!isxdigit((unsigned char)result->pass[i])) return false;
    }
    return !size || size >= 8;
}

// 只接受固定宽度的随机十六进制标识，拒绝截断、空标识碰撞与无效字符。
bool cubee_trial_id_valid(const char *id)
{
    return id && strlen(id) == CUBEE_TRIAL_ID_SIZE - 1 &&
           strspn(id, "0123456789abcdef") == CUBEE_TRIAL_ID_SIZE - 1;
}

// 不回传其他页面的试连结果。失败时允许新页面重新提交，不泄露先前错误。
const char *cubee_trial_status(const char *state, const char *owner, const char *viewer)
{
    if (!strcmp(state, "closed") || !strcmp(state, "idle")) return state;
    if (cubee_trial_id_valid(viewer) && !strcmp(owner, viewer)) return state;
    if (!strcmp(state, "saved")) return "other_saved";
    if (!strcmp(state, "connecting")) return "other_busy";
    return "idle";
}
