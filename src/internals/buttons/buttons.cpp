#include "buttons.h"

#include <Arduino.h>

#include "internals/pmu/pmu.h"

namespace {

// Debounce timing
static const uint32_t DEBOUNCE_MS = 25;

// Button 1 (BOOT) states
static bool s_boot_pressed = false;
static bool s_boot_clicked = false;
static bool s_boot_raw_last = false;
static uint32_t s_boot_last_change = 0;
static button_callback_t s_boot_callback = nullptr;

// Button 2 (PWR via AXP2101) states
static bool s_pwr_pressed = false;
static bool s_pwr_clicked = false;
static uint32_t s_pwr_last_poll = 0;
static uint32_t s_pwr_press_start = 0;
static button_callback_t s_pwr_callback = nullptr;

// UI feedback elements (two plain green tabs attached to right screen edge)
static const int16_t BTN_TAB_WIDTH = 10;    // Visible width from right edge (px)
static const int16_t BTN_TAB_RADIUS = 8;    // Left-corner radius (px)
static const int16_t BTN_PWR_HEIGHT = 50;   // Adjust height for physical PWR button
static const int16_t BTN_PWR_Y = 340;       // Adjust Y position from top edge
static const int16_t BTN_BOOT_HEIGHT = 50;  // Adjust height for physical BOOT button
static const int16_t BTN_BOOT_Y = 70;       // Adjust Y position from top edge

static const uint32_t BTN_COLOR_IDLE = 0x000000;     // Black
static const uint32_t BTN_COLOR_PRESSED = 0x00C853;  // Plain green

static lv_obj_t* s_btn_boot = nullptr;
static lv_obj_t* s_btn_pwr = nullptr;
static bool s_ui_created = false;
static bool s_last_ui_boot_pressed = false;
static bool s_last_ui_pwr_pressed = false;

}  // namespace

bool buttons_init() {
    // 1. Initialize hardware BOOT button on GPIO 0
    pinMode(BUTTON_BOOT_PIN, INPUT_PULLUP);
    s_boot_raw_last = (digitalRead(BUTTON_BOOT_PIN) == LOW);
    s_boot_pressed = s_boot_raw_last;
    s_boot_last_change = millis();

    // 2. Enable AXP2101 PMU Power Key (PEK) interrupts
    PMU.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ | XPOWERS_AXP2101_PKEY_POSITIVE_IRQ |
                  XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ);
    PMU.clearIrqStatus();

    s_pwr_last_poll = millis();
    Serial.println("[Buttons] BOOT (GPIO 0) and PWR (AXP2101 PEK) buttons initialized.");
    return true;
}

void buttons_update() {
    uint32_t now = millis();

    // --- 1. Debounce BOOT button (GPIO 0) ---
    bool raw_boot = (digitalRead(BUTTON_BOOT_PIN) == LOW);
    if (raw_boot != s_boot_raw_last) {
        s_boot_last_change = now;
        s_boot_raw_last = raw_boot;
    }

    if ((now - s_boot_last_change) > DEBOUNCE_MS) {
        if (raw_boot != s_boot_pressed) {
            s_boot_pressed = raw_boot;
            if (!s_boot_pressed) {
                // Button released -> registered as a click
                s_boot_clicked = true;
                if (s_boot_callback) {
                    s_boot_callback();
                }
            }
        }
    }

    // --- 2. Poll AXP2101 PMU Power Key (PWR) ---
    // Poll every 20ms to conserve I2C bus bandwidth while remaining responsive
    if (now - s_pwr_last_poll >= 20) {
        s_pwr_last_poll = now;
        uint32_t status = PMU.getIrqStatus();
        if (status != 0) {
            if (PMU.isPekeyPositiveIrq() || PMU.isPekeyShortPressIrq()) {
                s_pwr_pressed = true;
                s_pwr_clicked = true;
                s_pwr_press_start = now;
                if (s_pwr_callback) {
                    s_pwr_callback();
                }
            }
            if (PMU.isPekeyNegativeIrq()) {
                s_pwr_pressed = false;
            }
            PMU.clearIrqStatus();
        } else {
            // Auto-clear PWR state after 300ms if no negative edge is reported
            if (s_pwr_pressed && (now - s_pwr_press_start > 300)) {
                s_pwr_pressed = false;
            }
        }
    }
}

bool button_boot_is_pressed() { return s_boot_pressed; }

bool button_boot_was_clicked() {
    bool clicked = s_boot_clicked;
    s_boot_clicked = false;
    return clicked;
}

bool button_pwr_is_pressed() { return s_pwr_pressed; }

bool button_pwr_was_clicked() {
    bool clicked = s_pwr_clicked;
    s_pwr_clicked = false;
    return clicked;
}

void button_boot_attach_click(button_callback_t callback) { s_boot_callback = callback; }

void button_pwr_attach_click(button_callback_t callback) { s_pwr_callback = callback; }

static lv_obj_t* create_right_edge_tab(lv_obj_t* parent, int16_t height, int16_t y_offset) {
    lv_obj_t* tab = lv_obj_create(parent);
    // Add BTN_TAB_RADIUS to width and shift right by BTN_TAB_RADIUS so only the left corners are rounded
    lv_obj_set_size(tab, BTN_TAB_WIDTH + BTN_TAB_RADIUS, height);
    lv_obj_align(tab, LV_ALIGN_TOP_RIGHT, BTN_TAB_RADIUS, y_offset);
    lv_obj_set_style_bg_color(tab, lv_color_hex(BTN_COLOR_IDLE), 0);
    lv_obj_set_style_bg_opa(tab, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tab, 0, 0);
    lv_obj_set_style_radius(tab, BTN_TAB_RADIUS, 0);
    lv_obj_set_style_pad_all(tab, 0, 0);
    lv_obj_clear_flag(tab, LV_OBJ_FLAG_SCROLLABLE);
    return tab;
}

void buttons_create_feedback_ui(lv_obj_t* parent) {
    if (parent == nullptr || s_ui_created) {
        return;
    }

    // Prevent LVGL from drawing a horizontal scrollbar when tabs extend past the right edge
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(parent, LV_SCROLLBAR_MODE_OFF);

    s_btn_pwr = create_right_edge_tab(parent, BTN_PWR_HEIGHT, BTN_PWR_Y);
    s_btn_boot = create_right_edge_tab(parent, BTN_BOOT_HEIGHT, BTN_BOOT_Y);

    s_ui_created = true;
    s_last_ui_boot_pressed = false;
    s_last_ui_pwr_pressed = false;
}

void buttons_update_feedback_ui() {
    if (!s_ui_created) {
        return;
    }

    bool boot_pressed = s_boot_pressed;
    bool pwr_pressed = s_pwr_pressed;

    if (boot_pressed != s_last_ui_boot_pressed) {
        s_last_ui_boot_pressed = boot_pressed;
        lv_obj_set_style_bg_color(s_btn_boot, lv_color_hex(boot_pressed ? BTN_COLOR_PRESSED : BTN_COLOR_IDLE), 0);
    }

    if (pwr_pressed != s_last_ui_pwr_pressed) {
        s_last_ui_pwr_pressed = pwr_pressed;
        lv_obj_set_style_bg_color(s_btn_pwr, lv_color_hex(pwr_pressed ? BTN_COLOR_PRESSED : BTN_COLOR_IDLE), 0);
    }
}
