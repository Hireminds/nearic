#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

typedef struct {
    char operation_id[65];
    char binding_id[65];
    uint64_t uptime_ms;
    bool pending;
} nearic_service_status_t;

// Receive a validated snapshot from the same network link as the request.
void nearic_service_status_receive(nearic_service_status_t *status, const cJSON *snapshot,
                                   uint64_t uptime_ms);
cJSON *nearic_service_status_result(const nearic_service_status_t *status, const char *firmware_version);
