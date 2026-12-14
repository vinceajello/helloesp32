#include "llm/geminilive.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <cJSON.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <mbedtls/base64.h>

#include "internals/audio/audio.h"
#include "internals/buttons/buttons.h"
#include "internals/mic/mic.h"
#include "libraries/webtime/webtime.h"
#include "tools/calendar/calendar.h"
#include "tools/email/email.h"
#include "tools/images/images.h"
#include "tools/memory/memory_tools.h"
#include "tools/notes/notes.h"
#include "tools/notifications/notifications.h"
#include "tools/reminders/reminders.h"
#include "tools/timers/timers.h"
#include "ui/face/ui_face.h"

// ============================================================================
// Configuration & State
// ============================================================================

static String s_api_key = "";
static String s_model = "models/gemini-2.5-flash-native-audio-preview-12-2025";
static String s_voice = "";
static String s_system_instruction = "";

enum LiveState { LIVE_IDLE = 0, LIVE_CONNECTING, LIVE_ACTIVE, LIVE_ERROR };

static volatile LiveState s_state = LIVE_IDLE;
static volatile bool s_stop_requested = false;
static volatile bool s_setup_complete = false;
static volatile bool s_ai_speaking = false;
static volatile bool s_image_mic_enabled = false;
static bool s_image_ai_replied = false;
static volatile bool s_suppress_next_audio_turn = false;
static volatile uint32_t s_last_spk_active_ms = 0;
static volatile float s_output_level = 0.0f;
static const uint32_t ECHO_TAIL_COOLDOWN_MS = 220;  // Tight echo tail for faster turn-taking

// ============================================================================
// PSRAM Buffers & Audio Ring Buffer (16kHz Mono Playback)
// ============================================================================

static const uint32_t MIC_SAMPLE_RATE = 16000;
static const size_t MIC_CHUNK_SAMPLES = 256;      // 16ms per DMA read
static const size_t MIC_SEND_SAMPLES = 512;       // 32ms per WebSocket frame (low-latency streaming)
static const size_t WS_RX_BUF_SIZE = 256 * 1024;  // 256KB PSRAM buffer for incoming JSON/audio frames
static const size_t WS_TX_BUF_SIZE = 24 * 1024;   // 24KB PSRAM buffer for setup, toolResponse & audio frames
static const size_t PCM_DECODE_BUF_SIZE = 64 * 1024;

static uint8_t* s_ws_rx_buf = nullptr;
static char* s_ws_tx_buf = nullptr;
static uint8_t* s_ws_mask_buf = nullptr;
static int16_t* s_pcm_decode_buf = nullptr;
static int16_t* s_pcm_resample_buf = nullptr;
static int16_t* s_mic_accum_buf = nullptr;

// Speaker playback ring buffer (16kHz mono samples in PSRAM)
static const size_t SPEAKER_RING_CAPACITY = 480000;  // 30.0 seconds @ 16kHz (~960KB PSRAM) to absorb faster-than-realtime bursts
static int16_t* s_ring_buf = nullptr;
static volatile size_t s_ring_head = 0;
static volatile size_t s_ring_tail = 0;
static volatile size_t s_ring_count = 0;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

// 24kHz -> 16kHz fast nearest-neighbor decimator + robotic DSP state
static uint8_t s_decim_phase = 0;
static uint16_t s_robot_phase = 0;
static int16_t s_hold_sample = 0;
static bool s_hold_toggle = false;

// Background Tasks
static TaskHandle_t s_ws_task = nullptr;
static TaskHandle_t s_speaker_task = nullptr;
static volatile bool s_tasks_running = false;
static bool s_boot_btn_prev = false;

// ============================================================================
// Speaker Ring Buffer & Fast Robotic Audio Degradation (24kHz -> 16kHz -> 8kHz S&H)
// ============================================================================

static void ring_clear() {
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head = 0;
    s_ring_tail = 0;
    s_ring_count = 0;
    s_decim_phase = 0;
    s_robot_phase = 0;
    s_hold_sample = 0;
    s_hold_toggle = false;
    portEXIT_CRITICAL(&s_ring_mux);
    s_output_level = 0.0f;
}

static size_t ring_push(const int16_t* samples, size_t count) {
    if (s_ring_buf == nullptr || count == 0) return 0;
    portENTER_CRITICAL(&s_ring_mux);
    size_t free_space = SPEAKER_RING_CAPACITY - s_ring_count;
    size_t to_write = (count < free_space) ? count : free_space;
    for (size_t i = 0; i < to_write; ++i) {
        s_ring_buf[s_ring_head] = samples[i];
        s_ring_head = (s_ring_head + 1) % SPEAKER_RING_CAPACITY;
    }
    s_ring_count += to_write;
    portEXIT_CRITICAL(&s_ring_mux);
    return to_write;
}

static size_t ring_pop(int16_t* out, size_t max_count) {
    if (s_ring_buf == nullptr || max_count == 0) return 0;
    portENTER_CRITICAL(&s_ring_mux);
    size_t to_read = (max_count < s_ring_count) ? max_count : s_ring_count;
    for (size_t i = 0; i < to_read; ++i) {
        out[i] = s_ring_buf[s_ring_tail];
        s_ring_tail = (s_ring_tail + 1) % SPEAKER_RING_CAPACITY;
    }
    s_ring_count -= to_read;
    portEXIT_CRITICAL(&s_ring_mux);
    return to_read;
}

