#pragma once

#include <stdint.h>

typedef enum {
    PHONE_DISCONNECTED,
    PHONE_WAITING,
    PHONE_SHOW_ADDRESS,
    PHONE_PAGE_ACTIVE,
} nearic_phone_state_t;

static inline nearic_phone_state_t nearic_setup_phone_state(int64_t now, int64_t joined,
                                                          int64_t last_request)
{
    const int64_t wait_us = INT64_C(35000000);
    // The page polls every 900 ms. Allow brief gaps between requests.
    const int64_t activity_us = INT64_C(5000000);
    if (!joined) {
        return PHONE_DISCONNECTED;
    }
    if (last_request >= joined && now - last_request < activity_us) {
        return PHONE_PAGE_ACTIVE;
    }
    return now - joined >= wait_us ? PHONE_SHOW_ADDRESS : PHONE_WAITING;
}
