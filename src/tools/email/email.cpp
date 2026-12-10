#include "email.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <vector>

namespace {

static const char* IMAP_HOST = "imap.gmail.com";
static const uint16_t IMAP_PORT = 993;
static const size_t MAX_EMAIL_BODY_CHARS = 6144;

static String s_email = "";
static String s_app_password = "";
static bool s_configured = false;
static SemaphoreHandle_t s_email_mutex = nullptr;

static void ensure_mutex() {
    if (s_email_mutex == nullptr) {
        s_email_mutex = xSemaphoreCreateMutex();
    }
}

static bool is_valid_uid(const String& uid) {
    if (uid.length() == 0 || uid.length() > 16) return false;
    for (size_t i = 0; i < uid.length(); ++i) {
        char c = uid.charAt(i);
        if (c < '0' || c > '9') return false;
    }
    return true;
}

static String imap_escape_quoted(const String& in) {
    String out;
    out.reserve(in.length() + 4);
    for (size_t i = 0; i < in.length(); ++i) {
        char c = in.charAt(i);
        if (c == '\\' || c == '"') {
            out += '\\';
        }
        out += c;
    }
    return out;
}

static bool imap_read_line(WiFiClientSecure& client, String& line, uint32_t timeout_ms = 8000) {
    line = "";
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (client.available() > 0) {
            int c = client.read();
            if (c < 0) continue;
            if (c == '\n') {
                if (line.endsWith("\r")) {
                    line.remove(line.length() - 1);
                }
                return true;
            }
            if (line.length() < 4096) {
                line += (char)c;
            }
        } else {
            if (!client.connected()) return (line.length() > 0);
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return (line.length() > 0);
}

static String imap_read_exact(WiFiClientSecure& client, size_t nbytes, size_t max_keep, uint32_t timeout_ms = 10000) {
    String out;
    out.reserve((nbytes < max_keep ? nbytes : max_keep) + 1);
    size_t got = 0;
    uint32_t start = millis();
    while (got < nbytes && (millis() - start < timeout_ms)) {
        int avail = client.available();
        if (avail > 0) {
            uint8_t buf[256];
            size_t want = nbytes - got;
            if (want > sizeof(buf)) want = sizeof(buf);
            int r = client.read(buf, want);
            if (r > 0) {
                for (int i = 0; i < r; ++i) {
                    if (out.length() < max_keep) {
                        out += (char)buf[i];
                    }
                }
                got += (size_t)r;
                start = millis();
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return out;
}

// Extract trailing "{1234}" literal byte count from an IMAP response line, or -1 if none.
static int parse_literal_size(const String& line) {
    int lbrace = line.lastIndexOf('{');
    int rbrace = line.lastIndexOf('}');
    if (lbrace < 0 || rbrace != (int)line.length() - 1 || rbrace <= lbrace + 1) {
        return -1;
    }
    for (int i = lbrace + 1; i < rbrace; ++i) {
        if (!isDigit(line.charAt(i))) return -1;
    }
    return line.substring(lbrace + 1, rbrace).toInt();
}

static bool imap_send_command(WiFiClientSecure& client, const String& tag, const String& cmd,
                              std::vector<String>* out_lines = nullptr, uint32_t timeout_ms = 10000) {
    client.print(tag);
    client.print(" ");
    client.print(cmd);
    client.print("\r\n");
    client.flush();

    String line;
    String ok_prefix = tag + " OK";
    String no_prefix = tag + " NO";
    String bad_prefix = tag + " BAD";

    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (!imap_read_line(client, line, timeout_ms)) {
            return false;
        }
        if (out_lines) {
            out_lines->push_back(line);
        }
        if (line.startsWith(ok_prefix)) {
            return true;
        }
        if (line.startsWith(no_prefix) || line.startsWith(bad_prefix)) {
            Serial.printf("[Email] IMAP error (%s): %s\n", cmd.c_str(), line.c_str());
            return false;
        }
    }
    return false;
}

static bool imap_connect_and_login(WiFiClientSecure& client) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[Email] WiFi not connected.");
        return false;
    }

    client.setInsecure();
    client.setTimeout(8);
    if (!client.connect(IMAP_HOST, IMAP_PORT, 8000)) {
        Serial.println("[Email] Failed to connect to imap.gmail.com:993");
        return false;
    }

    // Read server greeting (* OK ...)
    String greeting;
    if (!imap_read_line(client, greeting, 8000) || !greeting.startsWith("* OK")) {
        Serial.printf("[Email] Unexpected IMAP greeting: %s\n", greeting.c_str());
        client.stop();
        return false;
    }

    String login_cmd = "LOGIN \"" + imap_escape_quoted(s_email) + "\" \"" + imap_escape_quoted(s_app_password) + "\"";
    if (!imap_send_command(client, "A001", login_cmd)) {
        Serial.println("[Email] IMAP login failed (check GMAIL_EMAIL / GMAIL_APP_PASSWORD).");
        client.stop();
        return false;
    }

    if (!imap_send_command(client, "A002", "SELECT INBOX")) {
        Serial.println("[Email] Failed to select INBOX.");
        client.stop();
        return false;
    }

    return true;
}

static void imap_logout(WiFiClientSecure& client) {
    if (client.connected()) {
        client.print("A999 LOGOUT\r\n");
        client.flush();
        client.stop();
    }
}

static String extract_header_value(const String& headers, const char* field_name) {
    String target = String(field_name);
    target.toLowerCase();

    int pos = 0;
    String value;
    bool capturing = false;

    while (pos < (int)headers.length()) {
        int nl = headers.indexOf('\n', pos);
        String line = (nl >= 0) ? headers.substring(pos, nl) : headers.substring(pos);
        pos = (nl >= 0) ? (nl + 1) : headers.length();
        line.replace("\r", "");

        if (capturing && (line.startsWith(" ") || line.startsWith("\t"))) {
            line.trim();
            value += " " + line;
            continue;
        }
        if (capturing) {
            break;
        }

        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith(target + ":")) {
            value = line.substring(target.length() + 1);
            value.trim();
            capturing = true;
        }
    }
    return value;
}

static String clean_email_body(const String& raw) {
    String s = raw;
    // Unwrap quoted-printable soft line breaks
    s.replace("=\r\n", "");
    s.replace("=\n", "");

    // Strip HTML tags if present
    String out;
    out.reserve(s.length());
    bool in_tag = false;
    bool prev_space = false;
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s.charAt(i);
        if (c == '<') {
            in_tag = true;
            continue;
        }
        if (c == '>') {
            in_tag = false;
            if (!prev_space) {
                out += ' ';
                prev_space = true;
            }
            continue;
        }
        if (in_tag) continue;

        if (c == '\r') continue;
        if (c == ' ' || c == '\t') {
            if (!prev_space) {
                out += ' ';
                prev_space = true;
            }
        } else {
            out += c;
            prev_space = (c == '\n');
        }
    }
    out.trim();
    return out;
}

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

