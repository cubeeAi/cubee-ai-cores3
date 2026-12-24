// SPDX-License-Identifier: Apache-2.0
#include "cubee_ota_protocol.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** @brief 保存 JSON 数字的原始切片，按词法顺序与 cJSON 数值节点一一对应。 */
typedef struct { const char *start; size_t length; } json_number_t;

/** @brief 检查 JSON 数字语法，拒绝 cJSON 宽松接受的前导零和不完整指数。 */
static bool valid_json_number(const char *text, size_t length)
{
    size_t i = 0;
    if (i < length && text[i] == '-') ++i;
    if (i == length) return false;
    if (text[i] == '0') ++i;
    else {
        if (text[i] < '1' || text[i] > '9') return false;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
    }
    if (i < length && text[i] == '.') {
        size_t start = ++i;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
        if (start == i) return false;
    }
    if (i < length && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < length && (text[i] == '+' || text[i] == '-')) ++i;
        size_t start = i;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
        if (start == i) return false;
    }
    return i == length;
}

/** @brief 在 cJSON 递归解析之前限制嵌套并扫描数值/字符串；避免深层输入耗尽 MQTT 任务栈。 */
static bool scan_numbers(const char *text, size_t length, json_number_t *numbers, size_t *count)
{
    unsigned depth = 0;
    for (size_t i = 0; i < length;) {
        if (text[i] == '"') {
            ++i;
            while (i < length && text[i] != '"') {
                if (text[i] == '\\') {
                    ++i;
                    if (i == length) return false;
                    if (text[i] == 'u' && length - i >= 5 && memcmp(text + i, "u0000", 5) == 0) return false;
                }
                ++i;
            }
            if (i == length) return false;
            ++i;
        } else if (text[i] == '-' || isdigit((unsigned char)text[i])) {
            size_t start = i++;
            while (i < length && (isdigit((unsigned char)text[i]) || strchr(".eE+-", text[i]) != NULL)) ++i;
            if (*count == 128 || !valid_json_number(text + start, i - start)) return false;
            numbers[*count] = (json_number_t){text + start, i - start};
            ++*count;
        } else {
            if (text[i] == '{' || text[i] == '[') { if (++depth > 16) return false; }
            else if (text[i] == '}' || text[i] == ']') { if (depth == 0) return false; --depth; }
            ++i;
        }
    }
    return depth == 0;
}

/** @brief 对 MQTT 外层解析执行相同的词法边界预检，不改变普通命令的 cJSON 数值类型。 */
bool cubee_ota_json_is_bounded(const char *text, size_t length)
{
    if (text == NULL || length == 0 || length > CUBEE_OTA_COMMAND_BYTES || memchr(text, '\0', length) != NULL) return false;
    json_number_t numbers[128]; size_t count = 0;
    return scan_numbers(text, length, numbers, &count);
}

/** @brief 递归拒绝重复对象键，并把数值节点替换为精确 Raw token；深度超过 16 时拒绝。 */
static bool preserve_numbers(cJSON *node, const json_number_t *numbers, size_t count, size_t *index, unsigned depth)
{
    if (depth > 16) return false;
    if (cJSON_IsObject(node)) {
        for (cJSON *child = node->child; child != NULL; child = child->next)
            for (cJSON *other = child->next; other != NULL; other = other->next)
                if (strcmp(child->string, other->string) == 0) return false;
    }
    if (cJSON_IsNumber(node)) {
        if (*index >= count) return false;
        const json_number_t number = numbers[(*index)++];
        char *raw = cJSON_malloc(number.length + 1);
        if (raw == NULL) return false;
        memcpy(raw, number.start, number.length); raw[number.length] = '\0';
        node->type = cJSON_Raw; node->valuestring = raw;
    }
    for (cJSON *child = node->child; child != NULL; child = child->next)
        if (!preserve_numbers(child, numbers, count, index, depth + 1)) return false;
    return true;
}

/** @brief 按有界长度解析 OTA JSON，原始整数在 cJSON 序列化后保持完全相同。 */
cJSON *cubee_ota_json_parse(const char *text, size_t length)
{
    if (text == NULL || length == 0 || length > CUBEE_OTA_COMMAND_BYTES || memchr(text, '\0', length) != NULL) return NULL;
    json_number_t numbers[128]; size_t count = 0, index = 0;
    if (!scan_numbers(text, length, numbers, &count)) return NULL;
    char *terminated = cJSON_malloc(length + 1);
    if (terminated == NULL) return NULL;
    memcpy(terminated, text, length); terminated[length] = '\0';
    cJSON *root = cJSON_ParseWithLengthOpts(terminated, length + 1, NULL, true);
    cJSON_free(terminated);
    if (root == NULL) return NULL;
    if (!preserve_numbers(root, numbers, count, &index, 0) || index != count) {
        cJSON_Delete(root); return NULL;
    }
    return root;
}

/** @brief 从原始数字或平台 Long 字符串读取无损整数；只接受规范十进制文本并检查范围。 */
bool cubee_ota_json_integer(const cJSON *object, const char *key, int64_t minimum, int64_t maximum, int64_t *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if ((!cJSON_IsRaw(item) && !cJSON_IsString(item)) || item->valuestring == NULL || value == NULL || minimum < 0 || maximum < minimum) return false;
    uint64_t parsed = 0;
    const char *p = item->valuestring;
    if (*p == '\0' || (p[0] == '0' && p[1] != '\0')) return false;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        unsigned digit = (unsigned)(*p - '0');
        if (parsed > (uint64_t)maximum / 10 || (parsed == (uint64_t)maximum / 10 && digit > (uint64_t)maximum % 10)) return false;
        parsed = parsed * 10 + digit;
    }
    if (parsed < (uint64_t)minimum || parsed > (uint64_t)maximum) return false;
    *value = (int64_t)parsed; return true;
}

