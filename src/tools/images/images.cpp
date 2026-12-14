#include "images.h"

#include <SD_MMC.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lvgl.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include <PNGdec.h>
#include "extra/libs/sjpg/tjpgd.h"
#include "internals/ssd/ssd.h"
#include "libraries/graphics/graphics.h"
#include "ui/face/ui_face.h"

namespace {

static const char* GEMINI_HOST = "generativelanguage.googleapis.com";
static const uint16_t HTTPS_PORT = 443;
static const size_t MAX_HTTP_RESP_BYTES = 4 * 1024 * 1024;  // 4 MB cap in PSRAM

static String s_api_key = "";
static String s_image_model = "";
static bool s_configured = false;
static uint32_t s_next_id = 1;
static String s_last_image_id = "";
static SemaphoreHandle_t s_img_tool_mutex = nullptr;

static void ensure_mutex() {
    if (s_img_tool_mutex == nullptr) {
        s_img_tool_mutex = xSemaphoreCreateMutex();
    }
}

static String sanitize_id(const String& raw_id) {
    String s = raw_id;
    s.trim();
    if (s.endsWith(".png") || s.endsWith(".PNG") || s.endsWith(".jpg") || s.endsWith(".JPG")) {
        s.remove(s.length() - 4);
    } else if (s.endsWith(".jpeg") || s.endsWith(".JPEG")) {
        s.remove(s.length() - 5);
    }
    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s.charAt(i);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out += c;
        }
    }
    if (out.length() > 48) out.remove(48);
    return out;
}

static String get_json_str(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return "";
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsString(item) && item->valuestring) {
        String s(item->valuestring);
        s.trim();
        return s;
    }
    return "";
}

static String escape_json_string(const String& in) {
    String out;
    out.reserve(in.length() + 16);
    for (size_t i = 0; i < in.length(); ++i) {
        char c = in.charAt(i);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((uint8_t)c >= 0x20) out += c;
                break;
        }
    }
    return out;
}

