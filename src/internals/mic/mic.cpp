#include "mic.h"

#include <driver/i2s_std.h>

#include <algorithm>
#include <cmath>

#include "internals/audio/audio.h"


namespace {

static bool s_mic_initialized = false;
static uint32_t s_sample_rate = 16000;

}  // namespace

bool mic_init(uint32_t sample_rate) {
    if (s_mic_initialized) {
        return true;
    }

    s_sample_rate = sample_rate;

    // Ensure audio subsystem and shared I2S channel handles are allocated
    if (!audio_init(sample_rate)) {
        Serial.println("[Mic] audio_init() failed, cannot init mic.");
        return false;
    }

    i2s_chan_handle_t rx_chan = audio_get_rx_channel();
    if (rx_chan == nullptr) {
        Serial.println("[Mic] I2S RX channel handle is null.");
        return false;
    }

    // Configure I2S RX channel with identical clock and GPIO mapping as TX for full duplex
    i2s_std_config_t rx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = static_cast<gpio_num_t>(AUDIO_I2S_MCLK_PIN),
                .bclk = static_cast<gpio_num_t>(AUDIO_I2S_BCLK_PIN),
                .ws = static_cast<gpio_num_t>(AUDIO_I2S_WS_PIN),
                .dout = static_cast<gpio_num_t>(AUDIO_I2S_DOUT_PIN),
                .din = static_cast<gpio_num_t>(AUDIO_I2S_DIN_PIN),
                .invert_flags =
                    {
                        .mclk_inv = false,
                        .bclk_inv = false,
                        .ws_inv = false,
                    },
            },
    };

    esp_err_t err = i2s_channel_init_std_mode(rx_chan, &rx_std_cfg);
    if (err != ESP_OK) {
        Serial.printf("[Mic] i2s_channel_init_std_mode failed: 0x%x\n", err);
        return false;
    }

    err = i2s_channel_enable(rx_chan);
    if (err != ESP_OK) {
        Serial.printf("[Mic] i2s_channel_enable failed: 0x%x\n", err);
        return false;
    }

    // Configure ES8311 ADC registers for the onboard analog microphone
    // 1. Select analog microphone input (MIC1P/MIC1N differential mode)
    audio_codec_write_reg(0x14, 0x1A);

    // 2. ADC format: I2S 16-bit, enable ADC serial output (clear bit 6 tristate)
    audio_codec_write_reg(0x0A, 0x0C);

    // 3. Set default analog PGA gain (+18 dB)
    audio_codec_write_reg(0x16, 0x24);

    // 4. Set ADC digital volume to +16 dB (0xDF) for clear voice pickup (0xBF = 0 dB)
    audio_codec_write_reg(0x17, 0xDF);

    // 5. Power up ADC analog & digital blocks (clear bits [5:4] of 0x0D) and ensure VMID is enabled (bit 0 = 1)
    uint8_t reg0d = audio_codec_read_reg(0x0D);
    audio_codec_write_reg(0x0D, (reg0d & ~0x30) | 0x01);

    // 6. Ensure analog blocks are powered up
    uint8_t reg0e = audio_codec_read_reg(0x0E);
    audio_codec_write_reg(0x0E, reg0e | 0x02);

    // 7. ADC ramp rate
    audio_codec_write_reg(0x15, 0x00);

    // 8. Release ADC reset (clear bit 1 of 0x00)
    uint8_t reg00 = audio_codec_read_reg(0x00);
    audio_codec_write_reg(0x00, reg00 & ~0x02);

    // 9. Enable ADC clock and digital filters (bits [3:1] |= 0x0A)
    uint8_t reg01 = audio_codec_read_reg(0x01);
    audio_codec_write_reg(0x01, reg01 | 0x0A);

    // 10. Digital filters (HPF)
    audio_codec_write_reg(0x1B, 0x0A);
    audio_codec_write_reg(0x1C, 0x6A);

    s_mic_initialized = true;
    Serial.println("[Mic] Microphone initialized successfully.");
    return true;
}

bool mic_is_initialized() { return s_mic_initialized; }

