#include "timers.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <time.h>

#include "internals/ssd/ssd.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"
#include "libraries/webtime/webtime.h"

namespace {

static const char* const kTimerTools[] = {"add_timer", "remove_timer", "list_timers", nullptr};

static const ToolSuiteEntry kTimerSuite = {
    "timers",
    kTimerTools,
    nullptr,
    timers_add_declarations,
    timers_execute,
    UI_FACE_TOOL_TIMERS,
    4000,
    "You have timer tools (add_timer, remove_timer, list_timers) for countdown timers.",
    nullptr
};

static SemaphoreHandle_t s_timers_mutex = nullptr;
static bool s_timers_initialized = false;
static uint32_t s_next_id = 1;

static void ensure_mutex() {
    if (s_timers_mutex == nullptr) {
        s_timers_mutex = xSemaphoreCreateMutex();
    }
}

static String sanitize_id(const String& raw_id) {
    String s = raw_id;
    s.trim();
    if (s.endsWith(".json") || s.endsWith(".JSON")) {
        s.remove(s.length() - 5);
    }
    return tool_sanitize_id(s, 48, false);
}

static bool normalize_datetime(const String& raw, String& out_formatted) {
    String s = raw;
    s.trim();
    s.replace('T', ' ');
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    int matched = sscanf(s.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se);
    if (matched < 5) {
        return false;
    }
    if (y < 2020 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 59) {
        return false;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, h, mi, se);
    out_formatted = String(buf);
    return true;
}

static void scan_existing_max_id() {
    File dir = SD_MMC.open(TIMERS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    uint32_t max_num = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            if (fname.startsWith("tmr_") && fname.endsWith(".json")) {
                String num_str = fname.substring(4, fname.length() - 5);
                uint32_t val = (uint32_t)num_str.toInt();
                if (val > max_num) max_num = val;
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    if (max_num >= s_next_id) {
        s_next_id = max_num + 1;
    }
}

}  // namespace

bool timers_init() {
    ensure_mutex();
    if (s_timers_mutex) xSemaphoreTake(s_timers_mutex, portMAX_DELAY);

    if (!ssd_init()) {
        Serial.println("[Timers] Cannot initialize: SD card not ready.");
        if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
        return false;
    }

    if (!SD_MMC.exists(TIMERS_DIR_PATH)) {
        if (!SD_MMC.mkdir(TIMERS_DIR_PATH)) {
            Serial.printf("[Timers] Failed to create directory %s\n", TIMERS_DIR_PATH);
            if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
            return false;
        }
    }

    scan_existing_max_id();
    s_timers_initialized = true;
    Serial.printf("[Timers] Initialized (%s, next_id=tmr_%lu)\n", TIMERS_DIR_PATH, (unsigned long)s_next_id);

    if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
    tool_registry_register(kTimerSuite);
    return true;
}

String add_timer(const String& timer_name, int duration_seconds, const String& timer_date) {
    if (!s_timers_initialized && !timers_init()) {
        return "Error: timers storage not initialized.";
    }

    String name = timer_name;
    name.trim();
    if (name.length() == 0) {
        name = "Timer";
    }

    String target_date;
    if (duration_seconds > 0) {
        if (!webtime_is_synced()) {
            return "Error: system clock is not synced yet, cannot compute timer target time.";
        }
        time_t target_epoch = time(nullptr) + duration_seconds;
        struct tm target_tm;
        if (!localtime_r(&target_epoch, &target_tm)) {
            return "Error: failed to format target timer date.";
        }
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &target_tm);
        target_date = String(buf);
    } else if (timer_date.length() > 0) {
        if (!normalize_datetime(timer_date, target_date)) {
            return "Error: invalid timer_date format. Use 'YYYY-MM-DD HH:MM:SS' or provide duration_seconds.";
        }
    } else {
        return "Error: provide either duration_seconds (> 0) or timer_date ('YYYY-MM-DD HH:MM:SS').";
    }

    ensure_mutex();
    if (s_timers_mutex) xSemaphoreTake(s_timers_mutex, portMAX_DELAY);

    scan_existing_max_id();
    String id = "tmr_" + String(s_next_id++);
    String path = String(TIMERS_DIR_PATH) + "/" + id + ".json";

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "timer_id", id.c_str());
    cJSON_AddStringToObject(root, "timer_name", name.c_str());
    cJSON_AddStringToObject(root, "timer_date", target_date.c_str());

