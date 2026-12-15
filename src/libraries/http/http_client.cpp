#include "http_client.h"

#include <SD_MMC.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cstring>

namespace {

static const char* CA_CERT_PATH = "/setup/cacert.pem";
static const size_t MAX_CA_CERT_BYTES = 512 * 1024;

static SemaphoreHandle_t s_ca_mutex = nullptr;
static bool s_ca_checked = false;
static char* s_ca_bundle = nullptr;

static void ensure_ca_loaded() {
    if (s_ca_checked) return;
    if (!s_ca_mutex) {
        s_ca_mutex = xSemaphoreCreateMutex();
    }
    if (s_ca_mutex) xSemaphoreTake(s_ca_mutex, portMAX_DELAY);

    if (!s_ca_checked) {
        s_ca_checked = true;
        if (SD_MMC.exists(CA_CERT_PATH)) {
            File f = SD_MMC.open(CA_CERT_PATH, FILE_READ);
            if (f && !f.isDirectory()) {
                size_t sz = f.size();
                if (sz > 0 && sz <= MAX_CA_CERT_BYTES) {
                    char* buf = static_cast<char*>(heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    if (buf) {
                        size_t rn = f.read(reinterpret_cast<uint8_t*>(buf), sz);
                        if (rn == sz) {
                            buf[sz] = '\0';
                            s_ca_bundle = buf;
                            Serial.printf("[HTTP] Loaded CA bundle %s (%u bytes)\n", CA_CERT_PATH, (unsigned)sz);
                        } else {
                            heap_caps_free(buf);
                        }
                    }
                }
                f.close();
            } else if (f) {
                f.close();
            }
        }
    }

    if (s_ca_mutex) xSemaphoreGive(s_ca_mutex);
}

static bool send_request_headers(WiFiClientSecure& client, const HttpRequestOptions& opts, size_t content_len, bool include_content_len) {
    String hdr;
    hdr.reserve(256 + opts.path.length() + opts.auth_bearer.length() + opts.extra_headers.length());
    hdr += opts.method ? opts.method : "GET";
    hdr += " ";
    hdr += opts.path;
    hdr += " HTTP/1.1\r\n";
    hdr += "Host: ";
    hdr += opts.host;
    hdr += "\r\n";
    hdr += "User-Agent: ESP32-Pix/1.0\r\n";
    hdr += "Connection: close\r\n";
    if (opts.auth_bearer.length() > 0) {
        hdr += "Authorization: Bearer ";
        hdr += opts.auth_bearer;
        hdr += "\r\n";
    }
    if (opts.content_type.length() > 0) {
        hdr += "Content-Type: ";
        hdr += opts.content_type;
        hdr += "\r\n";
    }
    if (opts.extra_headers.length() > 0) {
        hdr += opts.extra_headers;
        if (!opts.extra_headers.endsWith("\r\n")) {
            hdr += "\r\n";
        }
    }
    if (include_content_len) {
        hdr += "Content-Length: ";
        hdr += String(content_len);
        hdr += "\r\n";
    }
    hdr += "\r\n";
    return http_write_all(client, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.length());
}

static bool parse_response_headers(WiFiClientSecure& client,
                                   uint32_t read_timeout_ms,
                                   int& out_code,
                                   bool& out_chunked,
                                   int& out_content_len,
                                   String& out_err) {
    String status_line;
    if (!http_read_line(client, status_line, read_timeout_ms)) {
        out_err = "Empty or timed-out HTTP status response.";
        return false;
    }

    int sp1 = status_line.indexOf(' ');
    if (sp1 > 0) {
        out_code = status_line.substring(sp1 + 1).toInt();
    }

    out_chunked = false;
    out_content_len = -1;
    String line;
    uint32_t hdr_timeout = (read_timeout_ms < 15000) ? read_timeout_ms : 15000;
    while (http_read_line(client, line, hdr_timeout)) {
        if (line.length() == 0) break;
        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) {
            out_chunked = true;
        } else if (lower.startsWith("content-length:")) {
            out_content_len = line.substring(15).toInt();
        }
    }
    return true;
}

static bool read_exact_to_string(WiFiClientSecure& client, size_t nbytes, String& out, size_t max_bytes, uint32_t timeout_ms) {
    size_t got = 0;
    uint32_t start = millis();
    uint8_t buf[512];
    while (got < nbytes && (millis() - start < timeout_ms)) {
        int avail = client.available();
        if (avail > 0) {
            size_t want = nbytes - got;
            if (want > sizeof(buf)) want = sizeof(buf);
            int r = client.read(buf, want);
            if (r > 0) {
                for (int i = 0; i < r; ++i) {
                    if (out.length() < max_bytes) {
                        out += static_cast<char>(buf[i]);
                    }
                }
                got += static_cast<size_t>(r);
                start = millis();
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return (got == nbytes);
}

static bool read_exact_to_file(WiFiClientSecure& client,
                               size_t nbytes,
                               File& out_f,
                               uint8_t* tmp_buf,
                               size_t tmp_buf_sz,
                               size_t& total_written,
                               uint32_t timeout_ms) {
    size_t got = 0;
    uint32_t start = millis();
    while (got < nbytes && (millis() - start < timeout_ms)) {
        int avail = client.available();
        if (avail > 0) {
            size_t want = nbytes - got;
            if (want > tmp_buf_sz) want = tmp_buf_sz;
            int r = client.read(tmp_buf, want);
            if (r > 0) {
                if (out_f.write(tmp_buf, static_cast<size_t>(r)) != static_cast<size_t>(r)) {
                    return false;
                }
                got += static_cast<size_t>(r);
                total_written += static_cast<size_t>(r);
                start = millis();
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    return (got == nbytes);
}

}  // namespace

void http_configure_tls(WiFiClientSecure& client) {
    ensure_ca_loaded();
    if (s_ca_bundle != nullptr) {
        client.setCACert(s_ca_bundle);
    } else {
        client.setInsecure();
    }
}

String http_url_encode(const String& in) {
    static const char* hex = "0123456789ABCDEF";
    String out;
    out.reserve(in.length() * 3);
    for (size_t i = 0; i < in.length(); ++i) {
        uint8_t c = static_cast<uint8_t>(in.charAt(i));
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[(c >> 4) & 0x0F];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

bool http_write_all(WiFiClientSecure& client, const uint8_t* data, size_t len) {
    if (!data || len == 0) return true;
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

bool http_read_line(WiFiClientSecure& client, String& line, uint32_t timeout_ms) {
    line = "";
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (client.available() > 0) {
            int c = client.read();
            if (c < 0) continue;
            if (c == '\n') {
                if (line.endsWith("\r")) {
                    line.remove(line.length() - 1);
                }
                return true;
            }
            if (line.length() < 2048) {
                line += static_cast<char>(c);
            }
            start = millis();
        } else {
            if (!client.connected()) return (line.length() > 0);
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return (line.length() > 0);
}

bool http_request(const HttpRequestOptions& opts,
                  const String& body,
                  int& out_code,
                  String& out_resp,
                  size_t max_resp_bytes) {
    out_code = -1;
    out_resp = "";

    if (!opts.host || opts.host[0] == '\0') {
        out_resp = "Missing HTTP host";
        return false;
    }
    if (WiFi.status() != WL_CONNECTED) {
        out_resp = "WiFi not connected";
        return false;
    }

    WiFiClientSecure client;
    http_configure_tls(client);
    uint32_t timeout_sec = (opts.read_timeout_ms + 999) / 1000;
    if (timeout_sec < 5) timeout_sec = 5;
    client.setTimeout(timeout_sec);

    if (!client.connect(opts.host, opts.port, opts.connect_timeout_ms)) {
        char err_buf[128] = {0};
        int err = client.lastError(err_buf, sizeof(err_buf));
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        Serial.printf("[%s] TLS connect to %s failed (err=%d: %s, free_internal=%u)\n",
                      opts.log_tag ? opts.log_tag : "HTTP",
                      opts.host,
                      err,
                      err_buf,
                      (unsigned)free_int);
        out_resp = String("TLS connect failed: ") + (err_buf[0] ? err_buf : String(err));
        return false;
    }

    const char* method = opts.method ? opts.method : "GET";
    bool send_cl = (body.length() > 0) || (strcmp(method, "POST") == 0) || (strcmp(method, "PATCH") == 0) || (strcmp(method, "PUT") == 0);
    bool sent_ok = send_request_headers(client, opts, body.length(), send_cl);
    if (sent_ok && body.length() > 0) {
        sent_ok = http_write_all(client, reinterpret_cast<const uint8_t*>(body.c_str()), body.length());
    }
    if (!sent_ok) {
        client.stop();
        out_resp = "Failed to send HTTP request";
        return false;
    }
    client.flush();

    bool chunked = false;
    int content_length = -1;
    String hdr_err;
    if (!parse_response_headers(client, opts.read_timeout_ms, out_code, chunked, content_length, hdr_err)) {
        client.stop();
        out_resp = hdr_err;
        return false;
    }

    if (chunked) {
        String size_line;
        while (http_read_line(client, size_line, opts.read_timeout_ms)) {
            int semi = size_line.indexOf(';');
            if (semi >= 0) size_line = size_line.substring(0, semi);
            size_line.trim();
            if (size_line.length() == 0) continue;
            long chunk_sz = strtol(size_line.c_str(), nullptr, 16);
            if (chunk_sz <= 0) break;
            read_exact_to_string(client, static_cast<size_t>(chunk_sz), out_resp, max_resp_bytes, opts.read_timeout_ms);
            String crlf;
            http_read_line(client, crlf, 5000);
        }
    } else if (content_length > 0) {
        read_exact_to_string(client, static_cast<size_t>(content_length), out_resp, max_resp_bytes, opts.read_timeout_ms);
    } else if (content_length < 0) {
        uint8_t buf[512];
        uint32_t start = millis();
        while ((client.connected() || client.available() > 0) && (millis() - start < opts.read_timeout_ms)) {
            int avail = client.available();
            if (avail > 0) {
                size_t want = (avail > static_cast<int>(sizeof(buf))) ? sizeof(buf) : static_cast<size_t>(avail);
                int r = client.read(buf, want);
                if (r > 0) {
                    for (int i = 0; i < r; ++i) {
                        if (out_resp.length() < max_resp_bytes) {
                            out_resp += static_cast<char>(buf[i]);
                        }
                    }
                    start = millis();
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
    }

    client.stop();
    return (out_code >= 200 && out_code < 300);
}

bool http_request_to_file(const HttpRequestOptions& opts,
                          size_t content_length,
                          HttpBodyStreamFn body_stream_fn,
                          void* body_ctx,
                          const char* out_file_path,
                          int& out_code,
                          size_t& out_bytes_written,
                          String& out_err) {
    out_code = -1;
    out_bytes_written = 0;
    out_err = "";

    if (!opts.host || opts.host[0] == '\0' || !out_file_path || out_file_path[0] == '\0') {
        out_err = "Invalid HTTP streaming parameters.";
        return false;
    }
    if (WiFi.status() != WL_CONNECTED) {
        out_err = "WiFi not connected.";
        return false;
    }

    WiFiClientSecure client;
    http_configure_tls(client);
    uint32_t timeout_sec = (opts.read_timeout_ms + 999) / 1000;
    if (timeout_sec < 10) timeout_sec = 10;
    client.setTimeout(timeout_sec);

    if (!client.connect(opts.host, opts.port, opts.connect_timeout_ms)) {
        char err_buf[128] = {0};
        int err = client.lastError(err_buf, sizeof(err_buf));
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        Serial.printf("[%s] TLS connect to %s failed (err=%d: %s, free_internal=%u)\n",
                      opts.log_tag ? opts.log_tag : "HTTP",
                      opts.host,
                      err,
                      err_buf,
                      (unsigned)free_int);
        out_err = String("TLS connect failed: ") + (err_buf[0] ? err_buf : String(err));
        return false;
    }

    const char* method = opts.method ? opts.method : "POST";
    bool send_cl = (content_length > 0) || (strcmp(method, "POST") == 0) || (strcmp(method, "PATCH") == 0) || (strcmp(method, "PUT") == 0);
    bool sent_ok = send_request_headers(client, opts, content_length, send_cl);
    if (sent_ok && body_stream_fn != nullptr) {
        sent_ok = body_stream_fn(client, body_ctx);
    }
    if (!sent_ok) {
        client.stop();
        out_err = "Failed to send HTTP request body.";
        return false;
    }
    client.flush();

    bool chunked = false;
    int resp_content_len = -1;
    if (!parse_response_headers(client, opts.read_timeout_ms, out_code, chunked, resp_content_len, out_err)) {
        client.stop();
        return false;
    }

    if (SD_MMC.exists(out_file_path)) {
        SD_MMC.remove(out_file_path);
    }
    File out_f = SD_MMC.open(out_file_path, FILE_WRITE);
    if (!out_f) {
        client.stop();
        out_err = "Failed to open temporary SD file for HTTP response.";
        return false;
    }

    static const size_t STREAM_BUF_SZ = 4096;
    uint8_t* tmp_buf = static_cast<uint8_t*>(heap_caps_malloc(STREAM_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!tmp_buf) {
        out_f.close();
        client.stop();
        out_err = "Out of PSRAM for HTTP streaming buffer.";
        return false;
    }

    bool body_ok = true;
    uint32_t body_timeout = (opts.read_timeout_ms > 30000) ? opts.read_timeout_ms : 30000;

    if (chunked) {
        String size_line;
        while (http_read_line(client, size_line, body_timeout)) {
            int semi = size_line.indexOf(';');
            if (semi >= 0) size_line = size_line.substring(0, semi);
            size_line.trim();
            if (size_line.length() == 0) continue;
            long chunk_sz = strtol(size_line.c_str(), nullptr, 16);
            if (chunk_sz <= 0) break;
            if (!read_exact_to_file(client, static_cast<size_t>(chunk_sz), out_f, tmp_buf, STREAM_BUF_SZ, out_bytes_written, body_timeout)) {
                body_ok = false;
                out_err = "Disconnected or SD write failed while reading chunked response.";
                break;
            }
            String crlf;
            http_read_line(client, crlf, 5000);
        }
    } else if (resp_content_len > 0) {
        if (!read_exact_to_file(client, static_cast<size_t>(resp_content_len), out_f, tmp_buf, STREAM_BUF_SZ, out_bytes_written, body_timeout)) {
            body_ok = false;
            out_err = "Incomplete HTTP response body.";
        }
    } else {
        uint32_t start = millis();
        while ((client.connected() || client.available() > 0) && (millis() - start < body_timeout)) {
            int avail = client.available();
            if (avail > 0) {
                size_t want = (avail > static_cast<int>(STREAM_BUF_SZ)) ? STREAM_BUF_SZ : static_cast<size_t>(avail);
                int r = client.read(tmp_buf, want);
                if (r > 0) {
                    if (out_f.write(tmp_buf, static_cast<size_t>(r)) != static_cast<size_t>(r)) {
                        body_ok = false;
                        out_err = "SD write failed while saving HTTP response.";
                        break;
                    }
                    out_bytes_written += static_cast<size_t>(r);
                    start = millis();
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
    }

    heap_caps_free(tmp_buf);
    out_f.flush();
    out_f.close();
    client.stop();
    return body_ok && (out_code >= 200 && out_code < 300);
}
