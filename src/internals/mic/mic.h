#pragma once

#include <Arduino.h>
#include <cstddef>
#include <cstdint>

/**
 * @brief Initialize the onboard microphone and ES8311 ADC.
 * Configures the I2S RX channel and ES8311 analog microphone circuitry.
 *
 * @param sample_rate Audio sample rate in Hz (default: 16000).
 * @return true if initialization succeeded, false otherwise.
 */
bool mic_init(uint32_t sample_rate = 16000);

/**
 * @brief Check if the microphone subsystem is initialized.
 * @return true if initialized and ready, false otherwise.
 */
bool mic_is_initialized();

/**
 * @brief Read 16-bit mono PCM audio samples from the microphone.
 *
 * @param buffer Destination buffer for 16-bit audio samples.
 * @param samples_to_read Number of mono samples to read into buffer.
 * @param[out] samples_read Actual number of samples successfully read (optional, can be nullptr).
 * @param timeout_ms Timeout in milliseconds (default: 100 ms).
 * @return true if at least one sample was read successfully, false on error or timeout.
 */
bool mic_read(int16_t *buffer, size_t samples_to_read, size_t *samples_read = nullptr, uint32_t timeout_ms = 100);

/**
 * @brief Set the microphone analog PGA gain / sensitivity.
 *
 * @param gain_level Gain level from 0 (lowest, 0 dB) to 10 (highest, +30 dB).
 *                   Default gain level is 6 (+18 dB).
 */
void mic_set_gain(uint8_t gain_level);

/**
 * @brief Measure the current ambient sound level (Root Mean Square / RMS amplitude).
 * Reads audio samples for the specified duration and returns the normalized RMS level.
 *
 * @param duration_ms Duration in milliseconds to sample audio (default: 50 ms).
 * @return Normalized RMS amplitude in range [0.0f, 1.0f], or -1.0f on error.
 */
float mic_get_rms(uint32_t duration_ms = 50);

/**
 * @brief Measure current peak-to-peak amplitude (maximum minus minimum sample value).
 * Useful for fast voice/sound trigger detection.
 *
 * @param duration_ms Duration in milliseconds to sample audio (default: 50 ms).
 * @return Peak-to-peak amplitude in range [0, 65535], or 0 on error.
 */
uint16_t mic_get_peak(uint32_t duration_ms = 50);
