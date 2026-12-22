#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "wake_word_store.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NEARIC_SPOTTER_MEL_BINS 40U
#define NEARIC_SPOTTER_WINDOW_FRAMES 49U      /* Default 980 ms window for 1.x models */
#define NEARIC_SPOTTER_MAX_WINDOW_FRAMES 64U  /* Up to 1280 ms window @ 20 ms stride for 2.x models */
/* Buffered Mel frames for retroactive lookback: all 3 frames (-60/-40/-20 ms) skipped between
 * 80 ms (stride = 4) coarse evaluations keep their exact Mel rows and tail contrast. */
#define NEARIC_SPOTTER_LOOKBACK_FRAMES 3U
#define NEARIC_SPOTTER_HISTORY_FRAMES (NEARIC_SPOTTER_MAX_WINDOW_FRAMES + NEARIC_SPOTTER_LOOKBACK_FRAMES)
#define NEARIC_SPOTTER_COOLDOWN_FRAMES 45U    /* 900 ms refractory period after trigger */
#define NEARIC_SPOTTER_ARENA_BYTES (96U * 1024U)
#define NEARIC_SPOTTER_FFT_N 512U
#define NEARIC_SPOTTER_MIN_BLOCKS 4U
#define NEARIC_SPOTTER_MIN_BLOCK_FRAMES 15U   /* 4 x 15 frames = 1.20 s unbroken Minimum Statistics */

typedef struct {
    bool ready;
    bool triggered;
    bool speaker_active;
    uint8_t peak_score;
    uint8_t second_score;
    uint8_t threshold;
    uint8_t sust_peak_q2;
    uint16_t speech_ms;
    uint16_t eval_frames;
    uint32_t clean_rms;
    uint32_t clean_peak;
} nearic_spotter_attempt_t;

/* Last 32 x 40 values and their 30 x 40 three-frame means, binned in 0.25 dB steps. */
typedef struct {
    uint16_t raw[201], sustained[201];
    uint8_t peak_q2[1U + NEARIC_SPOTTER_LOOKBACK_FRAMES];
    uint8_t sustained_q2[1U + NEARIC_SPOTTER_LOOKBACK_FRAMES];
} nearic_spotter_tail_t;

typedef struct {
    uint32_t feature_us, norm_us, infer_us, infer_calls;
} nearic_spotter_timing_t;

/* Hot per-frame 512-pt FFT workspace (~6.0 KiB), placed in Internal 8-bit SRAM when available. */
typedef struct {
    float re[NEARIC_SPOTTER_FFT_N];
    float im[NEARIC_SPOTTER_FFT_N];
    float power[NEARIC_SPOTTER_FFT_N / 2U + 1U];
    int16_t win480[480];
} nearic_spotter_fft_scratch_t;

