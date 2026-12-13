#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VOICE_STREAM_PREBUFFER_BYTES 7680U /* Twelve 20 ms frames (240 ms) absorb TTS proxy gaps */
#define VOICE_STREAM_REBUFFER_BYTES 1920U  /* Three 20 ms frames */
#define VOICE_FOLLOWUP_ECHO_HOLDOFF_MS 500U

typedef struct {
    uint64_t squares;
    uint32_t peak;
} nearic_signal_energy_t;

static inline void nearic_signal_add(nearic_signal_energy_t *energy, int32_t sample)
{
    const uint32_t mag = (uint32_t)(sample < 0 ? -sample : sample);
    energy->squares += mag * mag;
    if (mag > energy->peak) energy->peak = mag;
}

static inline uint32_t nearic_signal_rms(nearic_signal_energy_t energy, uint64_t samples)
{
    return samples ? (uint32_t)sqrt((double)energy.squares / samples) : 0;
}

/* BOX-3B ES7210 I2S STD DMA halfwords: MIC3 (ref), MIC1, MIC4 (unused), MIC2.
 * Measure the original slots before replacing a missing reference or packing MR. */
static inline void nearic_prepare_afe_block(int16_t *rx_4ch, const int16_t *sw_ref, int16_t *mr_2ch,
                                            size_t n, bool earcon, bool *mic3_proven,
                                            unsigned *silent_blocks, nearic_signal_energy_t raw[4])
{
    uint32_t sw_peak = 0;
    for (size_t i = 0; i < n; ++i) {
        for (size_t slot = 0; slot < 4; ++slot) {
            nearic_signal_add(&raw[slot], rx_4ch[i * 4U + slot]);
        }
        const int32_t sample = sw_ref[i];
        const uint32_t mag = (uint32_t)(sample < 0 ? -sample : sample);
        if (mag > sw_peak) sw_peak = mag;
    }
    if (sw_peak <= 200 || raw[0].peak > 32) {
        *silent_blocks = 0;
    } else if (*silent_blocks < 5) {
        ++*silent_blocks;
    }
    if (sw_peak > 200 && raw[0].peak > 32) *mic3_proven = true;
    /* Five feed blocks can outlast the entire earcon. Until MIC3 has carried
     * playback once, supply the known local reference on a silent slot at once.
     * A proven MIC3 keeps priority: its loopback may trail the local copy by a
     * block, and a swapped edge block would show AEC the cue onset twice. */
    const bool use_sw = *silent_blocks == 5 ||
                        (earcon && !*mic3_proven && raw[0].peak <= 32 && sw_peak > 0);
    if (use_sw || mr_2ch != NULL) {
        for (size_t i = 0; i < n; ++i) {
            if (use_sw) rx_4ch[i * 4U] = sw_ref[i];
            if (mr_2ch != NULL) {
                mr_2ch[i * 2U] = rx_4ch[i * 4U + 1U];
                mr_2ch[i * 2U + 1U] = rx_4ch[i * 4U];
            }
        }
    }
}

static inline bool nearic_voice_can_resume(bool rebuffering, size_t used, bool eof)
{
    return !rebuffering || used >= VOICE_STREAM_REBUFFER_BYTES || eof;
}

/* A new playback.start can precede the player reset while volume is restored. */
static inline uint32_t nearic_voice_played_ms(uint32_t stream_id, uint32_t tracked_id, uint32_t played_ms)
{
    return stream_id != 0 && stream_id == tracked_id ? played_ms : 0;
}

static inline uint16_t nearic_voice_followup_vad_streak(uint16_t streak, bool speech, uint64_t elapsed_ms)
{
    if (!speech || elapsed_ms < VOICE_FOLLOWUP_ECHO_HOLDOFF_MS) return 0;
    return streak + 1U;
}
