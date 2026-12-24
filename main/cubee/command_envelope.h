#pragma once
#include <cJSON.h>
#include <cstring>
#include <string>
#include <string_view>

namespace cubee {
// 普通属性和 OTA 各有深度上限；解析前限制嵌套，保护 MQTT 回调的有限栈。
inline bool WithinNestingBudget(std::string_view json, int limit = 4) {
    bool quoted = false, escaped = false;
    int depth = 0;
    for (char ch : json) {
        if (quoted) {
            if (escaped)
                escaped = false;
            else if (ch == '\\')
                escaped = true;
            else if (ch == '"')
                quoted = false;
        } else if (ch == '"')
            quoted = true;
        else if (ch == '{' || ch == '[') {
            if (++depth > limit)
                return false;
        } else if (ch == '}' || ch == ']') {
            if (--depth < 0)
                return false;
        }
    }
    return true;  // 其余 JSON 语法仍由 cJSON 统一判定。
}

// 拒绝同一对象的重复字段，保持与现有建会响应解析器相同的身份边界。
inline bool UniqueObject(const cJSON* object) {
    if (!cJSON_IsObject(object))
        return false;
    size_t count = 0;
    for (auto* item = object->child; item; item = item->next) {
        if (++count > 32 || !item->string)
            return false;
        for (auto* prior = object->child; prior != item; prior = prior->next) {
            if (std::strcmp(prior->string, item->string) == 0)
                return false;
        }
    }
    return true;
}

// 请求身份只用于原样回执与去重，不从命令读取设备、租户或权限。
inline bool ReadRequestId(const cJSON* root, std::string& value) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, "reqId");
    if (!cJSON_IsString(item) || !item->valuestring)
        return false;
    const std::string_view text(item->valuestring);
    if (text.empty() || text.size() > 128)
        return false;
    for (unsigned char ch : text) {
        if (ch < 0x20 || ch == 0x7f)
            return false;
    }
    value.assign(text);
    return true;
}
}  // namespace cubee
