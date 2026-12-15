#pragma once

#include <Arduino.h>
#include <cJSON.h>

/**
 * @brief Find or create the shared `functionDeclarations` array inside `setup_obj.tools`.
 */
cJSON* tool_get_or_create_function_declarations(cJSON* setup_obj);

/**
 * @brief Extract a string field from a cJSON object. Returns "" if missing or not a string.
 */
String tool_get_json_string(cJSON* obj, const char* key, bool trim = true);

/**
 * @brief Extract an integer field from a cJSON object, returning default_val if missing or not numeric.
 */
int tool_get_json_int(cJSON* obj, const char* key, int default_val = 0);

/**
 * @brief Extract a boolean field from a cJSON object, returning default_val if missing or not boolean.
 */
bool tool_get_json_bool(cJSON* obj, const char* key, bool default_val = false);

/**
 * @brief Sanitize an identifier or filename stem (alphanumeric, '_', '-').
 *        Optionally converts spaces/dots to single underscores.
 */
String tool_sanitize_id(const String& raw_id, size_t max_len = 48, bool space_to_underscore = false);
