#include "ui/face/ui_face.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cmath>
#include <cstring>

#include "icons/tools/tool_icons.h"
#include "libraries/graphics/graphics.h"

namespace {

// Pixel Eyes geometry
static const int16_t EYE_WIDTH = 54;
static const int16_t EYE_HEIGHT = 74;
static const int16_t EYE_CLOSED_HEIGHT = 8;
static const int16_t EYE_X_OFFSET = 64;
static const int16_t EYE_Y_OFFSET = -52;

// Sound-wave Mouth geometry (pixel equalizer bars)
static const int MOUTH_BAR_COUNT = 9;
static const int16_t MOUTH_BAR_WIDTH = 12;
static const int16_t MOUTH_BAR_GAP = 6;
static const int16_t MOUTH_MAX_HEIGHT = 68;
static const int16_t MOUTH_MIN_HEIGHT = 6;
static const int16_t MOUTH_Y_OFFSET = 76;

// Colors
static const uint32_t COLOR_WHITE = 0xFFFFFF;
static const uint32_t COLOR_GREEN = 0x00FF88;
static const uint32_t COLOR_CYAN = 0x00E5FF;
static const uint32_t COLOR_RED = 0xFF5252;

static lv_obj_t* s_eye_left = nullptr;
static lv_obj_t* s_eye_right = nullptr;
static lv_obj_t* s_mouth_bars[MOUTH_BAR_COUNT] = {nullptr};
static lv_obj_t* s_tool_icon_img = nullptr;
static lv_obj_t* s_notif_dot = nullptr;
static lv_obj_t* s_image_overlay = nullptr;
static lv_obj_t* s_image_view = nullptr;
static lv_obj_t* s_listen_border = nullptr;

static SemaphoreHandle_t s_img_mutex = nullptr;
static uint16_t* s_img_buf = nullptr;
static uint16_t s_img_w = 0;
static uint16_t s_img_h = 0;
static lv_img_dsc_t s_img_dsc = {};
static volatile bool s_image_visible = false;
static bool s_applied_image_visible = false;
static volatile bool s_image_dirty = false;
static uint32_t s_last_applied_eye_color = COLOR_WHITE;
static uint32_t s_applied_border_color = COLOR_GREEN;
static volatile bool s_listen_border_visible = false;
static bool s_applied_listen_border_visible = false;

static UiFaceState s_state = UI_FACE_IDLE;
static UiFaceState s_last_applied_state = UI_FACE_IDLE;
static volatile UiFaceToolIcon s_tool_icon = UI_FACE_TOOL_NONE;
static volatile uint32_t s_tool_icon_until_ms = 0;
static UiFaceToolIcon s_applied_tool_icon = UI_FACE_TOOL_NONE;
static volatile bool s_notif_dot_visible = false;
static bool s_applied_notif_dot_visible = false;
static float s_mouth_level = 0.0f;
static float s_smoothed_level = 0.0f;
static bool s_created = false;

// Blink state machine
enum BlinkPhase { BLINK_OPEN = 0, BLINK_CLOSING, BLINK_HOLD_CLOSED, BLINK_OPENING };
static BlinkPhase s_blink_phase = BLINK_OPEN;
static uint32_t s_blink_phase_start = 0;
static uint32_t s_next_blink_ms = 0;
static int16_t s_current_eye_h = EYE_HEIGHT;
static uint32_t s_last_wave_ms = 0;
static float s_wave_phase = 0.0f;

static uint32_t next_blink_delay() { return 2400 + (esp_random() % 2800); }

static uint32_t get_eye_color(UiFaceState state) {
    switch (state) {
        case UI_FACE_LISTENING:
        case UI_FACE_SPEAKING:
            return COLOR_GREEN;
        case UI_FACE_CONNECTING:
            return COLOR_CYAN;
        case UI_FACE_ERROR:
            return COLOR_RED;
        case UI_FACE_IDLE:
        default:
            return COLOR_WHITE;
    }
}

static lv_obj_t* create_pixel_box(lv_obj_t* parent, int16_t w, int16_t h, int16_t x_ofs, int16_t y_ofs, uint32_t color_hex) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_set_size(obj, w, h);
    lv_obj_align(obj, LV_ALIGN_CENTER, x_ofs, y_ofs);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color_hex), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);  // Sharp pixel-style corners
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void set_eyes_height(int16_t h) {
    if (h == s_current_eye_h) return;
    s_current_eye_h = h;
    if (s_eye_left) lv_obj_set_height(s_eye_left, h);
    if (s_eye_right) lv_obj_set_height(s_eye_right, h);
}

