#pragma once

#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <cstddef>
#include <cstdint>

/**
 * @brief Configure TLS on a WiFiClientSecure instance.
 *        Uses /setup/cacert.pem from SD card (cached in PSRAM) if present;
 *        otherwise falls back to client.setInsecure().
 */
void http_configure_tls(WiFiClientSecure& client);

/**
 * @brief Percent-encode a string for URL query parameters or form bodies.
 */
String http_url_encode(const String& in);

/**
 * @brief Write all bytes to a WiFiClientSecure stream in safe 2KB chunks.
 */
bool http_write_all(WiFiClientSecure& client, const uint8_t* data, size_t len);

/**
 * @brief Read a CRLF- or LF-terminated line from a WiFiClientSecure stream.
 */
bool http_read_line(WiFiClientSecure& client, String& line, uint32_t timeout_ms = 12000);

struct HttpRequestOptions {
    const char* method = "GET";
    const char* host = nullptr;
    uint16_t port = 443;
    String path;
    String auth_bearer;
    String content_type;
    String extra_headers;
    uint32_t connect_timeout_ms = 10000;
    uint32_t read_timeout_ms = 12000;
    const char* log_tag = "HTTP";
};

/**
 * @brief Callback invoked to stream a request body directly to WiFiClientSecure.
 */
typedef bool (*HttpBodyStreamFn)(WiFiClientSecure& client, void* user_ctx);

/**
 * @brief Perform an HTTPS/1.1 request with an in-memory request and response body.
 *        Supports Content-Length, Transfer-Encoding: chunked, and close-delimited bodies.
 *
 * @return true if HTTP status is 2xx and transfer succeeded.
 */
bool http_request(const HttpRequestOptions& opts,
                  const String& body,
                  int& out_code,
                  String& out_resp,
                  size_t max_resp_bytes = 65536);

/**
 * @brief Perform an HTTPS/1.1 request with an optional streaming request body callback
 *        and stream the response body directly to an SD card file (4KB PSRAM buffer).
 *
 * @return true if HTTP status is 2xx and transfer/SD write succeeded.
 */
bool http_request_to_file(const HttpRequestOptions& opts,
                          size_t content_length,
                          HttpBodyStreamFn body_stream_fn,
                          void* body_ctx,
                          const char* out_file_path,
                          int& out_code,
                          size_t& out_bytes_written,
                          String& out_err);
