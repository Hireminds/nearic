#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define NEARIC_STARTUP_WINDOW_US INT64_C(60000000)

typedef struct {
    atomic_bool claimed;
    int64_t deadline;
} nearic_startup_check_t;

static inline void nearic_startup_begin(nearic_startup_check_t *check, int64_t now)
{
    atomic_init(&check->claimed, false);
    check->deadline = now + NEARIC_STARTUP_WINDOW_US;
}

static inline bool nearic_startup_expired(const nearic_startup_check_t *check, int64_t now)
{
    return now >= check->deadline;
}

// Confirmation and expiry compete once. Once the local checks have passed and
// confirmation owns the decision, the timer cannot restart during the OTA write.
static inline bool nearic_startup_claim(nearic_startup_check_t *check)
{
    return !atomic_exchange(&check->claimed, true);
}
