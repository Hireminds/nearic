#include "device_https.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "ext_ram.h"
#include "sdkconfig.h"

#if !CONFIG_MBEDTLS_HAVE_TIME_DATE || !CONFIG_ESP_HTTP_CLIENT_ENABLE_HTTPS
#error "Nearic service requests require HTTPS with certificate date checks"
#endif

bool nearic_https_valid_path(const char *path)
{
    if (path == NULL || path[0] != '/' || path[1] == '/') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)path; *p != '\0'; ++p) {
        if (*p == '%') {
            if (!isxdigit(p[1]) || !isxdigit(p[2])) {
                return false;
            }
            p += 2;
        } else if (*p > 0x7e || (!isalnum(*p) && strchr("-._~!$&'()*+,;=:@/", *p) == NULL)) {
            return false;
        }
    }
    return true;
}

static bool valid_access_token(const char *token)
{
    if (token == NULL || token[0] == '\0') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)token; *p != '\0'; ++p) {
        if (*p < 0x21 || *p > 0x7e) {
            return false;
        }
    }
    return true;
}

static esp_err_t set_access_token(esp_http_client_handle_t http, const char *token)
{
    static const char prefix[] = "Bearer ";
    const size_t token_size = strlen(token) + 1;
    const size_t size = sizeof(prefix) - 1 + token_size;
    char *authorization = malloc(size);
    if (authorization == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(authorization, prefix, sizeof(prefix) - 1);
    memcpy(authorization + sizeof(prefix) - 1, token, token_size);
    esp_err_t error = esp_http_client_set_header(http, "Authorization", authorization);
    explicit_bzero(authorization, size);
    free(authorization);
    return error;
}

bool nearic_https_valid_origin(const nearic_update_endpoint_t *endpoint)
{
    return endpoint != NULL && endpoint->host != NULL && endpoint->host[0] != '\0' &&
           endpoint->ca_pem != NULL && endpoint->ca_pem[0] != '\0' &&
           endpoint->timeout_ms >= 0;
}

bool nearic_https_valid_endpoint(const nearic_update_endpoint_t *endpoint)
{
    return nearic_https_valid_origin(endpoint) && valid_access_token(endpoint->access_token);
}

esp_err_t nearic_https_request(const nearic_update_endpoint_t *endpoint, const char *path,
                              esp_http_client_method_t method, esp_http_client_handle_t *client)
{
    if (!nearic_https_valid_origin(endpoint) || !nearic_https_valid_path(path) ||
        (endpoint->access_token != NULL && !valid_access_token(endpoint->access_token))) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_http_client_config_t config = {
        .host = endpoint->host,
        .port = endpoint->port,
        .path = path,
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .cert_pem = endpoint->ca_pem,
        .method = method,
        .disable_auto_redirect = true,
        .timeout_ms = endpoint->timeout_ms,
        .buffer_size = 4096,
    };
    *client = esp_http_client_init(&config);
    if (*client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (endpoint->access_token == NULL) {
        return ESP_OK;
    }
    esp_err_t error = set_access_token(*client, endpoint->access_token);
    if (error != ESP_OK) {
        esp_http_client_cleanup(*client);
        *client = NULL;
    }
    return error;
}

enum { RESPONSE_LIMIT = 8192 };

static bool has_null_escape(const char *body)
{
    for (const char *p = body; *p != '\0'; ++p) {
        if (*p == '\\' && p[1] != '\0') {
            if (strncmp(p + 1, "u0000", 5) == 0) {
                return true;
            }
            ++p;
        }
    }
    return false;
}

static esp_err_t read_json(esp_http_client_handle_t http, cJSON **snapshot)
{
    char *body = malloc(RESPONSE_LIMIT + 1);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }

    size_t size = 0;
    int count;
    do {
        count = esp_http_client_read(http, body + size, RESPONSE_LIMIT + 1 - size);
        if (count > 0) {
            size += count;
        }
    } while (count > 0 && size <= RESPONSE_LIMIT);

    esp_err_t error = ESP_ERR_INVALID_RESPONSE;
    if (size > RESPONSE_LIMIT) {
        error = ESP_ERR_INVALID_SIZE;
    } else if (count == -ESP_ERR_HTTP_EAGAIN) {
        error = ESP_ERR_TIMEOUT;
    } else if (count == 0 && esp_http_client_is_complete_data_received(http) &&
               memchr(body, '\0', size) == NULL) {
        body[size] = '\0';
        cJSON *json = has_null_escape(body) ? NULL : cJSON_ParseWithLengthOpts(body, size + 1, NULL, true);
        if (nearic_json_unique_keys(json)) {
            *snapshot = json;
            error = ESP_OK;
        } else {
            cJSON_Delete(json);
        }
    }
    explicit_bzero(body, RESPONSE_LIMIT + 1);
    free(body);
    return error;
}

static struct {
    esp_http_client_handle_t handle;
    char host[128];
    uint16_t port;
    const char *ca_pem;
    char token[128];
} keepalive;

static void reset_keepalive(void)
{
    if (keepalive.handle != NULL) {
        esp_http_client_cleanup(keepalive.handle);
    }
    explicit_bzero(&keepalive, sizeof(keepalive));
}

void nearic_https_close_keepalive(void)
{
    reset_keepalive();
}

static esp_err_t acquire_keepalive(const nearic_update_endpoint_t *endpoint, const char *path,
                                   esp_http_client_method_t method, int timeout_ms,
                                   esp_http_client_handle_t *out, bool *reused)
{
    *out = NULL;
    *reused = false;
    if (!nearic_https_valid_endpoint(endpoint) || !nearic_https_valid_path(path)) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t host_len = strlen(endpoint->host);
    const size_t tok_len = strlen(endpoint->access_token);
    if (host_len >= sizeof(keepalive.host) || tok_len >= sizeof(keepalive.token)) {
        return nearic_https_request(endpoint, path, method, out);
    }
    if (keepalive.handle != NULL &&
        keepalive.port == endpoint->port &&
        keepalive.ca_pem == endpoint->ca_pem &&
        strcmp(keepalive.host, endpoint->host) == 0 &&
        strcmp(keepalive.token, endpoint->access_token) == 0) {
        esp_err_t err = esp_http_client_set_url(keepalive.handle, path);
        if (err == ESP_OK) {
            err = esp_http_client_set_method(keepalive.handle, method);
        }
        if (err == ESP_OK) {
            err = esp_http_client_set_timeout_ms(keepalive.handle, timeout_ms);
        }
        if (err == ESP_OK) {
            *out = keepalive.handle;
            *reused = true;
            return ESP_OK;
        }
        reset_keepalive();
    }

    reset_keepalive();
    const esp_http_client_config_t config = {
        .host = endpoint->host,
        .port = endpoint->port,
        .path = path,
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .cert_pem = endpoint->ca_pem,
        .method = method,
        .disable_auto_redirect = true,
        .timeout_ms = timeout_ms,
        .keep_alive_enable = true,
        .buffer_size = 8192,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = set_access_token(client, endpoint->access_token);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return err;
    }
    keepalive.handle = client;
    keepalive.port = endpoint->port;
    keepalive.ca_pem = endpoint->ca_pem;
    memcpy(keepalive.host, endpoint->host, host_len + 1);
    memcpy(keepalive.token, endpoint->access_token, tok_len + 1);
    *out = client;
    *reused = false;
    return ESP_OK;
}

esp_err_t nearic_https_post_json_with_rollback_reason(const nearic_update_endpoint_t *endpoint,
                                                     const char *path, const char *body, const char *reason,
                                                     int *http_status, cJSON **reply)
{
    *http_status = 0;
    *reply = NULL;
    const bool use_keepalive = endpoint != NULL && endpoint->access_token != NULL;
    const int timeout_ms = (endpoint != NULL && endpoint->timeout_ms > 10000) ? endpoint->timeout_ms : 10000;
    const int length = strlen(body);

    for (int attempt = 0; attempt < 2; ++attempt) {
        *http_status = 0;
        *reply = NULL;
        esp_http_client_handle_t http = NULL;
        bool reused = false;
        esp_err_t error = use_keepalive
            ? acquire_keepalive(endpoint, path, HTTP_METHOD_POST, timeout_ms, &http, &reused)
            : nearic_https_request(endpoint, path, HTTP_METHOD_POST, &http);
        if (error != ESP_OK) {
            return error;
        }
        error = esp_http_client_set_header(http, "Content-Type", "application/json");
        if (error == ESP_OK) {
            if (reason != NULL) {
                // A failed optional header must leave the base rollback report sendable.
                esp_http_client_set_header(http, "Nearic-OTA-Rollback-Reason", reason);
            } else {
                esp_http_client_delete_header(http, "Nearic-OTA-Rollback-Reason");
            }
        }
        if (error == ESP_OK) {
            error = esp_http_client_open(http, length);
        }
        for (int sent = 0; error == ESP_OK && sent < length;) {
            const int count = esp_http_client_write(http, body + sent, length - sent);
            if (count <= 0) {
                error = ESP_ERR_HTTP_WRITE_DATA;
            } else {
                sent += count;
            }
        }
        if (error == ESP_OK) {
            const int64_t declared = esp_http_client_fetch_headers(http);
            if (declared < 0) {
                error = declared == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_FETCH_HEADER;
            } else {
                *http_status = esp_http_client_get_status_code(http);
                if (*http_status != 200 && *http_status != 201) {
                    error = ESP_ERR_INVALID_RESPONSE;
                } else if (declared > RESPONSE_LIMIT) {
                    error = ESP_ERR_INVALID_SIZE;
                } else {
                    error = read_json(http, reply);
                }
            }
        }
        if (!use_keepalive || http != keepalive.handle) {
            esp_http_client_cleanup(http);
            return error;
        }
        if (error == ESP_OK) {
            return ESP_OK;
        }
        reset_keepalive();
        if (!reused || *http_status != 0) {
            return error;
        }
    }
    return ESP_FAIL;
}

esp_err_t nearic_https_post_json(const nearic_update_endpoint_t *endpoint, const char *path,
                                const char *body, int *http_status, cJSON **reply)
{
    return nearic_https_post_json_with_rollback_reason(endpoint, path, body, NULL, http_status, reply);
}

static uint8_t *alloc_binary_buffer(size_t size)
{
    uint8_t *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(size);
    }
    return buf;
}

