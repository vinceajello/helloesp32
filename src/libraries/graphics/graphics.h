#include <Arduino_GFX_Library.h>
#include <lvgl.h>

#define SCREEN_WIDTH 368
#define SCREEN_HEIGHT 448

extern uint32_t buf_size;

extern lv_color_t* buf1;
extern lv_disp_draw_buf_t draw_buf;

extern lv_obj_t* screen;

void graphics_init();

void set_background_color(lv_color_t color);