bool mic_read(int16_t* buffer, size_t samples_to_read, size_t* samples_read, uint32_t timeout_ms) {
    if (!s_mic_initialized) {
        if (!mic_init()) {
            if (samples_read) *samples_read = 0;
            return false;
        }
    }

    if (buffer == nullptr || samples_to_read == 0) {
        if (samples_read) *samples_read = 0;
        return false;
    }

    i2s_chan_handle_t rx_chan = audio_get_rx_channel();
    if (rx_chan == nullptr) {
        if (samples_read) *samples_read = 0;
        return false;
    }

    const size_t CHUNK = 256;
    int16_t raw_stereo[CHUNK * 2];
    size_t total_read = 0;

    unsigned long start_time = millis();

    while (total_read < samples_to_read) {
        size_t count = std::min<size_t>(CHUNK, samples_to_read - total_read);
        size_t bytes_to_read = count * sizeof(int16_t) * 2;
        size_t bytes_read = 0;

        uint32_t remaining_ms = timeout_ms;
        if (timeout_ms != portMAX_DELAY) {
            unsigned long elapsed = millis() - start_time;
            if (elapsed >= timeout_ms) {
                break;
            }
            remaining_ms = timeout_ms - elapsed;
        }

        esp_err_t err = i2s_channel_read(rx_chan, raw_stereo, bytes_to_read, &bytes_read, pdMS_TO_TICKS(remaining_ms));
        if (err != ESP_OK || bytes_read == 0) {
            break;
        }

        size_t frames = bytes_read / (sizeof(int16_t) * 2);
        for (size_t i = 0; i < frames; ++i) {
            // Extract the mono sample from the active Left channel
            buffer[total_read + i] = raw_stereo[i * 2];
        }
        total_read += frames;
    }

    if (samples_read) {
        *samples_read = total_read;
    }
    return total_read > 0;
}

void mic_set_gain(uint8_t gain_level) {
    if (gain_level > 10) {
        gain_level = 10;
    }
    // Map levels 0..10 to ES8311 Reg 0x16 PGA gain
    static const uint8_t gain_table[11] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x24, 0x27, 0x2A, 0x38, 0x3A};
    audio_codec_write_reg(0x16, gain_table[gain_level]);
}

float mic_get_rms(uint32_t duration_ms) {
    if (!s_mic_initialized && !mic_init()) {
        return -1.0f;
    }

    const size_t CHUNK = 128;
    int16_t samples[CHUNK];
    uint32_t total_samples_needed = (s_sample_rate * duration_ms) / 1000;
    if (total_samples_needed == 0) {
        total_samples_needed = CHUNK;
    }

    uint32_t total_samples = 0;
    double sum_sq = 0.0;

    while (total_samples < total_samples_needed) {
        size_t to_read = std::min<size_t>(CHUNK, total_samples_needed - total_samples);
        size_t actually_read = 0;
        if (!mic_read(samples, to_read, &actually_read, 50) || actually_read == 0) {
            break;
        }

        for (size_t i = 0; i < actually_read; ++i) {
            double s = samples[i];
            sum_sq += s * s;
        }
        total_samples += actually_read;
    }

    if (total_samples == 0) {
        return 0.0f;
    }

    double rms = std::sqrt(sum_sq / total_samples);
    float normalized = static_cast<float>(rms / 32768.0);
    if (normalized > 1.0f) {
        normalized = 1.0f;
    }
    return normalized;
}

uint16_t mic_get_peak(uint32_t duration_ms) {
    if (!s_mic_initialized && !mic_init()) {
        return 0;
    }

    const size_t CHUNK = 128;
    int16_t samples[CHUNK];
    uint32_t total_samples_needed = (s_sample_rate * duration_ms) / 1000;
    if (total_samples_needed == 0) {
        total_samples_needed = CHUNK;
    }

    int16_t min_val = 32767;
    int16_t max_val = -32768;
    uint32_t total_samples = 0;

    while (total_samples < total_samples_needed) {
        size_t to_read = std::min<size_t>(CHUNK, total_samples_needed - total_samples);
        size_t actually_read = 0;
        if (!mic_read(samples, to_read, &actually_read, 50) || actually_read == 0) {
            break;
        }

        for (size_t i = 0; i < actually_read; ++i) {
            if (samples[i] < min_val) min_val = samples[i];
            if (samples[i] > max_val) max_val = samples[i];
        }
        total_samples += actually_read;
    }

    if (total_samples == 0) {
        return 0;
    }

    return static_cast<uint16_t>(max_val - min_val);
}
