#pragma once
#include <Arduino.h>

/**
 * @brief Initialize the WiFi hardware in Station mode (disconnected).
 */
void wifi_init();

/**
 * @brief Connect to a WiFi access point in Station mode.
 *
 * Blocks until connected or the timeout elapses.
 *
 * @param ssid Network SSID to connect to.
 * @param password Network password (empty string for open networks).
 * @param timeout_ms Maximum time to wait for a connection, in milliseconds.
 * @return true if connected (WL_CONNECTED), false otherwise.
 */
bool wifi_connect(const String& ssid, const String& password, uint32_t timeout_ms = 15000);

/**
 * @brief Perform a blocking WiFi scan and print all discovered SSIDs to Serial.
 */
void wifi_scan_sync();

/**
 * @brief Start a non-blocking (asynchronous) WiFi scan.
 */
void wifi_scan_start_async();

/**
 * @brief Check status of asynchronous scan and handle periodic rescanning.
 * Call this inside loop(). It does not block LVGL execution.
 */
void wifi_scan_update();
