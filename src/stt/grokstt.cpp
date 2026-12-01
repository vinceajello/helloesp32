#include "stt/grokstt.h"

#include <WiFiClientSecure.h>
#include <cJSON.h>
#include <esp_heap_caps.h>

#include "audio/audio.h"
#include "buttons/buttons.h"
#include "mic/mic.h"

// Configuration
static String s_api_key = "";
static String s_model = "grok-voice-transcribe-2.0";
static String s_language = "";

// Preallocated Audio Buffer in PSRAM
static const uint32_t SAMPLE_RATE = 16000;
static const size_t MAX_RECORD_SECONDS = 4;
static const size_t MAX_SAMPLES = SAMPLE_RATE * MAX_RECORD_SECONDS;  // 64000 samples = 128 KB
static int16_t* s_audio_buf = nullptr;
static volatile size_t s_recorded_samples = 0;

// State Machine
enum SttState { STT_IDLE = 0, STT_RECORDING, STT_TRANSCRIBING };
static volatile SttState s_state = STT_IDLE;
static uint32_t s_record_start_ms = 0;
static bool s_is_push_to_talk = false;
static uint32_t s_last_ui_update_ms = 0;
static uint8_t s_anim_phase = 0;

// Background worker task synchronization (runs recording + upload on Core 0)
static TaskHandle_t s_worker_task = nullptr;
static volatile bool s_stop_recording_req = false;
static volatile bool s_worker_busy = false;
static volatile bool s_worker_done = false;
static volatile bool s_upload_success = false;
static volatile bool s_recording_too_short = false;
static String s_transcript_result = "";

// UI references
static lv_obj_t* s_panel = nullptr;
static lv_obj_t* s_title_label = nullptr;
static lv_obj_t* s_text_label = nullptr;
static lv_obj_t* s_status_label = nullptr;

// Helper to style the STT card cleanly per state
static void set_ui_style(uint32_t border_hex, uint32_t status_hex, const char* status_text, uint32_t text_hex, const char* body_text) {
    if (s_panel != nullptr) {
        lv_obj_set_style_border_color(s_panel, lv_color_hex(border_hex), 0);
    }
    if (s_status_label != nullptr && status_text != nullptr) {
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(status_hex), 0);
        lv_label_set_text(s_status_label, status_text);
    }
    if (s_text_label != nullptr && body_text != nullptr) {
        lv_obj_set_style_text_color(s_text_label, lv_color_hex(text_hex), 0);
        lv_label_set_text(s_text_label, body_text);
    }
}

static void set_idle_status_hint() {
    if (s_status_label != nullptr) {
        char hint[32];
        if (s_language.length() > 0) {
            snprintf(hint, sizeof(hint), "Hold BOOT [%s]", s_language.c_str());
        } else {
            snprintf(hint, sizeof(hint), "Hold BOOT");
        }
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(0x888899), 0);
        lv_label_set_text(s_status_label, hint);
    }
}

bool grok_stt_init(const String& api_key, const String& model, const String& language) {
    if (api_key.length() > 0) {
        s_api_key = api_key;
        s_api_key.trim();
    }
    if (model.length() > 0) {
        s_model = model;
        s_model.trim();
    }
    if (language.length() > 0) {
        s_language = language;
        s_language.trim();
    }

    // Pre-allocate audio buffer once in PSRAM to eliminate runtime allocations
    if (s_audio_buf == nullptr) {
        s_audio_buf = (int16_t*)ps_malloc(MAX_SAMPLES * sizeof(int16_t));
        if (s_audio_buf == nullptr) {
            s_audio_buf = (int16_t*)malloc(MAX_SAMPLES * sizeof(int16_t));
        }
        if (s_audio_buf != nullptr) {
            Serial.printf("[GrokSTT] Pre-allocated %u bytes for audio buffer.\n", (unsigned)(MAX_SAMPLES * sizeof(int16_t)));
        } else {
            Serial.println("[GrokSTT] Error: Failed to allocate audio buffer!");
        }
    }

    // Ensure mic is initialized at 16kHz
    if (!mic_is_initialized()) {
        mic_init(SAMPLE_RATE);
    }

    Serial.printf("[GrokSTT] Initialized. Model: %s, Lang: %s, Key set: %s\n", s_model.c_str(), s_language.length() > 0 ? s_language.c_str() : "auto",
                  s_api_key.length() > 0 ? "YES" : "NO");

    return s_api_key.length() > 0 && (s_audio_buf != nullptr);
}

