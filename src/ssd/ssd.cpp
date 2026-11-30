#include "ssd.h"

#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cstring>

namespace {

enum class SsdCmdType {
    INIT,
    READ_SETUP_VARS,
    GET_STORAGE_INFO,
    STAT_PATH,
    STAT_HANDLE,
    LIST_DIR_BY_HANDLE,
    READ_FILE_RANGE,
    READ_FILE_PATH,
    CREATE_OBJECT,
    WRITE_FILE_CHUNK,
    FINISH_WRITE,
    DELETE_OBJECT,
    RENAME_OBJECT,
};

struct SsdIndexEntry {
    uint32_t handle = SSD_INVALID_HANDLE;
    uint32_t parent_handle = SSD_ROOT_HANDLE;
    String path;
    String name;
    bool is_dir = false;
    uint64_t size = 0;
    time_t mtime = 0;
    bool children_indexed = false;
};

struct SsdRequest {
    SsdCmdType cmd;
    SemaphoreHandle_t done_sem = nullptr;
    bool ok = false;

    const char* path = nullptr;
    const char* name = nullptr;
    uint32_t handle = SSD_INVALID_HANDLE;
    uint32_t parent_handle = SSD_ROOT_HANDLE;
    uint32_t new_parent_handle = SSD_ROOT_HANDLE;
    bool is_dir = false;
    bool truncate_first = false;
    bool notify_mtp = false;

    uint64_t offset = 0;
    uint8_t* read_buf = nullptr;
    const uint8_t* write_buf = nullptr;
    size_t len = 0;
    size_t* out_read = nullptr;
    uint32_t* out_handle = nullptr;