static void update_blink(uint32_t now) {
    const uint32_t CLOSE_MS = 65;
    const uint32_t HOLD_MS = 55;
    const uint32_t OPEN_MS = 75;

    switch (s_blink_phase) {
        case BLINK_OPEN:
            if (now >= s_next_blink_ms) {
                s_blink_phase = BLINK_CLOSING;
                s_blink_phase_start = now;
            }
            break;

        case BLINK_CLOSING: {
            uint32_t elapsed = now - s_blink_phase_start;
            if (elapsed >= CLOSE_MS) {
                set_eyes_height(EYE_CLOSED_HEIGHT);
                s_blink_phase = BLINK_HOLD_CLOSED;
                s_blink_phase_start = now;
            } else {
                int16_t h = EYE_HEIGHT - (int16_t)(((EYE_HEIGHT - EYE_CLOSED_HEIGHT) * elapsed) / CLOSE_MS);
                set_eyes_height(h);
            }
            break;
        }

        case BLINK_HOLD_CLOSED:
            if (now - s_blink_phase_start >= HOLD_MS) {
                s_blink_phase = BLINK_OPENING;
                s_blink_phase_start = now;
            }
            break;

        case BLINK_OPENING: {
            uint32_t elapsed = now - s_blink_phase_start;
            if (elapsed >= OPEN_MS) {
                set_eyes_height(EYE_HEIGHT);
                s_blink_phase = BLINK_OPEN;
                s_next_blink_ms = now + next_blink_delay();
            } else {
                int16_t h = EYE_CLOSED_HEIGHT + (int16_t)(((EYE_HEIGHT - EYE_CLOSED_HEIGHT) * elapsed) / OPEN_MS);
                set_eyes_height(h);
            }
            break;
        }
    }
}

