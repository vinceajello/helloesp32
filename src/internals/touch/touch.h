#pragma once

#include <Arduino.h>
#include <cstdint>

enum TouchGesture {
    TOUCH_GESTURE_NONE = 0,
    TOUCH_SWIPE_LEFT,
    TOUCH_SWIPE_RIGHT,
    TOUCH_SWIPE_UP,
    TOUCH_SWIPE_DOWN
};

/**
 * @brief Initialize the FT3168 capacitive touch controller on the shared I2C bus (0x38).
 * @return true if the touch controller responded on I2C, false otherwise.
 */
bool touch_init();

/**
 * @brief Poll the touch controller and track swipe gestures. Call regularly in loop().
 */
void touch_update();

/**
 * @brief Consume and return the last detected swipe gesture (or TOUCH_GESTURE_NONE).
 */
TouchGesture touch_consume_gesture();