typedef struct {
    nearic_wake_word_store_t *store;
    uint8_t *weights_buf;
    size_t weights_len;
    uint8_t *tensor_arena;
    nearic_spotter_fft_scratch_t *fft_scratch;
    int8_t mel_history[NEARIC_SPOTTER_MAX_WINDOW_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    uint8_t rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    nearic_spotter_tail_t tail;
    float noise_floor_db[NEARIC_SPOTTER_MEL_BINS];
    float min_curr_db[NEARIC_SPOTTER_MEL_BINS];
    float min_ring_db[NEARIC_SPOTTER_MIN_BLOCKS][NEARIC_SPOTTER_MEL_BINS];
    int16_t prev_pcm[160];
    bool noise_floor_seeded;
    bool prev_pcm_valid;
    uint16_t frames_filled;
    uint16_t model_window_frames;
    uint16_t cooldown_remaining;
    uint16_t min_block_frames;
    uint8_t min_ring_idx;
    uint8_t min_ring_filled;
    uint8_t hit_streak;
    uint8_t hit_grace;
    uint8_t eval_phase;
    uint8_t skipped_frames;
    uint8_t zoom_remaining;
    uint8_t vad_hangover;
    uint8_t last_sust_peak_q2;
    uint8_t last_arm_score;
    /* Frames left in the near-end voice window while the speaker plays (residual echo gate). */
    uint8_t speaker_voice_hangover;
    uint8_t active_threshold_scaled;
    bool tflm_graph_ready;
    bool initialized;
    /* Per-utterance diagnostic tracker (harvested only when runtime spotter diagnostics are enabled) */
    uint16_t attempt_frames;
    uint16_t attempt_eval_frames;
    uint8_t attempt_peak_score;
    uint8_t attempt_second_score;
    uint8_t attempt_sust_peak_q2;
    bool attempt_speaker_active;
    uint32_t attempt_peak_pcm;
    uint64_t attempt_sum_sq;
    nearic_spotter_attempt_t pending_attempt;
} nearic_wake_spotter_t;

esp_err_t nearic_wake_spotter_init(nearic_wake_spotter_t *spotter, nearic_wake_word_store_t *store);
void nearic_wake_spotter_deinit(nearic_wake_spotter_t *spotter);

/* Hot-swap active weights from store into the pre-allocated 16-byte-aligned PSRAM arena (< 50 ms, zero reboot). */
esp_err_t nearic_wake_spotter_reload(nearic_wake_spotter_t *spotter);

/*
 * Feed one 20 ms (320-sample) 16 kHz clean AEC+NS mono PCM frame.
 * Maintains every 20 ms Mel frame in the sliding history, scans TFLite Micro int8
 * with adaptive stride (80 ms both idle and during speaker playback, instant
 * 20 ms zoom + retroactive lookback over the 3 skipped frames on rising wake candidates),
 * freezes upward noise-floor drift while speaker playback is active, skips the graph on
 * quiet residual AEC echo until near-end voice energy appears, and returns true on confirmed hit.
 */
bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled);

/* Same frame processing, with optional wall-clock measurements for this frame only. */
bool nearic_wake_spotter_process_frame_profiled(nearic_wake_spotter_t *spotter,
                                               const int16_t pcm_frame[320],
                                               bool vad_speech,
                                               bool speaker_active,
                                               uint8_t *out_score_scaled,
                                               nearic_spotter_timing_t *timing);

bool nearic_wake_spotter_process_frame(nearic_wake_spotter_t *spotter,
                                       const int16_t pcm_frame[320],
                                       bool vad_speech,
                                       uint8_t *out_score_scaled);

/* Pop completed speech-segment spotter summary (both hits and misses) if one finished. */
bool nearic_wake_spotter_take_attempt(nearic_wake_spotter_t *spotter,
                                      nearic_spotter_attempt_t *out_attempt);

/*
 * Forget audio context after a gap in the frame sequence (an evicted queue copy): the Hann
 * overlap, the Mel and contrast history, the fill counter, stride, zoom and confirmation
 * state and the open attempt. Keeps the per-band room noise floor and its Minimum Statistics
 * blocks, the post-trigger cooldown, the bound model, weights and arena.
 */
void nearic_wake_spotter_reset_frontend(nearic_wake_spotter_t *spotter);

/* Latest 20 ms frame's top-4 speech-formant (250..3800 Hz) energy above room noise floor in Q2 dB (4 = 1.0 dB). */
uint8_t nearic_wake_spotter_current_voice_q2(const nearic_wake_spotter_t *spotter);

/* C++ TFLite Micro MicroInterpreter bridge (wake_spotter_tflm.cc). */
bool nearic_tflm_bind_model(const uint8_t *weights, size_t weights_len, uint8_t *arena, size_t arena_len);
size_t nearic_tflm_input_frames(void);
bool nearic_tflm_eval_window(const int8_t *mel_flat, size_t elem_count, uint8_t *out_prob_scaled);
void nearic_tflm_release(void);

#ifdef __cplusplus
}
#endif
