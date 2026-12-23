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
/* Buffered Mel frames for retroactive lookback: the 3 frames (-60/-40/-20 ms) skipped between
 * 80 ms (stride = 4) coarse evaluations plus up to 2 more frames delivered in one 32 ms ESP-AFE
 * double-frame burst keep their exact Mel rows and tail contrast instead of becoming overrun drops. */
#define NEARIC_SPOTTER_LOOKBACK_FRAMES 5U
#define NEARIC_SPOTTER_HISTORY_FRAMES (NEARIC_SPOTTER_MAX_WINDOW_FRAMES + NEARIC_SPOTTER_LOOKBACK_FRAMES)
/* Current window plus every lookback slot: the most graph scores one evaluation job can record. */
#define NEARIC_SPOTTER_MAX_EVAL_SCORES (1U + NEARIC_SPOTTER_LOOKBACK_FRAMES)
/* Recent Mel rows summarized by the tail contrast histograms (must cover every lookback slot). */
#define NEARIC_SPOTTER_TAIL_FRAMES 32U
#define NEARIC_SPOTTER_COOLDOWN_FRAMES 45U    /* 900 ms refractory period after trigger */
#define NEARIC_SPOTTER_ARENA_BYTES (96U * 1024U)
#define NEARIC_SPOTTER_FFT_N 512U
#define NEARIC_SPOTTER_MIN_BLOCKS 4U
#define NEARIC_SPOTTER_MIN_BLOCK_FRAMES 15U   /* 4 x 15 frames = 1.20 s unbroken Minimum Statistics */

/* Speaker-referenced residual AEC echo gate while speaker_active == true (FR-015). */
#define NEARIC_SPOTTER_SPEAKER_MIN_RMS 250U
#define NEARIC_SPOTTER_SPEAKER_MIN_REF_RATIO_PCT 25U
#define NEARIC_SPOTTER_SPEAKER_HANGOVER_FRAMES 12U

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
    uint8_t peak_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
    uint8_t sustained_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
} nearic_spotter_tail_t;

typedef struct {
    uint32_t feature_us, norm_us, infer_us, infer_calls;
} nearic_spotter_timing_t;

typedef struct {
    uint8_t voice_q2;
    bool eval_due;
    bool has_attempt;
    nearic_spotter_attempt_t attempt;
    uint32_t feature_us;
    uint32_t norm_us;
} nearic_spotter_push_result_t;

/* Immutable snapshot of the live Mel ring taken under the short frontend lock and evaluated
 * lock-free on Core 0 without a raw PCM queue between ESP-AFE and TFLite Micro. */
