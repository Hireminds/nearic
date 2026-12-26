#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VOICE_STREAM_PREBUFFER_BYTES 9600U /* Fifteen 20 ms frames (300 ms) absorb TTS proxy/Wi-Fi jitter */
#define VOICE_STREAM_REBUFFER_BYTES 12800U /* Twenty 20 ms frames (400 ms) prevent underrun stutter loops */
#define VOICE_FOLLOWUP_ECHO_HOLDOFF_MS 500U
#define VOICE_FOLLOWUP_SPEECH_FRAMES 10U   /* Ten 20 ms frames (200 ms) of real human voice energy */
#define VOICE_FOLLOWUP_MIN_VOICE_Q2 44U    /* +11.0 dB above per-band room noise floor in speech formants */
#define VOICE_FOLLOWUP_MIN_PCM_RMS 110U    /* -49.4 dBFS floor rejects post-playback AFE VAD hangover on silence */

#define VOICE_AMBIENT_BUCKET_FRAMES 25U    /* 500 ms of 20 ms frames without speaker output */
#define VOICE_AMBIENT_BUCKETS 4U           /* 2 s of completed minima */
#define VOICE_AMBIENT_MAX_FLOOR_RMS 4000U
#define VOICE_FOLLOWUP_AMBIENT_RATIO_PCT 165U   /* +4.35 dB over stationary room noise */
#define VOICE_SOFT_BARGE_AMBIENT_RATIO_PCT 175U /* +4.86 dB */

#define VOICE_SOFT_BARGE_QUIET_REF_RMS 220U    /* Inter-phrase TTS pause or low-volume playback reference */
#define VOICE_SOFT_BARGE_QUIET_CLEAN_RMS 220U  /* Near-end RMS floor when speaker output is quiet */
#define VOICE_SOFT_BARGE_QUIET_FRAMES 8U       /* Eight 20 ms frames (160 ms) during inter-phrase TTS pauses */
#define VOICE_SOFT_BARGE_ACTIVE_CLEAN_RMS 260U /* Near-end post-AEC RMS floor during active RMNN/SR TTS playback */
#define VOICE_SOFT_BARGE_MIN_RATIO_PCT 10U     /* clean_rms >= 0.10 * held MIC3 ref; RMNN/SR AEC suppresses speaker echo */
#define VOICE_REF_ENVELOPE_DECAY_NUM 3U        /* Held speaker level decays to 3/4 per 32 ms block (~390 ms to quiet) */
#define VOICE_REF_ENVELOPE_DECAY_DEN 4U
#define VOICE_PEAK_LIMIT_THRESHOLD 23170   /* -3 dBFS: only short speech peaks above it are softened */
#define VOICE_PEAK_LIMIT_RELEASE_SHIFT 10U /* Gain recovers with a ~64 ms time constant at 16 kHz */
#define VOICE_PEAK_LIMIT_MIN_VOLUME 70U    /* Upper volume range where the small speaker starts to distort */
#define VOICE_SOFT_BARGE_ACTIVE_FRAMES 9U      /* Nine 20 ms frames (180 ms) of double-talk voice energy */
#define VOICE_SOFT_BARGE_COOLDOWN_MS 1200U     /* Holdoff after a server-cancelled soft barge-in attempt */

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

typedef struct {
    uint16_t buckets[VOICE_AMBIENT_BUCKETS];
    uint16_t cur_min;
    uint8_t frame_in_bucket;
    uint8_t idx;
    uint8_t filled;
} nearic_voice_ambient_floor_t;

static inline void nearic_voice_ambient_floor_reset(nearic_voice_ambient_floor_t *st)
{
    *st = (nearic_voice_ambient_floor_t){.cur_min = UINT16_MAX};
}