    char* json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) {
        if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
        return "Error: failed to serialize timer JSON.";
    }

    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) {
        cJSON_free(json_str);
        if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
        return "Error: failed to open timer file for writing.";
    }

    size_t len = strlen(json_str);
    size_t written = f.write((const uint8_t*)json_str, len);
    f.flush();
    f.close();
    cJSON_free(json_str);

    if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);

    if (written != len) {
        return "Error: incomplete write while saving timer.";
    }

    Serial.printf("[Timers] Added %s (%s @ %s)\n", id.c_str(), name.c_str(), target_date.c_str());
    return "Timer added: ID=" + id + ", Name=" + name + ", Ends at=" + target_date;
}

bool remove_timer(const String& timer_id) {
    if (!s_timers_initialized && !timers_init()) {
        return false;
    }

    String clean_id = sanitize_id(timer_id);
    if (clean_id.length() == 0) {
        return false;
    }
    String path = String(TIMERS_DIR_PATH) + "/" + clean_id + ".json";

    ensure_mutex();
    if (s_timers_mutex) xSemaphoreTake(s_timers_mutex, portMAX_DELAY);

    bool ok = false;
    if (SD_MMC.exists(path.c_str())) {
        ok = SD_MMC.remove(path.c_str());
    }

    if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);

    Serial.printf("[Timers] Remove %s (%s)\n", clean_id.c_str(), ok ? "OK" : "NOT FOUND");
    return ok;
}

String list_timers() {
    if (!s_timers_initialized && !timers_init()) {
        return "Error: timers storage not initialized.";
    }

    ensure_mutex();
    if (s_timers_mutex) xSemaphoreTake(s_timers_mutex, portMAX_DELAY);

    File dir = SD_MMC.open(TIMERS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);
        return "(No timers found)";
    }

    String out;
    int count = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            if (fname.endsWith(".json")) {
                String content;
                content.reserve(entry.size() + 1);
                while (entry.available()) {
                    content += (char)entry.read();
                }
                cJSON* doc = cJSON_Parse(content.c_str());
                if (doc && cJSON_IsObject(doc)) {
                    String id = tool_get_json_string(doc, "timer_id");
                    if (id.length() == 0) id = fname.substring(0, fname.length() - 5);
                    String name = tool_get_json_string(doc, "timer_name");
                    if (name.length() == 0) name = tool_get_json_string(doc, "time_name");
                    String date = tool_get_json_string(doc, "timer_date");
                    ++count;
                    out += String(count) + ". ID: " + id + " | Name: " + name + " | Ends at: " + date + "\n";
                }
                if (doc) cJSON_Delete(doc);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (s_timers_mutex) xSemaphoreGive(s_timers_mutex);

    if (count == 0) {
        return "(No timers found)";
    }
    return "Active timers (" + String(count) + "):\n" + out;
}

void timers_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. add_timer
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "add_timer");
        cJSON_AddStringToObject(fn, "description",
                                "Create a countdown timer that triggers a notification when it expires. "
                                "Prefer passing duration_seconds for relative durations (e.g. 300 for 5 minutes).");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "timer_name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "Short label for the timer (e.g. Pasta, Tea, Workout).");

        cJSON* p_dur = cJSON_AddObjectToObject(props, "duration_seconds");
        cJSON_AddStringToObject(p_dur, "type", "INTEGER");
        cJSON_AddStringToObject(p_dur, "description", "Duration from now in seconds (e.g. 60 for 1 minute, 300 for 5 minutes).");

        cJSON* p_date = cJSON_AddObjectToObject(props, "timer_date");
        cJSON_AddStringToObject(p_date, "type", "STRING");
        cJSON_AddStringToObject(p_date, "description",
                                "Optional explicit local target date/time in 'YYYY-MM-DD HH:MM:SS' format if duration_seconds is not provided.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("timer_name"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 2. remove_timer
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "remove_timer");
        cJSON_AddStringToObject(fn, "description", "Cancel and delete an active timer by its timer_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "timer_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "The timer_id returned by add_timer or list_timers (e.g. tmr_1).");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("timer_id"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. list_timers
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_timers");
        cJSON_AddStringToObject(fn, "description", "List all active timers.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }
}

String timers_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "add_timer") == 0) {
        int dur = tool_get_json_int(args, "duration_seconds", 0);
        return add_timer(tool_get_json_string(args, "timer_name"), dur, tool_get_json_string(args, "timer_date"));
    }

    if (strcmp(name, "remove_timer") == 0) {
        String id = tool_get_json_string(args, "timer_id");
        if (id.length() == 0) return "Error: missing string argument 'timer_id'";
        bool ok = remove_timer(id);
        return ok ? ("Timer '" + id + "' removed.") : ("Error: timer '" + id + "' not found.");
    }

    if (strcmp(name, "list_timers") == 0) {
        return list_timers();
    }

    return String("Error: unknown tool ") + name;
}
