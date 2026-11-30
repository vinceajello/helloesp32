#pragma once

#include <Arduino.h>
#include <cstdint>
#include <driver/i2s_std.h>

// Waveshare ESP32-S3-Touch-AMOLED-1.8 Audio Pinout (ES8311 Codec)
#define AUDIO_I2S_MCLK_PIN  16
#define AUDIO_I2S_BCLK_PIN  9
#define AUDIO_I2S_WS_PIN    45
#define AUDIO_I2S_DOUT_PIN  8
#define AUDIO_I2S_DIN_PIN   10
#define AUDIO_PA_PIN        46
#define ES8311_I2C_ADDR     0x18

/**
 * @brief Initialize the ES8311 audio codec and ESP32-S3 I2S channels.
 * @param sample_rate Audio sample rate in Hz (default: 16000).
 * @return true if initialization and I2C handshake succeeded, false otherwise.
 */
bool audio_init(uint32_t sample_rate = 16000);

/**
 * @brief Enable or disable the onboard speaker power amplifier (GPIO 46).
 * @param enable true to power up amplifier, false to disable.
 */
void audio_set_pa_enabled(bool enable);

/**
 * @brief Set the speaker playback volume.
 * @param volume_percent Volume from 0 (mute) to 100 (maximum).
 */
void audio_set_volume(uint8_t volume_percent);

/**
 * @brief Play a sine-wave beep sound through the speaker.
 * @param freq_hz Beep frequency in Hertz (default: 1000 Hz).
 * @param duration_ms Duration in milliseconds (default: 200 ms).
 */
void audio_beep(uint16_t freq_hz = 1000, uint32_t duration_ms = 200);

/**
 * @brief Get the I2S TX channel handle (speaker / DAC).
 */
i2s_chan_handle_t audio_get_tx_channel();

/**
 * @brief Get the I2S RX channel handle (microphone / ADC).
 */
i2s_chan_handle_t audio_get_rx_channel();

/**
 * @brief Write a register to the ES8311 codec over I2C.
 */
bool audio_codec_write_reg(uint8_t reg, uint8_t val);

/**
 * @brief Read a register from the ES8311 codec over I2C.
 */
uint8_t audio_codec_read_reg(uint8_t reg);
