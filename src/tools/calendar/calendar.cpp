#include "calendar.h"

#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <time.h>

#include "libraries/http/http_client.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"
#include "libraries/webtime/webtime.h"

namespace {

static const char* const kCalendarTools[] = {"list_events", "create_event", "update_event", "freebusy_query", nullptr};

static const ToolSuiteEntry kCalendarSuite = {
    "calendar",
    kCalendarTools,
    calendar_tools_is_configured,
    calendar_tools_add_declarations,
    calendar_tools_execute,
    UI_FACE_TOOL_CALENDAR,
    8000,
    "You also have Google Calendar tools (list_events, create_event, update_event, freebusy_query) to check upcoming events, schedule or update events, and check availability.",
    nullptr
};

static const char* OAUTH_HOST = "oauth2.googleapis.com";
static const char* OAUTH_PATH = "/token";
static const char* GCAL_HOST = "www.googleapis.com";
static const char* GCAL_BASE_PATH = "/calendar/v3";

static String s_client_id = "";
static String s_client_secret = "";
static String s_refresh_token = "";
static String s_calendar_id = "primary";
static String s_timezone = "UTC";
static bool s_configured = false;

static String s_access_token = "";
static uint32_t s_token_obtained_ms = 0;
static uint32_t s_token_ttl_ms = 0;

static SemaphoreHandle_t s_cal_mutex = nullptr;

static void ensure_mutex() {
    if (s_cal_mutex == nullptr) {
        s_cal_mutex = xSemaphoreCreateMutex();
    }
}

static String resolve_calendar_id(const String& calendar_id) {
    String id = calendar_id;
    id.trim();
    if (id.length() == 0) {
        id = s_calendar_id;
    }
    if (id.length() == 0) {
        id = "primary";
    }
    return id;
}

static String resolve_timezone(const String& timezone) {
    String tz = timezone;
    tz.trim();
    if (tz.length() == 0) {
        tz = s_timezone;
    }
    if (tz.length() == 0) {
        tz = "UTC";
    }
    return tz;
}

static String get_now_rfc3339_utc() {
    if (!webtime_is_synced()) {
        return "";
    }
    time_t now = time(nullptr);
    struct tm utc_tm;
    if (!gmtime_r(&now, &utc_tm)) {
        return "";
    }
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);
    return String(buf);
}

static bool is_date_only(const String& value) {
    // Expects "YYYY-MM-DD"
    if (value.length() != 10) return false;
    return value.charAt(4) == '-' && value.charAt(7) == '-';
}

static void add_event_time_object(cJSON* parent, const char* key, const String& time_str, const String& tz) {
    cJSON* obj = cJSON_AddObjectToObject(parent, key);
    if (is_date_only(time_str)) {
        cJSON_AddStringToObject(obj, "date", time_str.c_str());
    } else {
        cJSON_AddStringToObject(obj, "dateTime", time_str.c_str());
        if (tz.length() > 0) {
            cJSON_AddStringToObject(obj, "timeZone", tz.c_str());
        }
    }
}

static bool https_request(const char* method,
                          const char* host,
                          const String& path,
                          const String& auth_bearer,
                          const String& content_type,
                          const String& body,
                          int& out_code,
                          String& out_resp) {
    HttpRequestOptions opts;
    opts.method = method;
    opts.host = host;
    opts.path = path;
    opts.auth_bearer = auth_bearer;
    opts.content_type = content_type;
    opts.connect_timeout_ms = 10000;
    opts.read_timeout_ms = 12000;
    opts.log_tag = "Calendar";
    return http_request(opts, body, out_code, out_resp);
}

