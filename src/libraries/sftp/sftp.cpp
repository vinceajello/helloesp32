#include "sftp.h"

#include <ESPmDNS.h>
#include <SD_MMC.h>
#include <WiFi.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <libssh/libssh.h>
#include <libssh/server.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <vector>

#include "internals/ssd/ssd.h"
#include "libssh_esp32.h"


namespace {

static const char* VFS_ROOT = "/sdcard";
static const char* HOST_KEY_SD_PATH = "/setup/ssh_host_ed25519_key";
static const uint32_t MAX_SFTP_PACKET_LEN = 65536 + 1024;
static const uint32_t MAX_READ_CHUNK = 32768;
static const size_t MAX_HANDLES = 16;
static const uint32_t SFTP_ACCEPT_STACK = 12288;
static const uint32_t SFTP_CLIENT_STACK = 28672;
static const int MAX_CLIENT_SESSIONS = 3;

// SFTP v3 packet types
enum SftpPacketType : uint8_t {
    SSH_FXP_INIT = 1,
    SSH_FXP_VERSION = 2,
    SSH_FXP_OPEN = 3,
    SSH_FXP_CLOSE = 4,
    SSH_FXP_READ = 5,
    SSH_FXP_WRITE = 6,
    SSH_FXP_LSTAT = 7,
    SSH_FXP_FSTAT = 8,
    SSH_FXP_SETSTAT = 9,
    SSH_FXP_FSETSTAT = 10,
    SSH_FXP_OPENDIR = 11,
    SSH_FXP_READDIR = 12,
    SSH_FXP_REMOVE = 13,
    SSH_FXP_MKDIR = 14,
    SSH_FXP_RMDIR = 15,
    SSH_FXP_REALPATH = 16,
    SSH_FXP_STAT = 17,
    SSH_FXP_RENAME = 18,
    SSH_FXP_STATUS = 101,
    SSH_FXP_HANDLE = 102,
    SSH_FXP_DATA = 103,
    SSH_FXP_NAME = 104,
    SSH_FXP_ATTRS = 105,
};

// SFTP v3 status codes
enum SftpStatus : uint32_t {
    SSH_FX_OK = 0,
    SSH_FX_EOF = 1,
    SSH_FX_NO_SUCH_FILE = 2,
    SSH_FX_PERMISSION_DENIED = 3,
    SSH_FX_FAILURE = 4,
    SSH_FX_BAD_MESSAGE = 5,
    SSH_FX_OP_UNSUPPORTED = 8,
};

// SFTP v3 open pflags
enum SftpOpenFlags : uint32_t {
    SSH_FXF_READ = 0x00000001,
    SSH_FXF_WRITE = 0x00000002,
    SSH_FXF_APPEND = 0x00000004,
    SSH_FXF_CREAT = 0x00000008,
    SSH_FXF_TRUNC = 0x00000010,
    SSH_FXF_EXCL = 0x00000020,
};

// SFTP v3 attribute flags
enum SftpAttrFlags : uint32_t {
    SSH_FILEXFER_ATTR_SIZE = 0x00000001,
    SSH_FILEXFER_ATTR_UIDGID = 0x00000002,
    SSH_FILEXFER_ATTR_PERMISSIONS = 0x00000004,
    SSH_FILEXFER_ATTR_ACMODTIME = 0x00000008,
};

struct SftpHandle {
    bool in_use = false;
    bool is_dir = false;
    bool append_mode = false;
    uint32_t gen = 0;
    int fd = -1;
    DIR* dir = nullptr;
    String path;
};

struct SftpAttrInfo {
    uint64_t size = 0;
    uint32_t perms = 0644 | S_IFREG;
    uint32_t atime = 0;
    uint32_t mtime = 0;
    bool is_dir = false;
};

static String s_username;
static String s_password;
static String s_mdns_host = "pix";
static uint16_t s_port = 22;
static TaskHandle_t s_task_handle = nullptr;
static volatile bool s_running = false;
static volatile bool s_stop_requested = false;
static int s_active_sessions = 0;
static portMUX_TYPE s_session_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_libssh_initialized = false;

// ---- Big-endian buffer reader / writer ----

class ByteReader {
   public:
    ByteReader(const uint8_t* data, size_t len) : _data(data), _len(len), _pos(0) {}

    bool read_u8(uint8_t& out) {
        if (_pos + 1 > _len) return false;
        out = _data[_pos++];
        return true;
    }

    bool read_u32(uint32_t& out) {
        if (_pos + 4 > _len) return false;
        out = (static_cast<uint32_t>(_data[_pos]) << 24) | (static_cast<uint32_t>(_data[_pos + 1]) << 16) |
              (static_cast<uint32_t>(_data[_pos + 2]) << 8) | static_cast<uint32_t>(_data[_pos + 3]);
        _pos += 4;
        return true;
    }

    bool read_u64(uint64_t& out) {
        uint32_t hi = 0;
        uint32_t lo = 0;
        if (!read_u32(hi) || !read_u32(lo)) return false;
        out = (static_cast<uint64_t>(hi) << 32) | lo;
        return true;
    }

