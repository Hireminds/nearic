#include "voice_earcon.h"

#include <math.h>

#define SAMPLES_MS(ms) (16U * (ms))
#define RADIANS(hz) (6.283185307f * (hz) / 16000.0f)

/* Raised-cosine attack, exponential decay and a soft final taper. The extra
 * zero at each boundary also makes the first and last differences zero. */
static float note(nearic_earcon_t cue, size_t i, size_t length, float omega, float peak)
{
    if (i <= 1 || i >= length - 1) return 0;
    const size_t attack = SAMPLES_MS(7);
    const size_t release = cue == NEARIC_EARCON_REPLY ? SAMPLES_MS(12) : SAMPLES_MS(14);
    const float decay = cue == NEARIC_EARCON_REPLY ? 3.4f : 3.5f;
    const float harmonic = cue == NEARIC_EARCON_REPLY ? 0.03f : 0.045f;
    float envelope = i < attack
        ? 0.5f - 0.5f * cosf(3.14159265f * i / attack)
        : expf(-decay * (i - attack) / (length - attack));
    if (i > length - release) {
        envelope *= 0.5f - 0.5f * cosf(3.14159265f * (length - i) / release);
    }
    const float c = cosf(omega * i);
    /* Differentiation roughly doubles the relative second harmonic. */
    return (peak / omega) * envelope * (c + harmonic * (2.0f * c * c - 1.0f));
}

static int32_t waveform(nearic_earcon_t cue, size_t i)
{
    if (cue == NEARIC_EARCON_REPLY) {
        return (int32_t)note(cue, i, SAMPLES_MS(80), RADIANS(554.37f), 3100);
    }
    const float g4 = RADIANS(392.00f), c5 = RADIANS(523.25f);
    float value;
    if (cue == NEARIC_EARCON_LISTEN) {
        value = note(cue, i, SAMPLES_MS(56), g4, 10800);
        if (i >= SAMPLES_MS(38)) {
            value += note(cue, i - SAMPLES_MS(38), SAMPLES_MS(67), c5, 11500);
        }
    } else {
        value = note(cue, i, SAMPLES_MS(52), c5, 9200);
        if (i >= SAMPLES_MS(36)) {
            value += note(cue, i - SAMPLES_MS(36), SAMPLES_MS(64), g4, 8700);
        }
    }
    return (int32_t)value;
}

size_t nearic_earcon_render(nearic_earcon_t cue, size_t offset, int16_t *out, size_t capacity)
{
    const size_t total = cue == NEARIC_EARCON_LISTEN ? SAMPLES_MS(105) : SAMPLES_MS(100);
    if (offset >= total) return 0;
    const size_t count = capacity < total - offset ? capacity : total - offset;
    /* Difference the quantized waveform. The sum telescopes to exactly zero
     * even across chunk boundaries, without a whole-clip buffer or DC correction. */
    int32_t previous = waveform(cue, offset);
    for (size_t i = 0; i < count; ++i) {
        const int32_t next = waveform(cue, offset + i + 1);
        out[i] = (int16_t)(previous - next);
        previous = next;
    }
    return count;
}
