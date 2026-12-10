#include "notes.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "internals/ssd/ssd.h"

namespace {

static SemaphoreHandle_t s_notes_mutex = nullptr;
static bool s_notes_initialized = false;
static const size_t MAX_NOTE_READ_BYTES = 16384;

static void ensure_mutex() {
    if (s_notes_mutex == nullptr) {
        s_notes_mutex = xSemaphoreCreateMutex();
    }
}

/**
 * @brief Sanitize a note title into a safe flat filename (without directory traversal).
 *        Returns empty string if the resulting name is empty.
 */
static String sanitize_note_name(const String& raw_name) {
    String s = raw_name;
    s.trim();
    if (s.endsWith(".txt") || s.endsWith(".TXT")) {
        s.remove(s.length() - 4);
    }

    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s.charAt(i);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out += c;
        } else if (c == ' ' || c == '.') {
            if (out.length() > 0 && out.charAt(out.length() - 1) != '_') {
                out += '_';
            }
        }
    }
    while (out.endsWith("_")) {
        out.remove(out.length() - 1);
    }
    if (out.length() > 64) {
        out.remove(64);
    }
    return out;
}

static String build_note_path(const String& raw_name) {
    String clean = sanitize_note_name(raw_name);
    if (clean.length() == 0) {
        return "";
    }
    return String(NOTES_DIR_PATH) + "/" + clean + ".txt";
}

/**
 * @brief Find or create the functionDeclarations array inside setup_obj.tools.
 */
static cJSON* get_or_create_function_declarations(cJSON* setup_obj) {
    cJSON* tools_arr = cJSON_GetObjectItem(setup_obj, "tools");
    if (!tools_arr || !cJSON_IsArray(tools_arr)) {
        tools_arr = cJSON_AddArrayToObject(setup_obj, "tools");
    }

    int n = cJSON_GetArraySize(tools_arr);
    for (int i = 0; i < n; ++i) {
        cJSON* item = cJSON_GetArrayItem(tools_arr, i);
        if (item && cJSON_IsObject(item)) {
            cJSON* decls = cJSON_GetObjectItem(item, "functionDeclarations");
            if (decls && cJSON_IsArray(decls)) {
                return decls;
            }
        }
    }

    cJSON* tool_obj = cJSON_CreateObject();
    cJSON_AddItemToArray(tools_arr, tool_obj);
    return cJSON_AddArrayToObject(tool_obj, "functionDeclarations");
}

}  // namespace

bool notes_init() {
    ensure_mutex();
    if (!ssd_init()) {
        Serial.println("[Notes] SSD init failed, cannot initialize notes.");
        return false;
    }

    if (s_notes_mutex) xSemaphoreTake(s_notes_mutex, portMAX_DELAY);

    if (!SD_MMC.exists("/setup")) {
        if (!SD_MMC.mkdir("/setup")) {
            Serial.println("[Notes] Failed to create /setup directory.");
            if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
            return false;
        }
    }

    if (!SD_MMC.exists(NOTES_DIR_PATH)) {
        if (!SD_MMC.mkdir(NOTES_DIR_PATH)) {
            Serial.printf("[Notes] Failed to create %s directory.\n", NOTES_DIR_PATH);
            if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
            return false;
        }
        Serial.printf("[Notes] Created notes directory: %s\n", NOTES_DIR_PATH);
    } else {
        Serial.printf("[Notes] Found notes directory: %s\n", NOTES_DIR_PATH);
    }

    s_notes_initialized = true;
    if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
    return true;
}

String list_notes() {
    ensure_mutex();
    if (!s_notes_initialized && !notes_init()) {
        return "Error: notes storage unavailable.";
    }

    if (s_notes_mutex) xSemaphoreTake(s_notes_mutex, portMAX_DELAY);

    String result;
    File dir = SD_MMC.open(NOTES_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
        return "Error: failed to open notes directory.";
    }

    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = entry.name();
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) {
                fname = fname.substring(slash + 1);
            }
            if (fname.endsWith(".txt") || fname.endsWith(".TXT")) {
                fname.remove(fname.length() - 4);
            }
            if (fname.length() > 0) {
                if (result.length() > 0) result += "\n";
                result += fname;
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
    return (result.length() > 0) ? result : "(No notes found)";
}

String read_note(const String& name) {
    ensure_mutex();
    if (!s_notes_initialized && !notes_init()) {
        return "Error: notes storage unavailable.";
    }

    String path = build_note_path(name);
    if (path.length() == 0) {
        return "Error: invalid note name.";
    }

    if (s_notes_mutex) xSemaphoreTake(s_notes_mutex, portMAX_DELAY);

    if (!SD_MMC.exists(path)) {
        if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
        return "Error: note not found.";
    }

    String result;
    File f = SD_MMC.open(path, FILE_READ);
    if (f && !f.isDirectory()) {
        size_t sz = f.size();
        if (sz > 0) {
            size_t to_read = (sz > MAX_NOTE_READ_BYTES) ? MAX_NOTE_READ_BYTES : sz;
            result.reserve(to_read + 1);
            while (f.available() && result.length() < to_read) {
                result += (char)f.read();
            }
        }
        f.close();
    } else {
        if (f) f.close();
        if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
        return "Error: failed to open note.";
    }

    if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
    result.trim();
    return (result.length() > 0) ? result : "(Note is empty)";
}

