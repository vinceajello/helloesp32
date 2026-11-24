#include "ui_boot_sequence.h"

#include <Arduino.h>

UIBootSequence::UIBootSequence(lv_obj_t* targetScreen) : screen(targetScreen) {}

void UIBootSequence::hello() { _create_step_label("Hello ESP32!", green); }

void UIBootSequence::step(const char* msg, bool success) {
    uint32_t color = success ? green : red;
    String message = String(msg) + " ......... " + (success ? "OK" : "FAIL");
    _create_step_label(message.c_str(), color);
}

void UIBootSequence::write_message(const char* msg) {
    _create_step_label(msg, green);
    lv_refr_now(NULL);
}

void UIBootSequence::write_error(const char* msg) {
    _create_step_label(msg, red);
    lv_refr_now(NULL);
}

void UIBootSequence::_create_step_label(const char* msg, uint32_t color) {
    lv_obj_t* label = lv_label_create(screen);
    lv_label_set_text(label, msg);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_pos(label, 5, 50 + (_gap * _step_count));
    _step_count++;

    lv_refr_now(NULL);
}