/**
 * @brief Ultra-fast integer-only 24kHz -> 16kHz decimation with robotic degradation:
 *  1. Zero-order 3:2 decimation (skips every 3rd sample, zero interpolation math).
 *  2. 2x sample-and-hold (8kHz effective bandwidth for retro-droid texture & half DSP cost).
 *  3. Subtle 85Hz integer triangle ring-modulation + 9-bit quantization for crisp robotic voice.
 */
static void push_24k_pcm_to_speaker(const int16_t* pcm24k, size_t num_samples) {
    if (num_samples == 0 || s_pcm_resample_buf == nullptr) return;

    size_t out_idx = 0;
    for (size_t i = 0; i < num_samples; ++i) {
        // 3:2 nearest-neighbor decimation: keep phase 0 and 1, drop phase 2
        if (s_decim_phase == 2) {
            s_decim_phase = 0;
            continue;
        }
        s_decim_phase++;

        int16_t sample;
        if (!s_hold_toggle) {
            // Compute robotic modulation only on even samples (half CPU work!)
            int32_t s = pcm24k[i];

            // Fast 85Hz triangle carrier (period = 188 samples @ 16kHz -> 94 half-period)
            // Modulates gain smoothly between ~72% and 100% (range 92..128 / 128)
            uint16_t p = s_robot_phase;
            s_robot_phase = (p + 2 >= 188) ? 0 : (p + 2);
            int32_t tri = (p < 94) ? p : (188 - p);  // 0..94
            int32_t mod = 92 + ((tri * 36) / 94);    // 92..128

            s = (s * mod) >> 7;

            // Light 9-bit bit-crush for clean digital robotic crispness
            s &= ~0x007F;
            if (s > 32767)
                s = 32767;
            else if (s < -32768)
                s = -32768;

            s_hold_sample = (int16_t)s;
            sample = s_hold_sample;
        } else {
            // Sample-and-hold repeat (8kHz lo-fi droid character)
            sample = s_hold_sample;
        }
        s_hold_toggle = !s_hold_toggle;

        s_pcm_resample_buf[out_idx++] = sample;
    }

    if (out_idx > 0) {
        ring_push(s_pcm_resample_buf, out_idx);
    }
}

static void speaker_task_func(void* param) {
    const size_t BLOCK = 64;  // 4ms block @ 16kHz for minimal playback latency
    int16_t mono[BLOCK];
    int16_t stereo[BLOCK * 2];
    bool was_playing = false;

    i2s_chan_handle_t tx_chan = audio_get_tx_channel();
    audio_set_pa_enabled(true);

    while (!s_stop_requested) {
        size_t got = ring_pop(mono, BLOCK);
        if (got > 0 && tx_chan != nullptr) {
            was_playing = true;
            s_last_spk_active_ms = millis();

            uint32_t sum_abs = 0;
            for (size_t i = 0; i < got; ++i) {
                int16_t sample = mono[i];
                sum_abs += (uint32_t)(sample < 0 ? -sample : sample);
                stereo[i * 2] = sample;
                stereo[i * 2 + 1] = sample;
            }
            float lvl = (float)(sum_abs / got) / 9500.0f;
            if (lvl > 1.0f) lvl = 1.0f;
            s_output_level = lvl;

            size_t written = 0;
            i2s_channel_write(tx_chan, stereo, got * sizeof(int16_t) * 2, &written, pdMS_TO_TICKS(30));
            s_last_spk_active_ms = millis();
        } else {
            s_output_level = 0.0f;
            if (was_playing && tx_chan != nullptr) {
                memset(stereo, 0, sizeof(stereo));
                size_t written = 0;
                i2s_channel_write(tx_chan, stereo, sizeof(stereo), &written, pdMS_TO_TICKS(10));
                s_last_spk_active_ms = millis();
                was_playing = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1));  // 1ms wakeup for instant playback start
        }
    }

    s_output_level = 0.0f;
    s_speaker_task = nullptr;
    vTaskDelete(NULL);
}

// ============================================================================
// Lightweight RFC6455 WebSocket Client over WiFiClientSecure
// ============================================================================