bool write_note(const String& name, const String& content, bool append) {
    ensure_mutex();
    if (!s_notes_initialized && !notes_init()) {
        return false;
    }

    String path = build_note_path(name);
    if (path.length() == 0) {
        return false;
    }

    if (s_notes_mutex) xSemaphoreTake(s_notes_mutex, portMAX_DELAY);

    bool do_append = append && SD_MMC.exists(path);
    const char* mode = do_append ? FILE_APPEND : FILE_WRITE;
    File f = SD_MMC.open(path, mode);
    if (!f) {
        Serial.printf("[Notes] Failed to open %s for writing\n", path.c_str());
        if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
        return false;
    }

    bool ok = true;
    if (do_append && f.size() > 0) {
        f.print("\n");
    }
    ok = (f.print(content) == content.length()) || (content.length() == 0);
    f.flush();
    f.close();

    if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);

    Serial.printf("[Notes] %s %u bytes to %s (%s)\n", do_append ? "Appended" : "Wrote",
                  (unsigned)content.length(), path.c_str(), ok ? "OK" : "FAIL");
    return ok;
}

bool remove_note(const String& name) {
    ensure_mutex();
    if (!s_notes_initialized && !notes_init()) {
        return false;
    }

    String path = build_note_path(name);
    if (path.length() == 0) {
        return false;
    }

    if (s_notes_mutex) xSemaphoreTake(s_notes_mutex, portMAX_DELAY);

    if (!SD_MMC.exists(path)) {
        if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);
        Serial.printf("[Notes] Note not found for removal: %s\n", path.c_str());
        return false;
    }

    bool ok = SD_MMC.remove(path);
    if (s_notes_mutex) xSemaphoreGive(s_notes_mutex);

    Serial.printf("[Notes] Removed %s (%s)\n", path.c_str(), ok ? "OK" : "FAIL");
    return ok;
}

void notes_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = get_or_create_function_declarations(setup_obj);

    // 1. list_notes
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_notes");
        cJSON_AddStringToObject(fn, "description", "List all saved note titles in /setup/notes/ on the SD card.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. read_note
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_note");
        cJSON_AddStringToObject(fn, "description", "Read the contents of a saved note by name from /setup/notes/.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The note title/name to read (e.g. 'shopping_list').");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. write_note
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "write_note");
        cJSON_AddStringToObject(fn, "description",
                                "Create, overwrite, or append to a note in /setup/notes/ on the SD card.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The note title/name (e.g. 'shopping_list', 'meeting_notes').");

        cJSON* p_content = cJSON_AddObjectToObject(props, "content");
        cJSON_AddStringToObject(p_content, "type", "STRING");
        cJSON_AddStringToObject(p_content, "description", "The text content to save in the note.");

        cJSON* p_append = cJSON_AddObjectToObject(props, "append");
        cJSON_AddStringToObject(p_append, "type", "BOOLEAN");
        cJSON_AddStringToObject(p_append, "description",
                                "If true, appends content on a new line. If false (default), overwrites the note.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));
        cJSON_AddItemToArray(req, cJSON_CreateString("content"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 4. remove_note
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "remove_note");
        cJSON_AddStringToObject(fn, "description", "Delete a saved note by name from /setup/notes/ on the SD card.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The note title/name to delete (e.g. 'shopping_list').");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));

        cJSON_AddItemToArray(decls, fn);
    }
}

String notes_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "list_notes") == 0) {
        return list_notes();
    }

    if (strcmp(name, "read_note") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for read_note";
        }
        cJSON* name_obj = cJSON_GetObjectItem(args, "name");
        if (!name_obj || !cJSON_IsString(name_obj) || !name_obj->valuestring) {
            return "Error: missing string argument 'name'";
        }
        return read_note(String(name_obj->valuestring));
    }

    if (strcmp(name, "write_note") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for write_note";
        }
        cJSON* name_obj = cJSON_GetObjectItem(args, "name");
        if (!name_obj || !cJSON_IsString(name_obj) || !name_obj->valuestring) {
            return "Error: missing string argument 'name'";
        }
        cJSON* content_obj = cJSON_GetObjectItem(args, "content");
        if (!content_obj || !cJSON_IsString(content_obj) || !content_obj->valuestring) {
            return "Error: missing string argument 'content'";
        }
        bool append = false;
        cJSON* append_obj = cJSON_GetObjectItem(args, "append");
        if (append_obj && cJSON_IsBool(append_obj)) {
            append = cJSON_IsTrue(append_obj);
        }

        bool ok = write_note(String(name_obj->valuestring), String(content_obj->valuestring), append);
        return ok ? "Note saved successfully." : "Error: failed to write note.";
    }

    if (strcmp(name, "remove_note") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for remove_note";
        }
        cJSON* name_obj = cJSON_GetObjectItem(args, "name");
        if (!name_obj || !cJSON_IsString(name_obj) || !name_obj->valuestring) {
            return "Error: missing string argument 'name'";
        }
        bool ok = remove_note(String(name_obj->valuestring));
        return ok ? "Note removed successfully." : "Error: note not found or failed to remove.";
    }

    return String("Error: unknown tool ") + name;
}
