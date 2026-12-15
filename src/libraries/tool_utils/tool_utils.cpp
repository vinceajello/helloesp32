#include "tool_utils.h"

cJSON* tool_get_or_create_function_declarations(cJSON* setup_obj) {
    if (!setup_obj || !cJSON_IsObject(setup_obj)) return nullptr;

    cJSON* tools_arr = cJSON_GetObjectItem(setup_obj, "tools");
    if (!tools_arr || !cJSON_IsArray(tools_arr)) {
        tools_arr = cJSON_AddArrayToObject(setup_obj, "tools");
    }

    int count = cJSON_GetArraySize(tools_arr);
    for (int i = 0; i < count; ++i) {
        cJSON* item = cJSON_GetArrayItem(tools_arr, i);
        if (item && cJSON_IsObject(item)) {
            cJSON* existing = cJSON_GetObjectItem(item, "functionDeclarations");
            if (existing && cJSON_IsArray(existing)) {
                return existing;
            }
        }
    }

    cJSON* tool_obj = cJSON_CreateObject();
    cJSON* fn_decls = cJSON_AddArrayToObject(tool_obj, "functionDeclarations");
    cJSON_AddItemToArray(tools_arr, tool_obj);
    return fn_decls;
}

String tool_get_json_string(cJSON* obj, const char* key, bool trim) {
    if (!obj || !cJSON_IsObject(obj) || !key) return "";
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsString(item) && item->valuestring) {
        String s(item->valuestring);
        if (trim) s.trim();
        return s;
    }
    return "";
}

int tool_get_json_int(cJSON* obj, const char* key, int default_val) {
    if (!obj || !cJSON_IsObject(obj) || !key) return default_val;
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsNumber(item)) {
        return item->valueint;
    }
    return default_val;
}

bool tool_get_json_bool(cJSON* obj, const char* key, bool default_val) {
    if (!obj || !cJSON_IsObject(obj) || !key) return default_val;
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    return default_val;
}

String tool_sanitize_id(const String& raw_id, size_t max_len, bool space_to_underscore) {
    String s = raw_id;
    s.trim();
    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s.charAt(i);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out += c;
        } else if (space_to_underscore && (c == ' ' || c == '.')) {
            if (out.length() > 0 && out.charAt(out.length() - 1) != '_') {
                out += '_';
            }
        }
    }
    if (space_to_underscore) {
        while (out.endsWith("_")) {
            out.remove(out.length() - 1);
        }
    }
    if (max_len > 0 && out.length() > max_len) {
        out.remove(max_len);
    }
    return out;
}