void grok_stt_set_api_key(const String& api_key) {
    s_api_key = api_key;
    s_api_key.trim();
}

void grok_stt_set_language(const String& language) {
    s_language = language;
    s_language.trim();
    if (s_state == STT_IDLE) {
        set_idle_status_hint();
    }
}

const String& grok_stt_get_language() { return s_language; }

bool grok_stt_is_configured() { return s_api_key.length() > 0; }

bool grok_stt_is_busy() { return (s_state != STT_IDLE) || s_worker_busy; }

// 44-byte standard RIFF PCM WAV Header structure
struct __attribute__((packed)) WavHeader {
    char riff_tag[4];          // "RIFF"
    uint32_t riff_size;        // Total file size minus 8
    char wave_tag[4];          // "WAVE"
    char fmt_tag[4];           // "fmt "
    uint32_t fmt_size;         // 16 for PCM
    uint16_t audio_format;     // 1 for PCM
    uint16_t num_channels;     // 1 for Mono
    uint32_t sample_rate;      // e.g. 16000
    uint32_t byte_rate;        // sample_rate * num_channels * (bits_per_sample / 8)
    uint16_t block_align;      // num_channels * (bits_per_sample / 8)
    uint16_t bits_per_sample;  // 16
    char data_tag[4];          // "data"
    uint32_t data_size;        // Raw PCM data byte length
};

static void make_wav_header(WavHeader& hdr, uint32_t sample_rate, uint32_t num_samples) {
    uint32_t data_size = num_samples * sizeof(int16_t);
    memcpy(hdr.riff_tag, "RIFF", 4);
    hdr.riff_size = data_size + sizeof(WavHeader) - 8;
    memcpy(hdr.wave_tag, "WAVE", 4);
    memcpy(hdr.fmt_tag, "fmt ", 4);
    hdr.fmt_size = 16;
    hdr.audio_format = 1;  // PCM
    hdr.num_channels = 1;  // Mono
    hdr.sample_rate = sample_rate;
    hdr.byte_rate = sample_rate * sizeof(int16_t);
    hdr.block_align = sizeof(int16_t);
    hdr.bits_per_sample = 16;
    memcpy(hdr.data_tag, "data", 4);
    hdr.data_size = data_size;
}

