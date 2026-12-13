#include "voice_earcon.h"

#include <math.h>

#define SAMPLES_MS(ms) (16U * (ms))
#define RADIANS(hz) (6.283185307f * (hz) / 16000.0f)

/* Raised-cosine attack, exponential decay and a soft final taper. The extra
 * zero at each boundary also makes the first and last differences zero. */
static float note(size_t i, size_t length, float omega, float peak)
{
    if (i <= 1 || i >= length - 1) return 0;
    const size_t attack = SAMPLES_MS(7);
    const size_t release = SAMPLES_MS(12);
    float envelope = i < attack
        ? 0.5f - 0.5f * cosf(3.14159265f * i / attack)
        : expf(-3.4f * (i - attack) / (length - attack));
    if (i > length - release) {
        envelope *= 0.5f - 0.5f * cosf(3.14159265f * (length - i) / release);
    }
    const float c = cosf(omega * i);
    /* Second harmonic at ~6% after differentiation. */
    return (peak / omega) * envelope * (c + 0.03f * (2.0f * c * c - 1.0f));
}

static int32_t waveform(nearic_earcon_t cue, size_t i)
{
    if (cue == NEARIC_EARCON_REPLY) {
        return (int32_t)note(i, SAMPLES_MS(80), RADIANS(554.37f), 3100);
    }
    float value = note(i, SAMPLES_MS(50), RADIANS(523.25f), 4050);
    if (i >= SAMPLES_MS(37)) {
        value += note(i - SAMPLES_MS(37), SAMPLES_MS(53), RADIANS(659.25f), 3850);
    }
    return (int32_t)value;
}

size_t nearic_earcon_render(nearic_earcon_t cue, size_t offset, int16_t *out, size_t capacity)
{
    const size_t total = cue == NEARIC_EARCON_REPLY ? SAMPLES_MS(80 + 20) : SAMPLES_MS(90);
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
