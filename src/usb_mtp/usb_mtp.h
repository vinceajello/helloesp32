#pragma once

#include <Arduino.h>

#include <cstdint>

/**
 * @brief Initialize the USB MTP worker task and register the SSD event callback.
 *
 * Note: The TinyUSB MTP interface descriptor is auto-registered before USB.begin()
 * via a static constructor so it enumerates alongside USB CDC Serial.
 */
void usb_mtp_init();

/**
 * @brief Send an MTP interrupt event to the host if an MTP session is open.
 */
void usb_mtp_notify_event(uint16_t event_code, uint32_t param1);

/**
 * @brief Returns true if an MTP session is currently open with the PC.
 */
bool usb_mtp_is_session_open();