    uint64_t* total_bytes = nullptr;
    uint64_t* free_bytes = nullptr;
    SsdObjectInfo* out_info = nullptr;
    std::vector<SsdObjectInfo>* out_list = nullptr;
    std::map<String, String>* out_vars = nullptr;
};

// Actor-private state (only touched by ssd_actor_task)
static bool s_sd_mounted = false;
static uint32_t s_next_handle = 1;
static std::map<uint32_t, SsdIndexEntry> s_entries;
static std::map<String, uint32_t> s_path_to_handle;
static ssd_mtp_event_cb_t s_mtp_cb = nullptr;

static QueueHandle_t s_req_queue = nullptr;
static TaskHandle_t s_actor_task = nullptr;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static void emit_mtp_event(uint16_t event_code, uint32_t handle) {
    ssd_mtp_event_cb_t cb = s_mtp_cb;
    if (cb && handle != SSD_INVALID_HANDLE) {
        cb(event_code, handle);
    }
}

static String normalize_path(const char* raw) {
    if (!raw || raw[0] == '\0') {
        return "/";
    }
    String p(raw);
    if (!p.startsWith("/")) {
        p = "/" + p;
    }
    while (p.length() > 1 && p.endsWith("/")) {
        p.remove(p.length() - 1);
    }
    return p;
}

static String join_path(const String& parent, const String& name) {
    if (parent == "/") {
        return "/" + name;
    }
    return parent + "/" + name;
}

static String base_name_of(const String& path) {
    if (path == "/") {
        return "/";
    }
    int idx = path.lastIndexOf('/');
    return (idx >= 0) ? path.substring(idx + 1) : path;
}

static String parent_path_of(const String& path) {
    if (path == "/") {
        return "/";
    }
    int idx = path.lastIndexOf('/');
    if (idx <= 0) {
        return "/";
    }
    return path.substring(0, idx);
}

static SsdObjectInfo to_public_info(const SsdIndexEntry& e) {
    SsdObjectInfo info;
    info.handle = e.handle;
    info.parent_handle = e.parent_handle;
    info.path = e.path;
    info.name = e.name;
    info.is_dir = e.is_dir;
    info.size = e.size;
    info.mtime = e.mtime;
    return info;
}

static void init_root_entry() {
    s_entries.clear();
    s_path_to_handle.clear();
    s_next_handle = 1;

    SsdIndexEntry root;
    root.handle = SSD_ROOT_HANDLE;
    root.parent_handle = 0;
    root.path = "/";
    root.name = "/";
    root.is_dir = true;
    root.size = 0;
    root.mtime = 0;
    root.children_indexed = false;
    s_entries[SSD_ROOT_HANDLE] = root;
    s_path_to_handle["/"] = SSD_ROOT_HANDLE;
}

static uint32_t upsert_entry(uint32_t parent_handle, const String& path, const String& name, bool is_dir, uint64_t size, time_t mtime) {
    auto it = s_path_to_handle.find(path);
    if (it != s_path_to_handle.end()) {
        uint32_t h = it->second;
        auto& e = s_entries[h];
        e.parent_handle = parent_handle;
        e.name = name;
        e.is_dir = is_dir;
        e.size = size;
        e.mtime = mtime;
        return h;
    }

    uint32_t h = s_next_handle++;
    if (s_next_handle == SSD_ROOT_HANDLE || s_next_handle == SSD_INVALID_HANDLE) {
        s_next_handle = 1;
    }

    SsdIndexEntry e;
    e.handle = h;
    e.parent_handle = parent_handle;
    e.path = path;
    e.name = name;
    e.is_dir = is_dir;
    e.size = size;
    e.mtime = mtime;
    e.children_indexed = false;
    s_entries[h] = e;
    s_path_to_handle[path] = h;
    return h;
}

static void remove_subtree_from_index(uint32_t handle) {
    auto it = s_entries.find(handle);
    if (it == s_entries.end() || handle == SSD_ROOT_HANDLE) {
        return;
    }
    String prefix = it->second.path;
    std::vector<uint32_t> to_erase;
    for (const auto& kv : s_entries) {
        if (kv.first == SSD_ROOT_HANDLE) {
            continue;
        }
        if (kv.first == handle || kv.second.path.startsWith(prefix + "/")) {
            to_erase.push_back(kv.first);
        }
    }
    for (uint32_t h : to_erase) {
        auto e_it = s_entries.find(h);
        if (e_it != s_entries.end()) {
            s_path_to_handle.erase(e_it->second.path);
            s_entries.erase(e_it);
        }
    }
}

static uint32_t ensure_path_indexed(const String& norm_path) {
    auto it = s_path_to_handle.find(norm_path);
    if (it != s_path_to_handle.end()) {
        return it->second;
    }
    if (norm_path == "/") {
        return SSD_ROOT_HANDLE;
    }

    String ppath = parent_path_of(norm_path);
    uint32_t parent_h = ensure_path_indexed(ppath);
    if (parent_h == SSD_INVALID_HANDLE) {
        return SSD_INVALID_HANDLE;
    }

    File f = SD_MMC.open(norm_path.c_str(), FILE_READ);
    if (!f) {
        return SSD_INVALID_HANDLE;
    }
    bool is_dir = f.isDirectory();
    uint64_t sz = is_dir ? 0 : static_cast<uint64_t>(f.size());
    time_t mt = f.getLastWrite();
    f.close();

    return upsert_entry(parent_h, norm_path, base_name_of(norm_path), is_dir, sz, mt);
}

static bool actor_mount_sd() {
    if (s_sd_mounted) {
        return true;
    }
    if (!SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN)) {
        Serial.println("[SSD] Failed to configure SD_MMC pins.");
        return false;
    }
    if (!SD_MMC.begin("/sdcard", true)) {
        Serial.println("[SSD] SD_MMC mount failed!");
        return false;
    }
    if (SD_MMC.cardType() == CARD_NONE) {
        Serial.println("[SSD] No SD card detected.");
        SD_MMC.end();
        return false;
    }
    s_sd_mounted = true;
    init_root_entry();
    Serial.printf("[SSD] SD card initialized (size: %llu MB).\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
    return true;
}

static bool parse_setup_line(String line, String& key, String& value) {
    line.trim();
    if (line.length() == 0 || line.startsWith("#") || line.startsWith(";") || line.startsWith("//")) {
        return false;
    }
    int sep = line.indexOf('=');
    if (sep <= 0) {
        return false;
    }
    key = line.substring(0, sep);
    key.trim();
    if (key.length() == 0) {
        return false;
    }
    value = line.substring(sep + 1);
    value.trim();
    if (value.length() >= 2) {
        char first = value.charAt(0);
        char last = value.charAt(value.length() - 1);
        if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) {
            value = value.substring(1, value.length() - 1);
        }
    }
    return true;
}