/** @brief 使用十进制 Raw token 序列化整数，成功后节点所有权交给 object。 */
bool cubee_ota_json_add_integer(cJSON *object, const char *key, int64_t value)
{
    char number[24]; snprintf(number, sizeof(number), "%" PRId64, value);
    cJSON *item = cJSON_CreateRaw(number);
    if (item == NULL) return false;
    if (!cJSON_AddItemToObject(object, key, item)) { cJSON_Delete(item); return false; }
    return true;
}

/** @brief 保存 SemVer 的核心版本与预发布标识，指针引用调用方的版本文本。 */
typedef struct { uint64_t core[3]; const char *pre; size_t pre_length; } semver_t;

/** @brief 校验点分标识；预发布纯数字标识禁止前导零，构建标识允许前导零。 */
static bool valid_identifiers(const char *start, size_t length, bool prerelease)
{
    if (length == 0) return false;
    size_t begin = 0;
    for (size_t i = 0; i <= length; ++i) {
        if (i == length || start[i] == '.') {
            if (i == begin) return false;
            bool numeric = true;
            for (size_t j = begin; j < i; ++j) if (!isdigit((unsigned char)start[j])) numeric = false;
            if (prerelease && numeric && i - begin > 1 && start[begin] == '0') return false;
            begin = i + 1;
        } else if (!(start[i] >= '0' && start[i] <= '9') && !(start[i] >= 'A' && start[i] <= 'Z') &&
                   !(start[i] >= 'a' && start[i] <= 'z') && start[i] != '-') return false;
    }
    return true;
}

/** @brief 严格解析 SemVer 2.0；核心数值溢出和不完整版本均返回 false。 */
static bool parse_semver(const char *text, semver_t *version)
{
    if (text == NULL || strlen(text) > 100) return false;
    const char *p = text;
    memset(version, 0, sizeof(*version));
    for (size_t i = 0; i < 3; ++i) {
        const char *start = p;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) {
            unsigned digit = (unsigned)(*p++ - '0');
            if (version->core[i] > (UINT64_MAX - digit) / 10) return false;
            version->core[i] = version->core[i] * 10 + digit;
        }
        if (p - start > 1 && *start == '0') return false;
        if (i < 2 && *p++ != '.') return false;
    }
    if (*p == '-') {
        version->pre = ++p;
        while (*p && *p != '+') ++p;
        version->pre_length = (size_t)(p - version->pre);
        if (!valid_identifiers(version->pre, version->pre_length, true)) return false;
    }
    if (*p == '+') {
        const char *build = ++p;
        if (!valid_identifiers(build, strlen(build), false)) return false;
        p += strlen(p);
    }
    return *p == '\0';
}

/** @brief 比较预发布点分标识，纯数字按长度及字面值比较，不通过整数或浮点转换。 */
static int compare_prerelease(const semver_t *left, const semver_t *right)
{
    if (left->pre == NULL || right->pre == NULL) return (left->pre == NULL) - (right->pre == NULL);
    size_t a = 0, b = 0;
    while (a < left->pre_length && b < right->pre_length) {
        size_t ae = a, be = b; bool an = true, bn = true;
        while (ae < left->pre_length && left->pre[ae] != '.') { an &= isdigit((unsigned char)left->pre[ae]) != 0; ++ae; }
        while (be < right->pre_length && right->pre[be] != '.') { bn &= isdigit((unsigned char)right->pre[be]) != 0; ++be; }
        size_t al = ae - a, bl = be - b;
        if (an != bn) return an ? -1 : 1;
        if (an && al != bl) return al < bl ? -1 : 1;
        int compared = memcmp(left->pre + a, right->pre + b, al < bl ? al : bl);
        if (compared) return compared;
        if (al != bl) return al < bl ? -1 : 1;
        a = ae < left->pre_length ? ae + 1 : ae;
        b = be < right->pre_length ? be + 1 : be;
    }
    return (a < left->pre_length) - (b < right->pre_length);
}

/** @brief 比较两个有效版本，返回方向而不比较 build 元数据。 */
bool cubee_ota_version_compare(const char *left, const char *right, int *comparison)
{
    semver_t a, b;
    if (comparison == NULL || !parse_semver(left, &a) || !parse_semver(right, &b)) return false;
    for (size_t i = 0; i < 3; ++i) {
        if (a.core[i] != b.core[i]) { *comparison = a.core[i] < b.core[i] ? -1 : 1; return true; }
    }
    *comparison = compare_prerelease(&a, &b); return true;
}

/** @brief 校验支持的版本范围交集，任何一个条件不满足或语法未知都拒绝。 */
bool cubee_ota_version_in_range(const char *version, const char *range)
{
    if (range == NULL || *range == '\0' || strlen(range) > 512) return false;
    const char *p = range; bool found = false;
    while (*p) {
        while (*p == ' ' || *p == ',') ++p;
        if (*p == '\0') break;
        char op = '='; bool equal = true;
        if (*p == '>' || *p == '<') { op = *p++; equal = *p == '='; if (equal) ++p; }
        else if (*p == '=') ++p;
        while (*p == ' ') ++p;
        const char *start = p;
        while (*p && *p != ' ' && *p != ',') ++p;
        size_t length = (size_t)(p - start);
        if (length == 0 || length > 100) return false;
        char bound[101]; memcpy(bound, start, length); bound[length] = '\0';
        int compared = 0;
        if (!cubee_ota_version_compare(version, bound, &compared)) return false;
        if ((op == '=' && compared != 0) || (op == '>' && (compared < 0 || (!equal && compared == 0))) ||
            (op == '<' && (compared > 0 || (!equal && compared == 0)))) return false;
        found = true;
    }
    return found;
}
