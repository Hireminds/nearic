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
#define NEARIC_SPOTTER_WINDOW_FRAMES 49U   /* 980 ms sliding window @ 20 ms stride */
#define NEARIC_SPOTTER_COOLDOWN_FRAMES 45U /* 900 ms refractory period after trigger */
#define NEARIC_SPOTTER_ARENA_BYTES (64U * 1024U)
#define NEARIC_SPOTTER_FFT_N 512U

typedef struct {
    nearic_wake_word_store_t *store;
    uint8_t *weights_buf;
    size_t weights_len;
    uint8_t *tensor_arena;
    int8_t mel_history[NEARIC_SPOTTER_WINDOW_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    uint8_t rel_q2_history[NEARIC_SPOTTER_WINDOW_FRAMES][NEARIC_SPOTTER_MEL_BINS];
    float noise_floor_db[NEARIC_SPOTTER_MEL_BINS];
    float min_curr_db[NEARIC_SPOTTER_MEL_BINS];
    float min_prev_db[NEARIC_SPOTTER_MEL_BINS];
    float fft_re[NEARIC_SPOTTER_FFT_N];
    float fft_im[NEARIC_SPOTTER_FFT_N];
    float fft_power[NEARIC_SPOTTER_FFT_N / 2U + 1U];
    int16_t fft_win480[480];
    int16_t prev_pcm[160];
    bool noise_floor_seeded;
    bool prev_pcm_valid;
    uint16_t frames_filled;
    uint16_t cooldown_remaining;
    uint16_t min_block_frames;
    uint8_t hit_streak;
    uint8_t hit_grace;
    uint8_t eval_phase;
    uint8_t vad_hangover;
    uint8_t active_threshold_scaled;
    bool tflm_graph_ready;
    bool initialized;
} nearic_wake_spotter_t;

esp_err_t nearic_wake_spotter_init(nearic_wake_spotter_t *spotter, nearic_wake_word_store_t *store);
void nearic_wake_spotter_deinit(nearic_wake_spotter_t *spotter);

/* Hot-swap active weights from store into the pre-allocated 16-byte-aligned PSRAM arena (< 50 ms, zero reboot). */
esp_err_t nearic_wake_spotter_reload(nearic_wake_spotter_t *spotter);

/*
 * Feed one 20 ms (320-sample) 16 kHz clean AEC+NS mono PCM frame.
 * Freezes upward noise-floor drift while speaker playback or speech VAD is active, normalizes
 * window contrast across near/far microphone distances, evaluates TFLite Micro int8 with
 * adaptive 40 ms -> 20 ms confirmation stride, and returns true on 2-frame hit streak.
 */
bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled);

bool nearic_wake_spotter_process_frame(nearic_wake_spotter_t *spotter,
                                       const int16_t pcm_frame[320],
                                       bool vad_speech,
                                       uint8_t *out_score_scaled);

/* C++ TFLite Micro MicroInterpreter bridge (wake_spotter_tflm.cc). */
bool nearic_tflm_bind_model(const uint8_t *weights, size_t weights_len, uint8_t *arena, size_t arena_len);
bool nearic_tflm_eval_window(const int8_t *mel_flat, size_t elem_count, uint8_t *out_prob_scaled);
void nearic_tflm_release(void);

#ifdef __cplusplus
}
#endif