bool email_tools_init(const String& email, const String& app_password) {
    ensure_mutex();
    s_email = email;
    s_email.trim();
    s_app_password = app_password;
    s_app_password.trim();

    s_configured = (s_email.length() > 0 && s_app_password.length() > 0);
    Serial.printf("[Email] %s (%s)\n", s_configured ? "Configured" : "Not configured",
                  s_configured ? s_email.c_str() : "missing GMAIL_EMAIL or GMAIL_APP_PASSWORD");
    return s_configured;
}

bool email_tools_is_configured() { return s_configured; }

String read_latest_emails() {
    if (!s_configured) {
        return "Error: Gmail credentials not configured.";
    }
    ensure_mutex();
    if (s_email_mutex) xSemaphoreTake(s_email_mutex, portMAX_DELAY);

    WiFiClientSecure client;
    if (!imap_connect_and_login(client)) {
        if (s_email_mutex) xSemaphoreGive(s_email_mutex);
        return "Error: failed to connect or authenticate with Gmail.";
    }

    std::vector<String> search_lines;
    if (!imap_send_command(client, "A003", "UID SEARCH UNSEEN", &search_lines)) {
        imap_logout(client);
        if (s_email_mutex) xSemaphoreGive(s_email_mutex);
        return "Error: failed to search unread emails.";
    }

    std::vector<String> uids;
    for (const String& line : search_lines) {
        if (line.startsWith("* SEARCH")) {
            String rest = line.substring(8);
            rest.trim();
            int pos = 0;
            while (pos < (int)rest.length()) {
                int sp = rest.indexOf(' ', pos);
                String tok = (sp >= 0) ? rest.substring(pos, sp) : rest.substring(pos);
                tok.trim();
                if (is_valid_uid(tok)) {
                    uids.push_back(tok);
                }
                pos = (sp >= 0) ? (sp + 1) : rest.length();
            }
        }
    }

    if (uids.empty()) {
        imap_logout(client);
        if (s_email_mutex) xSemaphoreGive(s_email_mutex);
        return "(No unread emails)";
    }

    // Take latest 10 unread UIDs (highest UIDs at the end), newest first
    size_t start_idx = (uids.size() > 10) ? (uids.size() - 10) : 0;
    String uid_set;
    for (size_t i = start_idx; i < uids.size(); ++i) {
        if (uid_set.length() > 0) uid_set += ",";
        uid_set += uids[i];
    }

    String fetch_cmd = "UID FETCH " + uid_set + " (BODY.PEEK[HEADER.FIELDS (FROM SUBJECT DATE)])";
    client.print("A004 ");
    client.print(fetch_cmd);
    client.print("\r\n");
    client.flush();

    struct EmailSummary {
        String uid;
        String from;
        String date;
        String subject;
    };
    std::vector<EmailSummary> summaries;

    String line;
    uint32_t start = millis();
    while (millis() - start < 12000) {
        if (!imap_read_line(client, line, 10000)) break;
        if (line.startsWith("A004 OK")) break;
        if (line.startsWith("A004 NO") || line.startsWith("A004 BAD")) break;

        if (line.startsWith("* ") && line.indexOf("FETCH") >= 0) {
            String uid_found;
            int uid_pos = line.indexOf("UID ");
            if (uid_pos >= 0) {
                int end_pos = uid_pos + 4;
                while (end_pos < (int)line.length() && isDigit(line.charAt(end_pos))) {
                    end_pos++;
                }
                uid_found = line.substring(uid_pos + 4, end_pos);
            }

            int lit = parse_literal_size(line);
            if (lit > 0) {
                String hdrs = imap_read_exact(client, (size_t)lit, 2048);
                // Read trailing ")" line
                String tail;
                imap_read_line(client, tail, 3000);

                EmailSummary s;
                s.uid = uid_found;
                s.from = extract_header_value(hdrs, "From");
                s.date = extract_header_value(hdrs, "Date");
                s.subject = extract_header_value(hdrs, "Subject");
                if (s.subject.length() == 0) s.subject = "(No subject)";
                summaries.push_back(s);
            }
        }
    }

    imap_logout(client);
    if (s_email_mutex) xSemaphoreGive(s_email_mutex);

    if (summaries.empty()) {
        return "(No unread emails)";
    }

    String out;
    out.reserve(1024);
    for (int i = (int)summaries.size() - 1; i >= 0; --i) {
        const auto& s = summaries[i];
        out += "UID: " + s.uid + " | From: " + s.from + " | Date: " + s.date + " | Subject: " + s.subject + "\n";
    }
    out.trim();
    return out;
}

