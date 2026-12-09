#pragma once
#include <Arduino_GFX_Library.h>
#include <display/Arduino_CO5300.h>

// Hardware pin definitions
#define LCD_CS 12
#define LCD_CLK 11
#define LCD_D0 4
#define LCD_D1 5
#define LCD_D2 6
#define LCD_D3 7
#define LCD_RST -1
#define DISPLAY_OFFSETS 16, 0, 16, 0

// "extern" tells the compiler: "gfx exists, but its memory is defined in another file"
extern Arduino_CO5300* gfx;

// Helper to initialize display hardware and brightness
void display_init();