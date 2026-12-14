#include "reminders.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <time.h>

#include "internals/ssd/ssd.h"

namespace {

static SemaphoreHandle_t s_reminders_mutex = nullptr;
static bool s_reminders_initialized = false;
static uint32_t s_next_id = 1;

static void ensure_mutex() {
    if (s_reminders_mutex == nullptr) {
        s_reminders_mutex = xSemaphoreCreateMutex();
    }
}

static String sanitize_id(const String& raw_id) {
    String s = raw_id;
    s.trim();
    if (s.endsWith(".json") || s.endsWith(".JSON")) {
        s.remove(s.length() - 5);
    }
    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s.charAt(i);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out += c;
        }
    }
    if (out.length() > 48) {
        out.remove(48);
    }
    return out;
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
    File dir = SD_MMC.open(REMINDERS_DIR_PATH);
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
            if (fname.startsWith("rem_") && fname.endsWith(".json")) {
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

static cJSON* get_or_create_function_declarations(cJSON* setup_obj) {
    cJSON* tools_arr = cJSON_GetObjectItem(setup_obj, "tools");
    if (!tools_arr || !cJSON_IsArray(tools_arr)) {
        tools_arr = cJSON_AddArrayToObject(setup_obj, "tools");
    }

    cJSON* fn_decls = nullptr;
    int count = cJSON_GetArraySize(tools_arr);
    for (int i = 0; i < count; ++i) {
        cJSON* item = cJSON_GetArrayItem(tools_arr, i);
        if (item && cJSON_IsObject(item)) {
            cJSON* existing = cJSON_GetObjectItem(item, "functionDeclarations");
            if (existing && cJSON_IsArray(existing)) {
                fn_decls = existing;
                break;
            }
        }
    }

    if (!fn_decls) {
        cJSON* tool_obj = cJSON_CreateObject();
        fn_decls = cJSON_AddArrayToObject(tool_obj, "functionDeclarations");
        cJSON_AddItemToArray(tools_arr, tool_obj);
    }

    return fn_decls;
}

static String get_json_str(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return "";
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsString(item) && item->valuestring) {
        String s(item->valuestring);
        s.trim();
        return s;
    }
    return "";
}

}  // namespace

bool reminders_init() {
    ensure_mutex();
    if (s_reminders_mutex) xSemaphoreTake(s_reminders_mutex, portMAX_DELAY);

    if (!ssd_init()) {
        Serial.println("[Reminders] Cannot initialize: SD card not ready.");
        if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
        return false;
    }

    if (!SD_MMC.exists(REMINDERS_DIR_PATH)) {
        if (!SD_MMC.mkdir(REMINDERS_DIR_PATH)) {
            Serial.printf("[Reminders] Failed to create directory %s\n", REMINDERS_DIR_PATH);
            if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
            return false;
        }
    }

    scan_existing_max_id();
    s_reminders_initialized = true;
    Serial.printf("[Reminders] Initialized (%s, next_id=rem_%lu)\n", REMINDERS_DIR_PATH, (unsigned long)s_next_id);

    if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
    return true;
}

String add_reminder(const String& reminder_name, const String& reminder_text, const String& reminder_date) {
    if (!s_reminders_initialized && !reminders_init()) {
        return "Error: reminders storage not initialized.";
    }

    String name = reminder_name;
    name.trim();
    String text = reminder_text;
    text.trim();
    if (name.length() == 0) {
        return "Error: reminder_name is required.";
    }

    String norm_date;
    if (!normalize_datetime(reminder_date, norm_date)) {
        return "Error: invalid reminder_date format. Use 'YYYY-MM-DD HH:MM:SS'.";
    }

    ensure_mutex();
    if (s_reminders_mutex) xSemaphoreTake(s_reminders_mutex, portMAX_DELAY);

    scan_existing_max_id();
    String id = "rem_" + String(s_next_id++);
    String path = String(REMINDERS_DIR_PATH) + "/" + id + ".json";

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "reminder_id", id.c_str());
    cJSON_AddStringToObject(root, "reminder_name", name.c_str());
    cJSON_AddStringToObject(root, "reminder_text", text.c_str());
    cJSON_AddStringToObject(root, "reminder_date", norm_date.c_str());

    char* json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) {
        if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
        return "Error: failed to serialize reminder JSON.";
    }

    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) {
        cJSON_free(json_str);
        if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
        return "Error: failed to open reminder file for writing.";
    }

    size_t len = strlen(json_str);
    size_t written = f.write((const uint8_t*)json_str, len);
    f.flush();
    f.close();
    cJSON_free(json_str);

    if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);

    if (written != len) {
        return "Error: incomplete write while saving reminder.";
    }

    Serial.printf("[Reminders] Added %s (%s @ %s)\n", id.c_str(), name.c_str(), norm_date.c_str());
    return "Reminder added: ID=" + id + ", Name=" + name + ", Date=" + norm_date;
}