esp_err_t nearic_https_stream_binary(const nearic_update_endpoint_t *endpoint, const char *path,
                                     size_t max_bytes, nearic_https_chunk_cb_t on_chunk, void *context,
                                     int *http_status)
{
    if (on_chunk == NULL || http_status == NULL || max_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *http_status = 0;
    const int timeout_ms = (endpoint != NULL && endpoint->timeout_ms > 5000) ? endpoint->timeout_ms : 5000;
    static EXT_RAM_BSS_ATTR uint8_t stream_buf[4096];

    for (int attempt = 0; attempt < 2; ++attempt) {
        *http_status = 0;
        esp_http_client_handle_t http = NULL;
        bool reused = false;
        esp_err_t error = acquire_keepalive(endpoint, path, HTTP_METHOD_GET, timeout_ms, &http, &reused);
        if (error != ESP_OK) {
            return error;
        }
        esp_http_client_delete_header(http, "Content-Type");
        esp_http_client_delete_header(http, "Nearic-OTA-Rollback-Reason");

        error = esp_http_client_open(http, 0);
        int64_t declared = -1;
        if (error == ESP_OK) {
            declared = esp_http_client_fetch_headers(http);
            if (declared < 0) {
                error = declared == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_FETCH_HEADER;
            } else {
                *http_status = esp_http_client_get_status_code(http);
                if (*http_status != 200) {
                    error = ESP_ERR_INVALID_RESPONSE;
                } else if ((uint64_t)declared > max_bytes) {
                    error = ESP_ERR_INVALID_SIZE;
                }
            }
        }
        if (error != ESP_OK) {
            const bool owning = http != keepalive.handle;
            if (owning) {
                esp_http_client_cleanup(http);
                return error;
            }
            reset_keepalive();
            if (reused && *http_status == 0) {
                continue;
            }
            return error;
        }

        size_t total = 0;
        while (true) {
            int count = esp_http_client_read(http, (char *)stream_buf, sizeof(stream_buf));
            if (count > 0) {
                if (total + (size_t)count > max_bytes) {
                    error = ESP_ERR_INVALID_SIZE;
                    break;
                }
                total += (size_t)count;
                error = on_chunk(stream_buf, (size_t)count, context);
                if (error != ESP_OK) {
                    break;
                }
            } else if (count == 0) {
                if (!esp_http_client_is_complete_data_received(http)) {
                    error = ESP_ERR_INVALID_RESPONSE;
                }
                break;
            } else {
                error = count == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
                break;
            }
        }
        if (error == ESP_OK && total == 0) {
            error = ESP_ERR_INVALID_RESPONSE;
        }
        if (http != keepalive.handle) {
            esp_http_client_cleanup(http);
        } else if (error != ESP_OK) {
            reset_keepalive();
        }
        return error;
    }
    return ESP_FAIL;
}

esp_err_t nearic_https_get_binary(const nearic_update_endpoint_t *endpoint, const char *path,
                                  size_t max_bytes, uint8_t **out_data, size_t *out_len, int *http_status)
{
    if (out_data == NULL || out_len == NULL || http_status == NULL || max_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_len = 0;
    *http_status = 0;

    esp_http_client_handle_t http = NULL;
    esp_err_t error = nearic_https_request(endpoint, path, HTTP_METHOD_GET, &http);
    if (error != ESP_OK) {
        return error;
    }
    error = esp_http_client_open(http, 0);
    if (error != ESP_OK) {
        esp_http_client_cleanup(http);
        return error;
    }
    const int64_t declared = esp_http_client_fetch_headers(http);
    if (declared < 0) {
        esp_http_client_cleanup(http);
        return declared == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_FETCH_HEADER;
    }
    *http_status = esp_http_client_get_status_code(http);
    if (*http_status != 200) {
        esp_http_client_cleanup(http);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if ((uint64_t)declared > max_bytes) {
        esp_http_client_cleanup(http);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t capacity = declared > 0 ? (size_t)declared + 1 : 32768;
    if (capacity > max_bytes) {
        capacity = max_bytes;
    }
    uint8_t *buffer = alloc_binary_buffer(capacity);
    if (buffer == NULL) {
        esp_http_client_cleanup(http);
        return ESP_ERR_NO_MEM;
    }

    size_t total = 0;
    while (true) {
        if (total == capacity) {
            if (capacity >= max_bytes) {
                char extra;
                int probe = esp_http_client_read(http, &extra, 1);
                if (probe > 0) {
                    error = ESP_ERR_INVALID_SIZE;
                } else if (probe == -ESP_ERR_HTTP_EAGAIN) {
                    error = ESP_ERR_TIMEOUT;
                }
                break;
            }
            size_t next_cap = capacity * 2;
            if (next_cap > max_bytes) {
                next_cap = max_bytes;
            }
            uint8_t *grown = alloc_binary_buffer(next_cap);
            if (grown == NULL) {
                error = ESP_ERR_NO_MEM;
                break;
            }
            memcpy(grown, buffer, total);
            free(buffer);
            buffer = grown;
            capacity = next_cap;
        }
        int count = esp_http_client_read(http, (char *)buffer + total, capacity - total);
        if (count > 0) {
            total += (size_t)count;
        } else if (count == 0) {
            if (!esp_http_client_is_complete_data_received(http)) {
                error = ESP_ERR_INVALID_RESPONSE;
            }
            break;
        } else {
            error = count == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
            break;
        }
    }

    esp_http_client_cleanup(http);
    if (error != ESP_OK || total == 0) {
        free(buffer);
        return error != ESP_OK ? error : ESP_ERR_INVALID_RESPONSE;
    }
    *out_data = buffer;
    *out_len = total;
    return ESP_OK;
}