static bool refresh_access_token() {
    String body = "client_id=" + http_url_encode(s_client_id) +
                  "&client_secret=" + http_url_encode(s_client_secret) +
                  "&refresh_token=" + http_url_encode(s_refresh_token) +
                  "&grant_type=refresh_token";

    int code = -1;
    String resp;
    if (!https_request("POST", OAUTH_HOST, OAUTH_PATH, "", "application/x-www-form-urlencoded", body, code, resp)) {
        Serial.printf("[Calendar] OAuth token refresh failed (HTTP %d): %s\n", code, resp.c_str());
        s_access_token = "";
        s_token_ttl_ms = 0;
        return false;
    }

    cJSON* json = cJSON_Parse(resp.c_str());
    if (!json) {
        Serial.println("[Calendar] Failed to parse OAuth token JSON.");
        return false;
    }

    cJSON* tok = cJSON_GetObjectItem(json, "access_token");
    cJSON* exp = cJSON_GetObjectItem(json, "expires_in");
    if (!tok || !cJSON_IsString(tok) || !tok->valuestring) {
        cJSON_Delete(json);
        Serial.println("[Calendar] OAuth response missing access_token.");
        return false;
    }

    s_access_token = String(tok->valuestring);
    int expires_sec = (exp && cJSON_IsNumber(exp)) ? exp->valueint : 3600;
    if (expires_sec < 120) expires_sec = 120;
    s_token_obtained_ms = millis();
    s_token_ttl_ms = (uint32_t)(expires_sec - 60) * 1000UL;

    cJSON_Delete(json);
    Serial.println("[Calendar] OAuth access token refreshed.");
    return true;
}

static bool ensure_access_token() {
    if (s_access_token.length() > 0 && (millis() - s_token_obtained_ms) < s_token_ttl_ms) {
        return true;
    }
    return refresh_access_token();
}

static bool gcal_http_request(const char* method,
                              const String& path,
                              const String& body,
                              int& out_code,
                              String& out_resp) {
    out_code = -1;
    out_resp = "";

    if (WiFi.status() != WL_CONNECTED) {
        out_resp = "Error: WiFi not connected.";
        return false;
    }

    if (!ensure_access_token()) {
        out_resp = "Error: failed to obtain Google Calendar OAuth access token.";
        return false;
    }

    String ct = (body.length() > 0) ? "application/json" : "";
    bool ok = https_request(method, GCAL_HOST, path, s_access_token, ct, body, out_code, out_resp);
    if (!ok && out_code == 401) {
        s_access_token = "";
        s_token_ttl_ms = 0;
        if (refresh_access_token()) {
            ok = https_request(method, GCAL_HOST, path, s_access_token, ct, body, out_code, out_resp);
        }
    }
    return ok;
}

static String extract_api_error(int http_code, const String& resp) {
    cJSON* json = cJSON_Parse(resp.c_str());
    if (json) {
        cJSON* err = cJSON_GetObjectItem(json, "error");
        if (err && cJSON_IsObject(err)) {
            cJSON* msg = cJSON_GetObjectItem(err, "message");
            if (msg && cJSON_IsString(msg) && msg->valuestring) {
                String out = "Error (HTTP " + String(http_code) + "): " + String(msg->valuestring);
                cJSON_Delete(json);
                return out;
            }
        }
        cJSON_Delete(json);
    }
    return "Error: Google Calendar API returned HTTP " + String(http_code);
}

static String format_event_time(cJSON* time_obj) {
    if (!time_obj || !cJSON_IsObject(time_obj)) return "(unknown)";
    cJSON* dt = cJSON_GetObjectItem(time_obj, "dateTime");
    if (dt && cJSON_IsString(dt) && dt->valuestring) {
        return String(dt->valuestring);
    }
    cJSON* d = cJSON_GetObjectItem(time_obj, "date");
    if (d && cJSON_IsString(d) && d->valuestring) {
        return String(d->valuestring) + " (all-day)";
    }
    return "(unknown)";
}

static String format_event_summary_line(cJSON* item, const char* prefix = nullptr) {
    cJSON* id_obj = cJSON_GetObjectItem(item, "id");
    cJSON* sum_obj = cJSON_GetObjectItem(item, "summary");
    cJSON* start_obj = cJSON_GetObjectItem(item, "start");
    cJSON* end_obj = cJSON_GetObjectItem(item, "end");
    cJSON* loc_obj = cJSON_GetObjectItem(item, "location");

    String id = (id_obj && cJSON_IsString(id_obj)) ? id_obj->valuestring : "";
    String summary = (sum_obj && cJSON_IsString(sum_obj)) ? sum_obj->valuestring : "(No title)";
    String start_str = format_event_time(start_obj);
    String end_str = format_event_time(end_obj);
    String location = (loc_obj && cJSON_IsString(loc_obj)) ? loc_obj->valuestring : "";

    String out;
    if (prefix) out += prefix;
    out += "ID: " + id + " | Title: " + summary + " | Start: " + start_str + " | End: " + end_str;
    if (location.length() > 0) {
        out += " | Location: " + location;
    }
    return out;
}

}  // namespace

