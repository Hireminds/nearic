#pragma once

#include <stdbool.h>

#include "cJSON.h"

/* Install once at startup, before any cJSON allocation. On BOX every node and string goes
 * to PSRAM first, so large pages do not exhaust internal SRAM needed by TLS and DMA. Memory
 * returned by cJSON_Print* is released with cJSON_free; free() is also safe on ESP-IDF.
 * No-op on the host. */
void nearic_json_use_external_ram(void);

bool nearic_json_unique_keys(const cJSON *object);
const char *nearic_json_ascii_token(const cJSON *item, size_t max_length);
