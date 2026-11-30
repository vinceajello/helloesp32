#include "audio.h"

#include <Wire.h>
#include <cmath>

namespace {

static i2s_chan_handle_t s_tx_chan = nullptr;
static i2s_chan_handle_t s_rx_chan = nullptr;
static uint32_t s_sample_rate = 16000;
static bool s_initialized = false;

static bool es8311_codec_init() {
    // 1. Noise immunity setup (double write per Espressif ES8311 errata)
    audio_codec_write_reg(0x44, 0x08);
    audio_codec_write_reg(0x44, 0x08);

    // 2. Power down analog reference during initial configuration
    audio_codec_write_reg(0x0D, 0xFA);

    // 3. System clock & dividers
    audio_codec_write_reg(0x01, 0x30);  // Enable clocks
    audio_codec_write_reg(0x02, 0x00);  // Pre-div=1, Mult=1
    audio_codec_write_reg(0x03, 0x10);  // ADC OSR=16
    audio_codec_write_reg(0x16, 0x24);  // ADC Gain
    audio_codec_write_reg(0x04, 0x20);  // DAC OSR=32 (for 16kHz Fs)
    audio_codec_write_reg(0x05, 0x00);  // ADC/DAC clk div=1
    audio_codec_write_reg(0x0B, 0x00);  // Power management
    audio_codec_write_reg(0x0C, 0x00);  // Power management
    audio_codec_write_reg(0x10, 0x1F);  // System
    audio_codec_write_reg(0x11, 0x7F);  // System

    // 4. Reset & Slave Mode
    audio_codec_write_reg(0x00, 0x80);  // Enable CSM, Slave mode (bit 6 = 0)
    audio_codec_write_reg(0x01, 0x3F);  // MCLK from MCLK pin, all internal clocks ON
    audio_codec_write_reg(0x13, 0x10);  // Route DAC to output
    audio_codec_write_reg(0x1B, 0x0A);  // ADC HPF filter
    audio_codec_write_reg(0x1C, 0x6A);  // ADC HPF filter
    audio_codec_write_reg(0x44, 0x08);  // GPIO default
    audio_codec_write_reg(0x0D, 0x01);  // Power up analog references & VMID

    // 5. Clock dividers for 16 kHz sample rate (MCLK = 256 * Fs = 4.096 MHz)
    audio_codec_write_reg(0x07, 0x00);  // LRCK divider high
    audio_codec_write_reg(0x08, 0xFF);  // LRCK divider low (256 * Fs)
    audio_codec_write_reg(0x06, 0x03);  // BCLK divider (div 4)

    // 6. Serial Port & DAC Startup
    audio_codec_write_reg(0x09, 0x0C);  // DAC format: I2S 16-bit, bit 6=0 (serial port enabled)
    audio_codec_write_reg(0x0E, 0x02);  // Power up analog output
    audio_codec_write_reg(0x12, 0x00);  // Power up DAC & driver
    audio_codec_write_reg(0x0D, 0x00);  // Power up state (clear bit 3)
    audio_codec_write_reg(0x37, 0x08);  // DAC ramprate
    audio_codec_write_reg(0x00, 0x80);  // Release DAC reset
    audio_codec_write_reg(0x01, 0x3F);  // Enable DAC clock
    delay(50);
    audio_codec_write_reg(0x45, 0x00);  // GP control

    // 7. Unmute and set default volume (0xBF = 0 dB full scale)
    audio_codec_write_reg(0x31, 0x00);  // Unmute DAC (bits 5 & 6 = 0)
    audio_codec_write_reg(0x32, 0xBF);  // Volume: 0xBF = 0 dB

    return true;
}

}  // namespace

bool audio_codec_write_reg(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(ES8311_I2C_ADDR);
    Wire.write(reg);
    Wire.write(val);
    return (Wire.endTransmission() == 0);
}

uint8_t audio_codec_read_reg(uint8_t reg) {
    Wire.beginTransmission(ES8311_I2C_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission() != 0) {
        return 0;
    }
    if (Wire.requestFrom(static_cast<uint8_t>(ES8311_I2C_ADDR), static_cast<uint8_t>(1)) == 1) {
        return Wire.read();
    }
    return 0;
}

i2s_chan_handle_t audio_get_tx_channel() {
    return s_tx_chan;
}

i2s_chan_handle_t audio_get_rx_channel() {
    return s_rx_chan;
}

