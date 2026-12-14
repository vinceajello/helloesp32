#include "notifications.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdio.h>
#include <time.h>

#include <vector>

#include "internals/audio/audio.h"
#include "internals/ssd/ssd.h"
#include "libraries/webtime/webtime.h"
#include "llm/geminilive.h"
#include "tools/reminders/reminders.h"
#include "tools/timers/timers.h"
#include "ui/face/ui_face.h"

namespace {

static SemaphoreHandle_t s_notif_mutex = nullptr;
static TaskHandle_t s_watchdog_task = nullptr;
static bool s_notif_initialized = false;
static uint32_t s_next_id = 1;
static const uint32_t WATCHDOG_INTERVAL_MS = 1000;
static const uint32_t WATCHDOG_STACK_SIZE = 6144;

static void ensure_mutex() {
    if (s_notif_mutex == nullptr) {
        s_notif_mutex = xSemaphoreCreateMutex();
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

static bool parse_local_datetime(const String& date_str, time_t& out_epoch) {
    String s = date_str;
    s.trim();
    s.replace('T', ' ');
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    int matched = sscanf(s.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se);
    if (matched < 5) {
        return false;
    }
    struct tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    t.tm_isdst = -1;
    time_t epoch = mktime(&t);
    if (epoch == (time_t)-1) {
        return false;
    }
    out_epoch = epoch;
    return true;
}

static void scan_existing_max_id_locked() {
    File dir = SD_MMC.open(NOTIFICATIONS_DIR_PATH);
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
            if (fname.startsWith("ntf_") && fname.endsWith(".json")) {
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

static int count_notifications_locked() {
    File dir = SD_MMC.open(NOTIFICATIONS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return 0;
    }
    int count = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            if (fname.endsWith(".json")) {
                ++count;
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return count;
}

static void refresh_indicator_locked() {
    int count = count_notifications_locked();
    ui_face_set_notification_indicator(count > 0);
}

static bool create_notification_locked(const String& source_type,
                                       const String& source_id,
                                       const String& title,
                                       const String& message,
                                       const String& scheduled_date) {
    scan_existing_max_id_locked();
    String id = "ntf_" + String(s_next_id++);
    String path = String(NOTIFICATIONS_DIR_PATH) + "/" + id + ".json";
    String triggered_date = webtime_get_formatted("%Y-%m-%d %H:%M:%S");

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "notification_id", id.c_str());
    cJSON_AddStringToObject(root, "source_type", source_type.c_str());
    cJSON_AddStringToObject(root, "source_id", source_id.c_str());
    cJSON_AddStringToObject(root, "title", title.c_str());
    cJSON_AddStringToObject(root, "message", message.c_str());
    cJSON_AddStringToObject(root, "scheduled_date", scheduled_date.c_str());
    cJSON_AddStringToObject(root, "triggered_date", triggered_date.c_str());

    char* json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) {
        return false;
    }

    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) {
        cJSON_free(json_str);
        return false;
    }

    size_t len = strlen(json_str);
    size_t written = f.write((const uint8_t*)json_str, len);
    f.flush();
    f.close();
    cJSON_free(json_str);

    if (written == len) {
        Serial.printf("[Notifications] Created %s (%s: %s)\n", id.c_str(), source_type.c_str(), title.c_str());
        return true;
    }
    return false;
}

struct DueItem {
    String id;
    String title;
    String message;
    String scheduled_date;
};

static bool check_due_reminders(time_t now) {
    std::vector<DueItem> due;
    if (SD_MMC.exists(REMINDERS_DIR_PATH)) {
        File dir = SD_MMC.open(REMINDERS_DIR_PATH);
        if (dir && dir.isDirectory()) {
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
                            String rdate = get_json_str(doc, "reminder_date");
                            time_t target_epoch = 0;
                            if (parse_local_datetime(rdate, target_epoch) && target_epoch <= now) {
                                DueItem item;
                                item.id = get_json_str(doc, "reminder_id");
                                if (item.id.length() == 0) item.id = fname.substring(0, fname.length() - 5);
                                item.title = get_json_str(doc, "reminder_name");
                                item.message = get_json_str(doc, "reminder_text");
                                item.scheduled_date = rdate;
                                due.push_back(item);
                            }
                        }
                        if (doc) cJSON_Delete(doc);
                    }
                }
                entry.close();
                entry = dir.openNextFile();
            }
            dir.close();
        } else if (dir) {
            dir.close();
        }
    }

    bool fired = false;
    for (const auto& item : due) {
        if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);
        bool created = create_notification_locked("reminder", item.id, item.title, item.message, item.scheduled_date);
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

        if (created) {
            remove_reminder(item.id);
            fired = true;
        }
    }
    return fired;
}

