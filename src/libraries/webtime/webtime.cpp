#include "webtime.h"

#include <WiFi.h>
#include <sys/time.h>

namespace {

struct TzEntry {
    const char* name;
    const char* posix;
};

static const TzEntry kTimezones[] = {
    {"UTC", "UTC0"},
    {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe/Paris", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Rome", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Madrid", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Amsterdam", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Zurich", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Athens", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Istanbul", "<+03>-3"},
    {"America/New_York", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"America/Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Sao_Paulo", "<-03>3"},
    {"Asia/Dubai", "<+04>-4"},
    {"Asia/Kolkata", "IST-5:30"},
    {"Asia/Singapore", "<+08>-8"},
    {"Asia/Shanghai", "CST-8"},
    {"Asia/Tokyo", "JST-9"},
    {"Asia/Seoul", "KST-9"},
    {"Australia/Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Pacific/Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
};

static const char* resolve_posix_tz(const String& timezone) {
    String tz = timezone;
    tz.trim();
    if (tz.length() == 0) {
        return "UTC0";
    }
    for (const auto& entry : kTimezones) {
        if (tz.equalsIgnoreCase(entry.name)) {
            return entry.posix;
        }
    }
    // Fallback: treat input as a raw POSIX TZ string
    return timezone.c_str();
}

static bool s_synced = false;

}  // namespace

bool webtime_init(const String& timezone, uint32_t timeout_ms) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WebTime] WiFi not connected, skipping sync.");
        s_synced = false;
        return false;
    }

    const char* posix_tz = resolve_posix_tz(timezone);
    Serial.printf("[WebTime] Syncing clock via NTP (TZ=%s -> %s)...\n",
                  timezone.length() > 0 ? timezone.c_str() : "UTC", posix_tz);

    configTzTime(posix_tz, "pool.ntp.org", "time.google.com", "time.nist.gov");

    struct tm timeinfo;
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (getLocalTime(&timeinfo, 250)) {
            s_synced = true;
            Serial.printf("[WebTime] Synced: %s\n", webtime_get_formatted().c_str());
            return true;
        }
        delay(50);
    }

    Serial.println("[WebTime] NTP sync timed out.");
    s_synced = false;
    return false;
}

bool webtime_is_synced() {
    if (s_synced) return true;
    time_t now = time(nullptr);
    return (now > 1700000000);
}

bool webtime_get_local_time(struct tm* out_tm) {
    if (!out_tm || !webtime_is_synced()) {
        return false;
    }
    time_t now = time(nullptr);
    localtime_r(&now, out_tm);
    return true;
}

String webtime_get_formatted(const char* fmt) {
    struct tm timeinfo;
    if (!webtime_get_local_time(&timeinfo)) {
        return "Not synced";
    }
    char buf[64];
    size_t n = strftime(buf, sizeof(buf), fmt ? fmt : "%Y-%m-%d %H:%M:%S", &timeinfo);
    if (n == 0) {
        return "Not synced";
    }
    return String(buf);
}