String read_email(const String& uid) {
    if (!s_configured) {
        return "Error: Gmail credentials not configured.";
    }
    String clean_uid = uid;
    clean_uid.trim();
    if (!is_valid_uid(clean_uid)) {
        return "Error: invalid email UID.";
    }

    ensure_mutex();
    if (s_email_mutex) xSemaphoreTake(s_email_mutex, portMAX_DELAY);

    WiFiClientSecure client;
    if (!imap_connect_and_login(client)) {
        if (s_email_mutex) xSemaphoreGive(s_email_mutex);
        return "Error: failed to connect or authenticate with Gmail.";
    }

    String fetch_cmd = "UID FETCH " + clean_uid + " (BODY.PEEK[HEADER.FIELDS (FROM SUBJECT DATE)] BODY.PEEK[TEXT])";
    client.print("A003 ");
    client.print(fetch_cmd);
    client.print("\r\n");
    client.flush();

    String hdrs;
    String body;
    String line;
    uint32_t start = millis();
    while (millis() - start < 15000) {
        if (!imap_read_line(client, line, 10000)) break;
        if (line.startsWith("A003 OK")) break;
        if (line.startsWith("A003 NO") || line.startsWith("A003 BAD")) break;

        int lit = parse_literal_size(line);
        if (lit > 0) {
            if (line.indexOf("HEADER.FIELDS") >= 0) {
                hdrs = imap_read_exact(client, (size_t)lit, 2048);
            } else {
                body = imap_read_exact(client, (size_t)lit, MAX_EMAIL_BODY_CHARS);
            }
        }
    }

    imap_logout(client);
    if (s_email_mutex) xSemaphoreGive(s_email_mutex);

    if (hdrs.length() == 0 && body.length() == 0) {
        return "Error: email not found.";
    }

    String from = extract_header_value(hdrs, "From");
    String date = extract_header_value(hdrs, "Date");
    String subject = extract_header_value(hdrs, "Subject");
    String cleaned = clean_email_body(body);
    if (cleaned.length() == 0) cleaned = "(Empty body)";

    String out;
    out += "UID: " + clean_uid + "\n";
    if (from.length() > 0) out += "From: " + from + "\n";
    if (date.length() > 0) out += "Date: " + date + "\n";
    if (subject.length() > 0) out += "Subject: " + subject + "\n";
    out += "\nBody:\n" + cleaned;
    return out;
}