static bool check_due_timers(time_t now) {
    std::vector<DueItem> due;
    if (SD_MMC.exists(TIMERS_DIR_PATH)) {
        File dir = SD_MMC.open(TIMERS_DIR_PATH);
        if (dir && dir.isDirectory()) {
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
                            String tdate = get_json_str(doc, "timer_date");
                            time_t target_epoch = 0;
                            if (parse_local_datetime(tdate, target_epoch) && target_epoch <= now) {
                                DueItem item;
                                item.id = get_json_str(doc, "timer_id");
                                if (item.id.length() == 0) item.id = fname.substring(0, fname.length() - 5);
                                item.title = get_json_str(doc, "timer_name");
                                if (item.title.length() == 0) item.title = get_json_str(doc, "time_name");
                                item.message = "Timer finished";
                                item.scheduled_date = tdate;
                                due.push_back(item);
                            }
                        }
                        if (doc) cJSON_Delete(doc);
                    }
                }
                entry.close();
                entry = dir.openNextFile();
            }
            dir.close();
        } else if (dir) {
            dir.close();
        }
    }

    bool fired = false;
    for (const auto& item : due) {
        if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);
        bool created = create_notification_locked("timer", item.id, item.title, item.message, item.scheduled_date);
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

        if (created) {
            remove_timer(item.id);
            fired = true;
        }
    }
    return fired;
}

static void notifications_watchdog_task(void* /*param*/) {
    while (true) {
        bool fired_any = false;
        if (webtime_is_synced()) {
            time_t now = time(nullptr);
            if (check_due_reminders(now)) fired_any = true;
            if (check_due_timers(now)) fired_any = true;
        }

        if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);
        refresh_indicator_locked();
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

        if (fired_any && !gemini_live_is_active()) {
            audio_beep(1200, 150);
            vTaskDelay(pdMS_TO_TICKS(100));
            audio_beep(1600, 200);
        }

        vTaskDelay(pdMS_TO_TICKS(WATCHDOG_INTERVAL_MS));
    }
}

static String format_notification_doc(cJSON* doc, const String& fallback_id) {
    String id = get_json_str(doc, "notification_id");
    if (id.length() == 0) id = fallback_id;
    String stype = get_json_str(doc, "source_type");
    String title = get_json_str(doc, "title");
    String msg = get_json_str(doc, "message");
    String sched = get_json_str(doc, "scheduled_date");
    String trig = get_json_str(doc, "triggered_date");

    String out = "ID: " + id;
    if (stype.length() > 0) out += " | Type: " + stype;
    if (title.length() > 0) out += " | Title: " + title;
    if (msg.length() > 0) out += " | Message: " + msg;
    if (sched.length() > 0) out += " | Scheduled: " + sched;
    if (trig.length() > 0) out += " | Triggered: " + trig;
    return out;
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

}  // namespace

bool notifications_init() {
    ensure_mutex();
    if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);

    if (!ssd_init()) {
        Serial.println("[Notifications] Cannot initialize: SD card not ready.");
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
        return false;
    }

    if (!SD_MMC.exists(NOTIFICATIONS_DIR_PATH)) {
        if (!SD_MMC.mkdir(NOTIFICATIONS_DIR_PATH)) {
            Serial.printf("[Notifications] Failed to create directory %s\n", NOTIFICATIONS_DIR_PATH);
            if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
            return false;
        }
    }

    scan_existing_max_id_locked();
    refresh_indicator_locked();
    s_notif_initialized = true;

    if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

    if (s_watchdog_task == nullptr) {
        BaseType_t ok = xTaskCreatePinnedToCore(notifications_watchdog_task,
                                                "notif_wd",
                                                WATCHDOG_STACK_SIZE,
                                                nullptr,
                                                1,
                                                &s_watchdog_task,
                                                0);
        if (ok != pdPASS) {
            Serial.println("[Notifications] Failed to start watchdog task.");
            s_watchdog_task = nullptr;
            return false;
        }
    }

    Serial.printf("[Notifications] Initialized (%s, watchdog running)\n", NOTIFICATIONS_DIR_PATH);
    return true;
}

int notifications_count() {
    if (!s_notif_initialized && !notifications_init()) {
        return 0;
    }
    ensure_mutex();
    if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);
    int count = count_notifications_locked();
    if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
    return count;
}

