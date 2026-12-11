#include "graphics.h"

#include <esp_heap_caps.h>

#include "../../internals/display/display.h"

uint32_t buf_size = SCREEN_WIDTH * SCREEN_HEIGHT / 10;

lv_color_t* buf1;
lv_disp_draw_buf_t draw_buf;

lv_obj_t* screen;

void disp_flush(lv_disp_drv_t* disp, const lv_area_t* area, lv_color_t* color_p) {
    // Calculate the width and height of the rectangle LVGL just drew
    uint32_t w = (area->x2 - area->x1 + 1);
    uint32_t h = (area->y2 - area->y1 + 1);

    // Send that rectangle of pixel colors over QSPI to the AMOLED screen
    // ("Be" stands for Big-Endian, matching LV_COLOR_16_SWAP = 1 in lv_conf.h)
    gfx->draw16bitBeRGBBitmap(area->x1, area->y1, (uint16_t*)&color_p->full, w, h);

    // Tell LVGL "I'm done sending those pixels, you can draw the next part now!"
    lv_disp_flush_ready(disp);
}

void display_rounder(lv_disp_drv_t* disp_drv, lv_area_t* area) {
    LV_UNUSED(disp_drv);       // Il parametro è richiesto dalla firma LVGL ma non usato qui
    area->x1 = area->x1 & ~1;  // Round start X down to an even number (e.g., 5 -> 4)
    area->x2 = area->x2 | 1;   // Round end X up to an odd number so total width is even
    area->y1 = area->y1 & ~1;  // Round start Y down to an even number
    area->y2 = area->y2 | 1;   // Round end Y up to an odd number so total height is even
}

void graphics_init() {
    // Prefer PSRAM for LVGL draw buffer to preserve internal SRAM for TLS sockets
    buf1 = (lv_color_t*)ps_malloc(buf_size * sizeof(lv_color_t));
    if (!buf1) {
        Serial.println("[Graphics] PSRAM unavailable, falling back to internal SRAM for draw buffer");
        buf1 = (lv_color_t*)heap_caps_malloc(buf_size * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    } else {
        Serial.println("[Graphics] PSRAM allocated for LVGL draw buffer");
    }

    lv_init();

    lv_disp_draw_buf_init(&draw_buf, buf1, NULL, buf_size);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = SCREEN_WIDTH;
    disp_drv.ver_res = SCREEN_HEIGHT;
    disp_drv.flush_cb = disp_flush;
    disp_drv.rounder_cb = display_rounder;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    screen = lv_scr_act();

    set_background_color(lv_color_hex(0x000000));
}

void set_background_color(lv_color_t color) { lv_obj_set_style_bg_color(screen, color, 0); }