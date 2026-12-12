#pragma once

#include <stdint.h>

/* The sole TX worker sees turns in FIFO order. A report carries the producer's
 * attempt count at that position, including packets later evicted or purged. */
typedef struct {
    uint32_t generation;
    uint32_t sent;
    uint32_t errors;
} nearic_voice_tx_stats_t;

static inline void nearic_voice_tx_select(nearic_voice_tx_stats_t *stats, uint32_t generation)
{
    if (generation != stats->generation) {
        *stats = (nearic_voice_tx_stats_t){.generation = generation};
    }
}

static inline void nearic_voice_tx_result(nearic_voice_tx_stats_t *stats, int expected, int written)
{
    if (written == expected) ++stats->sent;
    else ++stats->errors;
}

static inline uint32_t nearic_voice_tx_dropped(nearic_voice_tx_stats_t stats, uint32_t attempts)
{
    return attempts - stats.sent - stats.errors;
}