bool calendar_tools_init(const String& client_id,
                         const String& client_secret,
                         const String& refresh_token,
                         const String& calendar_id,
                         const String& timezone) {
    ensure_mutex();
    s_client_id = client_id;
    s_client_id.trim();
    s_client_secret = client_secret;
    s_client_secret.trim();
    s_refresh_token = refresh_token;
    s_refresh_token.trim();

    s_calendar_id = calendar_id;
    s_calendar_id.trim();
    if (s_calendar_id.length() == 0) {
        s_calendar_id = "primary";
    }

    s_timezone = timezone;
    s_timezone.trim();
    if (s_timezone.length() == 0) {
        s_timezone = "UTC";
    }

    s_access_token = "";
    s_token_ttl_ms = 0;
    s_configured = (s_client_id.length() > 0 && s_client_secret.length() > 0 && s_refresh_token.length() > 0);
    Serial.printf("[Calendar] Tools %s (calendar=%s, tz=%s)\n",
                  s_configured ? "configured" : "disabled (missing OAuth credentials)",
                  s_calendar_id.c_str(),
                  s_timezone.c_str());
    if (s_configured && WiFi.status() == WL_CONNECTED) {
        ensure_access_token();
    }
    tool_registry_register(kCalendarSuite);
    return s_configured;
}

bool calendar_tools_is_configured() {
    return s_configured;
}

String list_events(const String& time_min,
                   const String& time_max,
                   int max_results,
                   const String& query,
                   const String& calendar_id) {
    if (!s_configured) {
        return "Error: Google Calendar tools are not configured.";
    }

    if (max_results < 1) max_results = 10;
    if (max_results > 50) max_results = 50;

    String cal_id = resolve_calendar_id(calendar_id);
    String t_min = time_min;
    t_min.trim();
    if (t_min.length() == 0) {
        t_min = get_now_rfc3339_utc();
    }

    String url = String(GCAL_BASE_PATH) + "/calendars/" + http_url_encode(cal_id) +
                 "/events?singleEvents=true&orderBy=startTime&maxResults=" + String(max_results);
    if (t_min.length() > 0) {
        url += "&timeMin=" + http_url_encode(t_min);
    }
    String t_max = time_max;
    t_max.trim();
    if (t_max.length() > 0) {
        url += "&timeMax=" + http_url_encode(t_max);
    }
    String q = query;
    q.trim();
    if (q.length() > 0) {
        url += "&q=" + http_url_encode(q);
    }

    ensure_mutex();
    if (s_cal_mutex) xSemaphoreTake(s_cal_mutex, portMAX_DELAY);

    int code = 0;
    String resp;
    bool ok = gcal_http_request("GET", url, "", code, resp);

    if (s_cal_mutex) xSemaphoreGive(s_cal_mutex);

    if (!ok) {
        return (code > 0) ? extract_api_error(code, resp) : resp;
    }

    cJSON* json = cJSON_Parse(resp.c_str());
    if (!json) {
        return "Error: failed to parse calendar events response.";
    }

    cJSON* items = cJSON_GetObjectItem(json, "items");
    if (!items || !cJSON_IsArray(items) || cJSON_GetArraySize(items) == 0) {
        cJSON_Delete(json);
        return "No events found.";
    }

    int count = cJSON_GetArraySize(items);
    String out = "Found " + String(count) + " event(s):\n";
    for (int i = 0; i < count; ++i) {
        cJSON* item = cJSON_GetArrayItem(items, i);
        if (!item || !cJSON_IsObject(item)) continue;
        out += String(i + 1) + ". " + format_event_summary_line(item) + "\n";
    }

    cJSON_Delete(json);
    return out;
}