/* Minimum Statistics on post-AEC RMS, independent of the spotter's per-band noise estimate. */
static inline uint16_t nearic_voice_ambient_floor_step(nearic_voice_ambient_floor_t *st,
                                                       uint16_t clean_rms,
                                                       bool speaker_active,
                                                       bool hw_muted)
{
    if (hw_muted) {
        nearic_voice_ambient_floor_reset(st);
        return 0;
    }
    if (!speaker_active) {
        if (!st->frame_in_bucket || clean_rms < st->cur_min) st->cur_min = clean_rms;
        if (++st->frame_in_bucket == VOICE_AMBIENT_BUCKET_FRAMES) {
            st->buckets[st->idx] = st->cur_min < VOICE_AMBIENT_MAX_FLOOR_RMS
                ? st->cur_min : VOICE_AMBIENT_MAX_FLOOR_RMS;
            st->idx = (st->idx + 1U) % VOICE_AMBIENT_BUCKETS;
            if (st->filled < VOICE_AMBIENT_BUCKETS) ++st->filled;
            st->frame_in_bucket = 0;
            st->cur_min = UINT16_MAX;
        }
    }
    if (!st->filled) return 0;

    uint16_t minimum = VOICE_AMBIENT_MAX_FLOOR_RMS;
    for (unsigned i = 0; i < st->filled; ++i) {
        /* Echo cannot raise the estimate, but a return to silence can lower it immediately. */
        if (speaker_active && clean_rms < st->buckets[i]) st->buckets[i] = clean_rms;
        if (st->buckets[i] < minimum) minimum = st->buckets[i];
    }
    if (!speaker_active && st->frame_in_bucket >= 8U && st->cur_min < minimum) {
        minimum = st->cur_min;
    }
    return minimum;
}

static inline uint16_t nearic_voice_followup_min_rms(uint16_t ambient_rms)
{
    const uint32_t threshold = (uint32_t)ambient_rms * VOICE_FOLLOWUP_AMBIENT_RATIO_PCT / 100U;
    if (threshold < VOICE_FOLLOWUP_MIN_PCM_RMS) return VOICE_FOLLOWUP_MIN_PCM_RMS;
    if (threshold > VOICE_AMBIENT_MAX_FLOOR_RMS) return VOICE_AMBIENT_MAX_FLOOR_RMS;
    return (uint16_t)threshold;
}

static inline uint16_t nearic_voice_followup_vad_streak(uint16_t streak, bool speech, uint64_t elapsed_ms)
{
    if (!speech || elapsed_ms < VOICE_FOLLOWUP_ECHO_HOLDOFF_MS) return 0;
    return streak + 1U;
}

static inline uint16_t nearic_pcm320_rms(const int16_t pcm[320])
{
    if (pcm == NULL) return 0;
    uint64_t sum_sq = 0;
    for (size_t i = 0; i < 320U; ++i) {
        const int32_t s = pcm[i];
        sum_sq += (uint64_t)(s * s);
    }
    const uint32_t rms = (uint32_t)sqrt((double)sum_sq / 320.0);
    return (uint16_t)(rms > 65535U ? 65535U : rms);
}

static inline bool nearic_pcm320_rms_ge(const int16_t pcm[320], uint32_t min_rms)
{
    if (pcm == NULL) return false;
    uint64_t sum_sq = 0;
    for (size_t i = 0; i < 320U; ++i) {
        const int32_t s = pcm[i];
        sum_sq += (uint64_t)(s * s);
    }
    return sum_sq >= (uint64_t)min_rms * (uint64_t)min_rms * 320ULL;
}

/* A consonant can interrupt VAD or energy. A gap never counts as a voiced frame. */
static inline uint16_t nearic_voice_followup_speech_step(uint16_t streak,
                                                         uint8_t *gap_frames,
                                                         bool vad_speech,
                                                         bool voice_energy,
                                                         bool hw_muted,
                                                         uint64_t elapsed_ms)
{
    if (!hw_muted && elapsed_ms >= VOICE_FOLLOWUP_ECHO_HOLDOFF_MS) {
        if (vad_speech && voice_energy) {
            *gap_frames = 0;
            return streak + 1U;
        }
        if (streak >= 3U && *gap_frames < 3U) {
            ++*gap_frames;
            return streak;
        }
    }
    *gap_frames = 0;
    return 0;
}

