#include "buttons.h"

#include <Arduino.h>
#include "pmu/pmu.h"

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

// UI feedback elements
static lv_obj_t* s_panel = nullptr;
static lv_obj_t* s_btn_boot = nullptr;
static lv_obj_t* s_label_boot = nullptr;
static lv_obj_t* s_btn_pwr = nullptr;
static lv_obj_t* s_label_pwr = nullptr;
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
    PMU.enableIRQ(
        XPOWERS_AXP2101_PKEY_SHORT_IRQ |
        XPOWERS_AXP2101_PKEY_LONG_IRQ |
        XPOWERS_AXP2101_PKEY_POSITIVE_IRQ |
        XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ
    );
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

bool button_boot_is_pressed() {
    return s_boot_pressed;
}

bool button_boot_was_clicked() {
    bool clicked = s_boot_clicked;
    s_boot_clicked = false;
    return clicked;
}

bool button_pwr_is_pressed() {
    return s_pwr_pressed;
}

bool button_pwr_was_clicked() {
    bool clicked = s_pwr_clicked;
    s_pwr_clicked = false;
    return clicked;
}

void button_boot_attach_click(button_callback_t callback) {
    s_boot_callback = callback;
}

void button_pwr_attach_click(button_callback_t callback) {
    s_pwr_callback = callback;
}

void buttons_create_feedback_ui(lv_obj_t* parent) {
    if (parent == nullptr || s_ui_created) {
        return;
    }

    // Main background card docked at the bottom of the display
    s_panel = lv_obj_create(parent);
    lv_obj_set_size(s_panel, 350, 64);
    lv_obj_align(s_panel, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(s_panel, lv_color_hex(0x181820), 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(0x2E2E3E), 0);
    lv_obj_set_style_border_width(s_panel, 2, 0);
    lv_obj_set_style_radius(s_panel, 14, 0);
    lv_obj_set_style_pad_all(s_panel, 6, 0);
    lv_obj_clear_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);

    // --- BOOT Button Pill ---
    s_btn_boot = lv_obj_create(s_panel);
    lv_obj_set_size(s_btn_boot, 160, 48);
    lv_obj_align(s_btn_boot, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_set_style_bg_color(s_btn_boot, lv_color_hex(0x242432), 0);
    lv_obj_set_style_border_color(s_btn_boot, lv_color_hex(0x38384C), 0);
    lv_obj_set_style_border_width(s_btn_boot, 1, 0);
    lv_obj_set_style_radius(s_btn_boot, 10, 0);
    lv_obj_clear_flag(s_btn_boot, LV_OBJ_FLAG_SCROLLABLE);

    s_label_boot = lv_label_create(s_btn_boot);
    lv_label_set_text(s_label_boot, "BOOT: Idle");
    lv_obj_set_style_text_color(s_label_boot, lv_color_hex(0x9999AA), 0);
    lv_obj_center(s_label_boot);

    // --- PWR Button Pill ---
    s_btn_pwr = lv_obj_create(s_panel);
    lv_obj_set_size(s_btn_pwr, 160, 48);
    lv_obj_align(s_btn_pwr, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_set_style_bg_color(s_btn_pwr, lv_color_hex(0x242432), 0);
    lv_obj_set_style_border_color(s_btn_pwr, lv_color_hex(0x38384C), 0);
    lv_obj_set_style_border_width(s_btn_pwr, 1, 0);
    lv_obj_set_style_radius(s_btn_pwr, 10, 0);
    lv_obj_clear_flag(s_btn_pwr, LV_OBJ_FLAG_SCROLLABLE);

    s_label_pwr = lv_label_create(s_btn_pwr);
    lv_label_set_text(s_label_pwr, "PWR: Idle");
    lv_obj_set_style_text_color(s_label_pwr, lv_color_hex(0x9999AA), 0);
    lv_obj_center(s_label_pwr);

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

    // Update BOOT pill appearance on state change
    if (boot_pressed != s_last_ui_boot_pressed) {
        s_last_ui_boot_pressed = boot_pressed;
        if (boot_pressed) {
            lv_obj_set_style_bg_color(s_btn_boot, lv_color_hex(0x00E5FF), 0);  // Cyan
            lv_obj_set_style_border_color(s_btn_boot, lv_color_hex(0x80F2FF), 0);
            lv_label_set_text(s_label_boot, "BOOT: Pressed!");
            lv_obj_set_style_text_color(s_label_boot, lv_color_hex(0x000000), 0);
        } else {
            lv_obj_set_style_bg_color(s_btn_boot, lv_color_hex(0x242432), 0);
            lv_obj_set_style_border_color(s_btn_boot, lv_color_hex(0x38384C), 0);
            lv_label_set_text(s_label_boot, "BOOT: Idle");
            lv_obj_set_style_text_color(s_label_boot, lv_color_hex(0x9999AA), 0);
        }
    }

    // Update PWR pill appearance on state change
    if (pwr_pressed != s_last_ui_pwr_pressed) {
        s_last_ui_pwr_pressed = pwr_pressed;
        if (pwr_pressed) {
            lv_obj_set_style_bg_color(s_btn_pwr, lv_color_hex(0xFF9100), 0);  // Bright Amber / Orange
            lv_obj_set_style_border_color(s_btn_pwr, lv_color_hex(0xFFC400), 0);
            lv_label_set_text(s_label_pwr, "PWR: Pressed!");
            lv_obj_set_style_text_color(s_label_pwr, lv_color_hex(0x000000), 0);
        } else {
            lv_obj_set_style_bg_color(s_btn_pwr, lv_color_hex(0x242432), 0);
            lv_obj_set_style_border_color(s_btn_pwr, lv_color_hex(0x38384C), 0);
            lv_label_set_text(s_label_pwr, "PWR: Idle");
            lv_obj_set_style_text_color(s_label_pwr, lv_color_hex(0x9999AA), 0);
        }
    }
}
