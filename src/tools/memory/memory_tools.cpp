#include "memory_tools.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "internals/ssd/ssd.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"

namespace {

static const char* const kMemoryTools[] = {"read_memory", "write_memory", nullptr};

static const ToolSuiteEntry kMemorySuite = {
    "memory",
    kMemoryTools,
    nullptr,
    memory_tools_add_declarations,
    memory_tools_execute,
    UI_FACE_TOOL_MEMORY,
    4000,
    "You have persistent memory tools (read_memory, write_memory). Use write_memory for key facts/preferences about the user.",
    nullptr
};

static SemaphoreHandle_t s_mem_mutex = nullptr;
static bool s_mem_initialized = false;

static void ensure_mutex() {
    if (s_mem_mutex == nullptr) {
        s_mem_mutex = xSemaphoreCreateMutex();
    }
}

}  // namespace

bool memory_tools_init() {
    ensure_mutex();
    if (!ssd_init()) {
        Serial.println("[Memory] SSD init failed, cannot initialize memory.");
        return false;
    }

    if (s_mem_mutex) xSemaphoreTake(s_mem_mutex, portMAX_DELAY);

    if (!SD_MMC.exists("/setup")) {
        if (!SD_MMC.mkdir("/setup")) {
            Serial.println("[Memory] Failed to create /setup directory.");
            if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);
            return false;
        }
    }

    if (!SD_MMC.exists(MEMORY_FILE_PATH)) {
        File f = SD_MMC.open(MEMORY_FILE_PATH, FILE_WRITE);
        if (!f) {
            Serial.printf("[Memory] Failed to create %s\n", MEMORY_FILE_PATH);
            if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);
            return false;
        }
        f.close();
        Serial.printf("[Memory] Created new memory file: %s\n", MEMORY_FILE_PATH);
    } else {
        Serial.printf("[Memory] Found existing memory file: %s\n", MEMORY_FILE_PATH);
    }

    s_mem_initialized = true;
    if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);
    tool_registry_register(kMemorySuite);
    return true;
}

String read_memory() {
    ensure_mutex();
    if (!s_mem_initialized && !memory_tools_init()) {
        return "";
    }

    if (s_mem_mutex) xSemaphoreTake(s_mem_mutex, portMAX_DELAY);

    String result = "";
    File f = SD_MMC.open(MEMORY_FILE_PATH, FILE_READ);
    if (f && !f.isDirectory()) {
        size_t sz = f.size();
        if (sz > 0) {
            // Cap read to 16KB to protect RAM/WebSocket setup payload size
            size_t to_read = (sz > 16384) ? 16384 : sz;
            result.reserve(to_read + 1);
            while (f.available() && result.length() < to_read) {
                result += (char)f.read();
            }
        }
        f.close();
    } else {
        if (f) f.close();
        Serial.printf("[Memory] Failed to open %s for reading\n", MEMORY_FILE_PATH);
    }

    if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);
    result.trim();
    return result;
}

bool write_memory(const String& content, bool append) {
    ensure_mutex();
    if (!s_mem_initialized && !memory_tools_init()) {
        return false;
    }

    if (s_mem_mutex) xSemaphoreTake(s_mem_mutex, portMAX_DELAY);

    const char* mode = append ? FILE_APPEND : FILE_WRITE;
    File f = SD_MMC.open(MEMORY_FILE_PATH, mode);
    if (!f) {
        Serial.printf("[Memory] Failed to open %s for writing\n", MEMORY_FILE_PATH);
        if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);
        return false;
    }

    bool ok = true;
    if (append) {
        if (f.size() > 0) {
            f.print("\n");
        }
        ok = (f.print(content) == content.length()) || (content.length() == 0);
    } else {
        ok = (f.print(content) == content.length()) || (content.length() == 0);
    }
    f.flush();
    f.close();

    if (s_mem_mutex) xSemaphoreGive(s_mem_mutex);

    Serial.printf("[Memory] %s %u bytes to %s (%s)\n", append ? "Appended" : "Wrote", (unsigned)content.length(), MEMORY_FILE_PATH,
                  ok ? "OK" : "FAIL");
    return ok;
}

void memory_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. read_memory
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_memory");
        cJSON_AddStringToObject(fn, "description", "Read the assistant's persistent long-term memory from /setup/memory.txt on the SD card.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. write_memory
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "write_memory");
        cJSON_AddStringToObject(fn, "description",
                                "Save or update persistent long-term memory in /setup/memory.txt on the SD card. "
                                "Use this autonomously whenever the user shares important facts, preferences, or asks you to remember something.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_content = cJSON_AddObjectToObject(props, "content");
        cJSON_AddStringToObject(p_content, "type", "STRING");
        cJSON_AddStringToObject(p_content, "description", "The memory text to write to /setup/memory.txt.");

        cJSON* p_append = cJSON_AddObjectToObject(props, "append");
        cJSON_AddStringToObject(p_append, "type", "BOOLEAN");
        cJSON_AddStringToObject(p_append, "description",
                                "If true, appends content as a new line. If false (default), replaces the full memory file.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("content"));

        cJSON_AddItemToArray(decls, fn);
    }
}

String memory_tools_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "read_memory") == 0) {
        String mem = read_memory();
        if (mem.length() == 0) {
            return "(Memory is currently empty)";
        }
        return mem;
    }

    if (strcmp(name, "write_memory") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for write_memory";
        }
        cJSON* content_obj = cJSON_GetObjectItem(args, "content");
        if (!content_obj || !cJSON_IsString(content_obj) || !content_obj->valuestring) {
            return "Error: missing string argument 'content'";
        }
        bool append = tool_get_json_bool(args, "append", false);

        bool ok = write_memory(String(content_obj->valuestring), append);
        return ok ? "Memory updated successfully." : "Error: failed to write memory file.";
    }

    return String("Error: unknown tool ") + name;
}