/* Sample peak limiter: instant attack when a sample would exceed the threshold, smooth release.
 * Average loudness and the volume setting are unchanged; only peaks above -3 dBFS are softened.
 * Pure 32-bit unsigned arithmetic (mag <= 32768, gain <= 32768 -> product <= 2^30) avoids 64-bit
 * software division (__udivdi3) in the 16 kHz playback hot loop. */
static inline int16_t nearic_voice_peak_limit_sample(uint32_t *gain_q15, int16_t sample)
{
    uint32_t gain = *gain_q15;
    if (gain > 32768U) gain = 32768U;
    if (gain < 32768U) gain += ((32768U - gain) + (1U << VOICE_PEAK_LIMIT_RELEASE_SHIFT) - 1U) >> VOICE_PEAK_LIMIT_RELEASE_SHIFT;
    const uint32_t mag = (uint32_t)(sample < 0 ? -(int32_t)sample : sample);
    const uint32_t limit_q15 = (uint32_t)VOICE_PEAK_LIMIT_THRESHOLD << 15;
    if (mag > 0U && mag * gain > limit_q15) {
        gain = limit_q15 / mag;
    }
    *gain_q15 = gain;
    return (int16_t)(((int32_t)sample * (int32_t)gain) / 32768);
}

/* Peak-hold speaker reference level with exponential decay, updated once per DMA block. */
static inline uint32_t nearic_voice_ref_envelope_step(uint32_t envelope, uint32_t block_rms)
{
    const uint32_t clamped = envelope > 65535U ? 65535U : envelope;
    const uint32_t decayed = (clamped * VOICE_REF_ENVELOPE_DECAY_NUM) / VOICE_REF_ENVELOPE_DECAY_DEN;
    return block_rms > decayed ? block_rms : decayed;
}

/* Require voice above both room noise and speaker echo, allowing one 20 ms consonant dip. */
static inline bool nearic_voice_soft_barge_step_ambient(uint16_t *streak,
                                                        bool *grace_used,
                                                        bool vad_speech,
                                                        bool voice_energy,
                                                        bool hw_muted,
                                                        uint16_t clean_rms,
                                                        uint16_t ref_rms,
                                                        bool in_cooldown,
                                                        uint16_t ambient_rms)
{
    if (streak == NULL) return false;
    if (hw_muted || in_cooldown) {
        *streak = 0;
        if (grace_used != NULL) *grace_used = false;
        return false;
    }
    const bool quiet_ref = ref_rms < VOICE_SOFT_BARGE_QUIET_REF_RMS;
    const uint32_t ambient_min = (uint32_t)ambient_rms * VOICE_SOFT_BARGE_AMBIENT_RATIO_PCT / 100U;
    const uint16_t base_min = quiet_ref ? VOICE_SOFT_BARGE_QUIET_CLEAN_RMS : VOICE_SOFT_BARGE_ACTIVE_CLEAN_RMS;
    const bool double_talk = clean_rms >= base_min && clean_rms >= ambient_min &&
        (quiet_ref || (uint32_t)clean_rms * 100U >= (uint32_t)ref_rms * VOICE_SOFT_BARGE_MIN_RATIO_PCT);
    const uint16_t needed = quiet_ref ? VOICE_SOFT_BARGE_QUIET_FRAMES : VOICE_SOFT_BARGE_ACTIVE_FRAMES;

    if (vad_speech && voice_energy && double_talk) {
        *streak = (uint16_t)(*streak + 1U);
        if (grace_used != NULL) *grace_used = false;
        return *streak >= needed;
    }
    if (*streak >= 3U && grace_used != NULL && !*grace_used) {
        *grace_used = true;
        return false;
    }
    *streak = 0;
    if (grace_used != NULL) *grace_used = false;
    return false;
}

static inline bool nearic_voice_soft_barge_step(uint16_t *streak,
                                                bool *grace_used,
                                                bool vad_speech,
                                                bool voice_energy,
                                                bool hw_muted,
                                                uint16_t clean_rms,
                                                uint16_t ref_rms,
                                                bool in_cooldown)
{
    return nearic_voice_soft_barge_step_ambient(streak, grace_used, vad_speech, voice_energy,
                                                hw_muted, clean_rms, ref_rms, in_cooldown, 0);
}