static bool actor_read_setup_vars(const char* path, std::map<String, String>& variables) {
    variables.clear();
    if (!path || path[0] == '\0' || !actor_mount_sd()) {
        return false;
    }
    File file = SD_MMC.open(path, FILE_READ);
    if (!file || file.isDirectory()) {
        if (file) file.close();
        return false;
    }
    bool first_line = true;
    while (file.available()) {
        String line = file.readStringUntil('\n');
        if (first_line) {
            first_line = false;
            if (line.startsWith("\xEF\xBB\xBF")) {
                line.remove(0, 3);
            }
        }
        String key, value;
        if (parse_setup_line(line, key, value)) {
            variables[key] = value;
        }
    }
    file.close();
    Serial.printf("[SSD] Loaded %u setup variable(s) from %s.\n", static_cast<unsigned int>(variables.size()), path);
    return true;
}

static bool actor_list_dir(uint32_t parent_handle, std::vector<SsdObjectInfo>& out_entries) {
    out_entries.clear();
    if (!actor_mount_sd()) {
        return false;
    }
    auto p_it = s_entries.find(parent_handle);
    if (p_it == s_entries.end() || !p_it->second.is_dir) {
        return false;
    }
    String parent_path = p_it->second.path;

    File dir = SD_MMC.open(parent_path.c_str(), FILE_READ);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return false;
    }

    File entry = dir.openNextFile();
    while (entry) {
        String full_path = normalize_path(entry.path());
        // Some Arduino-ESP32 cores return relative or full path; ensure it's under parent_path
        String name = base_name_of(full_path);
        if (name.length() > 0 && name != "." && name != "..") {
            String canonical = join_path(parent_path, name);
            bool is_dir = entry.isDirectory();
            uint64_t sz = is_dir ? 0 : static_cast<uint64_t>(entry.size());
            time_t mt = entry.getLastWrite();
            uint32_t h = upsert_entry(parent_handle, canonical, name, is_dir, sz, mt);
            out_entries.push_back(to_public_info(s_entries[h]));
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    s_entries[parent_handle].children_indexed = true;
    return true;
}

static bool delete_recursive_sd(const String& path, bool is_dir) {
    if (!is_dir) {
        return SD_MMC.remove(path.c_str());
    }
    File dir = SD_MMC.open(path.c_str(), FILE_READ);
    if (!dir) {
        return false;
    }
    std::vector<std::pair<String, bool>> children;
    File entry = dir.openNextFile();
    while (entry) {
        String name = base_name_of(normalize_path(entry.path()));
        if (name.length() > 0 && name != "." && name != "..") {
            children.push_back({join_path(path, name), entry.isDirectory()});
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    for (const auto& c : children) {
        if (!delete_recursive_sd(c.first, c.second)) {
            return false;
        }
    }
    return SD_MMC.rmdir(path.c_str());
}

static void handle_request(SsdRequest* req) {
    switch (req->cmd) {
        case SsdCmdType::INIT: {
            req->ok = actor_mount_sd();
            break;
        }
        case SsdCmdType::READ_SETUP_VARS: {
            req->ok = actor_read_setup_vars(req->path, *req->out_vars);
            break;
        }
        case SsdCmdType::GET_STORAGE_INFO: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            uint64_t total = SD_MMC.totalBytes();
            uint64_t used = SD_MMC.usedBytes();
            if (req->total_bytes) *req->total_bytes = total;
            if (req->free_bytes) *req->free_bytes = (total >= used) ? (total - used) : 0;
            req->ok = true;
            break;
        }
        case SsdCmdType::STAT_PATH: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            uint32_t h = ensure_path_indexed(normalize_path(req->path));
            if (h == SSD_INVALID_HANDLE) {
                req->ok = false;
                break;
            }
            if (req->out_info) *req->out_info = to_public_info(s_entries[h]);
            req->ok = true;
            break;
        }
        case SsdCmdType::STAT_HANDLE: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            if (it == s_entries.end()) {
                req->ok = false;
                break;
            }
            if (req->out_info) *req->out_info = to_public_info(it->second);
            req->ok = true;
            break;
        }
        case SsdCmdType::LIST_DIR_BY_HANDLE: {
            req->ok = actor_list_dir(req->parent_handle, *req->out_list);
            break;
        }
        case SsdCmdType::READ_FILE_RANGE: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            if (it == s_entries.end() || it->second.is_dir) {
                req->ok = false;
                break;
            }
            File f = SD_MMC.open(it->second.path.c_str(), FILE_READ);
            if (!f) {
                req->ok = false;
                break;
            }
            if (req->offset > 0 && !f.seek(req->offset)) {
                f.close();
                req->ok = false;
                break;
            }
            size_t n = f.read(req->read_buf, req->len);
            f.close();
            if (req->out_read) *req->out_read = n;
            req->ok = true;
            break;
        }
        case SsdCmdType::READ_FILE_PATH: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            String p = normalize_path(req->path);
            File f = SD_MMC.open(p.c_str(), FILE_READ);
            if (!f || f.isDirectory()) {
                if (f) f.close();
                req->ok = false;
                break;
            }
            if (req->offset > 0 && !f.seek(req->offset)) {
                f.close();
                req->ok = false;
                break;
            }
            size_t n = f.read(req->read_buf, req->len);
            f.close();
            if (req->out_read) *req->out_read = n;
            req->ok = true;
            break;
        }
        case SsdCmdType::CREATE_OBJECT: {
            if (!actor_mount_sd() || !req->name || req->name[0] == '\0') {
                req->ok = false;
                break;
            }
            auto p_it = s_entries.find(req->parent_handle);
            if (p_it == s_entries.end() || !p_it->second.is_dir) {
                req->ok = false;
                break;
            }
            String full = join_path(p_it->second.path, String(req->name));
            bool existed = SD_MMC.exists(full.c_str());
            if (req->is_dir) {
                if (!existed && !SD_MMC.mkdir(full.c_str())) {
                    req->ok = false;
                    break;
                }
            } else {
                File f = SD_MMC.open(full.c_str(), FILE_WRITE);
                if (!f) {
                    req->ok = false;
                    break;
                }
                f.close();
            }
            uint32_t h = upsert_entry(req->parent_handle, full, String(req->name), req->is_dir, 0, 0);
            if (req->out_handle) *req->out_handle = h;
            req->ok = true;
            if (req->notify_mtp) {
                emit_mtp_event(existed ? SSD_MTP_EVENT_OBJECT_INFO_CHANGED : SSD_MTP_EVENT_OBJECT_ADDED, h);
            }
            break;
        }
        case SsdCmdType::WRITE_FILE_CHUNK: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            if (it == s_entries.end() || it->second.is_dir) {
                req->ok = false;
                break;
            }
            const char* mode = req->truncate_first ? FILE_WRITE : "r+";
            File f = SD_MMC.open(it->second.path.c_str(), mode);
            if (!f && !req->truncate_first) {
                f = SD_MMC.open(it->second.path.c_str(), FILE_WRITE);
            }
            if (!f) {
                req->ok = false;
                break;
            }
            if (!req->truncate_first && req->offset > 0 && !f.seek(req->offset)) {
                f.close();
                req->ok = false;
                break;
            }
            size_t written = (req->len > 0 && req->write_buf) ? f.write(req->write_buf, req->len) : 0;
            it->second.size = static_cast<uint64_t>(f.size());
            f.close();
            req->ok = (written == req->len);
            break;
        }
        case SsdCmdType::FINISH_WRITE: {
            if (!actor_mount_sd()) {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            if (it == s_entries.end()) {
                req->ok = false;
                break;
            }
            File f = SD_MMC.open(it->second.path.c_str(), FILE_READ);
            if (f) {
                it->second.size = it->second.is_dir ? 0 : static_cast<uint64_t>(f.size());
                it->second.mtime = f.getLastWrite();
                f.close();
            }
            req->ok = true;
            if (req->notify_mtp) {
                emit_mtp_event(SSD_MTP_EVENT_OBJECT_INFO_CHANGED, req->handle);
            }
            break;
        }
        case SsdCmdType::DELETE_OBJECT: {
            if (!actor_mount_sd() || req->handle == SSD_ROOT_HANDLE) {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            if (it == s_entries.end()) {
                req->ok = false;
                break;
            }
            String path = it->second.path;
            bool is_dir = it->second.is_dir;
            if (!delete_recursive_sd(path, is_dir)) {
                req->ok = false;
                break;
            }
            remove_subtree_from_index(req->handle);
            req->ok = true;
            if (req->notify_mtp) {
                emit_mtp_event(SSD_MTP_EVENT_OBJECT_REMOVED, req->handle);
            }
            break;
        }
        case SsdCmdType::RENAME_OBJECT: {
            if (!actor_mount_sd() || req->handle == SSD_ROOT_HANDLE || !req->name || req->name[0] == '\0') {
                req->ok = false;
                break;
            }
            auto it = s_entries.find(req->handle);
            auto p_it = s_entries.find(req->new_parent_handle);
            if (it == s_entries.end() || p_it == s_entries.end() || !p_it->second.is_dir) {
                req->ok = false;
                break;
            }
            String old_path = it->second.path;
            String new_path = join_path(p_it->second.path, String(req->name));
            if (old_path == new_path) {
                req->ok = true;
                break;
            }
            if (!SD_MMC.rename(old_path.c_str(), new_path.c_str())) {
                req->ok = false;
                break;
            }
            s_path_to_handle.erase(old_path);
            it->second.path = new_path;
            it->second.name = String(req->name);
            it->second.parent_handle = req->new_parent_handle;
            s_path_to_handle[new_path] = req->handle;
            req->ok = true;
            if (req->notify_mtp) {
                emit_mtp_event(SSD_MTP_EVENT_OBJECT_INFO_CHANGED, req->handle);
            }
            break;
        }
    }
}