static bool ws_read_line(WiFiClientSecure& client, char* buf, size_t max_len, uint32_t timeout_ms) {
    size_t pos = 0;
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (s_stop_requested) return false;
        int avail = client.available();
        if (avail > 0) {
            int c = client.read();
            if (c < 0) continue;
            if (c == '\n') {
                if (pos > 0 && buf[pos - 1] == '\r') pos--;
                buf[pos] = '\0';
                return true;
            }
            if (pos < max_len - 1) {
                buf[pos++] = (char)c;
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    buf[pos] = '\0';
    return (pos > 0);
}

static bool ws_read_exact(WiFiClientSecure& client, uint8_t* dst, size_t len, uint32_t timeout_ms) {
    size_t got = 0;
    uint32_t start = millis();
    while (got < len && (millis() - start < timeout_ms)) {
        if (s_stop_requested) return false;
        int avail = client.available();
        if (avail > 0) {
            int n = client.read(dst + got, len - got);
            if (n > 0) {
                got += (size_t)n;
            }
        } else {
            if (!client.connected()) return false;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    return (got == len);
}

static bool ws_send_frame(WiFiClientSecure& client, uint8_t opcode, const uint8_t* payload, size_t len) {
    if (!client.connected() || s_ws_mask_buf == nullptr || len + 16 > WS_TX_BUF_SIZE) {
        return false;
    }

    uint8_t header[14];
    size_t hdr_len = 0;
    header[0] = 0x80 | (opcode & 0x0F);

    if (len < 126) {
        header[1] = 0x80 | (uint8_t)len;
        hdr_len = 2;
    } else if (len <= 65535) {
        header[1] = 0x80 | 126;
        header[2] = (uint8_t)((len >> 8) & 0xFF);
        header[3] = (uint8_t)(len & 0xFF);
        hdr_len = 4;
    } else {
        return false;
    }

    uint32_t r = esp_random();
    uint8_t mask[4] = {(uint8_t)(r & 0xFF), (uint8_t)((r >> 8) & 0xFF), (uint8_t)((r >> 16) & 0xFF), (uint8_t)((r >> 24) & 0xFF)};
    memcpy(header + hdr_len, mask, 4);
    hdr_len += 4;

    memcpy(s_ws_mask_buf, header, hdr_len);
    for (size_t i = 0; i < len; ++i) {
        s_ws_mask_buf[hdr_len + i] = payload[i] ^ mask[i & 3];
    }

    size_t total = hdr_len + len;
    size_t sent = 0;
    while (sent < total && client.connected()) {
        size_t n = client.write(s_ws_mask_buf + sent, total - sent);
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
            if (!client.connected()) return false;
        } else {
            sent += n;
        }
    }
    return (sent == total);
}

static bool ws_connect(WiFiClientSecure& client, const char* host, uint16_t port, const String& path) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[GeminiLive] Error: WiFi not connected!");
        return false;
    }

    uint32_t t0 = millis();
    client.setInsecure();
    client.setNoDelay(true);
    client.setTimeout(5);

    if (!client.connect(host, port, 6000)) {
        Serial.println("[GeminiLive] TLS connect failed");
        return false;
    }

    uint8_t rand_bytes[16];
    for (int i = 0; i < 16; i += 4) {
        uint32_t r = esp_random();
        memcpy(rand_bytes + i, &r, 4);
    }
    char ws_key[32];
    size_t key_len = 0;
    mbedtls_base64_encode((unsigned char*)ws_key, sizeof(ws_key), &key_len, rand_bytes, 16);
    ws_key[key_len] = '\0';

    client.print("GET ");
    client.print(path);
    client.print(" HTTP/1.1\r\nHost: ");
    client.print(host);
    client.print("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ");
    client.print(ws_key);
    client.print("\r\nSec-WebSocket-Version: 13\r\n\r\n");
    client.flush();

    char line[256];
    if (!ws_read_line(client, line, sizeof(line), 5000)) {
        Serial.println("[GeminiLive] Handshake timeout");
        client.stop();
        return false;
    }
    if (strstr(line, "101") == nullptr) {
        Serial.printf("[GeminiLive] WebSocket upgrade failed: %s\n", line);
        client.stop();
        return false;
    }

    while (ws_read_line(client, line, sizeof(line), 2000)) {
        if (line[0] == '\0') break;
    }

    Serial.printf("[GeminiLive] WebSocket ready in %u ms\n", (unsigned)(millis() - t0));
    return true;
}

// ============================================================================
// Gemini Live JSON Protocol Handlers
// ============================================================================

static void handle_gemini_message(WiFiClientSecure& client, const char* json_str, size_t len) {
    cJSON* root = cJSON_ParseWithLength(json_str, len);
    if (!root) {
        return;
    }

    if (cJSON_GetObjectItem(root, "setupComplete") != nullptr) {
        s_setup_complete = true;
        s_state = LIVE_ACTIVE;
        Serial.println("[GeminiLive] Session ready (setupComplete)");
        audio_beep(1800, 25);
    }

    // Handle Tool Calls from Gemini (read_memory / write_memory)
    cJSON* tool_call = cJSON_GetObjectItem(root, "toolCall");
    if (tool_call && cJSON_IsObject(tool_call)) {
        cJSON* fn_calls = cJSON_GetObjectItem(tool_call, "functionCalls");
        if (fn_calls && cJSON_IsArray(fn_calls)) {
            cJSON* resp_root = cJSON_CreateObject();
            cJSON* tool_resp = cJSON_AddObjectToObject(resp_root, "toolResponse");
            cJSON* fn_resps = cJSON_AddArrayToObject(tool_resp, "functionResponses");

            int count = cJSON_GetArraySize(fn_calls);
            for (int i = 0; i < count; ++i) {
                cJSON* fc = cJSON_GetArrayItem(fn_calls, i);
                if (!fc) continue;
                cJSON* id_obj = cJSON_GetObjectItem(fc, "id");
                cJSON* name_obj = cJSON_GetObjectItem(fc, "name");
                cJSON* args_obj = cJSON_GetObjectItem(fc, "args");

                const char* call_id = (id_obj && cJSON_IsString(id_obj)) ? id_obj->valuestring : "";
                const char* fn_name = (name_obj && cJSON_IsString(name_obj)) ? name_obj->valuestring : "";

                Serial.printf("[GeminiLive] ToolCall: %s (id=%s)\n", fn_name, call_id);
                if (args_obj) {
                    char* args_str = cJSON_PrintUnformatted(args_obj);
                    if (args_str) {
                        Serial.printf("[GeminiLive] ToolArgs (%s): %s\n", fn_name, args_str);
                        cJSON_free(args_str);
                    }
                }
                String result;
                if (strcmp(fn_name, "read_note") == 0 || strcmp(fn_name, "list_notes") == 0 ||
                    strcmp(fn_name, "write_note") == 0 || strcmp(fn_name, "remove_note") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_NOTES, 4000);
                    result = notes_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_NOTES, 1200);
                } else if (strcmp(fn_name, "read_latest_emails") == 0 || strcmp(fn_name, "read_email") == 0 ||
                           strcmp(fn_name, "mark_email_as_read") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_EMAIL, 8000);
                    result = email_tools_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_EMAIL, 1200);
                } else if (strcmp(fn_name, "list_events") == 0 || strcmp(fn_name, "create_event") == 0 ||
                           strcmp(fn_name, "update_event") == 0 || strcmp(fn_name, "freebusy_query") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_CALENDAR, 8000);
                    result = calendar_tools_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_CALENDAR, 1200);
                } else if (strcmp(fn_name, "add_reminder") == 0 || strcmp(fn_name, "remove_reminder") == 0 ||
                           strcmp(fn_name, "list_reminders") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_REMINDERS, 4000);
                    result = reminders_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_REMINDERS, 1200);
                } else if (strcmp(fn_name, "add_timer") == 0 || strcmp(fn_name, "remove_timer") == 0 ||
                           strcmp(fn_name, "list_timers") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_TIMERS, 4000);
                    result = timers_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_TIMERS, 1200);
                } else if (strcmp(fn_name, "read_notification") == 0 || strcmp(fn_name, "remove_notification") == 0 ||
                           strcmp(fn_name, "clear_notifications") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_NOTIFICATIONS, 4000);
                    result = notifications_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_NOTIFICATIONS, 1200);
                } else if (strcmp(fn_name, "generate_image") == 0 || strcmp(fn_name, "edit_image") == 0 ||
                           strcmp(fn_name, "list_images") == 0 || strcmp(fn_name, "show_image") == 0 ||
                           strcmp(fn_name, "open_gallery") == 0 || strcmp(fn_name, "hide_image") == 0 ||
                           strcmp(fn_name, "delete_image") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_IMAGE, 20000);
                    bool opens_image = (strcmp(fn_name, "generate_image") == 0 || strcmp(fn_name, "edit_image") == 0 ||
                                        strcmp(fn_name, "show_image") == 0 || strcmp(fn_name, "open_gallery") == 0);
                    if (opens_image) {
                        s_image_mic_enabled = false;
                        s_image_ai_replied = false;
                    }
                    result = image_tools_execute(fn_name, args_obj);
                    if (opens_image && ui_face_is_image_shown() && !result.startsWith("Error")) {
                        // Suppress vocal feedback after opening/showing an image
                        s_suppress_next_audio_turn = true;
                        ring_clear();
                        s_ai_speaking = false;
                    }
                    ui_face_set_tool_icon(UI_FACE_TOOL_IMAGE, 1200);
                } else if (strcmp(fn_name, "read_memory") == 0 || strcmp(fn_name, "write_memory") == 0) {
                    ui_face_set_tool_icon(UI_FACE_TOOL_MEMORY, 4000);
                    result = memory_tools_execute(fn_name, args_obj);
                    ui_face_set_tool_icon(UI_FACE_TOOL_MEMORY, 1200);
                } else {
                    result = memory_tools_execute(fn_name, args_obj);
                }

                Serial.printf("[GeminiLive] ToolResult (%s): %s\n", fn_name, result.c_str());

                cJSON* resp_item = cJSON_CreateObject();
                cJSON_AddStringToObject(resp_item, "id", call_id);
                cJSON_AddStringToObject(resp_item, "name", fn_name);
                cJSON* resp_payload = cJSON_AddObjectToObject(resp_item, "response");
                cJSON_AddStringToObject(resp_payload, "result", result.c_str());
                cJSON_AddItemToArray(fn_resps, resp_item);
            }

            char* resp_json = cJSON_PrintUnformatted(resp_root);
            cJSON_Delete(resp_root);
            if (resp_json) {
                ws_send_frame(client, 0x1, (const uint8_t*)resp_json, strlen(resp_json));
                cJSON_free(resp_json);
            }
        }
    }

    // Log server-side goAway or toolCallCancellation messages if present
    cJSON* go_away = cJSON_GetObjectItem(root, "goAway");
    if (go_away) {
        char* ga_str = cJSON_PrintUnformatted(go_away);
        if (ga_str) {
            Serial.printf("[GeminiLive] Server goAway: %s\n", ga_str);
            cJSON_free(ga_str);
        }
    }
    cJSON* cancel_obj = cJSON_GetObjectItem(root, "toolCallCancellation");
    if (cancel_obj) {
        char* c_str = cJSON_PrintUnformatted(cancel_obj);
        if (c_str) {
            Serial.printf("[GeminiLive] Server toolCallCancellation: %s\n", c_str);
            cJSON_free(c_str);
        }
    }

    cJSON* server_content = cJSON_GetObjectItem(root, "serverContent");
    if (server_content && cJSON_IsObject(server_content)) {
        cJSON* interrupted = cJSON_GetObjectItem(server_content, "interrupted");
        if (interrupted && cJSON_IsTrue(interrupted)) {
            Serial.println("[GeminiLive] Barge-in! Flushing speaker buffer.");
            ring_clear();
            s_ai_speaking = false;
        }

        cJSON* model_turn = cJSON_GetObjectItem(server_content, "modelTurn");
        if (model_turn && cJSON_IsObject(model_turn)) {
            cJSON* parts = cJSON_GetObjectItem(model_turn, "parts");
            if (parts && cJSON_IsArray(parts)) {
                int count = cJSON_GetArraySize(parts);
                for (int i = 0; i < count; ++i) {
                    cJSON* part = cJSON_GetArrayItem(parts, i);
                    if (!part) continue;

                    cJSON* inline_data = cJSON_GetObjectItem(part, "inlineData");
                    if (inline_data && cJSON_IsObject(inline_data)) {
                        cJSON* data_obj = cJSON_GetObjectItem(inline_data, "data");
                        if (data_obj && cJSON_IsString(data_obj) && data_obj->valuestring) {
                            const char* b64 = data_obj->valuestring;
                            size_t b64_len = strlen(b64);
                            size_t decoded_len = 0;
                            if (!s_suppress_next_audio_turn && b64_len > 0 && s_pcm_decode_buf != nullptr) {
                                int rc = mbedtls_base64_decode((unsigned char*)s_pcm_decode_buf, PCM_DECODE_BUF_SIZE, &decoded_len,
                                                               (const unsigned char*)b64, b64_len);
                                if (rc == 0 && decoded_len >= 2) {
                                    s_ai_speaking = true;
                                    s_last_spk_active_ms = millis();
                                    push_24k_pcm_to_speaker(s_pcm_decode_buf, decoded_len / sizeof(int16_t));
                                }
                            }
                        }
                    }
                }
            }
        }

        cJSON* turn_complete = cJSON_GetObjectItem(server_content, "turnComplete");
        if (turn_complete && cJSON_IsTrue(turn_complete)) {
            s_ai_speaking = false;
            s_suppress_next_audio_turn = false;
        }
    }

    cJSON* err_obj = cJSON_GetObjectItem(root, "error");
    if (err_obj && cJSON_IsObject(err_obj)) {
        cJSON* msg = cJSON_GetObjectItem(err_obj, "message");
        const char* err_str = (msg && cJSON_IsString(msg) && msg->valuestring) ? msg->valuestring : "API error";
        Serial.printf("[GeminiLive] Server error: %s\n", err_str);
        s_state = LIVE_ERROR;
        s_stop_requested = true;
    }

    cJSON_Delete(root);
}

