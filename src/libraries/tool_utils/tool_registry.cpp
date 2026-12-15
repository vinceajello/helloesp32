#include "tool_registry.h"

#include <cstring>

namespace {

static const size_t MAX_TOOL_SUITES = 24;
static ToolSuiteEntry s_suites[MAX_TOOL_SUITES];
static size_t s_suite_count = 0;

static bool suite_is_enabled(const ToolSuiteEntry& entry) {
    return (entry.is_configured == nullptr) || entry.is_configured();
}

}  // namespace

bool tool_registry_register(const ToolSuiteEntry& entry) {
    if (!entry.suite_name || !entry.tool_names || !entry.execute) {
        return false;
    }

    for (size_t i = 0; i < s_suite_count; ++i) {
        if (strcmp(s_suites[i].suite_name, entry.suite_name) == 0) {
            s_suites[i] = entry;
            return true;
        }
    }

    if (s_suite_count >= MAX_TOOL_SUITES) {
        Serial.printf("[ToolRegistry] Error: registry full, cannot register '%s'\n", entry.suite_name);
        return false;
    }

    s_suites[s_suite_count++] = entry;
    return true;
}

void tool_registry_add_all_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;
    for (size_t i = 0; i < s_suite_count; ++i) {
        if (suite_is_enabled(s_suites[i]) && s_suites[i].add_declarations) {
            s_suites[i].add_declarations(setup_obj);
        }
    }
}

void tool_registry_append_prompts(String& full_instruction) {
    for (size_t i = 0; i < s_suite_count; ++i) {
        if (suite_is_enabled(s_suites[i]) && s_suites[i].prompt_snippet && s_suites[i].prompt_snippet[0] != '\0') {
            full_instruction += "\n";
            full_instruction += s_suites[i].prompt_snippet;
        }
    }
}

const ToolSuiteEntry* tool_registry_find(const char* fn_name) {
    if (!fn_name || fn_name[0] == '\0') return nullptr;
    for (size_t i = 0; i < s_suite_count; ++i) {
        if (!suite_is_enabled(s_suites[i])) continue;
        const char* const* names = s_suites[i].tool_names;
        for (size_t j = 0; names[j] != nullptr; ++j) {
            if (strcmp(names[j], fn_name) == 0) {
                return &s_suites[i];
            }
        }
    }
    return nullptr;
}

String tool_registry_execute(const char* fn_name, cJSON* args, bool* out_stop_session) {
    if (out_stop_session) *out_stop_session = false;
    if (!fn_name || fn_name[0] == '\0') {
        return "Error: missing tool name";
    }

    const ToolSuiteEntry* suite = tool_registry_find(fn_name);
    if (!suite) {
        return String("Error: unknown tool ") + fn_name;
    }

    if (suite->icon != UI_FACE_TOOL_NONE) {
        ui_face_set_tool_icon(suite->icon, suite->icon_hold_ms > 0 ? suite->icon_hold_ms : 4000);
    }

    String result = suite->execute(fn_name, args);

    if (out_stop_session && suite->should_stop_session) {
        *out_stop_session = suite->should_stop_session(fn_name, result);
    }

    if (suite->icon != UI_FACE_TOOL_NONE) {
        ui_face_set_tool_icon(suite->icon, 1200);
    }

    return result;
}

size_t tool_registry_count() {
    return s_suite_count;
}
