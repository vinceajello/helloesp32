#pragma once

#include <lvgl.h>

#include <cstdint>
#include <vector>

class UIBootSequence {
   public:
    lv_obj_t* screen;

    UIBootSequence(lv_obj_t* targetScreen);

    int _step_count = 0;
    const int _gap = 20;
    static constexpr int _max_visible_steps = 17;

    uint32_t green = 0x00FF88;
    uint32_t red = 0xFF0000;

    void hello();

    void step(const char* msg, bool success);

    void write_message(const char* msg);
    void write_error(const char* msg);

   private:
    std::vector<lv_obj_t*> _labels;
    void _create_step_label(const char* msg, uint32_t color);
};