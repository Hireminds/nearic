#include "voice_preroll.h"

#include <string.h>

void nearic_voice_preroll_init(nearic_voice_preroll_t *ring, uint8_t *external_storage, size_t capacity_frames)
{
    if (ring == NULL) {
        return;
    }
    ring->storage = external_storage;
    ring->capacity_frames = (external_storage != NULL && capacity_frames > 0) ? capacity_frames : 0;
    ring->write_index = 0;
    ring->filled_frames = 0;
    ring->owns_storage = false;
}

void nearic_voice_preroll_reset(nearic_voice_preroll_t *ring)
{
    if (ring == NULL) {
        return;
    }
    ring->write_index = 0;
    ring->filled_frames = 0;
}

bool nearic_voice_preroll_push(nearic_voice_preroll_t *ring, const uint8_t frame[NEARIC_VOICE_FRAME_BYTES])
{
    if (ring == NULL || ring->storage == NULL || ring->capacity_frames == 0 || frame == NULL) {
        return false;
    }
    uint8_t *dst = ring->storage + (ring->write_index * NEARIC_VOICE_FRAME_BYTES);
    memcpy(dst, frame, NEARIC_VOICE_FRAME_BYTES);
    ring->write_index = (ring->write_index + 1U) % ring->capacity_frames;
    if (ring->filled_frames < ring->capacity_frames) {
        ++ring->filled_frames;
    }
    return true;
}

uint16_t nearic_voice_preroll_available_ms(const nearic_voice_preroll_t *ring)
{
    if (ring == NULL) {
        return 0;
    }
    const size_t ms = ring->filled_frames * NEARIC_VOICE_FRAME_MS;
    return ms > UINT16_MAX ? UINT16_MAX : (uint16_t)ms;
}

size_t nearic_voice_preroll_drain(nearic_voice_preroll_t *ring,
                                  uint16_t target_ms,
                                  uint8_t *out_bytes,
                                  size_t out_max_frames,
                                  uint16_t *out_preroll_ms)
{
    if (out_preroll_ms != NULL) {
        *out_preroll_ms = 0;
    }
    if (ring == NULL || ring->storage == NULL || ring->capacity_frames == 0 ||
        out_bytes == NULL || out_max_frames == 0 || ring->filled_frames == 0) {
        return 0;
    }

    size_t want_frames = (size_t)(target_ms / NEARIC_VOICE_FRAME_MS);
    if (want_frames == 0) {
        nearic_voice_preroll_reset(ring);
        return 0;
    }
    if (want_frames > ring->filled_frames) {
        want_frames = ring->filled_frames;
    }
    if (want_frames > out_max_frames) {
        want_frames = out_max_frames;
    }

    /* Take the MOST RECENT want_frames ending at write_index in chronological order. */
    const size_t start = (ring->write_index + ring->capacity_frames - want_frames) % ring->capacity_frames;
    for (size_t i = 0; i < want_frames; ++i) {
        const size_t idx = (start + i) % ring->capacity_frames;
        memcpy(out_bytes + (i * NEARIC_VOICE_FRAME_BYTES),
               ring->storage + (idx * NEARIC_VOICE_FRAME_BYTES),
               NEARIC_VOICE_FRAME_BYTES);
    }

    nearic_voice_preroll_reset(ring);
    if (out_preroll_ms != NULL) {
        *out_preroll_ms = (uint16_t)(want_frames * NEARIC_VOICE_FRAME_MS);
    }
    return want_frames;
}
