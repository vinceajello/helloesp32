#pragma once

#include <Arduino.h>

#include <map>

// MicroSD (TF) card SD_MMC pins for Waveshare ESP32-S3-Touch-AMOLED-1.8 (1-bit mode)
#define SD_CLK_PIN 2
#define SD_CMD_PIN 1
#define SD_D0_PIN 3

#define SSD_SETUP_FILE_PATH "/setup/setup.txt"

/**
 * @brief Initialize the microSD card over SD_MMC (1-bit mode).
 * @return true if the SD card is mounted and ready, false otherwise.
 */
bool ssd_init();

/**
 * @brief Read key=value variables from a setup file on the SD card.
 *
 * Blank lines and lines starting with '#', ';', or '//' are ignored.
 * Surrounding whitespace and matching quotes around values are trimmed.
 *
 * @param variables Output map populated with the parsed key-value pairs.
 * @param path File path on the SD card (defaults to /setup/setup.txt).
 * @return true if the file was opened and parsed successfully, false otherwise.
 */
bool ssd_read_setup_variables(std::map<String, String>& variables, const char* path = SSD_SETUP_FILE_PATH);

/**
 * @brief Read a single variable by key from the setup file on the SD card.
 *
 * @param key Variable name to look up.
 * @param default_value Value returned if the file cannot be read or the key is absent.
 * @param path File path on the SD card (defaults to /setup/setup.txt).
 * @return The variable value if found, otherwise default_value.
 */
String ssd_read_setup_variable(const char* key, const String& default_value = "", const char* path = SSD_SETUP_FILE_PATH);
