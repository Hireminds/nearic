#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Canonical WaitingClip entity from specs/003-voice-core/data-model.md */
typedef struct {
    char clip_id[24];
    uint16_t sample_rate_hz; /* Strictly 16000 Hz */
    uint16_t duration_ms;    /* 150..2500 ms */
    bool loopable;
} nearic_waiting_clip_t;

const nearic_waiting_clip_t *nearic_waiting_clip_find(const char *clip_id);

/*
 * Synthesize deterministic 16 kHz s16le mono PCM samples for the given WaitingClip
 * into a newly allocated buffer (owned by caller, suitable for nearic_audio_player_play_pcm).
 * Returns NULL on unknown clip or allocation failure.
 */
uint8_t *nearic_waiting_clip_render_pcm(const char *clip_id, size_t *out_byte_len);
