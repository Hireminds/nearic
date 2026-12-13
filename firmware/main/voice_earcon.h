#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    NEARIC_EARCON_LISTEN,
    NEARIC_EARCON_REPLY,
    NEARIC_EARCON_LISTEN_END,
} nearic_earcon_t;

/* 16 kHz signed mono. The reply includes the quiet gap before speech. */
size_t nearic_earcon_render(nearic_earcon_t cue, size_t offset, int16_t *out, size_t capacity);