static void ssd_actor_task(void* arg) {
    (void)arg;
    SsdRequest* req = nullptr;
    for (;;) {
        if (xQueueReceive(s_req_queue, &req, portMAX_DELAY) == pdTRUE && req) {
            handle_request(req);
            xSemaphoreGive(req->done_sem);
        }
    }
}

static void ensure_actor_started() {
    if (s_actor_task != nullptr) {
        return;
    }
    portENTER_CRITICAL(&s_init_mux);
    if (s_actor_task == nullptr) {
        s_req_queue = xQueueCreate(16, sizeof(SsdRequest*));
        xTaskCreatePinnedToCore(ssd_actor_task, "ssd_actor", 6144, nullptr, 5, &s_actor_task, 1);
    }
    portEXIT_CRITICAL(&s_init_mux);
}

static bool dispatch_request(SsdRequest& req) {
    ensure_actor_started();
    StaticSemaphore_t sem_buf;
    req.done_sem = xSemaphoreCreateBinaryStatic(&sem_buf);
    SsdRequest* ptr = &req;
    if (xQueueSend(s_req_queue, &ptr, portMAX_DELAY) != pdTRUE) {
        vSemaphoreDelete(req.done_sem);
        return false;
    }
    xSemaphoreTake(req.done_sem, portMAX_DELAY);
    vSemaphoreDelete(req.done_sem);
    return req.ok;
}

}  // namespace

