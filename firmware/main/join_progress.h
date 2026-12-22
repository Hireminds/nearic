#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    NEARIC_JOIN_IDLE,
    NEARIC_JOIN_WORKER,
    NEARIC_JOIN_CLOCK_INIT,
    NEARIC_JOIN_CLOCK_DNS,
    NEARIC_JOIN_CLOCK_SOCKET,
    NEARIC_JOIN_CLOCK_SEND,
    NEARIC_JOIN_CLOCK_REPLY,
    NEARIC_JOIN_CLOCK_LATE,
    NEARIC_JOIN_CLOCK_VERIFY,
    NEARIC_JOIN_CLOCK_ACCURACY,
    NEARIC_JOIN_CLOCK_INSTALL,
    NEARIC_JOIN_IDENTITY,
    NEARIC_JOIN_CHALLENGE,
    NEARIC_JOIN_PROOF,
    NEARIC_JOIN_ACCESS,
    NEARIC_JOIN_CODE,
    NEARIC_JOIN_UPDATE,
    NEARIC_JOIN_PENDING,
    NEARIC_JOIN_READY,
    NEARIC_JOIN_DENIED,
} nearic_join_step_t;

typedef struct {
    nearic_join_step_t step;
    bool failed;
} nearic_join_status_t;

typedef struct {
    void (*update)(void *context, nearic_join_step_t step);
    void *context;
} nearic_join_observer_t;

static inline void nearic_join_step(const nearic_join_observer_t *observer, nearic_join_step_t step)
{
    if (observer != NULL) {
        observer->update(observer->context, step);
    }
}
