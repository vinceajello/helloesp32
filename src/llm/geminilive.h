#pragma once

#include <Arduino.h>
#include <cstdint>
#include <lvgl.h>

/**
 * @brief Initialize the Google Gemini Live API client.
 *
 * @param api_key Google Gemini API key (e.g. GEMINI_API_KEY from setup.txt).
 * @param model Gemini Live model resource name (default: "models/gemini-2.5-flash-native-audio-preview-12-2025").
 * @param voice Prebuilt voice name (e.g. "Puck", "Charon", "Kore", "Fenrir", "Aoede", "Zephyr"). Empty = model default.
 * @param system_instruction Optional system prompt for the assistant.
 * @return true if API key is valid and buffers allocated, false otherwise.
 */
bool gemini_live_init(
    const String& api_key,
    const String& model = "models/gemini-2.5-flash-native-audio-preview-12-2025",
    const String& voice = "",
    const String& system_instruction = ""
);

/**
 * @brief Start a bidirectional Gemini Live WebSocket session (non-blocking).
 * Connects over wss://, sends setup payload, and starts streaming 16kHz mic input
 * and 24kHz speaker output with built-in VAD and barge-in interruption handling.
 *
 * @return true if session startup was initiated.
 */
bool gemini_live_start();

/**
 * @brief Stop the active Gemini Live session and close the WebSocket.
 */
void gemini_live_stop();

/**
 * @brief Toggle the Gemini Live session on or off.
 */
void gemini_live_toggle();

/**
 * @brief Check whether a Gemini Live session is currently connecting or active.
 */
bool gemini_live_is_active();

/**
 * @brief Non-blocking update tick. Call this in loop() on every frame.
 * Updates LVGL UI state and handles BOOT button toggle.
 */
void gemini_live_update();

/**
 * @brief Create the on-screen Gemini Live UI card (reusing the STT card layout).
 *
 * @param parent Parent LVGL object (typically `screen`).
 */
void gemini_live_create_ui(lv_obj_t* parent);

/**
 * @brief Update the body text displayed inside the Gemini Live UI card.
 *
 * @param text Null-terminated text to display.
 */
void gemini_live_set_ui_text(const char* text);
