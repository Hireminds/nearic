#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef void *esp_websocket_client_handle_t;
typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *, esp_event_base_t, int32_t, void *);
enum {
    WEBSOCKET_TRANSPORT_OVER_SSL, WEBSOCKET_EVENT_ANY, WEBSOCKET_EVENT_CONNECTED,
    WEBSOCKET_EVENT_DISCONNECTED, WEBSOCKET_EVENT_CLOSED, WEBSOCKET_EVENT_ERROR, WEBSOCKET_EVENT_DATA, WEBSOCKET_EVENT_FINISH,
};

typedef struct {
    const char *host, *path, *cert_pem, *headers;
    int port, transport, buffer_size, task_stack, task_prio, task_core_id;
    int ping_interval_sec, pingpong_timeout_sec, reconnect_timeout_ms;
    bool task_core_id_set, enable_close_reconnect;
} esp_websocket_client_config_t;

typedef struct {
    esp_websocket_client_handle_t client;
    const char *data_ptr;
    int data_len, payload_offset, payload_len, op_code;
    bool fin;
} esp_websocket_event_data_t;

extern esp_event_handler_t ws_handler;
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client, int32_t id,
                                        esp_event_handler_t fn, void *ctx);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client);
#define esp_websocket_client_set_reconnect_timeout(client, ms) ((void)(ms))
#define esp_websocket_client_is_connected(client) ((client) != NULL)
int esp_websocket_client_send_bin(esp_websocket_client_handle_t client, const char *data, int len, unsigned ticks);
int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char *data, int len, unsigned ticks);