bool remove_reminder(const String& reminder_id) {
    if (!s_reminders_initialized && !reminders_init()) {
        return false;
    }

    String clean_id = sanitize_id(reminder_id);
    if (clean_id.length() == 0) {
        return false;
    }
    String path = String(REMINDERS_DIR_PATH) + "/" + clean_id + ".json";

    ensure_mutex();
    if (s_reminders_mutex) xSemaphoreTake(s_reminders_mutex, portMAX_DELAY);

    bool ok = false;
    if (SD_MMC.exists(path.c_str())) {
        ok = SD_MMC.remove(path.c_str());
    }

    if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);

    Serial.printf("[Reminders] Remove %s (%s)\n", clean_id.c_str(), ok ? "OK" : "NOT FOUND");
    return ok;
}

String list_reminders() {
    if (!s_reminders_initialized && !reminders_init()) {
        return "Error: reminders storage not initialized.";
    }

    ensure_mutex();
    if (s_reminders_mutex) xSemaphoreTake(s_reminders_mutex, portMAX_DELAY);

    File dir = SD_MMC.open(REMINDERS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);
        return "(No reminders found)";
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
                    String id = get_json_str(doc, "reminder_id");
                    if (id.length() == 0) id = fname.substring(0, fname.length() - 5);
                    String name = get_json_str(doc, "reminder_name");
                    String text = get_json_str(doc, "reminder_text");
                    String date = get_json_str(doc, "reminder_date");
                    ++count;
                    out += String(count) + ". ID: " + id + " | Name: " + name + " | Date: " + date;
                    if (text.length() > 0) {
                        out += " | Text: " + text;
                    }
                    out += "\n";
                }
                if (doc) cJSON_Delete(doc);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (s_reminders_mutex) xSemaphoreGive(s_reminders_mutex);

    if (count == 0) {
        return "(No reminders found)";
    }
    return "Active reminders (" + String(count) + "):\n" + out;
}

void reminders_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = get_or_create_function_declarations(setup_obj);

    // 1. add_reminder
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "add_reminder");
        cJSON_AddStringToObject(fn, "description",
                                "Create a reminder that will trigger a notification at reminder_date.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "reminder_name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "Short title for the reminder.");

        cJSON* p_text = cJSON_AddObjectToObject(props, "reminder_text");
        cJSON_AddStringToObject(p_text, "type", "STRING");
        cJSON_AddStringToObject(p_text, "description", "Detailed reminder message.");

        cJSON* p_date = cJSON_AddObjectToObject(props, "reminder_date");
        cJSON_AddStringToObject(p_date, "type", "STRING");
        cJSON_AddStringToObject(p_date, "description",
                                "Target local date and time in 'YYYY-MM-DD HH:MM:SS' format.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("reminder_name"));
        cJSON_AddItemToArray(req, cJSON_CreateString("reminder_text"));
        cJSON_AddItemToArray(req, cJSON_CreateString("reminder_date"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 2. remove_reminder
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "remove_reminder");
        cJSON_AddStringToObject(fn, "description", "Delete an active reminder by its reminder_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "reminder_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "The reminder_id returned by add_reminder or list_reminders (e.g. rem_1).");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("reminder_id"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. list_reminders
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_reminders");
        cJSON_AddStringToObject(fn, "description", "List all active reminders.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }
}

String reminders_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "add_reminder") == 0) {
        return add_reminder(get_json_str(args, "reminder_name"),
                            get_json_str(args, "reminder_text"),
                            get_json_str(args, "reminder_date"));
    }

    if (strcmp(name, "remove_reminder") == 0) {
        String id = get_json_str(args, "reminder_id");
        if (id.length() == 0) return "Error: missing string argument 'reminder_id'";
        bool ok = remove_reminder(id);
        return ok ? ("Reminder '" + id + "' removed.") : ("Error: reminder '" + id + "' not found.");
    }

    if (strcmp(name, "list_reminders") == 0) {
        return list_reminders();
    }

    return String("Error: unknown tool ") + name;
}