    bool read_string(String& out) {
        uint32_t slen = 0;
        if (!read_u32(slen)) return false;
        if (slen > _len - _pos) return false;
        out = "";
        out.reserve(slen);
        for (uint32_t i = 0; i < slen; ++i) {
            out += static_cast<char>(_data[_pos + i]);
        }
        _pos += slen;
        return true;
    }

    bool read_bytes_view(const uint8_t*& out_ptr, uint32_t& out_len) {
        if (!read_u32(out_len)) return false;
        if (out_len > _len - _pos) return false;
        out_ptr = _data + _pos;
        _pos += out_len;
        return true;
    }

    bool skip(size_t n) {
        if (n > _len - _pos) return false;
        _pos += n;
        return true;
    }

   private:
    const uint8_t* _data;
    size_t _len;
    size_t _pos;
};

class ByteWriter {
   public:
    explicit ByteWriter(std::vector<uint8_t>& buf) : _buf(buf) {
        _buf.clear();
        // Reserve 4 bytes for packet length header
        _buf.resize(4, 0);
    }

    void write_u8(uint8_t v) { _buf.push_back(v); }

    void write_u32(uint32_t v) {
        _buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        _buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        _buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        _buf.push_back(static_cast<uint8_t>(v & 0xFF));
    }