String read_notification(const String& notification_id) {
    if (!s_notif_initialized && !notifications_init()) {
        return "Error: notifications storage not initialized.";
    }

    String clean_id = sanitize_id(notification_id);

    ensure_mutex();
    if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);

    if (clean_id.length() > 0) {
        String path = String(NOTIFICATIONS_DIR_PATH) + "/" + clean_id + ".json";
        if (!SD_MMC.exists(path.c_str())) {
            if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
            return "Error: notification '" + clean_id + "' not found.";
        }
        File f = SD_MMC.open(path.c_str(), FILE_READ);
        if (!f || f.isDirectory()) {
            if (f) f.close();
            if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
            return "Error: failed to read notification '" + clean_id + "'.";
        }
        String content;
        content.reserve(f.size() + 1);
        while (f.available()) {
            content += (char)f.read();
        }
        f.close();
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

        cJSON* doc = cJSON_Parse(content.c_str());
        if (!doc || !cJSON_IsObject(doc)) {
            if (doc) cJSON_Delete(doc);
            return content;
        }
        String out = format_notification_doc(doc, clean_id);
        cJSON_Delete(doc);
        return out;
    }

    // Read all notifications
    File dir = SD_MMC.open(NOTIFICATIONS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);
        return "(No notifications)";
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
                    ++count;
                    out += String(count) + ". " + format_notification_doc(doc, fname.substring(0, fname.length() - 5)) + "\n";
                }
                if (doc) cJSON_Delete(doc);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

    if (count == 0) {
        return "(No notifications)";
    }
    return "Pending notifications (" + String(count) + "):\n" + out;
}

bool remove_notification(const String& notification_id) {
    if (!s_notif_initialized && !notifications_init()) {
        return false;
    }

    String clean_id = sanitize_id(notification_id);
    if (clean_id.length() == 0) {
        return false;
    }
    String path = String(NOTIFICATIONS_DIR_PATH) + "/" + clean_id + ".json";

    ensure_mutex();
    if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);

    bool ok = false;
    if (SD_MMC.exists(path.c_str())) {
        ok = SD_MMC.remove(path.c_str());
    }
    refresh_indicator_locked();

    if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

    Serial.printf("[Notifications] Remove %s (%s)\n", clean_id.c_str(), ok ? "OK" : "NOT FOUND");
    return ok;
}

int clear_notifications() {
    if (!s_notif_initialized && !notifications_init()) {
        return 0;
    }

    ensure_mutex();
    if (s_notif_mutex) xSemaphoreTake(s_notif_mutex, portMAX_DELAY);

    std::vector<String> paths;
    File dir = SD_MMC.open(NOTIFICATIONS_DIR_PATH);
    if (dir && dir.isDirectory()) {
        File entry = dir.openNextFile();
        while (entry) {
            if (!entry.isDirectory()) {
                String fname = String(entry.name());
                int slash = fname.lastIndexOf('/');
                if (slash >= 0) fname = fname.substring(slash + 1);
                if (fname.endsWith(".json")) {
                    paths.push_back(String(NOTIFICATIONS_DIR_PATH) + "/" + fname);
                }
            }
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    } else if (dir) {
        dir.close();
    }

    int deleted = 0;
    for (const auto& p : paths) {
        if (SD_MMC.remove(p.c_str())) {
            ++deleted;
        }
    }
    refresh_indicator_locked();

    if (s_notif_mutex) xSemaphoreGive(s_notif_mutex);

    Serial.printf("[Notifications] Cleared %d notification(s)\n", deleted);
    return deleted;
}

void notifications_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = get_or_create_function_declarations(setup_obj);

    // 1. read_notification
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_notification");
        cJSON_AddStringToObject(fn, "description",
                                "Read pending notifications. Omit notification_id to list and read all notifications, or pass a specific notification_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "notification_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "Optional notification_id (e.g. ntf_1). Leave empty to read all notifications.");

        cJSON_AddItemToArray(decls, fn);
    }

    // 2. remove_notification
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "remove_notification");
        cJSON_AddStringToObject(fn, "description", "Dismiss and delete a single notification by its notification_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "notification_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "The notification_id to remove (e.g. ntf_1).");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("notification_id"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. clear_notifications
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "clear_notifications");
        cJSON_AddStringToObject(fn, "description", "Dismiss and delete all pending notifications.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }
}

String notifications_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "read_notification") == 0) {
        return read_notification(get_json_str(args, "notification_id"));
    }

    if (strcmp(name, "remove_notification") == 0) {
        String id = get_json_str(args, "notification_id");
        if (id.length() == 0) return "Error: missing string argument 'notification_id'";
        bool ok = remove_notification(id);
        return ok ? ("Notification '" + id + "' removed.") : ("Error: notification '" + id + "' not found.");
    }

    if (strcmp(name, "clear_notifications") == 0) {
        int cleared = clear_notifications();
        return "Cleared " + String(cleared) + " notification(s).";
    }

    return String("Error: unknown tool ") + name;
}
