#pragma once

#include <Arduino.h>
#include <cJSON.h>
#include <cstdint>

#include "ui/face/ui_face.h"

/**
 * @brief Descriptor for a registered tool suite (e.g., notes, calendar, images).
 *        Centralizes function declarations, dispatch, face icon, and system prompt text.
 */
struct ToolSuiteEntry {
    const char* suite_name;                               // Unique suite identifier (e.g. "calendar")
    const char* const* tool_names;                        // nullptr-terminated array of function names
    bool (*is_configured)();                              // nullptr => always enabled
    void (*add_declarations)(cJSON* setup_obj);           // Adds cJSON functionDeclarations
    String (*execute)(const char* fn_name, cJSON* args);  // Executes a tool by name
    UiFaceToolIcon icon;                                  // Face icon shown during execution
    uint32_t icon_hold_ms;                                // Icon hold duration while running
    const char* prompt_snippet;                           // System prompt instruction appended when configured
    bool (*should_stop_session)(const char* fn_name, const String& result);  // Optional post-exec stop hook
};

/**
 * @brief Register (or update) a tool suite in the global registry.
 *        Idempotent by suite_name.
 */
bool tool_registry_register(const ToolSuiteEntry& entry);

/**
 * @brief Add cJSON functionDeclarations for all registered & configured tool suites.
 */
void tool_registry_add_all_declarations(cJSON* setup_obj);

/**
 * @brief Append prompt_snippet for all registered & configured tool suites to full_instruction.
 */
void tool_registry_append_prompts(String& full_instruction);

/**
 * @brief Look up the tool suite that owns fn_name, or nullptr if unknown.
 */
const ToolSuiteEntry* tool_registry_find(const char* fn_name);

/**
 * @brief Dispatch a tool call through the registry, managing the face tool icon and
 *        reporting whether the session should stop cleanly afterward.
 */
String tool_registry_execute(const char* fn_name, cJSON* args, bool* out_stop_session = nullptr);

/**
 * @brief Return the number of registered tool suites.
 */
size_t tool_registry_count();