String create_event(const String& summary,
                    const String& start_time,
                    const String& end_time,
                    const String& description,
                    const String& location,
                    const String& timezone,
                    const String& calendar_id) {
    if (!s_configured) {
        return "Error: Google Calendar tools are not configured.";
    }
    if (summary.length() == 0 || start_time.length() == 0 || end_time.length() == 0) {
        return "Error: summary, start_time, and end_time are required.";
    }

    String cal_id = resolve_calendar_id(calendar_id);
    String tz = resolve_timezone(timezone);

    cJSON* body_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(body_obj, "summary", summary.c_str());
    if (description.length() > 0) {
        cJSON_AddStringToObject(body_obj, "description", description.c_str());
    }
    if (location.length() > 0) {
        cJSON_AddStringToObject(body_obj, "location", location.c_str());
    }
    add_event_time_object(body_obj, "start", start_time, tz);
    add_event_time_object(body_obj, "end", end_time, tz);

    char* body_str = cJSON_PrintUnformatted(body_obj);
    cJSON_Delete(body_obj);
    if (!body_str) {
        return "Error: failed to serialize event JSON.";
    }
    String body(body_str);
    cJSON_free(body_str);

    String url = String(GCAL_BASE_PATH) + "/calendars/" + http_url_encode(cal_id) + "/events";

    ensure_mutex();
    if (s_cal_mutex) xSemaphoreTake(s_cal_mutex, portMAX_DELAY);

    int code = 0;
    String resp;
    bool ok = gcal_http_request("POST", url, body, code, resp);

    if (s_cal_mutex) xSemaphoreGive(s_cal_mutex);

    if (!ok) {
        return (code > 0) ? extract_api_error(code, resp) : resp;
    }

    cJSON* json = cJSON_Parse(resp.c_str());
    if (!json) {
        return "Event created, but response could not be parsed.";
    }

    String out = format_event_summary_line(json, "Event created: ");
    cJSON_Delete(json);
    return out;
}

String update_event(const String& event_id,
                    const String& summary,
                    const String& start_time,
                    const String& end_time,
                    const String& description,
                    const String& location,
                    const String& timezone,
                    const String& calendar_id) {
    if (!s_configured) {
        return "Error: Google Calendar tools are not configured.";
    }
    if (event_id.length() == 0) {
        return "Error: event_id is required.";
    }

    String cal_id = resolve_calendar_id(calendar_id);
    String tz = resolve_timezone(timezone);

    cJSON* body_obj = cJSON_CreateObject();
    bool has_changes = false;

    if (summary.length() > 0) {
        cJSON_AddStringToObject(body_obj, "summary", summary.c_str());
        has_changes = true;
    }
    if (description.length() > 0) {
        cJSON_AddStringToObject(body_obj, "description", description.c_str());
        has_changes = true;
    }
    if (location.length() > 0) {
        cJSON_AddStringToObject(body_obj, "location", location.c_str());
        has_changes = true;
    }
    if (start_time.length() > 0) {
        add_event_time_object(body_obj, "start", start_time, tz);
        has_changes = true;
    }
    if (end_time.length() > 0) {
        add_event_time_object(body_obj, "end", end_time, tz);
        has_changes = true;
    }

    if (!has_changes) {
        cJSON_Delete(body_obj);
        return "Error: provide at least one field to update (summary, start_time, end_time, description, or location).";
    }

    char* body_str = cJSON_PrintUnformatted(body_obj);
    cJSON_Delete(body_obj);
    if (!body_str) {
        return "Error: failed to serialize event update JSON.";
    }
    String body(body_str);
    cJSON_free(body_str);

    String url = String(GCAL_BASE_PATH) + "/calendars/" + http_url_encode(cal_id) + "/events/" + http_url_encode(event_id);

    ensure_mutex();
    if (s_cal_mutex) xSemaphoreTake(s_cal_mutex, portMAX_DELAY);

    int code = 0;
    String resp;
    bool ok = gcal_http_request("PATCH", url, body, code, resp);

    if (s_cal_mutex) xSemaphoreGive(s_cal_mutex);

    if (!ok) {
        return (code > 0) ? extract_api_error(code, resp) : resp;
    }

    cJSON* json = cJSON_Parse(resp.c_str());
    if (!json) {
        return "Event updated, but response could not be parsed.";
    }

    String out = format_event_summary_line(json, "Event updated: ");
    cJSON_Delete(json);
    return out;
}

