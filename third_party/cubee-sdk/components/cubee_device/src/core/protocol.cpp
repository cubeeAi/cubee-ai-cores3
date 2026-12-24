// SPDX-License-Identifier: Apache-2.0
// 改自 deskpetv1 4d4ee5e 的数字预检和信封规则。原始字节与 cJSON 树各保留一份。
#include "internal.hpp"
#include <cmath>
#include <cstring>
#include <new>

namespace cubee {

// 标识符按 UTF-8 字节计，拒绝空串、控制字符和截断。
bool valid_text(const char *value, size_t max_len)
{
    if (!value || !*value) return false;
    for (size_t i = 0; value[i]; ++i) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (i >= max_len || byte < 32 || byte == 127) return false;
    }
    return true;
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

// cJSON 对某些非标准数字较宽松。扫描完整 token，拒绝前导零和残缺指数。
static bool number(const char *&p)
{
    if (*p == '-') ++p;
    if (!digit(*p)) return false;
    if (*p == '0') ++p;
    else while (digit(*p)) ++p;
    if (*p == '.') {
        if (!digit(*++p)) return false;
        while (digit(*p)) ++p;
    }
    if (*p == 'e' || *p == 'E') {
        ++p;
        if (*p == '+' || *p == '-') ++p;
        if (!digit(*p)) return false;
        while (digit(*p)) ++p;
    }
    return *p == 0 || std::strchr(",]} \t\r\n", *p);
}

// 校验转义与原始 UTF-8，避免非法编码进入 reqId 重放及日志。
// 缓冲区末尾由组包器补零，任何跨越末尾的多字节序列都会失败。
static bool string_token(const char *&p)
{
    ++p;
    while (*p != '"') {
        const auto c = static_cast<unsigned char>(*p++);
        if (c < 32) return false;
        if (c == '\\') {
            if (!*p) return false;
            if (*p++ == 'u') {
                if (std::strncmp(p, "0000", 4) == 0) return false;
                for (int i = 0; i < 4; ++i) {
                    if (!*p || !std::strchr("0123456789ABCDEFabcdef", *p++)) return false;
                }
            }
        } else if (c >= 128) {
            if (c < 0xc2 || c > 0xf4) return false;
            const auto first = static_cast<unsigned char>(*p);
            if ((c == 0xe0 && first < 0xa0) || (c == 0xed && first >= 0xa0) ||
                (c == 0xf0 && first < 0x90) || (c == 0xf4 && first >= 0x90)) return false;
            for (int k = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3; k; --k)
                if ((*p++ & 0xc0) != 0x80) return false;
        }
    }
    ++p;
    return true;
}

// 深度必须在递归解析之前设限。限制容器与分隔符总数，约束大数组和对象节点的堆成本。
static bool bounded(const char *p)
{
    unsigned depth = 0, numbers = 0, nodes = 0;
    while (*p) {
        if (*p == '"') {
            if (!string_token(p)) return false;
        } else if (*p == '-' || digit(*p)) {
            if (++numbers > 128 || !number(p)) return false;
        } else {
            const char c = *p++;
            if ((c == '{' || c == '[') && ++depth > 16) return false;
            if (c == '}' || c == ']') {
                if (!depth) return false;
                --depth;
            }
            if ((c == ',' || c == '[' || c == '{') && ++nodes > 256) return false;
            if (static_cast<unsigned char>(c) < 32 && c != '\t' && c != '\n' && c != '\r')
                return false;
        }
    }
    return depth == 0;
}

// 使用解码后的键判断重复，拒绝溢出为无穷大的数值。
// 需要保留长整型精度或验签的专项业务仍然读取原始 wire。
static bool unique_keys(const cJSON *node)
{
    if (cJSON_IsNumber(node)) return std::isfinite(node->valuedouble);
    for (auto *child = node->child; child; child = child->next) {
        if (cJSON_IsObject(node)) {
            for (auto *other = child->next; other; other = other->next)
                if (!std::strcmp(child->string, other->string)) return false;
        }
        if (!unique_keys(child)) return false;
    }
    return true;
}

// 兼容历史十进制秒字符串。数值只接受能在 double 中精确表达的非负整数。
static bool timestamp(const cJSON *item)
{
    if (cJSON_IsNumber(item)) {
        const double n = item->valuedouble;
        return n >= 0 && n <= 9007199254740991.0 && n == std::floor(n);
    }
    const char *s = cJSON_GetStringValue(item);
    if (!s || !*s) return false;
    const auto len = std::strlen(s);
    return len <= 19 && (len < 19 || std::strcmp(s, "9223372036854775807") <= 0) &&
           std::strspn(s, "0123456789") == len;
}

// 先确认完整 JSON 和可信 reqId，才允许为非法业务信封返回 BAD_PAYLOAD。
cubee_status_t parse(Message &m, bool command)
{
    const char *wire = m.bytes.get();
    if (std::memchr(wire, 0, m.size) || !bounded(wire)) return CUBEE_INVALID;
    // IDF 5.5.3 的 cJSON 解析器会更新进程级错误位置。只串行化构树，
    // 不在持锁期间运行产品校验器或发出回执。
    {
        static std::mutex parser;
        Guard lock(parser);
        m.root.reset(cJSON_ParseWithLengthOpts(wire, m.size + 1, nullptr, true));
    }
    if (!cJSON_IsObject(m.root.get()) || !unique_keys(m.root.get())) return CUBEE_INVALID;
    auto get = [&](const char *name) { return cJSON_GetObjectItemCaseSensitive(m.root.get(), name); };
    const char *id = cJSON_GetStringValue(get("reqId"));
    if (!valid_text(id, 128)) return CUBEE_INVALID;
    m.view = {id, cJSON_GetStringValue(get("type")), get("payload"), get("extensions"), wire, m.size, m.root.get()}; // CoreS3 复用原始信封。
    const auto *schema = get("schemaVersion");
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 || !valid_text(m.view.type, 64) ||
        !timestamp(get("ts")) || (m.view.extensions && !cJSON_IsObject(m.view.extensions)) ||
        (command && m.view.payload && !cJSON_IsObject(m.view.payload))) return CUBEE_REJECTED;
    return CUBEE_OK;
}
} // namespace cubee
