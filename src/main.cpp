
#include <Arduino.h>  // Core Arduino functions (setup, loop, delay, Serial)
#include <Wire.h>     // Lets the ESP32 talk over I2C (two wires) to helper chips

#include "display/display.h"    // Hardware pin definitions (private to this file)
#include "graphics/graphics.h"  // Graphics definitions
#include "pmu/pmu.h"            // Power Management Unit (PMU) header
#include "wifi/wifi_scan.h"     // Wi-Fi scanning routines

void setup() {
    // Start USB Serial communication so you can print debug text to your PC
    Serial.begin(115200);

    // --- Start I2C communication
    Wire.begin(I2C_SDA, I2C_SCL);

    delay(200);  // Wait for power stabilization

    // --- INITIALIZE THE DISPLAY HARDWARE ---
    display_init();

    // --- INITIALIZE THE POWER MANAGEMENT UNIT ---
    pmu_init();

    // --- INITIALIZE THE GRAPHICS ---
    graphics_init();

    // --- INITIALIZE WI-FI ---
    wifi_init();

    // -------------------------------

    set_background_color(lv_color_hex(0x000000));

    // Create a new text label widget and place it onto the screen
    lv_obj_t* label = lv_label_create(screen);

    // Set the words the label will show
    lv_label_set_text(label, "Hello ESP32!");

    // Color the text bright neon green (hex RGB color: 00=Red, FF=Green, 88=Blue)
    lv_obj_set_style_text_color(label, lv_color_hex(0x00FF88), 0);

    // Automatically center the text label in the middle of the 368x448 screen
    lv_obj_center(label);

    // -------------------------------

    // --- START WIFI SCAN ---
    wifi_scan_start_async();
}

// =========================================================================
// 8. LOOP (Runs over and over forever as fast as possible)
// =========================================================================

void loop() {
    // Let LVGL do its work: redraw changed pixels, run animations, and check timers
    lv_timer_handler();

    // Check WiFi scan status and periodically trigger fresh scans
    wifi_scan_update();

    // Pause for 5 milliseconds so the ESP32's background Wi-Fi/system tasks can breathe
    delay(5);
}