String freebusy_query(const String& time_min,
                      const String& time_max,
                      const String& timezone,
                      const String& calendar_id) {
    if (!s_configured) {
        return "Error: Google Calendar tools are not configured.";
    }
    if (time_min.length() == 0 || time_max.length() == 0) {
        return "Error: time_min and time_max are required.";
    }

    String cal_id = resolve_calendar_id(calendar_id);
    String tz = resolve_timezone(timezone);

    cJSON* body_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(body_obj, "timeMin", time_min.c_str());
    cJSON_AddStringToObject(body_obj, "timeMax", time_max.c_str());
    if (tz.length() > 0) {
        cJSON_AddStringToObject(body_obj, "timeZone", tz.c_str());
    }
    cJSON* items = cJSON_AddArrayToObject(body_obj, "items");
    cJSON* cal_item = cJSON_CreateObject();
    cJSON_AddStringToObject(cal_item, "id", cal_id.c_str());
    cJSON_AddItemToArray(items, cal_item);

    char* body_str = cJSON_PrintUnformatted(body_obj);
    cJSON_Delete(body_obj);
    if (!body_str) {
        return "Error: failed to serialize freebusy query JSON.";
    }
    String body(body_str);
    cJSON_free(body_str);

    String url = String(GCAL_BASE_PATH) + "/freeBusy";

    ensure_mutex();
    if (s_cal_mutex) xSemaphoreTake(s_cal_mutex, portMAX_DELAY);

    int code = 0;
    String resp;
    bool ok = gcal_http_request("POST", url, body, code, resp);

    if (s_cal_mutex) xSemaphoreGive(s_cal_mutex);

    if (!ok) {
        return (code > 0) ? extract_api_error(code, resp) : resp;
    }

    cJSON* json = cJSON_Parse(resp.c_str());
    if (!json) {
        return "Error: failed to parse freebusy response.";
    }

    cJSON* cals = cJSON_GetObjectItem(json, "calendars");
    cJSON* cal_entry = (cals && cJSON_IsObject(cals)) ? cJSON_GetObjectItem(cals, cal_id.c_str()) : nullptr;
    if (!cal_entry && cals && cJSON_IsObject(cals)) {
        cal_entry = cals->child;
    }

    if (!cal_entry || !cJSON_IsObject(cal_entry)) {
        cJSON_Delete(json);
        return "Error: calendar entry missing in freebusy response.";
    }

    cJSON* errs = cJSON_GetObjectItem(cal_entry, "errors");
    if (errs && cJSON_IsArray(errs) && cJSON_GetArraySize(errs) > 0) {
        cJSON_Delete(json);
        return "Error: Google Calendar returned a freebusy lookup error for " + cal_id;
    }

    cJSON* busy = cJSON_GetObjectItem(cal_entry, "busy");
    if (!busy || !cJSON_IsArray(busy) || cJSON_GetArraySize(busy) == 0) {
        cJSON_Delete(json);
        return "Free: no busy intervals between " + time_min + " and " + time_max + ".";
    }

    int count = cJSON_GetArraySize(busy);
    String out = "Busy intervals (" + String(count) + "):\n";
    for (int i = 0; i < count; ++i) {
        cJSON* slot = cJSON_GetArrayItem(busy, i);
        if (!slot || !cJSON_IsObject(slot)) continue;
        cJSON* s = cJSON_GetObjectItem(slot, "start");
        cJSON* e = cJSON_GetObjectItem(slot, "end");
        String s_str = (s && cJSON_IsString(s)) ? s->valuestring : "?";
        String e_str = (e && cJSON_IsString(e)) ? e->valuestring : "?";
        out += String(i + 1) + ". " + s_str + " to " + e_str + "\n";
    }

    cJSON_Delete(json);
    return out;
}