bool grok_stt_transcribe(const int16_t* pcm_samples, size_t num_samples, uint32_t sample_rate, String& out_transcript) {
    if (!grok_stt_is_configured()) {
        Serial.println("[GrokSTT] Error: API key is not set!");
        out_transcript = "Error: GROK_STT_API_KEY missing";
        return false;
    }
    if (pcm_samples == nullptr || num_samples == 0) {
        Serial.println("[GrokSTT] Error: Empty audio buffer!");
        out_transcript = "Error: Empty audio recording";
        return false;
    }

    uint32_t upload_start = millis();
    Serial.printf("[GrokSTT] Uploading %u samples (%u ms audio)...\n", (unsigned)num_samples, (unsigned)((num_samples * 1000) / sample_rate));

    WiFiClientSecure client;
    client.setInsecure();  // Skip CA cert verification for speed & RAM savings
    client.setTimeout(6);  // 6s socket timeout

    const char* host = "api.x.ai";
    const uint16_t port = 443;
    const char* path = "/v1/stt";

    if (!client.connect(host, port)) {
        Serial.println("[GrokSTT] Connection to api.x.ai:443 failed!");
        out_transcript = "Error: Connection failed";
        return false;
    }

    const char* boundary = "---------------------------ESP32GrokBoundary8472910";
    WavHeader wav_hdr;
    make_wav_header(wav_hdr, sample_rate, num_samples);
    uint32_t audio_bytes = num_samples * sizeof(int16_t);
    uint32_t total_wav_bytes = sizeof(WavHeader) + audio_bytes;

    // Multipart form fields
    String part_model = "";
    part_model += "--";
    part_model += boundary;
    part_model += "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n";
    part_model += s_model;
    part_model += "\r\n";

    String part_language = "";
    if (s_language.length() > 0) {
        part_language += "--";
        part_language += boundary;
        part_language += "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n";
        part_language += s_language;
        part_language += "\r\n";
    }

    String part_file_header = "";
    part_file_header += "--";
    part_file_header += boundary;
    part_file_header += "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n";
    part_file_header += "Content-Type: audio/wav\r\n\r\n";

    String part_closing = "";
    part_closing += "\r\n--";
    part_closing += boundary;
    part_closing += "--\r\n";

    size_t content_length = part_model.length() + part_language.length() + part_file_header.length() + total_wav_bytes + part_closing.length();

    // HTTP POST headers
    client.printf("POST %s HTTP/1.1\r\n", path);
    client.printf("Host: %s\r\n", host);
    client.printf("Authorization: Bearer %s\r\n", s_api_key.c_str());
    client.printf("User-Agent: ESP32-S3-AMOLED\r\n");
    client.printf("Content-Type: multipart/form-data; boundary=%s\r\n", boundary);
    client.printf("Content-Length: %u\r\n", (unsigned)content_length);
    client.printf("Connection: close\r\n\r\n");

    // Write form headers
    client.print(part_model);
    if (part_language.length() > 0) {
        client.print(part_language);
    }
    client.print(part_file_header);

    // Send WAV header
    client.write((const uint8_t*)&wav_hdr, sizeof(WavHeader));

    // Stream PCM audio in 4096-byte blocks
    const uint8_t* raw_pcm = (const uint8_t*)pcm_samples;
    size_t remaining = audio_bytes;
    while (remaining > 0 && client.connected()) {
        size_t chunk = (remaining > 4096) ? 4096 : remaining;
        size_t written = client.write(raw_pcm, chunk);
        if (written == 0) {
            Serial.println("[GrokSTT] Write timeout sending audio data");
            break;
        }
        raw_pcm += written;
        remaining -= written;
    }

    // Send closing boundary
    client.print(part_closing);
    client.flush();

    // Wait for response headers with 8s timeout
    uint32_t wait_start = millis();
    while (!client.available() && client.connected() && millis() - wait_start < 8000) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (!client.available()) {
        Serial.println("[GrokSTT] Response timeout from api.x.ai");
        out_transcript = "Error: Response timeout";
        client.stop();
        return false;
    }

    // Parse HTTP Status code
    String status_line = client.readStringUntil('\n');
    status_line.trim();
    int http_code = 0;
    if (status_line.startsWith("HTTP/1.")) {
        http_code = status_line.substring(9, 12).toInt();
    }

    // Parse HTTP headers (case-insensitive Content-Length & Transfer-Encoding)
    int content_len = -1;
    bool is_chunked = false;
    while (client.connected()) {
        String line = client.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) {
            break;  // Body starts
        }
        String lower_line = line;
        lower_line.toLowerCase();
        if (lower_line.startsWith("content-length:")) {
            content_len = line.substring(15).toInt();
        } else if (lower_line.startsWith("transfer-encoding:") && lower_line.indexOf("chunked") >= 0) {
            is_chunked = true;
        }
    }

    // Read response body cleanly
    String response_body = "";
    if (is_chunked) {
        // Properly decode HTTP/1.1 chunked transfer encoding
        uint32_t chunk_start = millis();
        while ((client.connected() || client.available()) && (millis() - chunk_start < 5000)) {
            String size_line = client.readStringUntil('\n');
            size_line.trim();
            if (size_line.length() == 0) {
                if (!client.available()) vTaskDelay(pdMS_TO_TICKS(2));
                continue;
            }
            // Strip optional chunk extensions after ';'
            int semi = size_line.indexOf(';');
            if (semi >= 0) size_line = size_line.substring(0, semi);
            long chunk_size = strtol(size_line.c_str(), nullptr, 16);
            if (chunk_size <= 0) {
                break;  // Final 0-byte chunk
            }
            long read_bytes = 0;
            uint32_t read_start = millis();
            while (read_bytes < chunk_size && millis() - read_start < 4000) {
                if (client.available()) {
                    char c = (char)client.read();
                    response_body += c;
                    read_bytes++;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(2));
                }
            }
            // Consume trailing \r\n after chunk data
            client.readStringUntil('\n');
        }
    } else if (content_len > 0) {
        response_body.reserve(content_len + 1);
        uint32_t read_start = millis();
        while (response_body.length() < (size_t)content_len && millis() - read_start < 4000) {
            while (client.available()) {
                char c = (char)client.read();
                response_body += c;
                if (response_body.length() >= (size_t)content_len) break;
            }
            if (response_body.length() < (size_t)content_len) {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
    } else {
        uint32_t last_data = millis();
        while ((client.connected() || client.available()) && millis() - last_data < 600) {
            if (client.available()) {
                char c = (char)client.read();
                response_body += c;
                last_data = millis();
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
    }
    client.stop();

    Serial.printf("[GrokSTT] HTTP %d (round-trip: %u ms, body: %u bytes): %s\n", http_code, (unsigned)(millis() - upload_start),
                  (unsigned)response_body.length(), response_body.c_str());

    // Parse JSON and ensure it is a JSON object (avoids cJSON parsing leading chunk hex digits as numbers)
    cJSON* json = cJSON_Parse(response_body.c_str());
    if (!json || !cJSON_IsObject(json)) {
        if (json) {
            cJSON_Delete(json);
            json = nullptr;
        }
        int first_brace = response_body.indexOf('{');
        int last_brace = response_body.lastIndexOf('}');
        if (first_brace >= 0 && last_brace > first_brace) {
            String trimmed_json = response_body.substring(first_brace, last_brace + 1);
            json = cJSON_Parse(trimmed_json.c_str());
        }
    }

    if (!json || !cJSON_IsObject(json)) {
        if (json) cJSON_Delete(json);
        Serial.printf("[GrokSTT] Failed to parse JSON object from response: %s\n", response_body.c_str());
        out_transcript = (http_code == 200) ? "Error: Invalid JSON response" : ("HTTP Error " + String(http_code));
        return false;
    }

    bool success = false;
    cJSON* text_obj = cJSON_GetObjectItem(json, "text");
    if (text_obj && cJSON_IsString(text_obj) && (text_obj->valuestring != nullptr)) {
        out_transcript = String(text_obj->valuestring);
        out_transcript.trim();
        if (out_transcript.length() == 0) {
            out_transcript = "(No speech detected)";
        }
        success = true;
    } else {
        cJSON* err_obj = cJSON_GetObjectItem(json, "error");
        if (err_obj) {
            if (cJSON_IsString(err_obj)) {
                out_transcript = "Error: " + String(err_obj->valuestring);
            } else if (cJSON_IsObject(err_obj)) {
                cJSON* msg = cJSON_GetObjectItem(err_obj, "message");
                if (msg && cJSON_IsString(msg)) {
                    out_transcript = "Error: " + String(msg->valuestring);
                }
            }
        } else {
            out_transcript = "HTTP " + String(http_code) + ": No text field";
        }
    }

    cJSON_Delete(json);
    return success;
}

// Background FreeRTOS worker task on Core 0: handles continuous mic capture AND HTTPS upload
// so Core 1 (LVGL UI & buttons) never blocks or stutters.
static void stt_worker_task_func(void* param) {
    const size_t CHUNK = 256;

    // 1. Capture audio continuously until stop is requested or buffer is full
    while (!s_stop_recording_req && (s_recorded_samples + CHUNK <= MAX_SAMPLES)) {
        size_t read_count = 0;
        if (mic_read(s_audio_buf + s_recorded_samples, CHUNK, &read_count, 20)) {
            s_recorded_samples += read_count;
        } else {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    // 2. Check if recording is long enough (>= 300ms)
    if (s_recorded_samples < (SAMPLE_RATE * 300 / 1000)) {
        s_recording_too_short = true;
        s_upload_success = false;
        s_transcript_result = "Hold BOOT longer to speak...";
        s_worker_done = true;
        s_worker_busy = false;
        vTaskDelete(NULL);
        return;
    }

    // 3. Inspect audio signal level & normalize if quiet
    uint16_t peak = 0;
    uint64_t sum_abs = 0;
    for (size_t i = 0; i < s_recorded_samples; ++i) {
        int32_t v = s_audio_buf[i];
        uint16_t av = (uint16_t)(v < 0 ? -v : v);
        if (av > peak) peak = av;
        sum_abs += av;
    }
    uint32_t avg_abs = (uint32_t)(sum_abs / s_recorded_samples);
    Serial.printf("[GrokSTT] Audio stats: samples=%u, peak=%u, avg=%u\n", (unsigned)s_recorded_samples, (unsigned)peak, (unsigned)avg_abs);

    if (peak == 0) {
        s_recording_too_short = false;
        s_upload_success = false;
        s_transcript_result = "Error: Mic silent (peak=0)";
        s_worker_done = true;
        s_worker_busy = false;
        vTaskDelete(NULL);
        return;
    }

    // Apply gentle digital gain if speech is quiet (peak between 40 and 8000)
    if (peak > 40 && peak < 8000) {
        float gain = 16000.0f / (float)peak;
        if (gain > 8.0f) gain = 8.0f;
        Serial.printf("[GrokSTT] Boosting quiet audio by %.2fx\n", gain);
        for (size_t i = 0; i < s_recorded_samples; ++i) {
            int32_t boosted = (int32_t)((float)s_audio_buf[i] * gain);
            if (boosted > 32767)
                boosted = 32767;
            else if (boosted < -32768)
                boosted = -32768;
            s_audio_buf[i] = (int16_t)boosted;
        }
    }

    // 4. Upload and transcribe via Grok STT
    s_recording_too_short = false;
    String transcript;
    bool ok = grok_stt_transcribe(s_audio_buf, s_recorded_samples, SAMPLE_RATE, transcript);
    s_transcript_result = transcript;
    s_upload_success = ok;
    s_worker_done = true;
    s_worker_busy = false;
    vTaskDelete(NULL);
}

void grok_stt_start_recording() {
    if (s_state != STT_IDLE || s_worker_busy) {
        return;
    }
    if (s_audio_buf == nullptr) {
        set_ui_style(0xFF5252, 0xFF5252, "Error", 0xFF5252, "Audio buffer not allocated");
        return;
    }

    // 1. Update UI FIRST and flush immediately so the screen shows "SPEAK NOW" BEFORE the beep!
    set_ui_style(0x00FF88, 0x00FF88, "● REC 0.0s", 0x00FF88, "SPEAK NOW... (release BOOT when done)");
    lv_refr_now(NULL);

    // 2. Play start chime AFTER UI is visually ready
    audio_beep(1800, 35);

    // 3. Start background recording + upload task on Core 0
    s_recorded_samples = 0;
    s_record_start_ms = millis();
    s_last_ui_update_ms = millis();
    s_stop_recording_req = false;
    s_worker_done = false;
    s_recording_too_short = false;
    s_worker_busy = true;
    s_state = STT_RECORDING;

    BaseType_t res = xTaskCreatePinnedToCore(stt_worker_task_func, "stt_worker", 10240, NULL, 2, &s_worker_task,
                                             0  // Core 0 (WiFi & Audio DMA)
    );

    if (res != pdPASS) {
        Serial.println("[GrokSTT] Failed to create worker task!");
        s_worker_busy = false;
        s_state = STT_IDLE;
        set_ui_style(0xFF5252, 0xFF5252, "Error", 0xFF5252, "Task creation failed");
        return;
    }

    Serial.println("[GrokSTT] Recording started...");
}

void grok_stt_stop_recording() {
    if (s_state != STT_RECORDING) {
        return;
    }

    // Signal Core 0 worker to stop recording and start uploading
    s_stop_recording_req = true;

    uint32_t duration_ms = millis() - s_record_start_ms;
    Serial.printf("[GrokSTT] Recording stopped (%u ms, %u samples)\n", (unsigned)duration_ms, (unsigned)s_recorded_samples);

    // Update UI to transcribing state immediately, then play stop chime
    s_state = STT_TRANSCRIBING;
    s_anim_phase = 0;
    s_last_ui_update_ms = millis();
    set_ui_style(0x00E5FF, 0x00E5FF, "Sending...", 0x00E5FF, "Transcribing with Grok...");
    lv_refr_now(NULL);

    audio_beep(1200, 35);
}

void grok_stt_update() {
    uint32_t now = millis();

    switch (s_state) {
        case STT_IDLE: {
            if (button_boot_is_pressed()) {
                s_is_push_to_talk = true;
                grok_stt_start_recording();
            }
            break;
        }

        case STT_RECORDING: {
            // Update recording timer badge every 200ms (lightweight label update only)
            if (now - s_last_ui_update_ms >= 200) {
                s_last_ui_update_ms = now;
                float sec = (float)(now - s_record_start_ms) / 1000.0f;
                char badge[24];
                snprintf(badge, sizeof(badge), "● REC %.1fs", sec);
                if (s_status_label != nullptr) {
                    lv_label_set_text(s_status_label, badge);
                }
            }

            // Stop when user releases BOOT button
            if (s_is_push_to_talk && !button_boot_is_pressed()) {
                grok_stt_stop_recording();
                break;
            }

            // Stop if maximum recording duration (4s) reached
            if ((now - s_record_start_ms >= MAX_RECORD_SECONDS * 1000) || (s_recorded_samples >= MAX_SAMPLES - 256)) {
                grok_stt_stop_recording();
                break;
            }
            break;
        }

        case STT_TRANSCRIBING: {
            // Animate dots smoothly every 250ms
            if (now - s_last_ui_update_ms >= 250) {
                s_last_ui_update_ms = now;
                s_anim_phase = (s_anim_phase + 1) % 4;
                const char* dots[] = {"Transcribing with Grok", "Transcribing with Grok.", "Transcribing with Grok..", "Transcribing with Grok..."};
                if (s_text_label != nullptr) {
                    lv_label_set_text(s_text_label, dots[s_anim_phase]);
                }
            }

            // Check if Core 0 worker finished
            if (s_worker_done) {
                s_worker_done = false;
                s_state = STT_IDLE;

                if (s_recording_too_short) {
                    set_ui_style(0x282D3F, 0x888899, nullptr, 0xE0E0E0, s_transcript_result.c_str());
                    set_idle_status_hint();
                } else if (s_upload_success) {
                    Serial.printf("[GrokSTT] Transcription: \"%s\"\n", s_transcript_result.c_str());
                    set_ui_style(0x282D3F, 0x00FF88, "Done", 0xFFFFFF, s_transcript_result.c_str());
                } else {
                    Serial.printf("[GrokSTT] Transcription error: \"%s\"\n", s_transcript_result.c_str());
                    set_ui_style(0xFF5252, 0xFF5252, "Error", 0xFF8A80, s_transcript_result.c_str());
                }
            }
            break;
        }
    }
}

bool grok_stt_listen_and_transcribe(uint32_t max_duration_ms, String& out_transcript, void (*status_callback)(const char* status)) {
    grok_stt_start_recording();
    uint32_t start = millis();
    while (s_state == STT_RECORDING && (millis() - start < max_duration_ms)) {
        buttons_update();
        grok_stt_update();
        lv_timer_handler();
        delay(5);
    }
    if (s_state == STT_RECORDING) {
        grok_stt_stop_recording();
    }
    while (s_state == STT_TRANSCRIBING) {
        grok_stt_update();
        lv_timer_handler();
        delay(10);
    }
    out_transcript = s_transcript_result;
    return s_upload_success;
}

void grok_stt_create_ui(lv_obj_t* parent) {
    if (parent == nullptr || s_panel != nullptr) {
        return;
    }

    // Transcription container card located between boot text and button feedback
    s_panel = lv_obj_create(parent);
    lv_obj_set_size(s_panel, 350, 100);
    lv_obj_align(s_panel, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_set_style_bg_color(s_panel, lv_color_hex(0x12131A), 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(0x282D3F), 0);
    lv_obj_set_style_border_width(s_panel, 2, 0);
    lv_obj_set_style_radius(s_panel, 32, 0);
    lv_obj_set_style_pad_all(s_panel, 8, 0);
    lv_obj_clear_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);

    // Title label
    s_title_label = lv_label_create(s_panel);
    lv_obj_align(s_title_label, LV_ALIGN_TOP_LEFT, 2, 0);
    lv_label_set_text(s_title_label, LV_SYMBOL_AUDIO " GROK SPEECH-TO-TEXT");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0x00E5FF), 0);  // Cyan

    // Status / hint indicator
    s_status_label = lv_label_create(s_panel);
    lv_obj_align(s_status_label, LV_ALIGN_TOP_RIGHT, -2, 0);
    set_idle_status_hint();

    // Main transcript text label
    s_text_label = lv_label_create(s_panel);
    lv_obj_set_width(s_text_label, 330);
    lv_obj_align(s_text_label, LV_ALIGN_BOTTOM_LEFT, 2, 0);
    lv_label_set_long_mode(s_text_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_text_label, "Hold BOOT button to speak...");
    lv_obj_set_style_text_color(s_text_label, lv_color_hex(0xE0E0E0), 0);
}

void grok_stt_set_ui_text(const char* text) {
    if (s_text_label != nullptr && text != nullptr) {
        lv_label_set_text(s_text_label, text);
    }
}
