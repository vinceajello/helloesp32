#pragma once

#include <Arduino.h>
#include <time.h>

/**
 * Supported TIMEZONE values (IANA names, or any standard POSIX TZ string):
 *   "UTC"                 - Coordinated Universal Time (UTC+0)
 *   "Europe/London"       - UK / GMT / BST
 *   "Europe/Paris"        - Central European Time (CET/CEST)
 *   "Europe/Berlin"       - Central European Time (CET/CEST)
 *   "Europe/Rome"         - Central European Time (CET/CEST)
 *   "Europe/Madrid"       - Central European Time (CET/CEST)
 *   "Europe/Amsterdam"    - Central European Time (CET/CEST)
 *   "Europe/Zurich"       - Central European Time (CET/CEST)
 *   "Europe/Athens"       - Eastern European Time (EET/EEST)
 *   "Europe/Istanbul"     - Turkey Time (TRT, UTC+3)
 *   "America/New_York"    - US Eastern Time (EST/EDT)
 *   "America/Chicago"     - US Central Time (CST/CDT)
 *   "America/Denver"      - US Mountain Time (MST/MDT)
 *   "America/Los_Angeles" - US Pacific Time (PST/PDT)
 *   "America/Sao_Paulo"   - Brasilia Time (BRT, UTC-3)
 *   "Asia/Dubai"          - Gulf Standard Time (GST, UTC+4)
 *   "Asia/Kolkata"        - India Standard Time (IST, UTC+5:30)
 *   "Asia/Singapore"      - Singapore Time (SGT, UTC+8)
 *   "Asia/Shanghai"       - China Standard Time (CST, UTC+8)
 *   "Asia/Tokyo"          - Japan Standard Time (JST, UTC+9)
 *   "Asia/Seoul"          - Korea Standard Time (KST, UTC+9)
 *   "Australia/Sydney"    - Australian Eastern Time (AEST/AEDT)
 *   "Pacific/Auckland"    - New Zealand Time (NZST/NZDT)
 *
 * If empty, defaults to "UTC". Any custom POSIX TZ string (e.g. "CET-1CEST,M3.5.0,M10.5.0/3")
 * is also accepted directly.
 */

/**
 * @brief Synchronize the ESP32 system clock via NTP using the given timezone.
 *        Requires an active WiFi connection.
 *
 * @param timezone IANA timezone name or POSIX TZ string (empty defaults to "UTC").
 * @param timeout_ms Maximum time in milliseconds to wait for NTP sync.
 * @return true if the clock was synchronized, false otherwise.
 */
bool webtime_init(const String& timezone = "UTC", uint32_t timeout_ms = 8000);

/**
 * @brief Check whether the system clock has been synchronized.
 */
bool webtime_is_synced();

/**
 * @brief Populate a struct tm with the current local time.
 * @return true if synchronized and valid, false otherwise.
 */
bool webtime_get_local_time(struct tm* out_tm);

/**
 * @brief Return the current local date and time formatted with strftime.
 * @param fmt strftime format string (default: "%Y-%m-%d %H:%M:%S").
 */
String webtime_get_formatted(const char* fmt = "%Y-%m-%d %H:%M:%S");
