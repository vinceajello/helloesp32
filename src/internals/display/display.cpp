#include "display.h"

#include "../../libraries/graphics/graphics.h"

// 'bus' is static so it stays private to this file
static Arduino_DataBus* bus = new Arduino_ESP32QSPI(LCD_CS, LCD_CLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);

// 'gfx' is the actual global instance declared in display.h
Arduino_CO5300* gfx = new Arduino_CO5300(bus, LCD_RST, 0, SCREEN_WIDTH, SCREEN_HEIGHT, DISPLAY_OFFSETS);

void display_init() {
    if (!gfx->begin()) {
        Serial.println("Display init failed!");
    }
    gfx->setBrightness(200);
}