void calendar_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj || !s_configured) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. list_events
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_events");
        cJSON_AddStringToObject(fn, "description",
                                "List upcoming or matching events from Google Calendar.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_tmin = cJSON_AddObjectToObject(props, "time_min");
        cJSON_AddStringToObject(p_tmin, "type", "STRING");
        cJSON_AddStringToObject(p_tmin, "description",
                                "Optional lower bound in RFC3339 format (e.g. 2026-12-11T00:00:00Z). Defaults to now.");

        cJSON* p_tmax = cJSON_AddObjectToObject(props, "time_max");
        cJSON_AddStringToObject(p_tmax, "type", "STRING");
        cJSON_AddStringToObject(p_tmax, "description",
                                "Optional upper bound in RFC3339 format (e.g. 2026-12-12T23:59:59Z).");

        cJSON* p_max = cJSON_AddObjectToObject(props, "max_results");
        cJSON_AddStringToObject(p_max, "type", "INTEGER");
        cJSON_AddStringToObject(p_max, "description", "Maximum number of events to return (1-50, default 10).");

        cJSON* p_q = cJSON_AddObjectToObject(props, "query");
        cJSON_AddStringToObject(p_q, "type", "STRING");
        cJSON_AddStringToObject(p_q, "description", "Optional text search query to filter events.");

        cJSON* p_cal = cJSON_AddObjectToObject(props, "calendar_id");
        cJSON_AddStringToObject(p_cal, "type", "STRING");
        cJSON_AddStringToObject(p_cal, "description", "Optional calendar ID (defaults to configured calendar).");

        cJSON_AddItemToArray(decls, fn);
    }

    // 2. create_event
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "create_event");
        cJSON_AddStringToObject(fn, "description",
                                "Create a new event on Google Calendar.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_sum = cJSON_AddObjectToObject(props, "summary");
        cJSON_AddStringToObject(p_sum, "type", "STRING");
        cJSON_AddStringToObject(p_sum, "description", "Event title.");

        cJSON* p_start = cJSON_AddObjectToObject(props, "start_time");
        cJSON_AddStringToObject(p_start, "type", "STRING");
        cJSON_AddStringToObject(p_start, "description",
                                "Start time in RFC3339 (e.g. 2026-12-11T14:00:00+01:00) or YYYY-MM-DD for all-day.");

        cJSON* p_end = cJSON_AddObjectToObject(props, "end_time");
        cJSON_AddStringToObject(p_end, "type", "STRING");
        cJSON_AddStringToObject(p_end, "description",
                                "End time in RFC3339 (e.g. 2026-12-11T15:00:00+01:00) or YYYY-MM-DD for all-day.");

        cJSON* p_desc = cJSON_AddObjectToObject(props, "description");
        cJSON_AddStringToObject(p_desc, "type", "STRING");
        cJSON_AddStringToObject(p_desc, "description", "Optional event description.");

        cJSON* p_loc = cJSON_AddObjectToObject(props, "location");
        cJSON_AddStringToObject(p_loc, "type", "STRING");
        cJSON_AddStringToObject(p_loc, "description", "Optional event location.");

        cJSON* p_tz = cJSON_AddObjectToObject(props, "timezone");
        cJSON_AddStringToObject(p_tz, "type", "STRING");
        cJSON_AddStringToObject(p_tz, "description", "Optional IANA timezone (e.g. Europe/Rome).");

        cJSON* p_cal = cJSON_AddObjectToObject(props, "calendar_id");
        cJSON_AddStringToObject(p_cal, "type", "STRING");
        cJSON_AddStringToObject(p_cal, "description", "Optional calendar ID.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("summary"));
        cJSON_AddItemToArray(req, cJSON_CreateString("start_time"));
        cJSON_AddItemToArray(req, cJSON_CreateString("end_time"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. update_event
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "update_event");
        cJSON_AddStringToObject(fn, "description",
                                "Update an existing Google Calendar event by its event_id. Only provided fields are changed.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "event_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "The event ID returned by list_events or create_event.");

        cJSON* p_sum = cJSON_AddObjectToObject(props, "summary");
        cJSON_AddStringToObject(p_sum, "type", "STRING");
        cJSON_AddStringToObject(p_sum, "description", "New event title (optional).");

        cJSON* p_start = cJSON_AddObjectToObject(props, "start_time");
        cJSON_AddStringToObject(p_start, "type", "STRING");
        cJSON_AddStringToObject(p_start, "description", "New start time in RFC3339 or YYYY-MM-DD (optional).");

        cJSON* p_end = cJSON_AddObjectToObject(props, "end_time");
        cJSON_AddStringToObject(p_end, "type", "STRING");
        cJSON_AddStringToObject(p_end, "description", "New end time in RFC3339 or YYYY-MM-DD (optional).");

        cJSON* p_desc = cJSON_AddObjectToObject(props, "description");
        cJSON_AddStringToObject(p_desc, "type", "STRING");
        cJSON_AddStringToObject(p_desc, "description", "New event description (optional).");

        cJSON* p_loc = cJSON_AddObjectToObject(props, "location");
        cJSON_AddStringToObject(p_loc, "type", "STRING");
        cJSON_AddStringToObject(p_loc, "description", "New event location (optional).");

        cJSON* p_tz = cJSON_AddObjectToObject(props, "timezone");
        cJSON_AddStringToObject(p_tz, "type", "STRING");
        cJSON_AddStringToObject(p_tz, "description", "Optional IANA timezone.");

        cJSON* p_cal = cJSON_AddObjectToObject(props, "calendar_id");
        cJSON_AddStringToObject(p_cal, "type", "STRING");
        cJSON_AddStringToObject(p_cal, "description", "Optional calendar ID.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("event_id"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 4. freebusy_query
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "freebusy_query");
        cJSON_AddStringToObject(fn, "description",
                                "Check free/busy availability on Google Calendar for a given time range.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_tmin = cJSON_AddObjectToObject(props, "time_min");
        cJSON_AddStringToObject(p_tmin, "type", "STRING");
        cJSON_AddStringToObject(p_tmin, "description",
                                "Start of range in RFC3339 with offset or Z (e.g. 2026-12-11T08:00:00Z).");

        cJSON* p_tmax = cJSON_AddObjectToObject(props, "time_max");
        cJSON_AddStringToObject(p_tmax, "type", "STRING");
        cJSON_AddStringToObject(p_tmax, "description",
                                "End of range in RFC3339 with offset or Z (e.g. 2026-12-11T18:00:00Z).");

        cJSON* p_tz = cJSON_AddObjectToObject(props, "timezone");
        cJSON_AddStringToObject(p_tz, "type", "STRING");
        cJSON_AddStringToObject(p_tz, "description", "Optional IANA timezone.");

        cJSON* p_cal = cJSON_AddObjectToObject(props, "calendar_id");
        cJSON_AddStringToObject(p_cal, "type", "STRING");
        cJSON_AddStringToObject(p_cal, "description", "Optional calendar ID.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("time_min"));
        cJSON_AddItemToArray(req, cJSON_CreateString("time_max"));

        cJSON_AddItemToArray(decls, fn);
    }
}

String calendar_tools_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "list_events") == 0) {
        int max_results = tool_get_json_int(args, "max_results", 10);
        return list_events(tool_get_json_string(args, "time_min"),
                           tool_get_json_string(args, "time_max"),
                           max_results,
                           tool_get_json_string(args, "query"),
                           tool_get_json_string(args, "calendar_id"));
    }

    if (strcmp(name, "create_event") == 0) {
        return create_event(tool_get_json_string(args, "summary"),
                            tool_get_json_string(args, "start_time"),
                            tool_get_json_string(args, "end_time"),
                            tool_get_json_string(args, "description"),
                            tool_get_json_string(args, "location"),
                            tool_get_json_string(args, "timezone"),
                            tool_get_json_string(args, "calendar_id"));
    }

    if (strcmp(name, "update_event") == 0) {
        return update_event(tool_get_json_string(args, "event_id"),
                            tool_get_json_string(args, "summary"),
                            tool_get_json_string(args, "start_time"),
                            tool_get_json_string(args, "end_time"),
                            tool_get_json_string(args, "description"),
                            tool_get_json_string(args, "location"),
                            tool_get_json_string(args, "timezone"),
                            tool_get_json_string(args, "calendar_id"));
    }

    if (strcmp(name, "freebusy_query") == 0) {
        return freebusy_query(tool_get_json_string(args, "time_min"),
                              tool_get_json_string(args, "time_max"),
                              tool_get_json_string(args, "timezone"),
                              tool_get_json_string(args, "calendar_id"));
    }

    return String("Error: unknown tool ") + name;
}