    void write_u64(uint64_t v) {
        write_u32(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
        write_u32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    }

    void write_bytes(const uint8_t* data, uint32_t len) {
        write_u32(len);
        if (len > 0 && data != nullptr) {
            _buf.insert(_buf.end(), data, data + len);
        }
    }

    void write_string(const char* s) {
        uint32_t len = s ? static_cast<uint32_t>(strlen(s)) : 0;
        write_bytes(reinterpret_cast<const uint8_t*>(s), len);
    }

    void write_string(const String& s) { write_bytes(reinterpret_cast<const uint8_t*>(s.c_str()), static_cast<uint32_t>(s.length())); }

    void write_attrs(const SftpAttrInfo& attr) {
        uint32_t flags = SSH_FILEXFER_ATTR_SIZE | SSH_FILEXFER_ATTR_UIDGID | SSH_FILEXFER_ATTR_PERMISSIONS | SSH_FILEXFER_ATTR_ACMODTIME;
        write_u32(flags);
        write_u64(attr.size);
        write_u32(0);  // uid
        write_u32(0);  // gid
        write_u32(attr.perms);
        write_u32(attr.atime);
        write_u32(attr.mtime);
    }

    void finalize() {
        uint32_t pkt_len = static_cast<uint32_t>(_buf.size() - 4);
        _buf[0] = static_cast<uint8_t>((pkt_len >> 24) & 0xFF);
        _buf[1] = static_cast<uint8_t>((pkt_len >> 16) & 0xFF);
        _buf[2] = static_cast<uint8_t>((pkt_len >> 8) & 0xFF);
        _buf[3] = static_cast<uint8_t>(pkt_len & 0xFF);
    }

   private:
    std::vector<uint8_t>& _buf;
};

// ---- Helpers ----

static bool constant_time_equals(const char* a, const String& b) {
    if (!a) return false;
    size_t la = strlen(a);
    size_t lb = b.length();
    size_t max_len = std::max(la, lb);
    uint8_t diff = (la == lb) ? 0 : 1;
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t ca = (i < la) ? static_cast<uint8_t>(a[i]) : 0;
        uint8_t cb = (i < lb) ? static_cast<uint8_t>(b.charAt(i)) : 0;
        diff |= (ca ^ cb);
    }
    return diff == 0;
}

static String normalize_sftp_path(const String& raw) {
    if (raw.length() == 0 || raw == ".") {
        return "/";
    }

    std::vector<String> parts;
    size_t i = 0;
    size_t n = raw.length();
    while (i < n) {
        while (i < n && raw.charAt(i) == '/') {
            ++i;
        }
        if (i >= n) break;
        size_t j = i;
        while (j < n && raw.charAt(j) != '/') {
            ++j;
        }
        String seg = raw.substring(i, j);
        if (seg == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else if (seg.length() > 0 && seg != ".") {
            parts.push_back(seg);
        }
        i = j;
    }

    if (parts.empty()) {
        return "/";
    }

    String out;
    for (const String& seg : parts) {
        out += "/";
        out += seg;
    }
    return out;
}

static String to_vfs_path(const String& norm_path, bool for_opendir = false) {
    if (norm_path == "/") {
        return for_opendir ? String(VFS_ROOT) + "/" : String(VFS_ROOT);
    }
    return String(VFS_ROOT) + norm_path;
}

static uint32_t errno_to_sftp_status(int err) {
    switch (err) {
        case ENOENT:
        case ENOTDIR:
            return SSH_FX_NO_SUCH_FILE;
        case EACCES:
        case EPERM:
        case EROFS:
            return SSH_FX_PERMISSION_DENIED;
        default:
            return SSH_FX_FAILURE;
    }
}

static bool stat_sftp_path(const String& norm_path, SftpAttrInfo& out, int& out_errno) {
    if (norm_path == "/") {
        out.is_dir = true;
        out.size = 0;
        out.perms = S_IFDIR | 0755;
        out.atime = 0;
        out.mtime = 0;
        out_errno = 0;
        return true;
    }

    struct stat st{};
    String vfs = to_vfs_path(norm_path);
    if (::stat(vfs.c_str(), &st) != 0) {
        out_errno = errno;
        return false;
    }

    out.is_dir = S_ISDIR(st.st_mode);
    out.size = out.is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    out.perms = out.is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    out.atime = static_cast<uint32_t>(st.st_atime);
    out.mtime = static_cast<uint32_t>(st.st_mtime);
    out_errno = 0;
    return true;
}

static String format_longname(const String& name, const SftpAttrInfo& attr) {
    char date_buf[20] = "Jan  1  1970";
    if (attr.mtime > 0) {
        time_t t = static_cast<time_t>(attr.mtime);
        struct tm tm_info{};
        if (localtime_r(&t, &tm_info) != nullptr) {
            time_t now = time(nullptr);
            const char* fmt = (now > 0 && (now - t) < 15552000 && (t - now) < 3600) ? "%b %e %H:%M" : "%b %e  %Y";
            strftime(date_buf, sizeof(date_buf), fmt, &tm_info);
        }
    }

    char line[128];
    snprintf(line, sizeof(line), "%s   1 %-8s %-8s %8llu %s ", attr.is_dir ? "drwxr-xr-x" : "-rw-r--r--", "pix", "pix",
             static_cast<unsigned long long>(attr.size), date_buf);
    return String(line) + name;
}

static bool skip_sftp_attrs(ByteReader& r) {
    uint32_t flags = 0;
    if (!r.read_u32(flags)) return false;
    if (flags & SSH_FILEXFER_ATTR_SIZE) {
        uint64_t dummy = 0;
        if (!r.read_u64(dummy)) return false;
    }
    if (flags & SSH_FILEXFER_ATTR_UIDGID) {
        uint32_t uid = 0, gid = 0;
        if (!r.read_u32(uid) || !r.read_u32(gid)) return false;
    }
    if (flags & SSH_FILEXFER_ATTR_PERMISSIONS) {
        uint32_t perms = 0;
        if (!r.read_u32(perms)) return false;
    }
    if (flags & SSH_FILEXFER_ATTR_ACMODTIME) {
        uint32_t atime = 0, mtime = 0;
        if (!r.read_u32(atime) || !r.read_u32(mtime)) return false;
    }
    if (flags & 0x80000000U) {
        uint32_t ext_count = 0;
        if (!r.read_u32(ext_count)) return false;
        for (uint32_t i = 0; i < ext_count; ++i) {
            String k, v;
            if (!r.read_string(k) || !r.read_string(v)) return false;
        }
    }
    return true;
}

// ---- SSH Channel I/O ----

static bool channel_read_exact(ssh_channel chan, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len && !s_stop_requested) {
        if (ssh_channel_is_eof(chan) || ssh_channel_is_closed(chan)) {
            return false;
        }
        int n = ssh_channel_read_timeout(chan, dst + got, static_cast<uint32_t>(len - got), 0, 250);
        if (n == SSH_AGAIN) {
            continue;
        }
        if (n < 0) {
            return false;
        }
        if (n > 0) {
            got += static_cast<size_t>(n);
        }
    }
    return got == len;
}

static bool channel_write_all(ssh_channel chan, const std::vector<uint8_t>& buf) {
    size_t sent = 0;
    size_t total = buf.size();
    while (sent < total && !s_stop_requested) {
        if (ssh_channel_is_closed(chan)) {
            return false;
        }
        int n = ssh_channel_write(chan, buf.data() + sent, static_cast<uint32_t>(total - sent));
        if (n == SSH_ERROR || n < 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return sent == total;
}

static bool send_status(ssh_channel chan, std::vector<uint8_t>& tx, uint32_t id, uint32_t code, const char* msg) {
    ByteWriter w(tx);
    w.write_u8(SSH_FXP_STATUS);
    w.write_u32(id);
    w.write_u32(code);
    w.write_string(msg ? msg : "");
    w.write_string("en");
    w.finalize();
    return channel_write_all(chan, tx);
}

static bool send_handle(ssh_channel chan, std::vector<uint8_t>& tx, uint32_t id, uint32_t slot, uint32_t gen) {
    uint8_t raw[8] = {
        static_cast<uint8_t>((slot >> 24) & 0xFF), static_cast<uint8_t>((slot >> 16) & 0xFF), static_cast<uint8_t>((slot >> 8) & 0xFF),
        static_cast<uint8_t>(slot & 0xFF),         static_cast<uint8_t>((gen >> 24) & 0xFF),  static_cast<uint8_t>((gen >> 16) & 0xFF),
        static_cast<uint8_t>((gen >> 8) & 0xFF),   static_cast<uint8_t>(gen & 0xFF),
    };
    ByteWriter w(tx);
    w.write_u8(SSH_FXP_HANDLE);
    w.write_u32(id);
    w.write_bytes(raw, sizeof(raw));
    w.finalize();
    return channel_write_all(chan, tx);
}

static SftpHandle* lookup_handle(SftpHandle* table, const uint8_t* raw, uint32_t raw_len, bool expect_dir) {
    if (!raw || raw_len != 8) return nullptr;
    uint32_t slot = (static_cast<uint32_t>(raw[0]) << 24) | (static_cast<uint32_t>(raw[1]) << 16) | (static_cast<uint32_t>(raw[2]) << 8) |
                    static_cast<uint32_t>(raw[3]);
    uint32_t gen = (static_cast<uint32_t>(raw[4]) << 24) | (static_cast<uint32_t>(raw[5]) << 16) | (static_cast<uint32_t>(raw[6]) << 8) |
                   static_cast<uint32_t>(raw[7]);
    if (slot >= MAX_HANDLES) return nullptr;
    SftpHandle& h = table[slot];
    if (!h.in_use || h.gen != gen || h.is_dir != expect_dir) return nullptr;
    return &h;
}

static SftpHandle* lookup_any_handle(SftpHandle* table, const uint8_t* raw, uint32_t raw_len, uint32_t& out_slot) {
    if (!raw || raw_len != 8) return nullptr;
    uint32_t slot = (static_cast<uint32_t>(raw[0]) << 24) | (static_cast<uint32_t>(raw[1]) << 16) | (static_cast<uint32_t>(raw[2]) << 8) |
                    static_cast<uint32_t>(raw[3]);
    uint32_t gen = (static_cast<uint32_t>(raw[4]) << 24) | (static_cast<uint32_t>(raw[5]) << 16) | (static_cast<uint32_t>(raw[6]) << 8) |
                   static_cast<uint32_t>(raw[7]);
    if (slot >= MAX_HANDLES) return nullptr;
    SftpHandle& h = table[slot];
    if (!h.in_use || h.gen != gen) return nullptr;
    out_slot = slot;
    return &h;
}

static void close_handle_slot(SftpHandle& h) {
    if (!h.in_use) return;
    if (h.is_dir && h.dir != nullptr) {
        ::closedir(h.dir);
        h.dir = nullptr;
    } else if (!h.is_dir && h.fd >= 0) {
        ::close(h.fd);
        h.fd = -1;
    }
    h.in_use = false;
    h.is_dir = false;
    h.append_mode = false;
    h.path = "";
}

// ---- SFTP v3 Subsystem Session ----

static void run_sftp_subsystem(ssh_channel chan) {
    SftpHandle handles[MAX_HANDLES];
    uint32_t next_gen = 1;

    std::vector<uint8_t> rx;
    std::vector<uint8_t> tx;
    std::vector<uint8_t> io_buf(MAX_READ_CHUNK);

    uint8_t hdr[4];
    while (!s_stop_requested && channel_read_exact(chan, hdr, sizeof(hdr))) {
        uint32_t pkt_len = (static_cast<uint32_t>(hdr[0]) << 24) | (static_cast<uint32_t>(hdr[1]) << 16) | (static_cast<uint32_t>(hdr[2]) << 8) |
                           static_cast<uint32_t>(hdr[3]);
        if (pkt_len == 0 || pkt_len > MAX_SFTP_PACKET_LEN) {
            Serial.printf("[SFTP] Invalid packet length: %lu\n", static_cast<unsigned long>(pkt_len));
            break;
        }

        rx.resize(pkt_len);
        if (!channel_read_exact(chan, rx.data(), pkt_len)) {
            break;
        }

        ByteReader r(rx.data(), rx.size());
        uint8_t pkt_type = 0;
        if (!r.read_u8(pkt_type)) break;

        if (pkt_type == SSH_FXP_INIT) {
            uint32_t client_ver = 0;
            r.read_u32(client_ver);
            ByteWriter w(tx);
            w.write_u8(SSH_FXP_VERSION);
            w.write_u32(3);  // SFTP v3
            w.finalize();
            if (!channel_write_all(chan, tx)) break;
            continue;
        }

        uint32_t id = 0;
        if (!r.read_u32(id)) break;

        bool ok = true;
        switch (pkt_type) {
            case SSH_FXP_REALPATH: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                SftpAttrInfo attr;
                int err = 0;
                if (!stat_sftp_path(norm, attr, err)) {
                    attr.is_dir = (norm == "/");
                    attr.size = 0;
                    attr.perms = attr.is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
                }
                ByteWriter w(tx);
                w.write_u8(SSH_FXP_NAME);
                w.write_u32(id);
                w.write_u32(1);
                w.write_string(norm);
                w.write_string(format_longname(norm, attr));
                w.write_attrs(attr);
                w.finalize();
                ok = channel_write_all(chan, tx);
                break;
            }

            case SSH_FXP_STAT:
            case SSH_FXP_LSTAT: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                SftpAttrInfo attr;
                int err = 0;
                if (!stat_sftp_path(norm, attr, err)) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(err), strerror(err));
                    break;
                }
                ByteWriter w(tx);
                w.write_u8(SSH_FXP_ATTRS);
                w.write_u32(id);
                w.write_attrs(attr);
                w.finalize();
                ok = channel_write_all(chan, tx);
                break;
            }

            case SSH_FXP_FSTAT: {
                const uint8_t* h_ptr = nullptr;
                uint32_t h_len = 0;
                uint32_t slot = 0;
                if (!r.read_bytes_view(h_ptr, h_len)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad handle");
                    break;
                }
                SftpHandle* h = lookup_any_handle(handles, h_ptr, h_len, slot);
                if (!h) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Invalid handle");
                    break;
                }
                SftpAttrInfo attr;
                int err = 0;
                if (h->is_dir) {
                    if (!stat_sftp_path(h->path, attr, err)) {
                        attr.is_dir = true;
                        attr.perms = S_IFDIR | 0755;
                    }
                } else {
                    struct stat st{};
                    if (::fstat(h->fd, &st) != 0) {
                        ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                        break;
                    }
                    attr.is_dir = false;
                    attr.size = static_cast<uint64_t>(st.st_size);
                    attr.perms = S_IFREG | 0644;
                    attr.atime = static_cast<uint32_t>(st.st_atime);
                    attr.mtime = static_cast<uint32_t>(st.st_mtime);
                }
                ByteWriter w(tx);
                w.write_u8(SSH_FXP_ATTRS);
                w.write_u32(id);
                w.write_attrs(attr);
                w.finalize();
                ok = channel_write_all(chan, tx);
                break;
            }

