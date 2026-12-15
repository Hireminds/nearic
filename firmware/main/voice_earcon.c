#include "voice_earcon.h"

#include <math.h>

#define SAMPLES_MS(ms) (16U * (ms))
#define RADIANS(hz) (6.283185307f * (hz) / 16000.0f)

/* Raised-cosine attack, exponential decay, harmonic bell overtones and a soft final taper.
 * Zero endpoints ensure the telescoping first-difference sums to exact zero DC across chunks. */
static float note(size_t i,
                  size_t length,
                  float omega,
                  float peak,
                  size_t attack,
                  size_t release,
                  float decay,
                  float h2,
                  float h3)
{
    if (i <= 1 || i >= length - 1) return 0.0f;
    float envelope = i < attack
        ? 0.5f - 0.5f * cosf(3.14159265f * (float)i / (float)attack)
        : expf(-decay * (float)(i - attack) / (float)(length - attack));
    if (i > length - release) {
        envelope *= 0.5f - 0.5f * cosf(3.14159265f * (float)(length - i) / (float)release);
    }
    const float c1 = cosf(omega * (float)i);
    const float c2 = cosf(2.0f * omega * (float)i);
    const float c3 = cosf(3.0f * omega * (float)i);
    return (peak / omega) * envelope * (c1 + 0.5f * h2 * c2 + (h3 / 3.0f) * c3);
}

static int32_t waveform(nearic_earcon_t cue, size_t i)
{
    if (cue == NEARIC_EARCON_REPLY) {
        return (int32_t)note(i, SAMPLES_MS(80), RADIANS(554.37f), 3100.0f,
                             SAMPLES_MS(7), SAMPLES_MS(12), 3.4f, 0.06f, 0.0f);
    }
    if (cue == NEARIC_EARCON_LISTEN) {
        /* Bright ascending fifth G5 -> D6 (783.99 -> 1174.66 Hz, 235 ms) in the speaker's resonant band. */
        const float g5 = RADIANS(783.99f), d6 = RADIANS(1174.66f);
        float value = note(i, SAMPLES_MS(105), g5, 17500.0f,
                           SAMPLES_MS(5), SAMPLES_MS(16), 2.4f, 0.24f, 0.08f);
        if (i >= SAMPLES_MS(78)) {
            value += note(i - SAMPLES_MS(78), SAMPLES_MS(157), d6, 19500.0f,
                          SAMPLES_MS(5), SAMPLES_MS(18), 2.2f, 0.20f, 0.06f);
        }
        return (int32_t)value;
    }
    /* Bright descending fifth C6 -> F5 (1046.50 -> 698.46 Hz, 225 ms) confirming microphone close. */
    const float c6 = RADIANS(1046.50f), f5 = RADIANS(698.46f);
    float value = note(i, SAMPLES_MS(100), c6, 16500.0f,
                       SAMPLES_MS(5), SAMPLES_MS(16), 2.5f, 0.20f, 0.05f);
    if (i >= SAMPLES_MS(76)) {
        value += note(i - SAMPLES_MS(76), SAMPLES_MS(149), f5, 15500.0f,
                      SAMPLES_MS(6), SAMPLES_MS(18), 2.4f, 0.24f, 0.06f);
    }
    return (int32_t)value;
}

size_t nearic_earcon_render(nearic_earcon_t cue, size_t offset, int16_t *out, size_t capacity)
{
    const size_t total = cue == NEARIC_EARCON_LISTEN
        ? SAMPLES_MS(235)
        : (cue == NEARIC_EARCON_LISTEN_END ? SAMPLES_MS(225) : SAMPLES_MS(100));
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
