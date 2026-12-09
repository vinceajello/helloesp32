
#include "wifi_scan.h"

#include <WiFi.h>
#include <esp_wifi_types.h>

static unsigned long last_scan_time = 0;
static const unsigned long SCAN_INTERVAL_MS = 15000;  // Re-scan every 15 seconds
static bool is_scanning = false;

static const char* wifi_auth_to_string(wifi_auth_mode_t auth) {
    switch (auth) {
        case WIFI_AUTH_OPEN:
            return "Open";
        case WIFI_AUTH_WEP:
            return "WEP";
        case WIFI_AUTH_WPA_PSK:
            return "WPA";
        case WIFI_AUTH_WPA2_PSK:
            return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK:
            return "WPA/WPA2";
        case WIFI_AUTH_WPA2_ENTERPRISE:
            return "WPA2-Enterprise";
        case WIFI_AUTH_WPA3_PSK:
            return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return "WPA2/WPA3";
        case WIFI_AUTH_WAPI_PSK:
            return "WAPI";
        default:
            return "Unknown";
    }
}

static void print_scan_results(int16_t n) {
    if (n <= 0) {
        Serial.println("[WiFi] No networks found.");
        return;
    }

    Serial.printf("\n================ WiFi Scan: %d networks found ================\n", n);
    Serial.printf("%-3s | %-32s | %-7s | %-4s | %-16s | %s\n", "#", "SSID", "RSSI", "CHAN", "AUTH", "BSSID");
    Serial.println("-------------------------------------------------------------------------------");

    for (int i = 0; i < n; ++i) {
        String ssid = WiFi.SSID(i);
        if (ssid.length() == 0) {
            ssid = "[Hidden Network]";
        }
        Serial.printf("%-3d | %-32.32s | %4ddBm | %-4d | %-16s | %s\n", i + 1, ssid.c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i),
                      wifi_auth_to_string(WiFi.encryptionType(i)), WiFi.BSSIDstr(i).c_str());
    }
    Serial.println("===============================================================================\n");
}

static const char* wifi_status_to_string(wl_status_t status) {
    switch (status) {
        case WL_IDLE_STATUS:
            return "IDLE";
        case WL_NO_SSID_AVAIL:
            return "NO_SSID_AVAIL";
        case WL_SCAN_COMPLETED:
            return "SCAN_COMPLETED";
        case WL_CONNECTED:
            return "CONNECTED";
        case WL_CONNECT_FAILED:
            return "CONNECT_FAILED";
        case WL_CONNECTION_LOST:
            return "CONNECTION_LOST";
        case WL_DISCONNECTED:
            return "DISCONNECTED";
        default:
            return "UNKNOWN";
    }
}

void wifi_init() {
    Serial.println("[WiFi] Initializing WiFi in Station mode...");
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    delay(100);
}

bool wifi_connect(const String& ssid, const String& password, uint32_t timeout_ms) {
    if (ssid.length() == 0) {
        Serial.println("[WiFi] Cannot connect: SSID is empty.");
        return false;
    }

    if (WiFi.getMode() != WIFI_STA) {
        WiFi.mode(WIFI_STA);
    }

    Serial.printf("[WiFi] Connecting to \"%s\"...\n", ssid.c_str());
    const char* pass = password.length() > 0 ? password.c_str() : nullptr;
    WiFi.begin(ssid.c_str(), pass);

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeout_ms) {
        delay(250);
    }

    wl_status_t status = WiFi.status();
    if (status == WL_CONNECTED) {
        Serial.printf("[WiFi] Connected! IP: %s, RSSI: %d dBm\n",
                      WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
        return true;
    }

    Serial.printf("[WiFi] Connection failed after %lu ms (status=%d: %s).\n",
                  millis() - start, (int)status, wifi_status_to_string(status));
    WiFi.disconnect();
    return false;
}

void wifi_scan_sync() {
    Serial.println("[WiFi] Starting synchronous WiFi scan...");
    unsigned long start = millis();
    int16_t n = WiFi.scanNetworks();
    unsigned long duration = millis() - start;

    Serial.printf("[WiFi] Scan completed in %lu ms.\n", duration);
    print_scan_results(n);
    WiFi.scanDelete();
    last_scan_time = millis();
    is_scanning = false;
}

void wifi_scan_start_async() {
    if (is_scanning) {
        return;
    }
    Serial.println("[WiFi] Starting background WiFi scan...");
    WiFi.scanNetworks(true);  // async = true
    is_scanning = true;
}

void wifi_scan_update() {
    if (is_scanning) {
        int16_t n = WiFi.scanComplete();
        if (n >= 0) {
            print_scan_results(n);
            WiFi.scanDelete();
            is_scanning = false;
            last_scan_time = millis();
        } else if (n == WIFI_SCAN_FAILED) {
            Serial.println("[WiFi] Scan failed! Will retry later.");
            is_scanning = false;
            last_scan_time = millis();
        }
    } else {
        if (millis() - last_scan_time >= SCAN_INTERVAL_MS) {
            wifi_scan_start_async();
        }
    }
}
