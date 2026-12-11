#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEARIC_VOICE_SAMPLE_RATE_HZ 16000U
#define NEARIC_VOICE_FRAME_MS 20U
#define NEARIC_VOICE_FRAME_SAMPLES 320U
#define NEARIC_VOICE_FRAME_BYTES 640U

/* 1000 ms circular ring (50 x 20 ms frames = 32,000 bytes in PSRAM). */
#define NEARIC_VOICE_PREROLL_CAPACITY_FRAMES 50U
#define NEARIC_VOICE_PREROLL_MIN_FRAMES 25U /* 500 ms mandatory pre-roll */
#define NEARIC_VOICE_PREROLL_STORAGE_BYTES \
    (NEARIC_VOICE_PREROLL_CAPACITY_FRAMES * NEARIC_VOICE_FRAME_BYTES)

typedef struct {
    uint8_t *storage;
    size_t capacity_frames;
    size_t write_index;
    size_t filled_frames;
    bool owns_storage;
} nearic_voice_preroll_t;

void nearic_voice_preroll_init(nearic_voice_preroll_t *ring, uint8_t *external_storage, size_t capacity_frames);
void nearic_voice_preroll_reset(nearic_voice_preroll_t *ring);

/* Push one 20 ms (640-byte) 16 kHz s16le mono frame into the circular buffer. */
bool nearic_voice_preroll_push(nearic_voice_preroll_t *ring, const uint8_t frame[NEARIC_VOICE_FRAME_BYTES]);

/* Number of buffered milliseconds currently available (0..1000 ms). */
uint16_t nearic_voice_preroll_available_ms(const nearic_voice_preroll_t *ring);

/*
 * Extract up to target_ms (clamped to available frames and out_max_frames)
 * in chronological (oldest-to-newest) order and clear the ring so the same
 * pre-roll audio is never transmitted twice.
 * Returns number of 20 ms frames written and sets *out_preroll_ms.
 */
size_t nearic_voice_preroll_drain(nearic_voice_preroll_t *ring,
                                  uint16_t target_ms,
                                  uint8_t *out_bytes,
                                  size_t out_max_frames,
                                  uint16_t *out_preroll_ms);