bool audio_init(uint32_t sample_rate) {
    if (s_initialized) {
        return true;
    }

    s_sample_rate = sample_rate;

    // Keep speaker amplifier muted while configuring clocks and codec
    pinMode(AUDIO_PA_PIN, OUTPUT);
    digitalWrite(AUDIO_PA_PIN, LOW);

    // Verify I2C communication with ES8311
    Wire.beginTransmission(ES8311_I2C_ADDR);
    if (Wire.endTransmission() != 0) {
        Serial.println("[Audio] ES8311 not responding on I2C address 0x18.");
        return false;
    }

    // Configure ESP32-S3 I2S full-duplex channel pair (TX for speaker, RX for mic)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan);
    if (err != ESP_OK || s_tx_chan == nullptr) {
        Serial.printf("[Audio] i2s_new_channel failed: 0x%x\n", err);
        return false;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = static_cast<gpio_num_t>(AUDIO_I2S_MCLK_PIN),
            .bclk = static_cast<gpio_num_t>(AUDIO_I2S_BCLK_PIN),
            .ws   = static_cast<gpio_num_t>(AUDIO_I2S_WS_PIN),
            .dout = static_cast<gpio_num_t>(AUDIO_I2S_DOUT_PIN),
            .din  = static_cast<gpio_num_t>(AUDIO_I2S_DIN_PIN),
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    err = i2s_channel_init_std_mode(s_tx_chan, &std_cfg);
    if (err != ESP_OK) {
        Serial.printf("[Audio] i2s_channel_init_std_mode failed: 0x%x\n", err);
        return false;
    }

    // Enable I2S channel so MCLK/BCLK/WS clock signals are running before codec register init
    err = i2s_channel_enable(s_tx_chan);
    if (err != ESP_OK) {
        Serial.printf("[Audio] i2s_channel_enable failed: 0x%x\n", err);
        return false;
    }

    delay(20);

    // Initialize the ES8311 registers over I2C
    if (!es8311_codec_init()) {
        Serial.println("[Audio] ES8311 register initialization failed.");
        return false;
    }

    // Enable speaker power amplifier
    audio_set_pa_enabled(true);
    s_initialized = true;

    Serial.println("[Audio] Audio subsystem initialized successfully.");
    return true;
}

void audio_set_pa_enabled(bool enable) {
    digitalWrite(AUDIO_PA_PIN, enable ? HIGH : LOW);
}

void audio_set_volume(uint8_t volume_percent) {
    if (volume_percent > 100) {
        volume_percent = 100;
    }
    if (volume_percent == 0) {
        audio_codec_write_reg(0x31, 0x60);  // Mute DAC
        audio_codec_write_reg(0x32, 0x00);
    } else {
        audio_codec_write_reg(0x31, 0x00);  // Unmute DAC
        // In ES8311: 0x00 = -95.5dB (mute), 0xBF = 0dB (nominal max), 0xFF = +32dB
        uint8_t reg_val = static_cast<uint8_t>((volume_percent * 0xBF) / 100);
        audio_codec_write_reg(0x32, reg_val);
    }
}

void audio_beep(uint16_t freq_hz, uint32_t duration_ms) {
    if (!s_initialized || s_tx_chan == nullptr) {
        if (!audio_init()) {
            return;
        }
    }

    // Wake up power amplifier and allow charge pump / de-pop stage to stabilize
    audio_set_pa_enabled(true);
    delay(20);

    const size_t chunk_samples = 128;
    int16_t buffer[chunk_samples * 2];  // Stereo pairs (Left, Right)

    uint32_t total_samples = (s_sample_rate * duration_ms) / 1000;
    float phase = 0.0f;
    float phase_step = (2.0f * M_PI * freq_hz) / static_cast<float>(s_sample_rate);

    const float max_amplitude = 28000.0f;
    const uint32_t ramp_samples = std::min<uint32_t>(total_samples / 4, s_sample_rate * 5 / 1000);  // 5ms ramp

    uint32_t generated = 0;
    while (generated < total_samples) {
        size_t count = std::min<size_t>(chunk_samples, total_samples - generated);

        for (size_t i = 0; i < count; ++i) {
            float amp = max_amplitude;
            // Smooth attack and decay to prevent speaker pop
            if (generated + i < ramp_samples) {
                amp = max_amplitude * static_cast<float>(generated + i) / static_cast<float>(ramp_samples);
            } else if (total_samples - (generated + i) < ramp_samples) {
                amp = max_amplitude * static_cast<float>(total_samples - (generated + i)) / static_cast<float>(ramp_samples);
            }

            int16_t sample = static_cast<int16_t>(amp * std::sin(phase));
            buffer[i * 2]     = sample;  // Left
            buffer[i * 2 + 1] = sample;  // Right

            phase += phase_step;
            if (phase >= 2.0f * M_PI) {
                phase -= 2.0f * M_PI;
            }
        }

        size_t bytes_written = 0;
        i2s_channel_write(s_tx_chan, buffer, count * sizeof(int16_t) * 2, &bytes_written, portMAX_DELAY);
        generated += count;
    }

    // Small silence trail to clear DMA buffer
    std::fill(std::begin(buffer), std::end(buffer), 0);
    size_t bytes_written = 0;
    i2s_channel_write(s_tx_chan, buffer, sizeof(buffer), &bytes_written, portMAX_DELAY);
    delay(40);
}