bool mark_email_as_read(const String& uid) {
    if (!s_configured) {
        return false;
    }
    String clean_uid = uid;
    clean_uid.trim();
    if (!is_valid_uid(clean_uid)) {
        return false;
    }

    ensure_mutex();
    if (s_email_mutex) xSemaphoreTake(s_email_mutex, portMAX_DELAY);

    WiFiClientSecure client;
    if (!imap_connect_and_login(client)) {
        if (s_email_mutex) xSemaphoreGive(s_email_mutex);
        return false;
    }

    String cmd = "UID STORE " + clean_uid + " +FLAGS.SILENT (\\Seen)";
    bool ok = imap_send_command(client, "A003", cmd);

    imap_logout(client);
    if (s_email_mutex) xSemaphoreGive(s_email_mutex);

    Serial.printf("[Email] Mark UID %s as read (%s)\n", clean_uid.c_str(), ok ? "OK" : "FAIL");
    return ok;
}

void email_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj || !s_configured) return;

    cJSON* decls = get_or_create_function_declarations(setup_obj);

    // 1. read_latest_emails
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_latest_emails");
        cJSON_AddStringToObject(fn, "description",
                                "Fetch the latest 10 unread emails (UID, From, Date, Subject) from the user's Gmail inbox.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. read_email
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_email");
        cJSON_AddStringToObject(fn, "description",
                                "Read the full headers and body of an email by its UID so you can summarize or answer questions about it.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_uid = cJSON_AddObjectToObject(props, "uid");
        cJSON_AddStringToObject(p_uid, "type", "STRING");
        cJSON_AddStringToObject(p_uid, "description", "The numeric email UID returned by read_latest_emails.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("uid"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. mark_email_as_read
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "mark_email_as_read");
        cJSON_AddStringToObject(fn, "description", "Mark a Gmail email as read by its UID.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_uid = cJSON_AddObjectToObject(props, "uid");
        cJSON_AddStringToObject(p_uid, "type", "STRING");
        cJSON_AddStringToObject(p_uid, "description", "The numeric email UID to mark as read.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("uid"));

        cJSON_AddItemToArray(decls, fn);
    }
}

String email_tools_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "read_latest_emails") == 0) {
        return read_latest_emails();
    }

    if (strcmp(name, "read_email") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for read_email";
        }
        cJSON* uid_obj = cJSON_GetObjectItem(args, "uid");
        if (!uid_obj || !cJSON_IsString(uid_obj) || !uid_obj->valuestring) {
            return "Error: missing string argument 'uid'";
        }
        return read_email(String(uid_obj->valuestring));
    }

    if (strcmp(name, "mark_email_as_read") == 0) {
        if (!args || !cJSON_IsObject(args)) {
            return "Error: missing arguments for mark_email_as_read";
        }
        cJSON* uid_obj = cJSON_GetObjectItem(args, "uid");
        if (!uid_obj || !cJSON_IsString(uid_obj) || !uid_obj->valuestring) {
            return "Error: missing string argument 'uid'";
        }
        bool ok = mark_email_as_read(String(uid_obj->valuestring));
        return ok ? "Email marked as read." : "Error: failed to mark email as read.";
    }

    return String("Error: unknown tool ") + name;
}
