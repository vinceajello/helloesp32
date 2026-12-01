#pragma once

#include <Arduino.h>
#include <cstddef>
#include <cstdint>
#include <lvgl.h>

/**
 * @brief Initialize Grok Speech-to-Text client.
 *
 * @param api_key xAI / Grok API Key (typically loaded from setup.txt on SD card).
 * @param model Model name (default: "grok-voice-transcribe-2.0").
 * @param language ISO language code e.g. "en", "it", "es", "fr" (optional, empty = auto-detect).
 * @return true if initialized, false if key is empty.
 */
bool grok_stt_init(const String& api_key = "", const String& model = "grok-voice-transcribe-2.0", const String& language = "");

/**
 * @brief Set or update the Grok API Key.
 *
 * @param api_key xAI / Grok API key.
 */
void grok_stt_set_api_key(const String& api_key);

/**
 * @brief Set or update the transcription language.
 *
 * @param language ISO language code (e.g. "en", "it", "fr"), or empty for auto-detect.
 */
void grok_stt_set_language(const String& language);

/**
 * @brief Get the configured language code.
 */
const String& grok_stt_get_language();

/**
 * @brief Check if Grok STT is configured with an API key.
 */
bool grok_stt_is_configured();

/**
 * @brief Record audio from microphone and send to Grok STT for transcription.
 * Supports push-to-talk (stops if button is released) or fixed duration.
 *
 * @param max_duration_ms Maximum recording duration in milliseconds (default: 4000 ms).
 * @param[out] out_transcript Output string containing the transcribed text.
 * @param status_callback Optional callback to receive status updates during process.
 * @return true on successful transcription, false on error.
 */
bool grok_stt_listen_and_transcribe(uint32_t max_duration_ms, String& out_transcript, void (*status_callback)(const char* status) = nullptr);

/**
 * @brief Transcribe a raw 16-bit PCM mono audio buffer using Grok STT API.
 *
 * @param pcm_samples Pointer to 16-bit mono PCM audio samples.
 * @param num_samples Number of audio samples.
 * @param sample_rate Audio sample rate in Hz (default: 16000).
 * @param[out] out_transcript Output string for the transcribed text.
 * @return true on success, false on error.
 */
bool grok_stt_transcribe(const int16_t* pcm_samples, size_t num_samples, uint32_t sample_rate, String& out_transcript);

/**
 * @brief Create an on-screen transcription UI card with a label to display live transcripts.
 *
 * @param parent LVGL parent object (typically `screen`).
 */
void grok_stt_create_ui(lv_obj_t* parent);

/**
 * @brief Non-blocking Grok STT engine updater.
 * Call this in loop() every frame! Handles push-to-talk, audio capture,
 * asynchronous background upload on Core 0, and UI updates without blocking LVGL.
 */
void grok_stt_update();

/**
 * @brief Check if STT is actively recording or transcribing.
 */
bool grok_stt_is_busy();

/**
 * @brief Start recording audio immediately (non-blocking).
 */
void grok_stt_start_recording();

/**
 * @brief Stop recording audio and trigger background transcription (non-blocking).
 */
void grok_stt_stop_recording();

/**
 * @brief Update the text in the on-screen transcription UI widget.
 *
 * @param text The text message or transcript to display.
 */
void grok_stt_set_ui_text(const char* text);
