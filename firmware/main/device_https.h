#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "json_object.h"

typedef struct {
    const char *host;
    uint16_t port;
    const char *ca_pem;
    const char *access_token;
    int timeout_ms;
} nearic_update_endpoint_t;

bool nearic_https_valid_path(const char *path);
bool nearic_https_valid_origin(const nearic_update_endpoint_t *endpoint);
bool nearic_https_valid_endpoint(const nearic_update_endpoint_t *endpoint);

// Initialize one request to the configured origin after the device has verified UTC.
esp_err_t nearic_https_request(const nearic_update_endpoint_t *endpoint, const char *path,
                              esp_http_client_method_t method, esp_http_client_handle_t *client);

// Release any cached keep-alive TLS session before opening a separate HTTPS transfer.
void nearic_https_close_keepalive(void);

// Read a bounded JSON response from HTTP 200 or 201. The caller owns the returned object.
esp_err_t nearic_https_post_json(const nearic_update_endpoint_t *endpoint, const char *path,
                                const char *body, int *http_status, cJSON **reply);

esp_err_t nearic_https_post_json_with_rollback_reason(const nearic_update_endpoint_t *endpoint,
                                                     const char *path, const char *body, const char *reason,
                                                     int *http_status, cJSON **reply);

// Download a bounded binary payload from HTTP 200 into a heap/PSRAM buffer owned by the caller.
esp_err_t nearic_https_get_binary(const nearic_update_endpoint_t *endpoint, const char *path,
                                  size_t max_bytes, uint8_t **out_data, size_t *out_len, int *http_status);

typedef esp_err_t (*nearic_https_chunk_cb_t)(const uint8_t *data, size_t len, void *context);

// Stream a bounded binary payload from HTTP 200 chunk-by-chunk over a warm keep-alive TLS connection.
esp_err_t nearic_https_stream_binary(const nearic_update_endpoint_t *endpoint, const char *path,
                                     size_t max_bytes, nearic_https_chunk_cb_t on_chunk, void *context,
                                     int *http_status);