void ssd_set_mtp_event_callback(ssd_mtp_event_cb_t cb) {
    s_mtp_cb = cb;
}

bool ssd_init() {
    SsdRequest req;
    req.cmd = SsdCmdType::INIT;
    return dispatch_request(req);
}

bool ssd_read_setup_variables(std::map<String, String>& variables, const char* path) {
    SsdRequest req;
    req.cmd = SsdCmdType::READ_SETUP_VARS;
    req.path = path;
    req.out_vars = &variables;
    return dispatch_request(req);
}

String ssd_read_setup_variable(const char* key, const String& default_value, const char* path) {
    if (!key || key[0] == '\0') {
        return default_value;
    }
    std::map<String, String> variables;
    if (!ssd_read_setup_variables(variables, path)) {
        return default_value;
    }
    auto it = variables.find(String(key));
    return (it != variables.end()) ? it->second : default_value;
}

bool ssd_get_storage_info(uint64_t* total_bytes, uint64_t* free_bytes) {
    SsdRequest req;
    req.cmd = SsdCmdType::GET_STORAGE_INFO;
    req.total_bytes = total_bytes;
    req.free_bytes = free_bytes;
    return dispatch_request(req);
}

bool ssd_stat_path(const char* path, SsdObjectInfo* info) {
    SsdRequest req;
    req.cmd = SsdCmdType::STAT_PATH;
    req.path = path;
    req.out_info = info;
    return dispatch_request(req);
}