static void scan_existing_max_id() {
    File dir = SD_MMC.open(IMAGES_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    uint32_t max_num = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            if (fname.startsWith("img_")) {
                int dot = fname.lastIndexOf('.');
                if (dot > 4) {
                    uint32_t val = (uint32_t)fname.substring(4, dot).toInt();
                    if (val > max_num) max_num = val;
                }
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    if (max_num >= s_next_id) {
        s_next_id = max_num + 1;
    }
}

static bool resolve_image_file(const String& id, String& out_path, String& out_mime) {
    String clean = sanitize_id(id);
    if (clean.length() == 0) return false;

    String p_png = String(IMAGES_DIR_PATH) + "/" + clean + ".png";
    if (SD_MMC.exists(p_png.c_str())) {
        out_path = p_png;
        out_mime = "image/png";
        return true;
    }
    String p_jpg = String(IMAGES_DIR_PATH) + "/" + clean + ".jpg";
    if (SD_MMC.exists(p_jpg.c_str())) {
        out_path = p_jpg;
        out_mime = "image/jpeg";
        return true;
    }
    String p_jpeg = String(IMAGES_DIR_PATH) + "/" + clean + ".jpeg";
    if (SD_MMC.exists(p_jpeg.c_str())) {
        out_path = p_jpeg;
        out_mime = "image/jpeg";
        return true;
    }
    return false;
}

// ---- RGB565 Swapped Conversion & Aspect-Fill (Cover Full Screen) Decoding ----

static inline uint16_t rgb888_to_rgb565_swapped(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((c >> 8) | (c << 8));
}

static void compute_cover_crop(uint32_t src_w, uint32_t src_h,
                               uint32_t& crop_x, uint32_t& crop_y,
                               uint32_t& crop_w, uint32_t& crop_h) {
    if (src_w == 0 || src_h == 0) {
        crop_x = 0;
        crop_y = 0;
        crop_w = 1;
        crop_h = 1;
        return;
    }
    if ((uint64_t)src_w * SCREEN_HEIGHT > (uint64_t)src_h * SCREEN_WIDTH) {
        // Source is wider than screen: crop left/right
        crop_h = src_h;
        crop_w = (uint32_t)(((uint64_t)src_h * SCREEN_WIDTH) / SCREEN_HEIGHT);
        if (crop_w < 1) crop_w = 1;
        if (crop_w > src_w) crop_w = src_w;
        crop_x = (src_w - crop_w) / 2;
        crop_y = 0;
    } else {
        // Source is taller than screen: crop top/bottom
        crop_w = src_w;
        crop_h = (uint32_t)(((uint64_t)src_w * SCREEN_HEIGHT) / SCREEN_WIDTH);
        if (crop_h < 1) crop_h = 1;
        if (crop_h > src_h) crop_h = src_h;
        crop_x = 0;
        crop_y = (src_h - crop_h) / 2;
    }
}

struct PngDecodeCtx {
    PNG* png;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint16_t* dst_buf;
    uint16_t* line_buf;
};

static void png_draw_cb(PNGDRAW* pDraw) {
    PngDecodeCtx* ctx = static_cast<PngDecodeCtx*>(pDraw->pUser);
    if (!ctx || !ctx->dst_buf || !ctx->line_buf || !ctx->png) return;

    uint32_t sy = (uint32_t)pDraw->y;
    if (sy < ctx->crop_y || sy >= ctx->crop_y + ctx->crop_h) return;

    uint32_t rel_y = sy - ctx->crop_y;
    uint32_t dy_start = (rel_y * SCREEN_HEIGHT) / ctx->crop_h;
    uint32_t dy_end = ((rel_y + 1) * SCREEN_HEIGHT + ctx->crop_h - 1) / ctx->crop_h;
    if (dy_end > SCREEN_HEIGHT) dy_end = SCREEN_HEIGHT;

    bool needed = false;
    for (uint32_t dy = dy_start; dy < dy_end; ++dy) {
        if ((dy * ctx->crop_h) / SCREEN_HEIGHT == rel_y) {
            needed = true;
            break;
        }
    }
    if (!needed) return;

    // LV_COLOR_16_SWAP == 1 expects big-endian RGB565 bytes
    ctx->png->getLineAsRGB565(pDraw, ctx->line_buf, PNG_RGB565_BIG_ENDIAN, 0x00000000);

    for (uint32_t dy = dy_start; dy < dy_end; ++dy) {
        if ((dy * ctx->crop_h) / SCREEN_HEIGHT != rel_y) continue;
        uint16_t* dst_row = ctx->dst_buf + dy * SCREEN_WIDTH;
        for (uint16_t dx = 0; dx < SCREEN_WIDTH; ++dx) {
            uint32_t sx = ctx->crop_x + ((uint32_t)dx * ctx->crop_w) / SCREEN_WIDTH;
            dst_row[dx] = ctx->line_buf[sx];
        }
    }
}

static bool decode_png_and_display(const uint8_t* raw, size_t raw_len) {
    PNG* png = static_cast<PNG*>(heap_caps_malloc(sizeof(PNG), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!png) {
        Serial.println("[Images] Out of PSRAM for PNG decoder.");
        return false;
    }
    new (png) PNG();

    int rc = png->openRAM(const_cast<uint8_t*>(raw), (int)raw_len, png_draw_cb);
    if (rc != PNG_SUCCESS) {
        Serial.printf("[Images] PNG openRAM failed (rc=%d)\n", rc);
        png->~PNG();
        heap_caps_free(png);
        return false;
    }

    uint32_t src_w = (uint32_t)png->getWidth();
    uint32_t src_h = (uint32_t)png->getHeight();
    if (src_w == 0 || src_h == 0) {
        png->close();
        png->~PNG();
        heap_caps_free(png);
        return false;
    }

    uint32_t crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
    compute_cover_crop(src_w, src_h, crop_x, crop_y, crop_w, crop_h);

    uint16_t* out565 = (uint16_t*)heap_caps_calloc((size_t)SCREEN_WIDTH * SCREEN_HEIGHT, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint16_t* line_buf = (uint16_t*)heap_caps_malloc((size_t)src_w * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out565 || !line_buf) {
        if (out565) heap_caps_free(out565);
        if (line_buf) heap_caps_free(line_buf);
        png->close();
        png->~PNG();
        heap_caps_free(png);
        Serial.println("[Images] Out of PSRAM for PNG display/line buffer.");
        return false;
    }

    PngDecodeCtx ctx{};
    ctx.png = png;
    ctx.crop_x = crop_x;
    ctx.crop_y = crop_y;
    ctx.crop_w = crop_w;
    ctx.crop_h = crop_h;
    ctx.dst_buf = out565;
    ctx.line_buf = line_buf;

    rc = png->decode(&ctx, 0);
    png->close();
    png->~PNG();
    heap_caps_free(png);
    heap_caps_free(line_buf);

    if (rc != PNG_SUCCESS) {
        Serial.printf("[Images] PNG decode failed (rc=%d)\n", rc);
        heap_caps_free(out565);
        return false;
    }

    Serial.printf("[Images] Decoded PNG %lux%lu -> %ux%u (cover)\n",
                  (unsigned long)src_w, (unsigned long)src_h, (unsigned)SCREEN_WIDTH, (unsigned)SCREEN_HEIGHT);
    bool shown = ui_face_show_image_rgb565(out565, SCREEN_WIDTH, SCREEN_HEIGHT);
    heap_caps_free(out565);
    return shown;
}

struct JpegDecodeCtx {
    const uint8_t* data;
    size_t size;
    size_t pos;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint16_t* dst_buf;
};

static size_t jpeg_in_func(JDEC* jd, uint8_t* buff, size_t nbyte) {
    JpegDecodeCtx* ctx = static_cast<JpegDecodeCtx*>(jd->device);
    if (!ctx || ctx->pos >= ctx->size) return 0;
    size_t avail = ctx->size - ctx->pos;
    size_t to_read = (nbyte < avail) ? nbyte : avail;
    if (buff) {
        memcpy(buff, ctx->data + ctx->pos, to_read);
    }
    ctx->pos += to_read;
    return to_read;
}

static int jpeg_out_func(JDEC* jd, void* bitmap, JRECT* rect) {
    JpegDecodeCtx* ctx = static_cast<JpegDecodeCtx*>(jd->device);
    if (!ctx || !ctx->dst_buf || !bitmap || !rect) return 0;

    if ((uint32_t)rect->right < ctx->crop_x || (uint32_t)rect->left >= ctx->crop_x + ctx->crop_w ||
        (uint32_t)rect->bottom < ctx->crop_y || (uint32_t)rect->top >= ctx->crop_y + ctx->crop_h) {
        return 1;
    }

    const uint8_t* src = static_cast<const uint8_t*>(bitmap);
    uint32_t rw = (uint32_t)(rect->right - rect->left + 1);

    uint32_t y0 = ((uint32_t)rect->top > ctx->crop_y) ? ((uint32_t)rect->top - ctx->crop_y) : 0;
    uint32_t y1 = ((uint32_t)rect->bottom + 1 > ctx->crop_y) ? ((uint32_t)rect->bottom + 1 - ctx->crop_y) : 0;
    if (y1 > ctx->crop_h) y1 = ctx->crop_h;

    uint32_t x0 = ((uint32_t)rect->left > ctx->crop_x) ? ((uint32_t)rect->left - ctx->crop_x) : 0;
    uint32_t x1 = ((uint32_t)rect->right + 1 > ctx->crop_x) ? ((uint32_t)rect->right + 1 - ctx->crop_x) : 0;
    if (x1 > ctx->crop_w) x1 = ctx->crop_w;

    uint32_t dy_start = (y0 * SCREEN_HEIGHT) / ctx->crop_h;
    uint32_t dy_end = (y1 * SCREEN_HEIGHT + ctx->crop_h - 1) / ctx->crop_h;
    if (dy_end > SCREEN_HEIGHT) dy_end = SCREEN_HEIGHT;

    uint32_t dx_start = (x0 * SCREEN_WIDTH) / ctx->crop_w;
    uint32_t dx_end = (x1 * SCREEN_WIDTH + ctx->crop_w - 1) / ctx->crop_w;
    if (dx_end > SCREEN_WIDTH) dx_end = SCREEN_WIDTH;

    for (uint32_t dy = dy_start; dy < dy_end; ++dy) {
        uint32_t sy = ctx->crop_y + (dy * ctx->crop_h) / SCREEN_HEIGHT;
        if (sy < rect->top || sy > rect->bottom) continue;
        uint32_t ry = sy - rect->top;
        for (uint32_t dx = dx_start; dx < dx_end; ++dx) {
            uint32_t sx = ctx->crop_x + (dx * ctx->crop_w) / SCREEN_WIDTH;
            if (sx < rect->left || sx > rect->right) continue;
            uint32_t rx = sx - rect->left;
            const uint8_t* px = src + (ry * rw + rx) * 3;
            ctx->dst_buf[dy * SCREEN_WIDTH + dx] = rgb888_to_rgb565_swapped(px[0], px[1], px[2]);
        }
    }
    return 1;
}

static bool decode_jpeg_and_display(const uint8_t* raw, size_t raw_len) {
    const size_t work_sz = 4096;
    void* work = heap_caps_malloc(work_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!work) return false;

    JpegDecodeCtx ctx{};
    ctx.data = raw;
    ctx.size = raw_len;
    ctx.pos = 0;

    JDEC jd{};
    JRESULT res = jd_prepare(&jd, jpeg_in_func, work, work_sz, &ctx);
    if (res != JDR_OK || jd.width == 0 || jd.height == 0) {
        Serial.printf("[Images] JPEG prepare failed (res=%d)\n", (int)res);
        heap_caps_free(work);
        return false;
    }

    uint8_t scale = 0;
    while (scale < 3 && (jd.width >> (scale + 1)) >= SCREEN_WIDTH && (jd.height >> (scale + 1)) >= SCREEN_HEIGHT) {
        ++scale;
    }
    uint32_t scaled_w = jd.width >> scale;
    uint32_t scaled_h = jd.height >> scale;
    compute_cover_crop(scaled_w, scaled_h, ctx.crop_x, ctx.crop_y, ctx.crop_w, ctx.crop_h);

    ctx.dst_buf = (uint16_t*)heap_caps_calloc((size_t)SCREEN_WIDTH * SCREEN_HEIGHT, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx.dst_buf) {
        heap_caps_free(work);
        return false;
    }

    res = jd_decomp(&jd, jpeg_out_func, scale);
    heap_caps_free(work);

    if (res != JDR_OK) {
        Serial.printf("[Images] JPEG decomp failed (res=%d)\n", (int)res);
        heap_caps_free(ctx.dst_buf);
        return false;
    }

    bool shown = ui_face_show_image_rgb565(ctx.dst_buf, SCREEN_WIDTH, SCREEN_HEIGHT);
    heap_caps_free(ctx.dst_buf);
    return shown;
}

static bool decode_and_display_buffer(const uint8_t* raw, size_t raw_len) {
    if (!raw || raw_len < 8) return false;
    // PNG magic: 89 50 4E 47
    if (raw[0] == 0x89 && raw[1] == 0x50 && raw[2] == 0x4E && raw[3] == 0x47) {
        return decode_png_and_display(raw, raw_len);
    }
    // JPEG magic: FF D8
    if (raw[0] == 0xFF && raw[1] == 0xD8) {
        return decode_jpeg_and_display(raw, raw_len);
    }
    Serial.println("[Images] Unsupported image format (expected PNG or JPEG).");
    return false;
}

// ---- Streaming HTTPS Helpers (PSRAM-backed) ----

static const char* RESP_TMP_PATH = "/images/.resp.tmp";

static bool https_read_line(WiFiClientSecure& client, String& line, uint32_t timeout_ms = 45000) {
    line = "";
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (client.available() > 0) {
            int c = client.read();
            if (c < 0) continue;
            if (c == '\n') {
                if (line.endsWith("\r")) line.remove(line.length() - 1);
                return true;
            }
            if (line.length() < 2048) line += (char)c;
            start = millis();
        } else {
            if (!client.connected()) return (line.length() > 0);
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return (line.length() > 0);
}

static bool https_read_exact_to_file(WiFiClientSecure& client, size_t nbytes, File& out_f, size_t& total_written, uint32_t timeout_ms = 45000) {
    size_t got = 0;
    uint32_t start = millis();
    uint8_t tmp[1024];
    while (got < nbytes && (millis() - start < timeout_ms)) {
        int avail = client.available();
        if (avail > 0) {
            size_t want = nbytes - got;
            if (want > sizeof(tmp)) want = sizeof(tmp);
            int r = client.read(tmp, want);
            if (r > 0) {
                if (out_f.write(tmp, (size_t)r) != (size_t)r) return false;
                got += (size_t)r;
                total_written += (size_t)r;
                start = millis();
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return (got == nbytes);
}

static bool write_all_client(WiFiClientSecure& client, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > 2048) chunk = 2048;
        size_t w = client.write(data + sent, chunk);
        if (w == 0) {
            if (!client.connected()) return false;
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        sent += w;
    }
    return true;
}

static bool stream_file_as_base64(WiFiClientSecure& client, const String& file_path) {
    File f = SD_MMC.open(file_path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return false;
    }
    // 1536 bytes is a multiple of 3 -> encodes cleanly to 2048 base64 bytes with no intermediate padding
    uint8_t raw_buf[1536];
    uint8_t b64_buf[2056];
    bool ok = true;
    while (f.available()) {
        size_t n = f.read(raw_buf, sizeof(raw_buf));
        if (n == 0) break;
        size_t out_len = 0;
        if (mbedtls_base64_encode(b64_buf, sizeof(b64_buf), &out_len, raw_buf, n) != 0) {
            ok = false;
            break;
        }
        if (!write_all_client(client, b64_buf, out_len)) {
            ok = false;
            break;
        }
    }
    f.close();
    return ok;
}

static bool call_nano_banana_to_file(const String& prefix_json,
                                     const String& upload_img_path,
                                     size_t upload_b64_len,
                                     const String& suffix_json,
                                     int& out_code,
                                     size_t& out_resp_bytes,
                                     String& out_err) {
    out_code = -1;
    out_resp_bytes = 0;
    out_err = "";

    if (WiFi.status() != WL_CONNECTED) {
        out_err = "WiFi not connected.";
        return false;
    }

    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(60);

    if (!client.connect(GEMINI_HOST, HTTPS_PORT, 15000)) {
        char err_buf[128] = {0};
        int err = client.lastError(err_buf, sizeof(err_buf));
        out_err = String("TLS connect failed: ") + (err_buf[0] ? err_buf : String(err));
        return false;
    }

    size_t content_len = prefix_json.length() + upload_b64_len + suffix_json.length();
    String path = "/v1beta/models/" + s_image_model + ":generateContent?key=" + s_api_key;

    String hdr;
    hdr.reserve(256 + path.length());
    hdr += "POST " + path + " HTTP/1.1\r\n";
    hdr += "Host: " + String(GEMINI_HOST) + "\r\n";
    hdr += "Content-Type: application/json\r\n";
    hdr += "Content-Length: " + String(content_len) + "\r\n";
    hdr += "Connection: close\r\n\r\n";

    bool sent_ok = write_all_client(client, (const uint8_t*)hdr.c_str(), hdr.length()) &&
                   write_all_client(client, (const uint8_t*)prefix_json.c_str(), prefix_json.length());
    if (sent_ok && upload_img_path.length() > 0 && upload_b64_len > 0) {
        sent_ok = stream_file_as_base64(client, upload_img_path);
    }
    if (sent_ok && suffix_json.length() > 0) {
        sent_ok = write_all_client(client, (const uint8_t*)suffix_json.c_str(), suffix_json.length());
    }
    if (!sent_ok) {
        client.stop();
        out_err = "Failed to send request to Gemini image API.";
        return false;
    }
    client.flush();

    String status_line;
    if (!https_read_line(client, status_line, 60000)) {
        client.stop();
        out_err = "Timed out waiting for image generation response.";
        return false;
    }

    int sp1 = status_line.indexOf(' ');
    if (sp1 > 0) out_code = status_line.substring(sp1 + 1).toInt();

    bool chunked = false;
    int resp_content_len = -1;
    String line;
    while (https_read_line(client, line, 15000)) {
        if (line.length() == 0) break;
        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) {
            chunked = true;
        } else if (lower.startsWith("content-length:")) {
            resp_content_len = line.substring(15).toInt();
        }
    }

    if (SD_MMC.exists(RESP_TMP_PATH)) SD_MMC.remove(RESP_TMP_PATH);
    File out_f = SD_MMC.open(RESP_TMP_PATH, FILE_WRITE);
    if (!out_f) {
        client.stop();
        out_err = "Failed to open temporary SD file for response.";
        return false;
    }

    bool body_ok = true;
    if (chunked) {
        String size_line;
        while (https_read_line(client, size_line, 30000)) {
            int semi = size_line.indexOf(';');
            if (semi >= 0) size_line = size_line.substring(0, semi);
            size_line.trim();
            if (size_line.length() == 0) continue;
            long chunk_sz = strtol(size_line.c_str(), nullptr, 16);
            if (chunk_sz <= 0) break;
            if (!https_read_exact_to_file(client, (size_t)chunk_sz, out_f, out_resp_bytes, 30000)) {
                body_ok = false;
                out_err = "Disconnected or SD write failed while reading chunked response.";
                break;
            }
            String crlf;
            https_read_line(client, crlf, 5000);
        }
    } else if (resp_content_len > 0) {
        if (!https_read_exact_to_file(client, (size_t)resp_content_len, out_f, out_resp_bytes, 45000)) {
            body_ok = false;
            out_err = "Incomplete HTTP response body.";
        }
    } else {
        uint8_t tmp[1024];
        uint32_t start = millis();
        while ((client.connected() || client.available() > 0) && (millis() - start < 45000)) {
            int avail = client.available();
            if (avail > 0) {
                int r = client.read(tmp, (avail > (int)sizeof(tmp)) ? sizeof(tmp) : avail);
                if (r > 0) {
                    if (out_f.write(tmp, (size_t)r) != (size_t)r) {
                        body_ok = false;
                        out_err = "SD write failed while saving response.";
                        break;
                    }
                    out_resp_bytes += (size_t)r;
                    start = millis();
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
    }

    out_f.flush();
    out_f.close();
    client.stop();
    return body_ok && (out_code >= 200 && out_code < 300);
}

static bool file_find_substr(File& f, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    size_t matched = 0;
    while (f.available()) {
        int c = f.read();
        if (c < 0) break;
        if ((char)c == needle[matched]) {
            ++matched;
            if (matched == nlen) return true;
        } else {
            matched = ((char)c == needle[0]) ? 1 : 0;
        }
    }
    return false;
}

static bool file_read_quoted_value(File& f, String& out, size_t max_len = 128) {
    out = "";
    // Skip until opening quote
    while (f.available()) {
        int c = f.read();
        if (c == '"') break;
    }
    while (f.available()) {
        int c = f.read();
        if (c < 0 || c == '"') return true;
        if (out.length() < max_len) out += (char)c;
    }
    return false;
}

static String extract_error_msg_from_file(int http_code) {
    File f = SD_MMC.open(RESP_TMP_PATH, FILE_READ);
    if (f && !f.isDirectory()) {
        size_t sz = f.size();
        if (sz > 0 && sz < 8192) {
            String body;
            body.reserve(sz + 1);
            while (f.available()) body += (char)f.read();
            f.close();
            cJSON* doc = cJSON_Parse(body.c_str());
            if (doc) {
                cJSON* err = cJSON_GetObjectItem(doc, "error");
                if (err && cJSON_IsObject(err)) {
                    cJSON* msg = cJSON_GetObjectItem(err, "message");
                    if (msg && cJSON_IsString(msg) && msg->valuestring) {
                        String out = "Error (HTTP " + String(http_code) + "): " + String(msg->valuestring);
                        cJSON_Delete(doc);
                        return out;
                    }
                }
                cJSON_Delete(doc);
            }
        } else {
            f.close();
        }
    }
    return "Error: Gemini image API returned HTTP " + String(http_code);
}

static String save_and_show_from_response_file() {
    File rf = SD_MMC.open(RESP_TMP_PATH, FILE_READ);
    if (!rf || rf.isDirectory()) {
        if (rf) rf.close();
        return "Error: temporary response file missing.";
    }

    if (!file_find_substr(rf, "\"inlineData\"")) {
        rf.seek(0);
        if (!file_find_substr(rf, "\"inline_data\"")) {
            rf.close();
            return "Error: model did not return an image.";
        }
    }

    size_t after_inline = rf.position();
    String mime = "image/png";
    if (file_find_substr(rf, "\"mimeType\"") || (rf.seek(after_inline), file_find_substr(rf, "\"mime_type\""))) {
        String parsed_mime;
        if (file_read_quoted_value(rf, parsed_mime, 64) && parsed_mime.length() > 0) {
            mime = parsed_mime;
        }
    }

    rf.seek(after_inline);
    if (!file_find_substr(rf, "\"data\"")) {
        rf.close();
        return "Error: model response missing image data field.";
    }
    // Seek to opening quote of base64 value
    while (rf.available()) {
        int c = rf.read();
        if (c == '"') break;
    }

    scan_existing_max_id();
    String id = "img_" + String(s_next_id++);
    String ext = (mime.indexOf("jpeg") >= 0 || mime.indexOf("jpg") >= 0) ? ".jpg" : ".png";
    String path = String(IMAGES_DIR_PATH) + "/" + id + ext;

    File wf = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!wf) {
        rf.close();
        return "Error: failed to open " + path + " for writing.";
    }

    uint8_t b64_buf[1024];
    uint8_t dec_buf[780];
    size_t b64_fill = 0;
    size_t total_dec = 0;
    bool ok = true;

    while (rf.available()) {
        int c = rf.read();
        if (c < 0 || c == '"') break;
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
        b64_buf[b64_fill++] = (uint8_t)c;
        if (b64_fill == sizeof(b64_buf)) {
            size_t out_n = 0;
            if (mbedtls_base64_decode(dec_buf, sizeof(dec_buf), &out_n, b64_buf, b64_fill) != 0 ||
                wf.write(dec_buf, out_n) != out_n) {
                ok = false;
                break;
            }
            total_dec += out_n;
            b64_fill = 0;
        }
    }

    if (ok && b64_fill > 0) {
        size_t out_n = 0;
        if (mbedtls_base64_decode(dec_buf, sizeof(dec_buf), &out_n, b64_buf, b64_fill) != 0 ||
            wf.write(dec_buf, out_n) != out_n) {
            ok = false;
        } else {
            total_dec += out_n;
        }
    }

    rf.close();
    wf.flush();
    wf.close();
    SD_MMC.remove(RESP_TMP_PATH);

    if (!ok || total_dec == 0) {
        SD_MMC.remove(path.c_str());
        return "Error: failed to decode/save base64 image.";
    }

    s_last_image_id = id;

    // Load saved image into PSRAM and display (now that no HTTP/upload buffers are allocated)
    File img_f = SD_MMC.open(path.c_str(), FILE_READ);
    bool shown = false;
    if (img_f && !img_f.isDirectory()) {
        size_t fsz = img_f.size();
        uint8_t* raw = (uint8_t*)heap_caps_malloc(fsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (raw) {
            size_t rn = img_f.read(raw, fsz);
            shown = decode_and_display_buffer(raw, rn);
            heap_caps_free(raw);
        }
        img_f.close();
    } else if (img_f) {
        img_f.close();
    }

    Serial.printf("[Images] Saved %s (%u bytes, mime=%s, shown=%d)\n",
                  path.c_str(), (unsigned)total_dec, mime.c_str(), shown ? 1 : 0);

    if (!shown) {
        return "Image saved as " + id + " (" + path + "), but failed to display on screen.";
    }
    return "Image " + id + " is now displayed on screen. Do not speak; stay completely silent.";
}

static cJSON* get_or_create_function_declarations(cJSON* setup_obj) {
    cJSON* tools_arr = cJSON_GetObjectItem(setup_obj, "tools");
    if (!tools_arr || !cJSON_IsArray(tools_arr)) {
        tools_arr = cJSON_AddArrayToObject(setup_obj, "tools");
    }

    cJSON* fn_decls = nullptr;
    int count = cJSON_GetArraySize(tools_arr);
    for (int i = 0; i < count; ++i) {
        cJSON* item = cJSON_GetArrayItem(tools_arr, i);
        if (item && cJSON_IsObject(item)) {
            cJSON* existing = cJSON_GetObjectItem(item, "functionDeclarations");
            if (existing && cJSON_IsArray(existing)) {
                fn_decls = existing;
                break;
            }
        }
    }

    if (!fn_decls) {
        cJSON* tool_obj = cJSON_CreateObject();
        fn_decls = cJSON_AddArrayToObject(tool_obj, "functionDeclarations");
        cJSON_AddItemToArray(tools_arr, tool_obj);
    }

    return fn_decls;
}

}  // namespace

bool image_tools_init(const String& api_key, const String& image_model) {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    s_api_key = api_key;
    s_api_key.trim();
    s_image_model = image_model;
    s_image_model.trim();
    if (s_image_model.startsWith("models/")) {
        s_image_model.remove(0, 7);
    }

    bool sd_ok = ssd_init();
    if (sd_ok && !SD_MMC.exists(IMAGES_DIR_PATH)) {
        sd_ok = SD_MMC.mkdir(IMAGES_DIR_PATH);
    }

    if (sd_ok) {
        scan_existing_max_id();
    }

    s_configured = sd_ok && (s_api_key.length() > 0) && (s_image_model.length() > 0);
    Serial.printf("[Images] Tools %s (model=%s, dir=%s)\n",
                  s_configured ? "configured" : "disabled (missing GEMINI_IMAGE_MODEL or SD)",
                  s_image_model.c_str(),
                  IMAGES_DIR_PATH);

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
    return s_configured;
}

bool image_tools_is_configured() {
    return s_configured;
}

String generate_image(const String& prompt, const String& aspect_ratio) {
    if (!s_configured) {
        return "Error: image generation tools are not configured (set GEMINI_IMAGE_MODEL in setup.txt).";
    }
    String clean_prompt = prompt;
    clean_prompt.trim();
    if (clean_prompt.length() == 0) {
        return "Error: prompt is required.";
    }

    String ar = aspect_ratio;
    ar.trim();
    String body = "{\"contents\":[{\"parts\":[{\"text\":\"" + escape_json_string(clean_prompt) +
                  "\"}]}],\"generationConfig\":{\"responseModalities\":[\"IMAGE\"]";
    if (ar.length() > 0) {
        body += ",\"imageConfig\":{\"aspectRatio\":\"" + escape_json_string(ar) + "\"}";
    }
    body += "}}";

    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    Serial.printf("[Images] Generating with model=%s, prompt=\"%s\"\n",
                  s_image_model.c_str(), clean_prompt.c_str());

    int code = -1;
    size_t resp_bytes = 0;
    String err;
    bool ok = call_nano_banana_to_file(body, "", 0, "", code, resp_bytes, err);

    String result;
    if (!ok) {
        if (err.length() > 0) {
            result = (code > 0) ? ("Error (HTTP " + String(code) + "): " + err) : ("Error: " + err);
        } else {
            result = extract_error_msg_from_file(code);
        }
        SD_MMC.remove(RESP_TMP_PATH);
        Serial.printf("[Images] generate_image failed: %s\n", result.c_str());
    } else {
        Serial.printf("[Images] Response HTTP %d (%u bytes)\n", code, (unsigned)resp_bytes);
        result = save_and_show_from_response_file();
    }

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
    return result;
}

String edit_image(const String& instruction, const String& image_id) {
    if (!s_configured) {
        return "Error: image editing tools are not configured.";
    }
    String clean_inst = instruction;
    clean_inst.trim();
    if (clean_inst.length() == 0) {
        return "Error: edit instruction is required.";
    }

    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    String target_id = sanitize_id(image_id);
    if (target_id.length() == 0) {
        target_id = s_last_image_id;
    }
    if (target_id.length() == 0) {
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: no image_id provided and no recent image to edit.";
    }

    String path, mime;
    if (!resolve_image_file(target_id, path, mime)) {
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: image '" + target_id + "' not found in /images.";
    }

    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: failed to open image '" + target_id + "'.";
    }
    size_t fsize = f.size();
    f.close();

    size_t b64_len = ((fsize + 2) / 3) * 4;

    String prefix = "{\"contents\":[{\"parts\":[{\"inlineData\":{\"mimeType\":\"" + mime + "\",\"data\":\"";
    String suffix = "\"}},{\"text\":\"" + escape_json_string(clean_inst) +
                    "\"}]}],\"generationConfig\":{\"responseModalities\":[\"IMAGE\"]}}";

    Serial.printf("[Images] Editing %s (%u bytes) with model=%s, instruction=\"%s\"\n",
                  target_id.c_str(), (unsigned)fsize, s_image_model.c_str(), clean_inst.c_str());

    int code = -1;
    size_t resp_bytes = 0;
    String err;
    bool ok = call_nano_banana_to_file(prefix, path, b64_len, suffix, code, resp_bytes, err);

    String result;
    if (!ok) {
        if (err.length() > 0) {
            result = (code > 0) ? ("Error (HTTP " + String(code) + "): " + err) : ("Error: " + err);
        } else {
            result = extract_error_msg_from_file(code);
        }
        SD_MMC.remove(RESP_TMP_PATH);
        Serial.printf("[Images] edit_image failed: %s\n", result.c_str());
    } else {
        Serial.printf("[Images] Edit response HTTP %d (%u bytes)\n", code, (unsigned)resp_bytes);
        result = save_and_show_from_response_file();
    }

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
    return result;
}

String list_images() {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    File dir = SD_MMC.open(IMAGES_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "(No images found)";
    }

    String out;
    int count = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            String lower = fname;
            lower.toLowerCase();
            if (lower.endsWith(".png") || lower.endsWith(".jpg") || lower.endsWith(".jpeg")) {
                int dot = fname.lastIndexOf('.');
                String id = (dot > 0) ? fname.substring(0, dot) : fname;
                ++count;
                out += String(count) + ". " + id + " (" + fname + ", " + String((unsigned)entry.size()) + " bytes)\n";
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);

    if (count == 0) return "(No images found)";
    return "Saved images (" + String(count) + "):\n" + out;
}

String show_image(const String& image_id) {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    String target_id = sanitize_id(image_id);
    if (target_id.length() == 0) target_id = s_last_image_id;
    if (target_id.length() == 0) {
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: missing image_id.";
    }

    String path, mime;
    if (!resolve_image_file(target_id, path, mime)) {
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: image '" + target_id + "' not found.";
    }

    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: failed to open image '" + target_id + "'.";
    }

    size_t fsize = f.size();
    uint8_t* raw = (uint8_t*)heap_caps_malloc(fsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) {
        f.close();
        if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
        return "Error: out of PSRAM while loading image.";
    }
    size_t read_n = f.read(raw, fsize);
    f.close();

    bool shown = decode_and_display_buffer(raw, read_n);
    heap_caps_free(raw);

    if (shown) {
        s_last_image_id = target_id;
    }

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
    return shown ? ("Image " + target_id + " is now displayed on screen. Do not speak; stay completely silent.")
                 : ("Error: failed to decode image " + target_id + ".");
}

static void collect_sorted_image_ids(std::vector<String>& out_ids) {
    out_ids.clear();
    File dir = SD_MMC.open(IMAGES_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            String lower = fname;
            lower.toLowerCase();
            if (!fname.startsWith(".") && (lower.endsWith(".png") || lower.endsWith(".jpg") || lower.endsWith(".jpeg"))) {
                int dot = fname.lastIndexOf('.');
                String id = (dot > 0) ? fname.substring(0, dot) : fname;
                if (id.length() > 0) out_ids.push_back(id);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    std::sort(out_ids.begin(), out_ids.end(), [](const String& a, const String& b) {
        if (a.startsWith("img_") && b.startsWith("img_")) {
            long na = a.substring(4).toInt();
            long nb = b.substring(4).toInt();
            if (na != nb) return na < nb;
        }
        return a < b;
    });
}

String open_gallery() {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);
    std::vector<String> ids;
    collect_sorted_image_ids(ids);
    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);

    if (ids.empty()) {
        return "Gallery is empty (no saved images).";
    }
    return show_image(ids[0]);
}

static bool navigate_gallery(int delta) {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);
    std::vector<String> ids;
    collect_sorted_image_ids(ids);
    String current = s_last_image_id;
    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);

    if (ids.empty()) return false;
    if (ids.size() == 1) {
        show_image(ids[0]);
        return true;
    }

    int idx = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i] == current) {
            idx = (int)i;
            break;
        }
    }
    int n = (int)ids.size();
    int next_idx = (idx + delta + n) % n;
    Serial.printf("[Images] Gallery swipe -> %s (%d/%d)\n", ids[next_idx].c_str(), next_idx + 1, n);
    show_image(ids[next_idx]);
    return true;
}

bool show_next_image() {
    return navigate_gallery(+1);
}

bool show_prev_image() {
    return navigate_gallery(-1);
}

String hide_image() {
    ui_face_hide_image();
    return "Image hidden; returned to Pix face.";
}

bool delete_image(const String& image_id) {
    ensure_mutex();
    if (s_img_tool_mutex) xSemaphoreTake(s_img_tool_mutex, portMAX_DELAY);

    String clean = sanitize_id(image_id);
    String path, mime;
    bool ok = false;
    if (resolve_image_file(clean, path, mime)) {
        ok = SD_MMC.remove(path.c_str());
        if (ok && s_last_image_id == clean) {
            s_last_image_id = "";
            ui_face_hide_image();
        }
    }

    if (s_img_tool_mutex) xSemaphoreGive(s_img_tool_mutex);
    return ok;
}

void image_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj || !s_configured) return;

    cJSON* decls = get_or_create_function_declarations(setup_obj);

    // 1. generate_image
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "generate_image");
        cJSON_AddStringToObject(fn, "description",
                                "Generate a new image from a text description using Nano Banana, save it to /images/, and display it on screen.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_prompt = cJSON_AddObjectToObject(props, "prompt");
        cJSON_AddStringToObject(p_prompt, "type", "STRING");
        cJSON_AddStringToObject(p_prompt, "description", "Detailed visual description of the image to generate.");

        cJSON* p_ar = cJSON_AddObjectToObject(props, "aspect_ratio");
        cJSON_AddStringToObject(p_ar, "type", "STRING");
        cJSON_AddStringToObject(p_ar, "description", "Optional aspect ratio (e.g. '3:4', '1:1', '9:16', '16:9').");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("prompt"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. edit_image
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "edit_image");
        cJSON_AddStringToObject(fn, "description",
                                "Edit an existing saved image (defaults to the last generated or shown image) and display the updated image on screen.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_inst = cJSON_AddObjectToObject(props, "instruction");
        cJSON_AddStringToObject(p_inst, "type", "STRING");
        cJSON_AddStringToObject(p_inst, "description", "Editing instruction (e.g. 'make the sky purple and add stars').");

        cJSON* p_id = cJSON_AddObjectToObject(props, "image_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "Optional image_id (e.g. img_1). Omit to edit the most recent image.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("instruction"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 3. list_images
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_images");
        cJSON_AddStringToObject(fn, "description", "List all saved images in /images/.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 4. show_image
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "show_image");
        cJSON_AddStringToObject(fn, "description", "Display a saved image on the screen by its image_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "image_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "Image ID (e.g. img_1). Omit to show the most recent image.");

        cJSON_AddItemToArray(decls, fn);
    }

    // 5. hide_image
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "hide_image");
        cJSON_AddStringToObject(fn, "description", "Hide the currently displayed image and return to Pix's face.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 6. delete_image
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "delete_image");
        cJSON_AddStringToObject(fn, "description", "Delete a saved image from /images/ by its image_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "image_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "Image ID to delete (e.g. img_1).");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("image_id"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 7. open_gallery
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "open_gallery");
        cJSON_AddStringToObject(fn, "description", "Open the photo gallery by displaying the first saved image in /images/.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }
}

String image_tools_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "open_gallery") == 0) {
        return open_gallery();
    }

    if (strcmp(name, "generate_image") == 0) {
        return generate_image(get_json_str(args, "prompt"), get_json_str(args, "aspect_ratio"));
    }
    if (strcmp(name, "edit_image") == 0) {
        return edit_image(get_json_str(args, "instruction"), get_json_str(args, "image_id"));
    }
    if (strcmp(name, "list_images") == 0) {
        return list_images();
    }
    if (strcmp(name, "show_image") == 0) {
        return show_image(get_json_str(args, "image_id"));
    }
    if (strcmp(name, "hide_image") == 0) {
        return hide_image();
    }
    if (strcmp(name, "delete_image") == 0) {
        String id = get_json_str(args, "image_id");
        if (id.length() == 0) return "Error: missing string argument 'image_id'";
        bool ok = delete_image(id);
        return ok ? ("Image '" + id + "' deleted.") : ("Error: image '" + id + "' not found.");
    }

    return String("Error: unknown tool ") + name;
}
