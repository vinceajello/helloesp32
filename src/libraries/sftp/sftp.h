#pragma once

#include <Arduino.h>
#include <cstdint>

/**
 * @brief Initialize mDNS (default "pix.local") and start the background SFTP server.
 *
 * Exposes the microSD card mounted at "/sdcard" over SFTP (SSH subsystem "sftp")
 * using password authentication with the provided username and password.
 * Clients can connect via "<mdns_host>.local" or the device's IP address.
 *
 * @param username Username required for SFTP login.
 * @param password Password required for SFTP login.
 * @param port TCP port to listen on (default: 22).
 * @param mdns_host mDNS hostname without ".local" suffix (default: "pix").
 * @return true if the server task and mDNS started successfully, false otherwise.
 */
bool sftp_init(const String& username, const String& password, uint16_t port = 22, const char* mdns_host = "pix");

/**
 * @brief Stop the SFTP server task and release server resources.
 */
void sftp_stop();

/**
 * @brief Check whether the SFTP server is currently running.
 */
bool sftp_is_running();