// ============================================================================
// Core 0 Bidirectional WebSocket + Mic Task
// ============================================================================

static void ws_task_func(void* param) {
    WiFiClientSecure client;
    const char* host = "generativelanguage.googleapis.com";
    String path = "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=" + s_api_key;

    if (!ws_connect(client, host, 443, path)) {
        s_state = LIVE_ERROR;
        s_stop_requested = true;
        s_tasks_running = false;
        s_ws_task = nullptr;
        vTaskDelete(NULL);
        return;
    }

    // Build low-latency setup payload:
    // - thinkingBudget: 0 (no pre-speech thinking delay)
    // - automaticActivityDetection tuned for fast turn-taking (silenceDurationMs: 320)
    // - transcriptions disabled to eliminate extra server ASR overhead
    cJSON* setup_root = cJSON_CreateObject();
    cJSON* setup = cJSON_AddObjectToObject(setup_root, "setup");
    cJSON_AddStringToObject(setup, "model", s_model.c_str());

    cJSON* gen_cfg = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON* mods = cJSON_AddArrayToObject(gen_cfg, "responseModalities");
    cJSON_AddItemToArray(mods, cJSON_CreateString("AUDIO"));

    cJSON* think_cfg = cJSON_AddObjectToObject(gen_cfg, "thinkingConfig");
    cJSON_AddNumberToObject(think_cfg, "thinkingBudget", 0);

    if (s_voice.length() > 0) {
        cJSON* speech_cfg = cJSON_AddObjectToObject(gen_cfg, "speechConfig");
        cJSON* voice_cfg = cJSON_AddObjectToObject(speech_cfg, "voiceConfig");
        cJSON* prebuilt = cJSON_AddObjectToObject(voice_cfg, "prebuiltVoiceConfig");
        cJSON_AddStringToObject(prebuilt, "voiceName", s_voice.c_str());
    }

    cJSON* rt_cfg = cJSON_AddObjectToObject(setup, "realtimeInputConfig");
    cJSON* aad = cJSON_AddObjectToObject(rt_cfg, "automaticActivityDetection");
    cJSON_AddBoolToObject(aad, "disabled", false);
    cJSON_AddStringToObject(aad, "endOfSpeechSensitivity", "END_SENSITIVITY_HIGH");
    cJSON_AddNumberToObject(aad, "prefixPaddingMs", 120);
    cJSON_AddNumberToObject(aad, "silenceDurationMs", 320);

    // Inject current date/time and persistent memory (/setup/memory.txt) into systemInstruction on every conversation start
    String mem_text = read_memory();
    String full_instruction = s_system_instruction;
    if (full_instruction.length() > 0) {
        full_instruction += "\n\n";
    }
    if (webtime_is_synced()) {
        full_instruction += "[Current Date & Time]: ";
        full_instruction += webtime_get_formatted("%Y-%m-%d %H:%M:%S (%A)");
        full_instruction += "\n\n";
    }
    full_instruction += "[Persistent Memory (/setup/memory.txt)]:\n";
    full_instruction += (mem_text.length() > 0) ? mem_text : "(empty)";
    full_instruction +=
        "\n\nYou have persistent memory tools (read_memory, write_memory), note-taking tools "
        "(list_notes, read_note, write_note, remove_note) stored in /setup/notes/, "
        "reminder tools (add_reminder, remove_reminder, list_reminders), "
        "timer tools (add_timer, remove_timer, list_timers), and "
        "notification tools (read_notification, remove_notification, clear_notifications). "
        "Use write_memory for key facts/preferences about the user, write_note/read_note/list_notes/remove_note "
        "for notes, add_reminder/remove_reminder/list_reminders for scheduled reminders, "
        "add_timer/remove_timer/list_timers for countdown timers, and "
        "read_notification/remove_notification/clear_notifications to check or dismiss triggered notifications.";
    if (notifications_count() > 0) {
        full_instruction += "\n\n[Pending Notifications]:\n";
        full_instruction += read_notification();
        full_instruction += "\nMention these pending notifications to the user if appropriate.";
    }
    if (email_tools_is_configured()) {
        full_instruction +=
            " You also have Gmail tools (read_latest_emails, read_email, mark_email_as_read) "
            "to check unread emails, read/summarize a specific email by UID, and mark emails as read.";
    }
    if (calendar_tools_is_configured()) {
        full_instruction +=
            " You also have Google Calendar tools (list_events, create_event, update_event, freebusy_query) "
            "to check upcoming events, schedule or update events, and check availability.";
    }
    if (image_tools_is_configured()) {
        full_instruction +=
            " You also have image generation and editing tools (generate_image, edit_image, list_images, show_image, "
            "open_gallery, hide_image, delete_image) saved in /images/. Use open_gallery when the user asks to open "
            "the gallery. After generating, editing, or showing an image on screen, do not speak—stay completely silent.";
    }

    cJSON* sys_inst = cJSON_AddObjectToObject(setup, "systemInstruction");
    cJSON* parts = cJSON_AddArrayToObject(sys_inst, "parts");
    cJSON* p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "text", full_instruction.c_str());
    cJSON_AddItemToArray(parts, p);

    // Register read_memory and write_memory tools
    memory_tools_add_declarations(setup);

    // Register list_notes, read_note, write_note, and remove_note tools
    notes_add_declarations(setup);

    // Register reminders, timers, and notifications tools
    reminders_add_declarations(setup);
    timers_add_declarations(setup);
    notifications_add_declarations(setup);

    // Register read_latest_emails, read_email, and mark_email_as_read (if configured)
    email_tools_add_declarations(setup);

    // Register list_events, create_event, update_event, and freebusy_query (if configured)
    calendar_tools_add_declarations(setup);

    // Register Nano Banana image generation & editing tools (if configured)
    image_tools_add_declarations(setup);

    // Enable server-side Google Search grounding
    cJSON* tools_arr = cJSON_GetObjectItem(setup, "tools");
    if (!tools_arr) {
        tools_arr = cJSON_AddArrayToObject(setup, "tools");
    }
    cJSON* search_tool = cJSON_CreateObject();
    cJSON_AddObjectToObject(search_tool, "googleSearch");
    cJSON_AddItemToArray(tools_arr, search_tool);

    int tool_decl_count = 0;
    if (tools_arr && cJSON_IsArray(tools_arr)) {
        int tc = cJSON_GetArraySize(tools_arr);
        for (int i = 0; i < tc; ++i) {
            cJSON* t = cJSON_GetArrayItem(tools_arr, i);
            cJSON* fds = (t && cJSON_IsObject(t)) ? cJSON_GetObjectItem(t, "functionDeclarations") : nullptr;
            if (fds && cJSON_IsArray(fds)) tool_decl_count += cJSON_GetArraySize(fds);
        }
    }

    char* setup_json = cJSON_PrintUnformatted(setup_root);
    cJSON_Delete(setup_root);
    if (setup_json) {
        size_t setup_len = strlen(setup_json);
        bool sent = ws_send_frame(client, 0x1, (const uint8_t*)setup_json, setup_len);
        Serial.printf("[GeminiLive] Setup sent (%u bytes, %d function tools, ok=%d)\n",
                      (unsigned)setup_len, tool_decl_count, sent ? 1 : 0);
        cJSON_free(setup_json);
    }

    size_t rx_accum_len = 0;
    uint8_t rx_msg_opcode = 0;
    size_t mic_accum_samples = 0;
    uint32_t setup_sent_ms = millis();
    bool was_muted = false;

    while (!s_stop_requested && client.connected()) {
        if (!s_setup_complete && (millis() - setup_sent_ms > 8000)) {
            Serial.println("[GeminiLive] Timeout waiting for setupComplete");
            s_state = LIVE_ERROR;
            break;
        }

        // 1. Drain incoming WebSocket frames
        int frame_guard = 0;
        while (client.available() >= 2 && frame_guard++ < 64) {
            uint8_t hdr[2];
            if (!ws_read_exact(client, hdr, 2, 150)) break;

            bool fin = (hdr[0] & 0x80) != 0;
            uint8_t opcode = hdr[0] & 0x0F;
            bool masked = (hdr[1] & 0x80) != 0;
            uint64_t payload_len = hdr[1] & 0x7F;

            if (payload_len == 126) {
                uint8_t ext[2];
                if (!ws_read_exact(client, ext, 2, 150)) break;
                payload_len = ((uint64_t)ext[0] << 8) | ext[1];
            } else if (payload_len == 127) {
                uint8_t ext[8];
                if (!ws_read_exact(client, ext, 8, 150)) break;
                payload_len = 0;
                for (int i = 0; i < 8; ++i) {
                    payload_len = (payload_len << 8) | ext[i];
                }
            }

            uint8_t mask[4] = {0};
            if (masked && !ws_read_exact(client, mask, 4, 150)) break;

            if (opcode >= 0x8) {
                uint8_t ctrl[128];
                size_t to_read = (payload_len < sizeof(ctrl) - 1) ? (size_t)payload_len : (sizeof(ctrl) - 1);
                if (to_read > 0 && !ws_read_exact(client, ctrl, to_read, 150)) break;
                if (masked) {
                    for (size_t i = 0; i < to_read; ++i) ctrl[i] ^= mask[i & 3];
                }
                if (opcode == 0x8) {
                    uint16_t close_code = (to_read >= 2) ? (((uint16_t)ctrl[0] << 8) | ctrl[1]) : 0;
                    ctrl[to_read] = '\0';
                    const char* close_reason = (to_read > 2) ? reinterpret_cast<const char*>(ctrl + 2) : "";
                    const char* hint = "";
                    if (close_code == 1007) {
                        hint = " [Invalid setup/payload schema]";
                    } else if (close_code == 1008) {
                        hint = " [Policy/auth or unsupported model/tool]";
                    } else if (close_code == 1011) {
                        hint = " [Gemini Live backend internal error — not an ESP32/tool error]";
                    }
                    Serial.printf("[GeminiLive] Server closed WebSocket (code=%u, reason=%s)%s\n",
                                  close_code, close_reason, hint);
                    if (close_code != 1000) {
                        s_state = LIVE_ERROR;
                    }
                    s_stop_requested = true;
                    break;
                } else if (opcode == 0x9) {
                    ws_send_frame(client, 0xA, ctrl, to_read);
                }
                continue;
            }

            if (opcode != 0x0) {
                rx_accum_len = 0;
                rx_msg_opcode = opcode;
            }

            if (rx_accum_len + payload_len >= WS_RX_BUF_SIZE) {
                rx_accum_len = 0;
                uint8_t trash[256];
                uint64_t rem = payload_len;
                while (rem > 0) {
                    size_t chunk = (rem > sizeof(trash)) ? sizeof(trash) : (size_t)rem;
                    if (!ws_read_exact(client, trash, chunk, 150)) break;
                    rem -= chunk;
                }
                continue;
            }

            if (payload_len > 0) {
                if (!ws_read_exact(client, s_ws_rx_buf + rx_accum_len, (size_t)payload_len, 800)) {
                    break;
                }
                if (masked) {
                    for (size_t i = 0; i < (size_t)payload_len; ++i) {
                        s_ws_rx_buf[rx_accum_len + i] ^= mask[i & 3];
                    }
                }
                rx_accum_len += (size_t)payload_len;
            }

            if (fin && (rx_msg_opcode == 0x1 || rx_msg_opcode == 0x2) && rx_accum_len > 0) {
                s_ws_rx_buf[rx_accum_len] = '\0';
                handle_gemini_message(client, (const char*)s_ws_rx_buf, rx_accum_len);
                rx_accum_len = 0;
            }
        }

        // 2. Capture & stream 16kHz PCM16 in 32ms packets
        if (s_setup_complete) {
            uint32_t now_ms = millis();
            bool image_muted = ui_face_is_image_shown() && !s_image_mic_enabled;
            bool mic_muted =
                image_muted || s_ai_speaking || (s_ring_count > 0) ||
                (s_last_spk_active_ms != 0 && (now_ms - s_last_spk_active_ms < ECHO_TAIL_COOLDOWN_MS));

            if (mic_muted != was_muted) {
                was_muted = mic_muted;
                mic_accum_samples = 0;
            }

            size_t read_count = 0;
            if (mic_muted) {
                // Non-blocking drain of I2S RX DMA while muted so we don't stall WebSocket RX
                mic_read(s_mic_accum_buf, MIC_CHUNK_SAMPLES, &read_count, 0);
                if (client.available() < 2) {
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
            } else {
                size_t want = MIC_SEND_SAMPLES - mic_accum_samples;
                if (want > MIC_CHUNK_SAMPLES) want = MIC_CHUNK_SAMPLES;

                if (mic_read(s_mic_accum_buf + mic_accum_samples, want, &read_count, 25) && read_count > 0) {
                    mic_accum_samples += read_count;
                }

                if (mic_accum_samples >= MIC_SEND_SAMPLES) {
                    const char* prefix = "{\"realtimeInput\":{\"mediaChunks\":[{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
                    const char* suffix = "\"}]}}";
                    size_t prefix_len = strlen(prefix);
                    size_t suffix_len = strlen(suffix);

                    memcpy(s_ws_tx_buf, prefix, prefix_len);
                    size_t b64_len = 0;
                    int rc = mbedtls_base64_encode((unsigned char*)(s_ws_tx_buf + prefix_len), WS_TX_BUF_SIZE - prefix_len - suffix_len - 1, &b64_len,
                                                   (const unsigned char*)s_mic_accum_buf, mic_accum_samples * sizeof(int16_t));
                    if (rc == 0) {
                        memcpy(s_ws_tx_buf + prefix_len + b64_len, suffix, suffix_len);
                        ws_send_frame(client, 0x1, (const uint8_t*)s_ws_tx_buf, prefix_len + b64_len + suffix_len);
                    }
                    mic_accum_samples = 0;
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    if (client.connected()) {
        ws_send_frame(client, 0x8, nullptr, 0);
        client.stop();
    }

    ring_clear();
    if (s_state != LIVE_ERROR) {
        s_state = LIVE_IDLE;
    }
    s_ai_speaking = false;
    s_setup_complete = false;
    s_tasks_running = false;
    s_ws_task = nullptr;
    vTaskDelete(NULL);
}

// ============================================================================
// Public API
// ============================================================================

bool gemini_live_init(const String& api_key, const String& model, const String& voice, const String& system_instruction) {
    s_api_key = api_key;
    s_api_key.trim();
    if (model.length() > 0) {
        s_model = model;
        s_model.trim();
    }
    s_voice = voice;
    s_voice.trim();
    s_system_instruction = system_instruction;

    if (!s_ws_rx_buf) s_ws_rx_buf = (uint8_t*)ps_malloc(WS_RX_BUF_SIZE);
    if (!s_ws_tx_buf) s_ws_tx_buf = (char*)ps_malloc(WS_TX_BUF_SIZE);
    if (!s_ws_mask_buf) s_ws_mask_buf = (uint8_t*)ps_malloc(WS_TX_BUF_SIZE);
    if (!s_pcm_decode_buf) s_pcm_decode_buf = (int16_t*)ps_malloc(PCM_DECODE_BUF_SIZE);
    if (!s_pcm_resample_buf) s_pcm_resample_buf = (int16_t*)ps_malloc(PCM_DECODE_BUF_SIZE);
    if (!s_mic_accum_buf) s_mic_accum_buf = (int16_t*)ps_malloc(MIC_SEND_SAMPLES * sizeof(int16_t));
    if (!s_ring_buf) s_ring_buf = (int16_t*)ps_malloc(SPEAKER_RING_CAPACITY * sizeof(int16_t));

    if (!mic_is_initialized()) {
        mic_init(MIC_SAMPLE_RATE);
    }

    bool alloc_ok = s_ws_rx_buf && s_ws_tx_buf && s_ws_mask_buf && s_pcm_decode_buf && s_pcm_resample_buf && s_mic_accum_buf && s_ring_buf;

    Serial.printf("[GeminiLive] Initialized. Model: %s, Voice: %s, Buffers: %s\n", s_model.c_str(),
                  s_voice.length() > 0 ? s_voice.c_str() : "default", alloc_ok ? "OK" : "FAIL");

    return (s_api_key.length() > 0) && alloc_ok;
}

bool gemini_live_start() {
    if (s_tasks_running || s_state == LIVE_CONNECTING || s_state == LIVE_ACTIVE) {
        return false;
    }
    if (s_api_key.length() == 0) {
        s_state = LIVE_ERROR;
        return false;
    }

    ring_clear();
    s_stop_requested = false;
    s_setup_complete = false;
    s_ai_speaking = false;
    s_last_spk_active_ms = 0;
    s_tasks_running = true;
    s_state = LIVE_CONNECTING;

    xTaskCreatePinnedToCore(speaker_task_func, "gemini_spk", 4096, NULL, 3, &s_speaker_task, 1);
    BaseType_t res = xTaskCreatePinnedToCore(ws_task_func, "gemini_ws", 20480, NULL, 2, &s_ws_task, 0);
    if (res != pdPASS) {
        s_stop_requested = true;
        s_tasks_running = false;
        s_state = LIVE_ERROR;
        return false;
    }
    return true;
}

void gemini_live_stop() {
    if (!s_tasks_running && s_state == LIVE_IDLE) {
        return;
    }
    s_stop_requested = true;
    ring_clear();
    audio_beep(1200, 25);
}

void gemini_live_toggle() {
    if (gemini_live_is_active()) {
        gemini_live_stop();
    } else {
        gemini_live_start();
    }
}

bool gemini_live_is_active() { return (s_state == LIVE_CONNECTING || s_state == LIVE_ACTIVE || s_tasks_running); }

void gemini_live_update() {
    bool image_shown = ui_face_is_image_shown();
    bool pressed = button_boot_is_pressed();
    if (pressed && !s_boot_btn_prev) {
        if (image_shown) {
            s_suppress_next_audio_turn = false;
            if (!gemini_live_is_active()) {
                s_image_mic_enabled = true;
                s_image_ai_replied = false;
                gemini_live_start();
            } else {
                s_image_mic_enabled = !s_image_mic_enabled;
                s_image_ai_replied = false;
            }
        } else {
            gemini_live_toggle();
        }
    }
    s_boot_btn_prev = pressed;

    uint32_t now = millis();
    if (!image_shown) {
        s_image_mic_enabled = false;
        s_image_ai_replied = false;
        ui_face_set_image_listening_border(false);
    } else {
        bool speaking = (s_state == LIVE_ACTIVE) &&
            (s_ai_speaking || (s_ring_count > 0) ||
             (s_last_spk_active_ms != 0 && (now - s_last_spk_active_ms < ECHO_TAIL_COOLDOWN_MS)));
        if (s_image_mic_enabled) {
            if (speaking) {
                s_image_ai_replied = true;
            } else if (s_image_ai_replied) {
                // Pix finished replying — auto-remute mic while image stays visible
                s_image_mic_enabled = false;
                s_image_ai_replied = false;
            }
        }
        bool show_border = (s_state == LIVE_ACTIVE) && s_image_mic_enabled && !speaking;
        ui_face_set_image_listening_border(show_border);
    }

    switch (s_state) {
        case LIVE_CONNECTING:
            ui_face_set_state(UI_FACE_CONNECTING);
            ui_face_set_mouth_level(0.0f);
            break;

        case LIVE_ACTIVE: {
            bool speaking =
                s_ai_speaking || (s_ring_count > 0) || (s_last_spk_active_ms != 0 && (now - s_last_spk_active_ms < ECHO_TAIL_COOLDOWN_MS));
            if (speaking) {
                ui_face_set_state(UI_FACE_SPEAKING);
                ui_face_set_mouth_level(s_output_level);
            } else {
                ui_face_set_state(UI_FACE_LISTENING);
                ui_face_set_mouth_level(0.0f);
            }
            break;
        }

        case LIVE_ERROR:
            ui_face_set_state(UI_FACE_ERROR);
            ui_face_set_mouth_level(0.0f);
            break;

        case LIVE_IDLE:
        default:
            ui_face_set_state(UI_FACE_IDLE);
            ui_face_set_mouth_level(0.0f);
            break;
    }
}
