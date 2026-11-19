#pragma once
#include <Arduino.h>

/**
 * @brief Initialize the Wi-Fi hardware in Station mode (disconnected).
 */
void wifi_init();

/**
 * @brief Perform a blocking Wi-Fi scan and print all discovered SSIDs to Serial.
 */
void wifi_scan_sync();

/**
 * @brief Start a non-blocking (asynchronous) Wi-Fi scan.
 */
void wifi_scan_start_async();

/**
 * @brief Check status of asynchronous scan and handle periodic rescanning.
 * Call this inside loop(). It does not block LVGL execution.
 */
void wifi_scan_update();