typedef struct {
    uint8_t rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    int8_t packed_mel[NEARIC_SPOTTER_MAX_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS];
    uint8_t peak_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
    uint8_t sustained_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
    uint32_t frontend_gen;
    uint32_t eval_frame_seq;
    uint32_t client_seq;
    uint16_t frames_filled;
    uint16_t win_frames;
    uint8_t lookback_count;
    uint8_t threshold_scaled;
    uint8_t hit_streak;
    uint8_t hit_grace;
    uint8_t last_arm_score;
    uint8_t zoom_remaining;
    uint8_t eval_phase;
    bool was_unarmed;
    bool is_latched;
    bool from_latched_end;
    bool ok;
    bool triggered;
    uint8_t out_score;
    uint8_t eval_count;
    uint8_t scores[NEARIC_SPOTTER_MAX_EVAL_SCORES];
} nearic_spotter_eval_job_t;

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
    uint8_t latched_rel_q2[NEARIC_SPOTTER_HISTORY_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    uint8_t latched_peak_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
    uint8_t latched_sustained_q2[NEARIC_SPOTTER_MAX_EVAL_SCORES];
    nearic_spotter_tail_t tail;
    float noise_floor_db[NEARIC_SPOTTER_MEL_BINS];
    float min_curr_db[NEARIC_SPOTTER_MEL_BINS];
    float min_ring_db[NEARIC_SPOTTER_MIN_BLOCKS][NEARIC_SPOTTER_MEL_BINS];
    int16_t prev_pcm[160];
    bool noise_floor_seeded;
    bool prev_pcm_valid;
    bool eval_due;
    bool latched_eval_due;
    bool latched_end_of_speech;
    uint32_t frontend_gen;
    uint32_t frame_seq;
    uint32_t last_client_seq;
    uint32_t skipped_frames;
    uint32_t latched_frame_seq;
    uint32_t latched_client_seq;
    uint32_t latched_skipped_frames;
    uint16_t latched_frames_filled;
    uint8_t latched_hit_streak;
    uint8_t latched_hit_grace;
    uint8_t latched_last_arm_score;
    uint8_t latched_zoom_remaining;
    uint8_t latched_eval_phase;
    uint16_t frames_filled;
    uint16_t model_window_frames;
    uint16_t cooldown_remaining;
    uint16_t min_block_frames;
    uint8_t min_ring_idx;
    uint8_t min_ring_filled;
    uint8_t hit_streak;
    uint8_t hit_grace;
    uint8_t eval_phase;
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
 * Stage 1 (synchronous 20 ms Mel frontend, ~2 ms in internal SRAM):
 * Appends one 40-bin Mel row to the live ring rel_q2_history, updates Minimum-Statistics noise floor
 * and tail contrast histograms, applies the quiet-room (+4 dB) and speaker-referenced residual echo
 * gates (clean_rms >= 250 && clean_rms >= 0.25 * ref_rms), and schedules adaptive 80 ms / 20 ms graph
 * evaluation without any intermediate raw PCM queue.
 */
void nearic_wake_spotter_push_frame(nearic_wake_spotter_t *spotter,
                                    const int16_t pcm_frame[320],
                                    bool vad_speech,
                                    bool speaker_active,
                                    uint16_t ref_rms,
                                    uint32_t client_seq,
                                    bool profile,
                                    nearic_spotter_push_result_t *out);

/*
 * Stage 2 (lock-free latest-window TFLite Micro evaluation on Core 0):
 * - prepare_eval copies the 2.76 KiB live Mel snapshot under the short frontend lock (< 50 us) and
 *   reports any frames skipped beyond NEARIC_SPOTTER_LOOKBACK_FRAMES in *out_overrun_drops without
 *   wiping rel_q2_history.
 * - run_eval packs int8 input windows on demand and invokes TFLite Micro under spotter_lock only.
 *   When the current window already reaches the trigger threshold, the -20 ms neighbour is checked
 *   first and confirms the series with one extra graph call; otherwise older lookback slots are
 *   replayed in chronological order.
 * - commit_eval updates the confirmation FSM under the short frontend lock.
 */
bool nearic_wake_spotter_prepare_eval(nearic_wake_spotter_t *spotter,
                                      nearic_spotter_eval_job_t *job,
                                      uint32_t *out_overrun_drops);

bool nearic_wake_spotter_run_eval(const nearic_wake_spotter_t *spotter,
                                  nearic_spotter_eval_job_t *job,
                                  nearic_spotter_timing_t *timing);

bool nearic_wake_spotter_commit_eval(nearic_wake_spotter_t *spotter,
                                     const nearic_spotter_eval_job_t *job,
                                     uint8_t *out_score_scaled,
                                     nearic_spotter_attempt_t *out_attempt,
                                     bool *out_has_attempt,
                                     bool *out_more_due);

/* Single-call convenience wrappers executing Stage 1 + Stage 2 sequentially on one thread. */
bool nearic_wake_spotter_process_frame_ref_profiled(nearic_wake_spotter_t *spotter,
                                                    const int16_t pcm_frame[320],
                                                    bool vad_speech,
                                                    bool speaker_active,
                                                    uint16_t ref_rms,
                                                    uint8_t *out_score_scaled,
                                                    nearic_spotter_timing_t *timing);

bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled);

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
 * Forget audio context on explicit stream reset (e.g. hardware mute or model reload): the Hann
 * overlap, the Mel and contrast history, the fill counter, stride, zoom and confirmation
 * state and the open attempt. Keeps the per-band room noise floor and its Minimum Statistics
 * blocks, the post-trigger cooldown, the bound model, weights and arena.
 */
void nearic_wake_spotter_reset_frontend(nearic_wake_spotter_t *spotter);

/* Clear pending evaluation/lookback/confirmation state across a detection_epoch change while
 * keeping rel_q2_history, Hann overlap, and the room noise floor warm. */
void nearic_wake_spotter_clear_pending(nearic_wake_spotter_t *spotter);

/* Mean Q2 dB above per-band noise floor across the four strongest speech-formant Mel bins (bins 4..28)
 * of the latest processed 20 ms frame. Returns 0 when uninitialized. */
uint8_t nearic_wake_spotter_current_voice_q2(const nearic_wake_spotter_t *spotter);

/* Low-level C->C++ TFLite Micro bridge (implemented in wake_spotter_tflm.cc, stubbable in unit tests) */
bool nearic_tflm_bind_model(const uint8_t *weights, size_t weights_len, uint8_t *arena, size_t arena_len);
bool nearic_tflm_eval_window(const int8_t *mel_flat, size_t elem_count, uint8_t *out_prob_scaled);
void nearic_tflm_release(void);
size_t nearic_tflm_input_frames(void);

#ifdef __cplusplus
}
#endif