static void update_mouth(uint32_t now) {
    UiFaceToolIcon active_icon = s_tool_icon;
    bool show_tool_icon = (active_icon != UI_FACE_TOOL_NONE) && ((int32_t)(s_tool_icon_until_ms - now) > 0);
    if (!show_tool_icon && s_tool_icon != UI_FACE_TOOL_NONE) {
        s_tool_icon = UI_FACE_TOOL_NONE;
        active_icon = UI_FACE_TOOL_NONE;
    }

    if (s_tool_icon_img) {
        if (show_tool_icon) {
            if (active_icon != s_applied_tool_icon) {
                const lv_img_dsc_t* src = nullptr;
                switch (active_icon) {
                    case UI_FACE_TOOL_NOTES:
                        src = &icon_notes;
                        break;
                    case UI_FACE_TOOL_EMAIL:
                        src = &icon_email;
                        break;
                    case UI_FACE_TOOL_MEMORY:
                        src = &icon_memory;
                        break;
                    case UI_FACE_TOOL_CALENDAR:
                        src = &icon_calendar;
                        break;
                    case UI_FACE_TOOL_REMINDERS:
                        src = &icon_reminders;
                        break;
                    case UI_FACE_TOOL_TIMERS:
                        src = &icon_timers;
                        break;
                    case UI_FACE_TOOL_NOTIFICATIONS:
                        src = &icon_notifications;
                        break;
                    case UI_FACE_TOOL_IMAGE:
                        src = &icon_image;
                        break;
                    default:
                        break;
                }
                if (src) {
                    lv_img_set_src(s_tool_icon_img, src);
                }
                s_applied_tool_icon = active_icon;
            }
            lv_obj_clear_flag(s_tool_icon_img, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < MOUTH_BAR_COUNT; ++i) {
                if (s_mouth_bars[i]) {
                    lv_obj_add_flag(s_mouth_bars[i], LV_OBJ_FLAG_HIDDEN);
                }
            }
            return;
        } else {
            if (s_applied_tool_icon != UI_FACE_TOOL_NONE) {
                s_applied_tool_icon = UI_FACE_TOOL_NONE;
            }
            lv_obj_add_flag(s_tool_icon_img, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (now - s_last_wave_ms < 25) {
        return;
    }
    s_last_wave_ms = now;

    // Smooth audio amplitude envelope
    float target = (s_state == UI_FACE_SPEAKING) ? s_mouth_level : 0.0f;
    if (target > s_smoothed_level) {
        s_smoothed_level = s_smoothed_level * 0.4f + target * 0.6f;  // Fast attack
    } else {
        s_smoothed_level = s_smoothed_level * 0.72f + target * 0.28f;  // Smooth decay
    }

    bool show_mouth = (s_state == UI_FACE_SPEAKING) || (s_smoothed_level > 0.02f);
    if (!show_mouth) {
        for (int i = 0; i < MOUTH_BAR_COUNT; ++i) {
            if (s_mouth_bars[i]) {
                lv_obj_add_flag(s_mouth_bars[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        return;
    }

    s_wave_phase += 0.55f;
    if (s_wave_phase > 62.8318f) s_wave_phase -= 62.8318f;

    // Bell-curve weights so center bars are taller like a mouth
    const float center = (MOUTH_BAR_COUNT - 1) * 0.5f;
    for (int i = 0; i < MOUTH_BAR_COUNT; ++i) {
        if (!s_mouth_bars[i]) continue;
        lv_obj_clear_flag(s_mouth_bars[i], LV_OBJ_FLAG_HIDDEN);
        if (s_applied_image_visible) {
            lv_obj_move_foreground(s_mouth_bars[i]);
        }

        float dist = fabsf((float)i - center) / center;  // 0 at center, 1 at edges
        float envelope = 1.0f - 0.65f * (dist * dist);
        float ripple = 0.55f + 0.45f * sinf(s_wave_phase + (float)i * 0.95f);

        float amp = s_smoothed_level;
        if (amp < 0.08f && s_state == UI_FACE_SPEAKING) {
            amp = 0.08f;  // Keep subtle mouth line while actively speaking
        }

        int16_t h = MOUTH_MIN_HEIGHT + (int16_t)(amp * envelope * ripple * (float)(MOUTH_MAX_HEIGHT - MOUTH_MIN_HEIGHT));
        if (h < MOUTH_MIN_HEIGHT) h = MOUTH_MIN_HEIGHT;
        if (h > MOUTH_MAX_HEIGHT) h = MOUTH_MAX_HEIGHT;

        lv_obj_set_height(s_mouth_bars[i], h);
    }
}

}  // namespace

void ui_face_create(lv_obj_t* parent) {
    if (parent == nullptr || s_created) {
        return;
    }

    lv_obj_set_style_bg_color(parent, lv_color_hex(0x000000), 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(parent, LV_SCROLLBAR_MODE_OFF);

    uint32_t initial_color = get_eye_color(s_state);
    s_eye_left = create_pixel_box(parent, EYE_WIDTH, EYE_HEIGHT, -EYE_X_OFFSET, EYE_Y_OFFSET, initial_color);
    s_eye_right = create_pixel_box(parent, EYE_WIDTH, EYE_HEIGHT, EYE_X_OFFSET, EYE_Y_OFFSET, initial_color);

    int16_t total_w = MOUTH_BAR_COUNT * MOUTH_BAR_WIDTH + (MOUTH_BAR_COUNT - 1) * MOUTH_BAR_GAP;
    int16_t start_x = -(total_w / 2) + (MOUTH_BAR_WIDTH / 2);

    for (int i = 0; i < MOUTH_BAR_COUNT; ++i) {
        int16_t x_ofs = start_x + i * (MOUTH_BAR_WIDTH + MOUTH_BAR_GAP);
        s_mouth_bars[i] = create_pixel_box(parent, MOUTH_BAR_WIDTH, MOUTH_MIN_HEIGHT, x_ofs, MOUTH_Y_OFFSET, COLOR_WHITE);
        lv_obj_add_flag(s_mouth_bars[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_tool_icon_img = lv_img_create(parent);
    lv_obj_align(s_tool_icon_img, LV_ALIGN_CENTER, 0, MOUTH_Y_OFFSET);
    lv_obj_set_style_img_recolor(s_tool_icon_img, lv_color_hex(COLOR_WHITE), 0);
    lv_obj_set_style_img_recolor_opa(s_tool_icon_img, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_tool_icon_img, LV_OBJ_FLAG_HIDDEN);

    s_notif_dot = lv_obj_create(parent);
    lv_obj_remove_style_all(s_notif_dot);
    lv_obj_set_size(s_notif_dot, 12, 12);
    lv_obj_set_style_bg_color(s_notif_dot, lv_color_hex(COLOR_GREEN), 0);
    lv_obj_set_style_bg_opa(s_notif_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_notif_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(s_notif_dot, LV_ALIGN_BOTTOM_MID, 0, -22);
    if (!s_notif_dot_visible) {
        lv_obj_add_flag(s_notif_dot, LV_OBJ_FLAG_HIDDEN);
    }
    s_applied_notif_dot_visible = s_notif_dot_visible;

    // Full-screen image overlay (centered on black, with top-level green listening border)
    s_image_overlay = lv_obj_create(parent);
    lv_obj_remove_style_all(s_image_overlay);
    lv_obj_set_size(s_image_overlay, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(s_image_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_image_overlay, LV_OPA_COVER, 0);
    lv_obj_center(s_image_overlay);
    lv_obj_add_flag(s_image_overlay, LV_OBJ_FLAG_HIDDEN);

    s_image_view = lv_img_create(s_image_overlay);
    lv_obj_center(s_image_view);

    s_listen_border = lv_obj_create(s_image_overlay);
    lv_obj_remove_style_all(s_listen_border);
    lv_obj_set_size(s_listen_border, SCREEN_WIDTH - 4, SCREEN_HEIGHT - 4);
    lv_obj_set_style_bg_opa(s_listen_border, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_listen_border, lv_color_hex(COLOR_GREEN), 0);
    lv_obj_set_style_border_width(s_listen_border, 6, 0);
    lv_obj_set_style_radius(s_listen_border, 56, 0);
    lv_obj_set_style_border_opa(s_listen_border, LV_OPA_COVER, 0);
    lv_obj_center(s_listen_border);
    lv_obj_add_flag(s_listen_border, LV_OBJ_FLAG_HIDDEN);
    s_applied_image_visible = false;
    s_applied_listen_border_visible = false;

    s_created = true;
    s_last_applied_state = s_state;
    s_blink_phase = BLINK_OPEN;
    s_next_blink_ms = millis() + next_blink_delay();
}

void ui_face_set_state(UiFaceState state) { s_state = state; }

void ui_face_set_mouth_level(float level) {
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    s_mouth_level = level;
}

void ui_face_set_tool_icon(UiFaceToolIcon icon, uint32_t hold_ms) {
    s_tool_icon_until_ms = millis() + hold_ms;
    s_tool_icon = icon;
}

void ui_face_set_notification_indicator(bool visible) { s_notif_dot_visible = visible; }

bool ui_face_show_image_rgb565(const uint16_t* pixels, uint16_t width, uint16_t height) {
    if (!pixels || width == 0 || height == 0 || width > SCREEN_WIDTH || height > SCREEN_HEIGHT) {
        return false;
    }
    if (s_img_mutex == nullptr) {
        s_img_mutex = xSemaphoreCreateMutex();
    }
    if (s_img_mutex) xSemaphoreTake(s_img_mutex, portMAX_DELAY);

    const size_t max_bytes = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(uint16_t);
    if (s_img_buf == nullptr) {
        s_img_buf = (uint16_t*)heap_caps_malloc(max_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_img_buf == nullptr) {
            if (s_img_mutex) xSemaphoreGive(s_img_mutex);
            return false;
        }
    }

    size_t copy_bytes = (size_t)width * height * sizeof(uint16_t);
    memcpy(s_img_buf, pixels, copy_bytes);
    s_img_w = width;
    s_img_h = height;
    s_image_dirty = true;
    s_image_visible = true;

    if (s_img_mutex) xSemaphoreGive(s_img_mutex);
    return true;
}

void ui_face_hide_image() {
    s_image_visible = false;
    s_listen_border_visible = false;
}

bool ui_face_is_image_shown() { return s_image_visible; }

void ui_face_set_image_listening_border(bool visible) { s_listen_border_visible = visible; }

void ui_face_update() {
    if (!s_created) {
        return;
    }

    uint32_t now = millis();
    bool tool_active = (s_tool_icon != UI_FACE_TOOL_NONE) && ((int32_t)(s_tool_icon_until_ms - now) > 0);
    uint32_t active_color = tool_active ? COLOR_CYAN : get_eye_color(s_state);

    if (s_image_overlay && s_image_view) {
        if (s_image_dirty && s_image_visible) {
            if (s_img_mutex) xSemaphoreTake(s_img_mutex, portMAX_DELAY);
            if (s_img_buf && s_img_w > 0 && s_img_h > 0) {
                s_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
                s_img_dsc.header.always_zero = 0;
                s_img_dsc.header.reserved = 0;
                s_img_dsc.header.w = s_img_w;
                s_img_dsc.header.h = s_img_h;
                s_img_dsc.data_size = (uint32_t)s_img_w * s_img_h * sizeof(uint16_t);
                s_img_dsc.data = (const uint8_t*)s_img_buf;
                lv_img_set_src(s_image_view, &s_img_dsc);
                lv_obj_center(s_image_view);
                lv_obj_invalidate(s_image_view);
            }
            s_image_dirty = false;
            if (s_img_mutex) xSemaphoreGive(s_img_mutex);
        }

        if (s_image_visible != s_applied_image_visible) {
            s_applied_image_visible = s_image_visible;
            if (s_applied_image_visible) {
                lv_obj_clear_flag(s_image_overlay, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(s_image_overlay);
            } else {
                lv_obj_add_flag(s_image_overlay, LV_OBJ_FLAG_HIDDEN);
            }
        }

        bool border_should_show = s_applied_image_visible && (s_state != UI_FACE_IDLE || tool_active);
        if (s_listen_border) {
            if (border_should_show && active_color != s_applied_border_color) {
                s_applied_border_color = active_color;
                lv_obj_set_style_border_color(s_listen_border, lv_color_hex(active_color), 0);
            }
            if (border_should_show != s_applied_listen_border_visible) {
                s_applied_listen_border_visible = border_should_show;
                if (s_applied_listen_border_visible) {
                    lv_obj_clear_flag(s_listen_border, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_move_foreground(s_listen_border);
                } else {
                    lv_obj_add_flag(s_listen_border, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
    }

    if (s_notif_dot && s_notif_dot_visible != s_applied_notif_dot_visible) {
        s_applied_notif_dot_visible = s_notif_dot_visible;
        if (s_applied_notif_dot_visible) {
            lv_obj_clear_flag(s_notif_dot, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_notif_dot, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (active_color != s_last_applied_eye_color) {
        s_last_applied_eye_color = active_color;
        if (s_eye_left) lv_obj_set_style_bg_color(s_eye_left, lv_color_hex(active_color), 0);
        if (s_eye_right) lv_obj_set_style_bg_color(s_eye_right, lv_color_hex(active_color), 0);
    }

    update_blink(now);
    update_mouth(now);
}
