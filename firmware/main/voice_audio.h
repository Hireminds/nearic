#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VOICE_STREAM_PREBUFFER_BYTES 9600U /* Fifteen 20 ms frames (300 ms) absorb TTS proxy/Wi-Fi jitter */
#define VOICE_STREAM_REBUFFER_BYTES 12800U /* Twenty 20 ms frames (400 ms) prevent underrun stutter loops */
#define VOICE_FOLLOWUP_ECHO_HOLDOFF_MS 500U

typedef struct {
    uint64_t squares;
    uint32_t peak;
} nearic_signal_energy_t;

typedef struct {
    bool initialized;
    bool last_hw_muted;
    unsigned settle_blocks;
    unsigned zero_blocks;
    unsigned retry_blocks;
} nearic_mic_recovery_t;

/* Called once per DMA block, using peaks measured before AEC reference substitution.
 * Any GPIO1 Mute edge schedules a two-block (~64 ms) ADC rail settle regardless of
 * pin polarity; sustained four-channel zero frames (~800 ms) provide self-healing. */
static inline bool nearic_mic_recovery_step(nearic_mic_recovery_t *state, bool hw_muted,
                                            const nearic_signal_energy_t raw[4])
{
    if (!state->initialized) {
        state->initialized = true;
        state->last_hw_muted = hw_muted;
    } else if (hw_muted != state->last_hw_muted) {
        state->last_hw_muted = hw_muted;
        state->settle_blocks = 2;
        state->zero_blocks = 0;
        state->retry_blocks = 0;
        return false;
    }
    if (state->settle_blocks) {
        return --state->settle_blocks == 0;
    }

    const bool all_zero = raw[0].peak == 0 && raw[1].peak == 0 && raw[2].peak == 0 && raw[3].peak == 0;
    if (!all_zero) {
        state->zero_blocks = state->retry_blocks = 0;
        return false;
    }
    /* At 512 samples per block: 800 ms initially, then ~1, 2, 4 and 10 s. */
    const unsigned threshold = state->retry_blocks ? state->retry_blocks : 25;
    if (++state->zero_blocks < threshold) return false;
    state->zero_blocks = 0;
    if (!state->retry_blocks) state->retry_blocks = 32;
    else if (state->retry_blocks < 128) state->retry_blocks *= 2;
    else state->retry_blocks = 312;
    return true;
}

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
    /* Single-capsule dead/occluded failover without comb-filter averaging: if primary
     * omnidirectional MIC1 (slot 1) is silent while MIC2 (slot 3) carries speech, feed MIC2. */
    const bool failover_mic1 = raw[1].peak <= 16U && raw[3].peak > 64U;
    if (use_sw || failover_mic1 || mr_2ch != NULL) {
        for (size_t i = 0; i < n; ++i) {
            if (use_sw) rx_4ch[i * 4U] = sw_ref[i];
            if (failover_mic1) rx_4ch[i * 4U + 1U] = rx_4ch[i * 4U + 3U];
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
