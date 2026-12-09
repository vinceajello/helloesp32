#pragma once

#include <Arduino.h>
#include <cstdint>
#include <lvgl.h>

// Pin mapping for onboard buttons
#define BUTTON_BOOT_PIN  0  // Hardware BOOT button on ESP32-S3 GPIO 0 (Active LOW)

/**
 * @brief Initialize the two hardware buttons:
 * - Button 1 (BOOT): GPIO 0 with internal pullup.
 * - Button 2 (PWR): AXP2101 PMU PEK (Power Key) interrupts over I2C.
 *
 * @return true if initialization succeeded, false otherwise.
 */
bool buttons_init();

/**
 * @brief Poll and debounce the buttons. Must be called regularly inside loop().
 */
void buttons_update();

/**
 * @brief Check if the BOOT button is currently physically held down.
 * @return true while pressed, false when released.
 */
bool button_boot_is_pressed();

/**
 * @brief Check if the BOOT button was clicked (single press and release).
 * Clears the clicked flag upon reading.
 * @return true if a click occurred since last call.
 */
bool button_boot_was_clicked();

/**
 * @brief Check if the PWR button is currently pressed or recently triggered.
 * @return true while active, false otherwise.
 */
bool button_pwr_is_pressed();

/**
 * @brief Check if the PWR button was clicked (short press).
 * Clears the clicked flag upon reading.
 * @return true if a click occurred since last call.
 */
bool button_pwr_was_clicked();

/**
 * @brief Optional callback type for button event handlers.
 */
typedef void (*button_callback_t)();

/**
 * @brief Register a callback for the BOOT button click event.
 */
void button_boot_attach_click(button_callback_t callback);

/**
 * @brief Register a callback for the PWR button click event.
 */
void button_pwr_attach_click(button_callback_t callback);

/**
 * @brief Create an on-screen visual feedback widget for the two buttons using LVGL.
 *
 * @param parent Parent LVGL object (e.g. `screen`).
 */
void buttons_create_feedback_ui(lv_obj_t* parent);

/**
 * @brief Update the visual feedback widget state based on current button states.
 * Call this in loop() alongside buttons_update().
 */
void buttons_update_feedback_ui();
