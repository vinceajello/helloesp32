#pragma once

#include <lvgl.h>
#include <cstdint>

enum UiFaceState {
    UI_FACE_IDLE = 0,     // White blinking pixel eyes, no mouth
    UI_FACE_CONNECTING,   // Cyan blinking pixel eyes
    UI_FACE_LISTENING,    // Green blinking pixel eyes (agent listening)
    UI_FACE_SPEAKING,     // Green blinking pixel eyes + animated sound-wave mouth
    UI_FACE_ERROR         // Red pixel eyes
};

enum UiFaceToolIcon {
    UI_FACE_TOOL_NONE = 0,
    UI_FACE_TOOL_NOTES,
    UI_FACE_TOOL_EMAIL,
    UI_FACE_TOOL_MEMORY,
    UI_FACE_TOOL_CALENDAR,
    UI_FACE_TOOL_REMINDERS,
    UI_FACE_TOOL_TIMERS,
    UI_FACE_TOOL_NOTIFICATIONS,
    UI_FACE_TOOL_IMAGE
};

/**
 * @brief Create the pixel-style face UI (blinking eyes + sound-wave mouth) on a black screen.
 *
 * @param parent Parent LVGL screen object.
 */
void ui_face_create(lv_obj_t* parent);

/**
 * @brief Set the current face expression/state (changes eye color and mouth visibility).
 */
void ui_face_set_state(UiFaceState state);

/**
 * @brief Set the normalized audio amplitude [0.0f, 1.0f] for the sound-wave mouth animation.
 */
void ui_face_set_mouth_level(float level);

/**
 * @brief Show a white tool icon at the mouth position for hold_ms milliseconds.
 *        Thread-safe (applied on the next ui_face_update() tick).
 */
void ui_face_set_tool_icon(UiFaceToolIcon icon, uint32_t hold_ms = 2000);

/**
 * @brief Show or hide the small green notification indicator dot at the bottom of the screen.
 *        Thread-safe (applied on the next ui_face_update() tick).
 */
void ui_face_set_notification_indicator(bool visible);

/**
 * @brief Display a full-screen RGB565 (byte-swapped for LV_COLOR_16_SWAP) image overlay.
 *        Thread-safe: copies pixels into an internal PSRAM buffer and updates on the next ui_face_update().
 */
bool ui_face_show_image_rgb565(const uint16_t* pixels, uint16_t width, uint16_t height);

/**
 * @brief Hide the full-screen image overlay and return to Pix's face.
 *        Thread-safe (applied on the next ui_face_update() tick).
 */
void ui_face_hide_image();

/**
 * @brief Check whether a full-screen image is currently being displayed.
 */
bool ui_face_is_image_shown();

/**
 * @brief Show or hide the colored listening border around the displayed image.
 *        Thread-safe (applied on the next ui_face_update() tick).
 */
void ui_face_set_image_listening_border(bool visible);

/**
 * @brief Update blinking and sound-wave mouth animations. Call every frame in loop().
 */
void ui_face_update();
