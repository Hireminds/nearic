#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

typedef enum {
    NEARIC_REGISTRATION_WAITING,
    NEARIC_REGISTRATION_CODE_READY,
    NEARIC_REGISTRATION_CODE_EXPIRED,
    NEARIC_REGISTRATION_REGISTERED,
    NEARIC_REGISTRATION_BOUND,
} nearic_registration_phase_t;

typedef struct {
    nearic_registration_phase_t phase;
    char code[17];
    char revision[65];
    uint32_t remaining_seconds;
} nearic_registration_t;

// Validate a snapshot before replacing the screen state. An invalid response
// leaves the output cleared and does not expose a code or binding.
bool nearic_registration_parse(const cJSON *snapshot, nearic_registration_t *registration);
void nearic_registration_elapse(nearic_registration_t *registration, uint32_t seconds);