            case SSH_FXP_SETSTAT:
            case SSH_FXP_FSETSTAT: {
                String dummy;
                if (!r.read_string(dummy) || !skip_sftp_attrs(r)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad setstat");
                    break;
                }
                // FatFs does not support Unix ownership/permissions; acknowledge cleanly for client compatibility
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_OPENDIR: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                int free_slot = -1;
                for (size_t i = 0; i < MAX_HANDLES; ++i) {
                    if (!handles[i].in_use) {
                        free_slot = static_cast<int>(i);
                        break;
                    }
                }
                if (free_slot < 0) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Too many open handles");
                    break;
                }

                String vfs = to_vfs_path(norm, true);
                DIR* d = ::opendir(vfs.c_str());
                if (!d) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }

                SftpHandle& h = handles[free_slot];
                h.in_use = true;
                h.is_dir = true;
                h.gen = next_gen++;
                h.dir = d;
                h.path = norm;
                ok = send_handle(chan, tx, id, static_cast<uint32_t>(free_slot), h.gen);
                break;
            }

            case SSH_FXP_READDIR: {
                const uint8_t* h_ptr = nullptr;
                uint32_t h_len = 0;
                if (!r.read_bytes_view(h_ptr, h_len)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad handle");
                    break;
                }
                SftpHandle* h = lookup_handle(handles, h_ptr, h_len, true);
                if (!h || !h->dir) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Invalid directory handle");
                    break;
                }

                struct DirEntryOut {
                    String name;
                    String longname;
                    SftpAttrInfo attr;
                };
                std::vector<DirEntryOut> entries;
                entries.reserve(24);

                while (entries.size() < 24) {
                    struct dirent* ent = ::readdir(h->dir);
                    if (!ent) break;
                    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                        continue;
                    }

                    DirEntryOut item;
                    item.name = String(ent->d_name);
                    String child_norm = (h->path == "/") ? (String("/") + item.name) : (h->path + "/" + item.name);
                    int err = 0;
                    if (!stat_sftp_path(child_norm, item.attr, err)) {
                        item.attr.is_dir = (ent->d_type == DT_DIR);
                        item.attr.size = 0;
                        item.attr.perms = item.attr.is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
                    }
                    item.longname = format_longname(item.name, item.attr);
                    entries.push_back(item);
                }

                if (entries.empty()) {
                    ok = send_status(chan, tx, id, SSH_FX_EOF, "End of directory");
                    break;
                }

                ByteWriter w(tx);
                w.write_u8(SSH_FXP_NAME);
                w.write_u32(id);
                w.write_u32(static_cast<uint32_t>(entries.size()));
                for (const auto& item : entries) {
                    w.write_string(item.name);
                    w.write_string(item.longname);
                    w.write_attrs(item.attr);
                }
                w.finalize();
                ok = channel_write_all(chan, tx);
                break;
            }

            case SSH_FXP_OPEN: {
                String raw_path;
                uint32_t pflags = 0;
                if (!r.read_string(raw_path) || !r.read_u32(pflags) || !skip_sftp_attrs(r)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad open");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                if (norm == "/") {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Cannot open root as file");
                    break;
                }

                int free_slot = -1;
                for (size_t i = 0; i < MAX_HANDLES; ++i) {
                    if (!handles[i].in_use) {
                        free_slot = static_cast<int>(i);
                        break;
                    }
                }
                if (free_slot < 0) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Too many open handles");
                    break;
                }

                int oflags = 0;
                if ((pflags & SSH_FXF_READ) && (pflags & SSH_FXF_WRITE)) {
                    oflags = O_RDWR;
                } else if (pflags & SSH_FXF_WRITE) {
                    oflags = O_WRONLY;
                } else {
                    oflags = O_RDONLY;
                }
                if (pflags & SSH_FXF_CREAT) oflags |= O_CREAT;
                if (pflags & SSH_FXF_TRUNC) oflags |= O_TRUNC;
                if (pflags & SSH_FXF_EXCL) oflags |= O_EXCL;
                if (pflags & SSH_FXF_APPEND) oflags |= O_APPEND;

                String vfs = to_vfs_path(norm);
                int fd = ::open(vfs.c_str(), oflags, 0644);
                if (fd < 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }

                struct stat st{};
                if (::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
                    ::close(fd);
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Path is a directory");
                    break;
                }

                SftpHandle& h = handles[free_slot];
                h.in_use = true;
                h.is_dir = false;
                h.append_mode = (pflags & SSH_FXF_APPEND) != 0;
                h.gen = next_gen++;
                h.fd = fd;
                h.path = norm;
                ok = send_handle(chan, tx, id, static_cast<uint32_t>(free_slot), h.gen);
                break;
            }

            case SSH_FXP_READ: {
                const uint8_t* h_ptr = nullptr;
                uint32_t h_len = 0;
                uint64_t offset = 0;
                uint32_t req_len = 0;
                if (!r.read_bytes_view(h_ptr, h_len) || !r.read_u64(offset) || !r.read_u32(req_len)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad read");
                    break;
                }
                SftpHandle* h = lookup_handle(handles, h_ptr, h_len, false);
                if (!h || h->fd < 0) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Invalid file handle");
                    break;
                }
                if (::lseek(h->fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                uint32_t to_read = std::min(req_len, MAX_READ_CHUNK);
                ssize_t n = (to_read > 0) ? ::read(h->fd, io_buf.data(), to_read) : 0;
                if (n < 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                if (n == 0 && to_read > 0) {
                    ok = send_status(chan, tx, id, SSH_FX_EOF, "EOF");
                    break;
                }
                ByteWriter w(tx);
                w.write_u8(SSH_FXP_DATA);
                w.write_u32(id);
                w.write_bytes(io_buf.data(), static_cast<uint32_t>(n));
                w.finalize();
                ok = channel_write_all(chan, tx);
                break;
            }

            case SSH_FXP_WRITE: {
                const uint8_t* h_ptr = nullptr;
                uint32_t h_len = 0;
                uint64_t offset = 0;
                const uint8_t* data_ptr = nullptr;
                uint32_t data_len = 0;
                if (!r.read_bytes_view(h_ptr, h_len) || !r.read_u64(offset) || !r.read_bytes_view(data_ptr, data_len)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad write");
                    break;
                }
                SftpHandle* h = lookup_handle(handles, h_ptr, h_len, false);
                if (!h || h->fd < 0) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Invalid file handle");
                    break;
                }
                off_t seek_res = h->append_mode ? ::lseek(h->fd, 0, SEEK_END) : ::lseek(h->fd, static_cast<off_t>(offset), SEEK_SET);
                if (seek_res < 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                size_t written = 0;
                bool write_err = false;
                while (written < data_len) {
                    ssize_t n = ::write(h->fd, data_ptr + written, data_len - written);
                    if (n <= 0) {
                        write_err = true;
                        break;
                    }
                    written += static_cast<size_t>(n);
                }
                if (write_err) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_CLOSE: {
                const uint8_t* h_ptr = nullptr;
                uint32_t h_len = 0;
                uint32_t slot = 0;
                if (!r.read_bytes_view(h_ptr, h_len)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad close");
                    break;
                }
                SftpHandle* h = lookup_any_handle(handles, h_ptr, h_len, slot);
                if (!h) {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Invalid handle");
                    break;
                }
                close_handle_slot(*h);
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_REMOVE: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                if (norm == "/") {
                    ok = send_status(chan, tx, id, SSH_FX_PERMISSION_DENIED, "Cannot remove root");
                    break;
                }
                String vfs = to_vfs_path(norm);
                if (::unlink(vfs.c_str()) != 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_MKDIR: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                if (norm == "/") {
                    ok = send_status(chan, tx, id, SSH_FX_FAILURE, "Already exists");
                    break;
                }
                String vfs = to_vfs_path(norm);
                if (::mkdir(vfs.c_str(), 0755) != 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_RMDIR: {
                String raw_path;
                if (!r.read_string(raw_path)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad path");
                    break;
                }
                String norm = normalize_sftp_path(raw_path);
                if (norm == "/") {
                    ok = send_status(chan, tx, id, SSH_FX_PERMISSION_DENIED, "Cannot remove root");
                    break;
                }
                String vfs = to_vfs_path(norm);
                if (::rmdir(vfs.c_str()) != 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            case SSH_FXP_RENAME: {
                String raw_old, raw_new;
                if (!r.read_string(raw_old) || !r.read_string(raw_new)) {
                    ok = send_status(chan, tx, id, SSH_FX_BAD_MESSAGE, "Bad rename");
                    break;
                }
                String norm_old = normalize_sftp_path(raw_old);
                String norm_new = normalize_sftp_path(raw_new);
                if (norm_old == "/" || norm_new == "/") {
                    ok = send_status(chan, tx, id, SSH_FX_PERMISSION_DENIED, "Cannot rename root");
                    break;
                }
                String vfs_old = to_vfs_path(norm_old);
                String vfs_new = to_vfs_path(norm_new);
                if (::rename(vfs_old.c_str(), vfs_new.c_str()) != 0) {
                    ok = send_status(chan, tx, id, errno_to_sftp_status(errno), strerror(errno));
                    break;
                }
                ok = send_status(chan, tx, id, SSH_FX_OK, "OK");
                break;
            }

            default:
                ok = send_status(chan, tx, id, SSH_FX_OP_UNSUPPORTED, "Operation unsupported");
                break;
        }

        if (!ok) break;
    }

    for (size_t i = 0; i < MAX_HANDLES; ++i) {
        close_handle_slot(handles[i]);
    }
}

// ---- SSH Host Key & Session Handling ----

static ssh_key load_or_generate_host_key() {
    ssh_key key = nullptr;

    if (SD_MMC.exists(HOST_KEY_SD_PATH)) {
        File f = SD_MMC.open(HOST_KEY_SD_PATH, FILE_READ);
        if (f && !f.isDirectory()) {
            String key_data;
            key_data.reserve(f.size() + 1);
            while (f.available()) {
                key_data += static_cast<char>(f.read());
            }
            f.close();

            if (ssh_pki_import_privkey_base64(key_data.c_str(), nullptr, nullptr, nullptr, &key) == SSH_OK && key) {
                Serial.printf("[SFTP] Loaded Ed25519 host key from %s\n", HOST_KEY_SD_PATH);
                return key;
            }
            Serial.println("[SFTP] Stored host key invalid, regenerating...");
        } else if (f) {
            f.close();
        }
    }

    if (ssh_pki_generate(SSH_KEYTYPE_ED25519, 0, &key) != SSH_OK || !key) {
        Serial.println("[SFTP] Failed to generate Ed25519 host key.");
        return nullptr;
    }

    char* b64_key = nullptr;
    if (ssh_pki_export_privkey_base64(key, nullptr, nullptr, nullptr, &b64_key) == SSH_OK && b64_key) {
        if (!SD_MMC.exists("/setup")) {
            SD_MMC.mkdir("/setup");
        }
        File f = SD_MMC.open(HOST_KEY_SD_PATH, FILE_WRITE);
        if (f) {
            f.print(b64_key);
            f.flush();
            f.close();
            Serial.printf("[SFTP] Saved new Ed25519 host key to %s\n", HOST_KEY_SD_PATH);
        }
        ssh_string_free_char(b64_key);
    }

    return key;
}

static bool authenticate_session(ssh_session session) {
    int attempts = 0;
    while (!s_stop_requested && attempts < 10) {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;

        int type = ssh_message_type(msg);
        int subtype = ssh_message_subtype(msg);

        if (type == SSH_REQUEST_AUTH && subtype == SSH_AUTH_METHOD_PASSWORD) {
            const char* user = ssh_message_auth_user(msg);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            const char* pass = ssh_message_auth_password(msg);
#pragma GCC diagnostic pop
            if (constant_time_equals(user, s_username) && constant_time_equals(pass, s_password)) {
                Serial.printf("[SFTP] Authenticated user \"%s\"\n", user ? user : "");
                ssh_message_auth_reply_success(msg, 0);
                ssh_message_free(msg);
                return true;
            }
            ++attempts;
            Serial.printf("[SFTP] Auth failed for user \"%s\"\n", user ? user : "");
            ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_PASSWORD);
            ssh_message_reply_default(msg);
        } else if (type == SSH_REQUEST_AUTH) {
            ssh_message_auth_set_methods(msg, SSH_AUTH_METHOD_PASSWORD);
            ssh_message_reply_default(msg);
        } else {
            ssh_message_reply_default(msg);
        }
        ssh_message_free(msg);
    }
    return false;
}

static void handle_client_session(ssh_session session) {
    if (ssh_handle_key_exchange(session) != SSH_OK) {
        Serial.printf("[SFTP] Key exchange failed: %s\n", ssh_get_error(session));
        return;
    }

    if (!authenticate_session(session)) {
        return;
    }

    ssh_channel chan = nullptr;
    while (!s_stop_requested && !chan) {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;
        if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL_OPEN && ssh_message_subtype(msg) == SSH_CHANNEL_SESSION) {
            chan = ssh_message_channel_request_open_reply_accept(msg);
        } else {
            ssh_message_reply_default(msg);
        }
        ssh_message_free(msg);
    }

    if (!chan) {
        return;
    }

    bool sftp_started = false;
    while (!s_stop_requested && !sftp_started) {
        ssh_message msg = ssh_message_get(session);
        if (!msg) break;

        if (ssh_message_type(msg) == SSH_REQUEST_CHANNEL) {
            int sub = ssh_message_subtype(msg);
            if (sub == SSH_CHANNEL_REQUEST_SUBSYSTEM) {
                const char* subsys = ssh_message_channel_request_subsystem(msg);
                if (subsys && strcmp(subsys, "sftp") == 0) {
                    ssh_message_channel_request_reply_success(msg);
                    sftp_started = true;
                    ssh_message_free(msg);
                    break;
                }
            } else if (sub == SSH_CHANNEL_REQUEST_ENV) {
                ssh_message_channel_request_reply_success(msg);
                ssh_message_free(msg);
                continue;
            }
        }
        ssh_message_reply_default(msg);
        ssh_message_free(msg);
    }

    if (sftp_started) {
        Serial.println("[SFTP] SFTP subsystem started.");
        run_sftp_subsystem(chan);
        Serial.println("[SFTP] SFTP subsystem closed.");
    }

    ssh_channel_send_eof(chan);
    ssh_channel_close(chan);
    ssh_channel_free(chan);
}

static void sftp_client_task(void* param) {
    ssh_session session = static_cast<ssh_session>(param);
    Serial.println("[SFTP] Client connected.");
    handle_client_session(session);
    ssh_disconnect(session);
    ssh_free(session);
    Serial.println("[SFTP] Client disconnected.");

    portENTER_CRITICAL(&s_session_mux);
    if (s_active_sessions > 0) {
        --s_active_sessions;
    }
    portEXIT_CRITICAL(&s_session_mux);

    vTaskDelete(nullptr);
}

static void sftp_server_task(void* /*param*/) {
    if (!s_libssh_initialized) {
        libssh_begin();
        s_libssh_initialized = true;
    }

    ssh_bind sshbind = ssh_bind_new();
    if (!sshbind) {
        Serial.println("[SFTP] Failed to create ssh_bind.");
        s_running = false;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    ssh_key host_key = load_or_generate_host_key();
    if (!host_key) {
        ssh_bind_free(sshbind);
        s_running = false;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    unsigned int port_val = s_port;
    ssh_bind_options_set(sshbind, SSH_BIND_OPTIONS_BINDADDR, "0.0.0.0");
    ssh_bind_options_set(sshbind, SSH_BIND_OPTIONS_BINDPORT, &port_val);
    ssh_bind_options_set(sshbind, SSH_BIND_OPTIONS_IMPORT_KEY, host_key);

    if (ssh_bind_listen(sshbind) < 0) {
        Serial.printf("[SFTP] ssh_bind_listen failed: %s\n", ssh_get_error(sshbind));
        ssh_bind_free(sshbind);
        s_running = false;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    Serial.printf("[SFTP] Listening on port %u (sftp %s@%s.local or %s@%s)\n", static_cast<unsigned>(s_port), s_username.c_str(), s_mdns_host.c_str(),
                  s_username.c_str(), WiFi.localIP().toString().c_str());

    socket_t listen_fd = ssh_bind_get_fd(sshbind);

    while (!s_stop_requested) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        struct timeval tv{0, 250000};
        int sel = ::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) {
            continue;
        }

        ssh_session session = ssh_new();
        if (!session) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (ssh_bind_accept(sshbind, session) == SSH_OK) {
            bool can_spawn = false;
            portENTER_CRITICAL(&s_session_mux);
            if (s_active_sessions < MAX_CLIENT_SESSIONS) {
                ++s_active_sessions;
                can_spawn = true;
            }
            portEXIT_CRITICAL(&s_session_mux);

            if (!can_spawn) {
                Serial.println("[SFTP] Max concurrent sessions reached, rejecting client.");
                ssh_disconnect(session);
                ssh_free(session);
                continue;
            }

            BaseType_t spawned = xTaskCreatePinnedToCore(sftp_client_task, "sftp_cli", SFTP_CLIENT_STACK, session, 1, nullptr, 0);
            if (spawned != pdPASS) {
                Serial.println("[SFTP] Failed to spawn client task.");
                portENTER_CRITICAL(&s_session_mux);
                if (s_active_sessions > 0) {
                    --s_active_sessions;
                }
                portEXIT_CRITICAL(&s_session_mux);
                ssh_disconnect(session);
                ssh_free(session);
            }
        } else {
            ssh_free(session);
        }
    }

    ssh_bind_free(sshbind);
    s_running = false;
    s_task_handle = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

bool sftp_init(const String& username, const String& password, uint16_t port, const char* mdns_host) {
    if (s_running) {
        return true;
    }

    if (username.length() == 0 || password.length() == 0) {
        Serial.println("[SFTP] Cannot start: username or password is empty.");
        return false;
    }

    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[SFTP] Cannot start: WiFi is not connected.");
        return false;
    }

    if (!ssd_init()) {
        Serial.println("[SFTP] Cannot start: SD card not mounted.");
        return false;
    }

    s_username = username;
    s_password = password;
    s_port = port;
    s_mdns_host = (mdns_host && mdns_host[0] != '\0') ? String(mdns_host) : String("pix");
    s_stop_requested = false;

    if (MDNS.begin(s_mdns_host.c_str())) {
        MDNS.addService("sftp-ssh", "tcp", s_port);
        MDNS.addService("ssh", "tcp", s_port);
        Serial.printf("[SFTP] mDNS responder started: %s.local\n", s_mdns_host.c_str());
    } else {
        Serial.println("[SFTP] Warning: MDNS.begin() failed (IP connection still available).");
    }

    s_running = true;
    BaseType_t res = xTaskCreatePinnedToCore(sftp_server_task, "sftp_srv", SFTP_ACCEPT_STACK, nullptr, 1, &s_task_handle, 0);
    if (res != pdPASS) {
        s_running = false;
        s_task_handle = nullptr;
        Serial.println("[SFTP] Failed to create SFTP server task.");
        return false;
    }

    return true;
}

void sftp_stop() {
    if (!s_running) {
        return;
    }
    s_stop_requested = true;
    uint32_t waited = 0;
    while (waited < 3000) {
        int active = 0;
        portENTER_CRITICAL(&s_session_mux);
        active = s_active_sessions;
        portEXIT_CRITICAL(&s_session_mux);
        if (!s_running && active == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    MDNS.end();
}

bool sftp_is_running() { return s_running; }