bool ssd_stat_handle(uint32_t handle, SsdObjectInfo* info) {
    SsdRequest req;
    req.cmd = SsdCmdType::STAT_HANDLE;
    req.handle = handle;
    req.out_info = info;
    return dispatch_request(req);
}

bool ssd_list_dir_by_handle(uint32_t parent_handle, std::vector<SsdObjectInfo>& out_entries) {
    SsdRequest req;
    req.cmd = SsdCmdType::LIST_DIR_BY_HANDLE;
    req.parent_handle = parent_handle;
    req.out_list = &out_entries;
    return dispatch_request(req);
}

bool ssd_read_file_range(uint32_t handle, uint64_t offset, uint8_t* buf, size_t len, size_t* out_read) {
    SsdRequest req;
    req.cmd = SsdCmdType::READ_FILE_RANGE;
    req.handle = handle;
    req.offset = offset;
    req.read_buf = buf;
    req.len = len;
    req.out_read = out_read;
    return dispatch_request(req);
}

bool ssd_read_file_path(const char* path, uint64_t offset, uint8_t* buf, size_t len, size_t* out_read) {
    SsdRequest req;
    req.cmd = SsdCmdType::READ_FILE_PATH;
    req.path = path;
    req.offset = offset;
    req.read_buf = buf;
    req.len = len;
    req.out_read = out_read;
    return dispatch_request(req);
}

bool ssd_create_object(uint32_t parent_handle, const char* name, bool is_dir, uint32_t* out_handle, bool notify_mtp) {
    SsdRequest req;
    req.cmd = SsdCmdType::CREATE_OBJECT;
    req.parent_handle = parent_handle;
    req.name = name;
    req.is_dir = is_dir;
    req.out_handle = out_handle;
    req.notify_mtp = notify_mtp;
    return dispatch_request(req);
}

bool ssd_write_file_chunk(uint32_t handle, uint64_t offset, const uint8_t* buf, size_t len, bool truncate_first, bool notify_mtp) {
    SsdRequest req;
    req.cmd = SsdCmdType::WRITE_FILE_CHUNK;
    req.handle = handle;
    req.offset = offset;
    req.write_buf = buf;
    req.len = len;
    req.truncate_first = truncate_first;
    req.notify_mtp = notify_mtp;
    return dispatch_request(req);
}

bool ssd_finish_write(uint32_t handle, bool notify_mtp) {
    SsdRequest req;
    req.cmd = SsdCmdType::FINISH_WRITE;
    req.handle = handle;
    req.notify_mtp = notify_mtp;
    return dispatch_request(req);
}

bool ssd_delete_object(uint32_t handle, bool notify_mtp) {
    SsdRequest req;
    req.cmd = SsdCmdType::DELETE_OBJECT;
    req.handle = handle;
    req.notify_mtp = notify_mtp;
    return dispatch_request(req);
}

bool ssd_rename_object(uint32_t handle, uint32_t new_parent_handle, const char* new_name, bool notify_mtp) {
    SsdRequest req;
    req.cmd = SsdCmdType::RENAME_OBJECT;
    req.handle = handle;
    req.new_parent_handle = new_parent_handle;
    req.name = new_name;
    req.notify_mtp = notify_mtp;
    return dispatch_request(req);
}
