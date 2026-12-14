#include "touch.h"

#include <Wire.h>
#include <stdlib.h>

namespace {

static const uint8_t FT3168_I2C_ADDR = 0x38;
static const uint8_t CST820_I2C_ADDR = 0x15;
static const uint32_t TOUCH_POLL_INTERVAL_MS = 20;
static const int16_t SWIPE_THRESHOLD_PX = 40;

static uint8_t s_touch_addr = 0;  // 0 = auto-probe both 0x38 and 0x15
static uint32_t s_last_poll_ms = 0;
static bool s_touching = false;
static int16_t s_start_x = 0;
static int16_t s_start_y = 0;
static int16_t s_last_x = 0;
static int16_t s_last_y = 0;
static TouchGesture s_pending_gesture = TOUCH_GESTURE_NONE;

static bool i2c_probe(uint8_t addr) {
    Wire.beginTransmission(addr);
    return (Wire.endTransmission() == 0);
}

static void cst820_disable_autosleep() {
    Wire.beginTransmission(CST820_I2C_ADDR);
    Wire.write(0xFE);
    Wire.write(0xFF);
    Wire.endTransmission();
}

// Both FT3168 (0x38) and CST820 (0x15) share the 0x02..0x06 touch point register layout:
// 0x02 = finger count, 0x03/0x04 = X (12-bit), 0x05/0x06 = Y (12-bit)
static bool read_touch_point_at(uint8_t addr, bool& pressed, int16_t& x, int16_t& y) {
    Wire.beginTransmission(addr);
    Wire.write(0x02);
    if (Wire.endTransmission(false) != 0) {
        return false;
    }

    uint8_t n = Wire.requestFrom(addr, (uint8_t)5);
    if (n < 5) {
        return false;
    }

    uint8_t td_status = Wire.read();
    uint8_t xh = Wire.read();
    uint8_t xl = Wire.read();
    uint8_t yh = Wire.read();
    uint8_t yl = Wire.read();

    uint8_t points = td_status & 0x0F;
    if (points > 0 && points <= 2) {
        pressed = true;
        x = (int16_t)(((xh & 0x0F) << 8) | xl);
        y = (int16_t)(((yh & 0x0F) << 8) | yl);
    } else {
        pressed = false;
    }
    return true;
}

static bool read_touch_point(bool& pressed, int16_t& x, int16_t& y) {
    if (s_touch_addr != 0) {
        if (read_touch_point_at(s_touch_addr, pressed, x, y)) {
            return true;
        }
        // CST820 may NACK while asleep (no finger touching) -> treat as not pressed
        pressed = false;
        return true;
    }

    // Auto-detect on the fly (CST820 only ACKs when awake/touched)
    if (read_touch_point_at(FT3168_I2C_ADDR, pressed, x, y)) {
        s_touch_addr = FT3168_I2C_ADDR;
        Serial.println("[Touch] Locked onto FT3168 (0x38)");
        return true;
    }
    if (read_touch_point_at(CST820_I2C_ADDR, pressed, x, y)) {
        s_touch_addr = CST820_I2C_ADDR;
        cst820_disable_autosleep();
        Serial.println("[Touch] Locked onto CST820 (0x15)");
        return true;
    }
    return false;
}

}  // namespace

bool touch_init() {
    String found;
    for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
        if (i2c_probe(addr)) {
            if (found.length() > 0) found += ", ";
            char buf[8];
            snprintf(buf, sizeof(buf), "0x%02X", addr);
            found += buf;
        }
    }
    Serial.printf("[Touch] I2C devices: %s\n", found.length() > 0 ? found.c_str() : "(none)");

    if (i2c_probe(FT3168_I2C_ADDR)) {
        s_touch_addr = FT3168_I2C_ADDR;
        Serial.println("[Touch] FT3168 (0x38) initialized");
        return true;
    }
    if (i2c_probe(CST820_I2C_ADDR)) {
        s_touch_addr = CST820_I2C_ADDR;
        cst820_disable_autosleep();
        Serial.println("[Touch] CST820 (0x15) initialized");
        return true;
    }

    // CST820 sleeps until first touch — keep polling enabled so it wakes on touch
    s_touch_addr = 0;
    Serial.println("[Touch] Controller asleep at boot; will auto-detect 0x38/0x15 on touch");
    return true;
}

void touch_update() {
    uint32_t now = millis();
    if (now - s_last_poll_ms < TOUCH_POLL_INTERVAL_MS) {
        return;
    }
    s_last_poll_ms = now;

    bool pressed = false;
    int16_t x = 0, y = 0;
    if (!read_touch_point(pressed, x, y)) {
        if (s_touching) {
            pressed = false;
        } else {
            return;
        }
    }

    if (pressed) {
        if (!s_touching) {
            s_touching = true;
            s_start_x = x;
            s_start_y = y;
        }
        s_last_x = x;
        s_last_y = y;
    } else if (s_touching) {
        s_touching = false;
        int16_t dx = s_last_x - s_start_x;
        int16_t dy = s_last_y - s_start_y;
        int16_t adx = (dx < 0) ? -dx : dx;
        int16_t ady = (dy < 0) ? -dy : dy;

        if (adx >= SWIPE_THRESHOLD_PX && adx > ady) {
            s_pending_gesture = (dx < 0) ? TOUCH_SWIPE_LEFT : TOUCH_SWIPE_RIGHT;
            Serial.printf("[Touch] Swipe %s (dx=%d, dy=%d)\n",
                          (dx < 0) ? "LEFT" : "RIGHT", (int)dx, (int)dy);
        } else if (ady >= SWIPE_THRESHOLD_PX && ady > adx) {
            s_pending_gesture = (dy < 0) ? TOUCH_SWIPE_UP : TOUCH_SWIPE_DOWN;
            Serial.printf("[Touch] Swipe %s (dx=%d, dy=%d)\n",
                          (dy < 0) ? "UP" : "DOWN", (int)dx, (int)dy);
        }
    }
}

TouchGesture touch_consume_gesture() {
    TouchGesture g = s_pending_gesture;
    s_pending_gesture = TOUCH_GESTURE_NONE;
    return g;
}
