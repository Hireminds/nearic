#include "wake_spotter.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPOTTER_FFT_BINS (NEARIC_SPOTTER_FFT_N / 2U + 1U) /* 257 */

static bool g_mel_tables_ready = false;
static float *g_hann_480;
static float *g_twiddle_cos;
static float *g_twiddle_sin;
static uint16_t *g_bitrev;
static uint16_t g_mel_left[NEARIC_SPOTTER_MEL_BINS];
static uint16_t g_mel_center[NEARIC_SPOTTER_MEL_BINS];
static uint16_t g_mel_right[NEARIC_SPOTTER_MEL_BINS];

static uint8_t *spotter_alloc_aligned16(size_t bytes);

static float hz_to_mel(float hz)
{
    return 2595.0f * log10f(1.0f + hz / 700.0f);
}

static float mel_to_hz(float mel)
{
    return 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
}

static bool ensure_mel_tables(void)
{
    if (g_mel_tables_ready) {
        return true;
    }
    if (g_hann_480 == NULL) {
        g_hann_480 = (float *)spotter_alloc_aligned16(480U * sizeof(float));
    }
    if (g_twiddle_cos == NULL) {
        g_twiddle_cos = (float *)spotter_alloc_aligned16((NEARIC_SPOTTER_FFT_N / 2U) * sizeof(float));
    }
    if (g_twiddle_sin == NULL) {
        g_twiddle_sin = (float *)spotter_alloc_aligned16((NEARIC_SPOTTER_FFT_N / 2U) * sizeof(float));
    }
    if (g_bitrev == NULL) {
        g_bitrev = (uint16_t *)spotter_alloc_aligned16(NEARIC_SPOTTER_FFT_N * sizeof(uint16_t));
    }
    if (g_hann_480 == NULL || g_twiddle_cos == NULL || g_twiddle_sin == NULL || g_bitrev == NULL) {
        return false;
    }
    for (size_t i = 0; i < 480U; ++i) {
        g_hann_480[i] = 0.5f - 0.5f * cosf((2.0f * (float)M_PI * (float)i) / 479.0f);
    }
    for (size_t k = 0; k < NEARIC_SPOTTER_FFT_N / 2U; ++k) {
        const float ang = -2.0f * (float)M_PI * (float)k / (float)NEARIC_SPOTTER_FFT_N;
        g_twiddle_cos[k] = cosf(ang);
        g_twiddle_sin[k] = sinf(ang);
    }
    for (uint16_t i = 0; i < NEARIC_SPOTTER_FFT_N; ++i) {
        uint16_t x = i;
        uint16_t r = 0;
        for (int b = 0; b < 9; ++b) {
            r = (uint16_t)((r << 1) | (x & 1U));
            x >>= 1;
        }
        g_bitrev[i] = r;
    }

    const float mel_lo = hz_to_mel(80.0f);
    const float mel_hi = hz_to_mel(7600.0f);
    uint16_t pts[NEARIC_SPOTTER_MEL_BINS + 2U];
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS + 2U; ++m) {
        const float mel = mel_lo + (mel_hi - mel_lo) * (float)m / (float)(NEARIC_SPOTTER_MEL_BINS + 1U);
        const float hz = mel_to_hz(mel);
        int bin = (int)floorf(((float)(NEARIC_SPOTTER_FFT_N + 1U) * hz) / 16000.0f);
        if (bin < 1) bin = 1;
        if (bin > (int)(SPOTTER_FFT_BINS - 1U)) bin = (int)(SPOTTER_FFT_BINS - 1U);
        pts[m] = (uint16_t)bin;
    }
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        uint16_t l = pts[m];
        uint16_t c = pts[m + 1U];
        uint16_t r = pts[m + 2U];
        if (c <= l) c = (uint16_t)(l + 1U);
        if (r <= c) r = (uint16_t)(c + 1U);
        if (r >= SPOTTER_FFT_BINS) r = (uint16_t)(SPOTTER_FFT_BINS - 1U);
        g_mel_left[m] = l;
        g_mel_center[m] = c;
        g_mel_right[m] = r;
    }
    g_mel_tables_ready = true;
    return true;
}

static void fft_512(float re[NEARIC_SPOTTER_FFT_N], float im[NEARIC_SPOTTER_FFT_N])
{
    for (uint16_t i = 0; i < NEARIC_SPOTTER_FFT_N; ++i) {
        const uint16_t j = g_bitrev[i];
        if (j > i) {
            const float tr = re[i];
            re[i] = re[j];
            re[j] = tr;
            const float ti = im[i];
            im[i] = im[j];
            im[j] = ti;
        }
    }
    for (size_t len = 2U; len <= NEARIC_SPOTTER_FFT_N; len <<= 1) {
        const size_t half = len >> 1;
        const size_t step = NEARIC_SPOTTER_FFT_N / len;
        for (size_t i = 0; i < NEARIC_SPOTTER_FFT_N; i += len) {
            for (size_t j = 0; j < half; ++j) {
                const size_t tw = j * step;
                const float wr = g_twiddle_cos[tw];
                const float wi = g_twiddle_sin[tw];
                const float ur = re[i + j];
                const float ui = im[i + j];
                const float vr = re[i + j + half] * wr - im[i + j + half] * wi;
                const float vi = re[i + j + half] * wi + im[i + j + half] * wr;
                re[i + j] = ur + vr;
                im[i + j] = ui + vi;
                re[i + j + half] = ur - vr;
                im[i + j + half] = ui - vi;
            }
        }
    }
}

static void extract_40bin_rel_q2(nearic_wake_spotter_t *spotter,
                                 const int16_t pcm320[320],
                                 bool vad_speech,
                                 bool speaker_active,
                                 uint8_t out_rel_q2[NEARIC_SPOTTER_MEL_BINS])
{
    int16_t *win480 = spotter->fft_win480;
    if (spotter->prev_pcm_valid) {
        memcpy(win480, spotter->prev_pcm, 160U * sizeof(int16_t));
    } else {
        memcpy(win480, pcm320, 160U * sizeof(int16_t));
        spotter->prev_pcm_valid = true;
    }
    memcpy(win480 + 160U, pcm320, 320U * sizeof(int16_t));
    memcpy(spotter->prev_pcm, pcm320 + 160U, 160U * sizeof(int16_t));

    float *re = spotter->fft_re;
    float *im = spotter->fft_im;
    memset(re, 0, NEARIC_SPOTTER_FFT_N * sizeof(float));
    memset(im, 0, NEARIC_SPOTTER_FFT_N * sizeof(float));
    float prev = (float)win480[0];
    for (size_t i = 0; i < 480U; ++i) {
        const float cur = (float)win480[i];
        const float pre = cur - 0.97f * prev;
        prev = cur;
        re[i] = (pre / 32768.0f) * g_hann_480[i];
    }
    fft_512(re, im);

    float *power = spotter->fft_power;
    for (size_t k = 0; k < SPOTTER_FFT_BINS; ++k) {
        power[k] = re[k] * re[k] + im[k] * im[k] + 1e-10f;
    }

    float db_bins[NEARIC_SPOTTER_MEL_BINS];
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        const uint16_t l = g_mel_left[m];
        const uint16_t c = g_mel_center[m];
        const uint16_t r = g_mel_right[m];
        float sum = 0.0f;
        for (uint16_t k = l; k < c; ++k) {
            const float w = (float)(k - l) / (float)(c - l);
            sum += power[k] * w;
        }
        for (uint16_t k = c; k <= r; ++k) {
            const float w = (float)(r - k) / (float)(r - c + 1U);
            sum += power[k] * w;
        }
        db_bins[m] = 10.0f * log10f(sum + 1e-9f);
    }

    const bool seed_quiet = !spotter->noise_floor_seeded && !vad_speech && !speaker_active;
    const bool track_min = !speaker_active;
    const bool first_in_block = track_min && (spotter->min_block_frames == 0U);

    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        float floor_m = spotter->noise_floor_db[m];
        const float db = db_bins[m];
        if (seed_quiet) {
            floor_m = db;
            spotter->min_prev_db[m] = db;
            spotter->min_curr_db[m] = db;
        } else {
            if (track_min) {
                if (first_in_block || db < spotter->min_curr_db[m]) {
                    spotter->min_curr_db[m] = db;
                }
            }
            if (!vad_speech && !speaker_active) {
                if (spotter->frames_filled < 16U) {
                    floor_m = 0.75f * floor_m + 0.25f * db;
                } else if (db < floor_m) {
                    floor_m = 0.92f * floor_m + 0.08f * db;
                } else if (db < floor_m + 8.0f) {
                    floor_m = 0.94f * floor_m + 0.06f * db;
                } else {
                    floor_m = 0.985f * floor_m + 0.015f * db;
                }
            } else if (db < floor_m) {
                floor_m = 0.96f * floor_m + 0.04f * db;
            }
        }
        if (floor_m < -88.0f) floor_m = -88.0f;
        if (floor_m > -15.0f) floor_m = -15.0f;
        spotter->noise_floor_db[m] = floor_m;
    }

    if (seed_quiet) {
        spotter->noise_floor_seeded = true;
        spotter->min_block_frames = 1U;
    } else if (track_min) {
        ++spotter->min_block_frames;
        if (spotter->min_block_frames >= 20U) {
            /* Two-block (0.80 s) Minimum-Statistics noise floor estimator: adapts rapidly when
             * ambient noise rises and holds VAD active, without tracking transient speech formants
             * or loudspeaker echo (strictly frozen while speaker_active is true). */
            for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
                const float c_min = spotter->min_curr_db[m];
                if (!spotter->noise_floor_seeded) {
                    float f0 = c_min + 3.2f;
                    if (f0 < -88.0f) f0 = -88.0f;
                    if (f0 > -15.0f) f0 = -15.0f;
                    spotter->noise_floor_db[m] = f0;
                } else {
                    const float p_min = spotter->min_prev_db[m];
                    const float min2 = c_min < p_min ? c_min : p_min;
                    const float est = min2 + 3.2f;
                    if (est > spotter->noise_floor_db[m]) {
                        float f1 = 0.15f * spotter->noise_floor_db[m] + 0.85f * est;
                        if (f1 < -88.0f) f1 = -88.0f;
                        if (f1 > -15.0f) f1 = -15.0f;
                        spotter->noise_floor_db[m] = f1;
                    }
                }
                spotter->min_prev_db[m] = c_min;
            }
            spotter->noise_floor_seeded = true;
            spotter->min_block_frames = 0U;
        }
    }

    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        float rel_db = db_bins[m] - spotter->noise_floor_db[m];
        if (rel_db < 0.0f) rel_db = 0.0f;
        if (rel_db > 50.0f) rel_db = 50.0f;
        int q2 = (int)(rel_db * 4.0f + 0.5f);
        if (q2 > 200) q2 = 200;
        out_rel_q2[m] = (uint8_t)q2;
    }
}

static bool normalize_window_to_mel_int8(nearic_wake_spotter_t *spotter)
{
    /* Measure contrast and sustained 60 ms formant energy over the most recent 32 frames (640 ms)
     * so a louder leading greeting ("ПРИВЕТ, тамагент") in frames 0..16 never crushes wake-word
     * contrast, while 1-frame Rayleigh noise speckles in broadband hiss are rejected before TFLM. */
    const size_t total = NEARIC_SPOTTER_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS;
    const size_t tail_start_frame = NEARIC_SPOTTER_WINDOW_FRAMES - 32U;
    const size_t tail_bins = 32U * NEARIC_SPOTTER_MEL_BINS;
    const uint8_t *src = &spotter->rel_q2_history[0][0];
    const uint8_t *tail = &spotter->rel_q2_history[tail_start_frame][0];
    uint16_t hist_raw[201] = {0};
    uint16_t hist_sustained[201] = {0};

    for (size_t i = 0; i < tail_bins; ++i) {
        const uint8_t v = tail[i] <= 200U ? tail[i] : 200U;
        ++hist_raw[v];
    }
    for (size_t f = tail_start_frame + 2U; f < NEARIC_SPOTTER_WINDOW_FRAMES; ++f) {
        const uint8_t *r0 = spotter->rel_q2_history[f - 2U];
        const uint8_t *r1 = spotter->rel_q2_history[f - 1U];
        const uint8_t *r2 = spotter->rel_q2_history[f];
        for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
            uint16_t avg = (uint16_t)(((uint16_t)r0[m] + (uint16_t)r1[m] + (uint16_t)r2[m] + 1U) / 3U);
            if (avg > 200U) avg = 200U;
            ++hist_sustained[avg];
        }
    }

    uint16_t acc_sust = 0;
    int sust_peak_q2 = 0;
    for (int v = 200; v >= 0; --v) {
        acc_sust = (uint16_t)(acc_sust + hist_sustained[v]);
        if (acc_sust >= 12U) {
            sust_peak_q2 = v;
            break;
        }
    }
    if (sust_peak_q2 < 24) {
        return false;
    }

    uint16_t acc_top = 0;
    int peak_q2 = 0;
    for (int v = 200; v >= 0; --v) {
        acc_top = (uint16_t)(acc_top + hist_raw[v]);
        if (acc_top >= 16U) {
            peak_q2 = v;
            break;
        }
    }

    int span_q2 = (peak_q2 * 118 + 50) / 100;
    if (span_q2 < 48) span_q2 = 48;   /* 12.0 dB minimum dynamic span */
    if (span_q2 > 192) span_q2 = 192; /* 48.0 dB maximum dynamic span */

    int8_t lut[201];
    const int inv_fp = (255 * 1024 + (span_q2 / 2)) / span_q2;
    for (int v = 0; v <= 200; ++v) {
        if (v >= span_q2) {
            lut[v] = 127;
        } else {
            int q = ((v * inv_fp + 512) >> 10) - 128;
            if (q < -128) q = -128;
            if (q > 127) q = 127;
            lut[v] = (int8_t)q;
        }
    }

    int8_t *dst = &spotter->mel_history[0][0];
    for (size_t i = 0; i < total; ++i) {
        dst[i] = lut[src[i] <= 200U ? src[i] : 200U];
    }
    return true;
}

static uint8_t *spotter_alloc_aligned16(size_t bytes)
{
    const size_t aligned_bytes = (bytes + 15U) & ~(size_t)15U;
#ifdef ESP_PLATFORM
    uint8_t *p = heap_caps_aligned_calloc(16U, 1U, aligned_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
    p = heap_caps_aligned_calloc(16U, 1U, aligned_bytes, MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, 16U, aligned_bytes) == 0 && ptr != NULL) {
        memset(ptr, 0, aligned_bytes);
        return (uint8_t *)ptr;
    }
#endif
    return calloc(1U, aligned_bytes);
}

static void spotter_reset_frontend(nearic_wake_spotter_t *spotter)
{
    memset(spotter->mel_history, -128, sizeof(spotter->mel_history));
    memset(spotter->rel_q2_history, 0, sizeof(spotter->rel_q2_history));
    memset(spotter->prev_pcm, 0, sizeof(spotter->prev_pcm));
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        spotter->noise_floor_db[m] = -65.0f;
        spotter->min_curr_db[m] = -65.0f;
        spotter->min_prev_db[m] = -65.0f;
    }
    spotter->noise_floor_seeded = false;
    spotter->prev_pcm_valid = false;
    spotter->frames_filled = 0;
    spotter->cooldown_remaining = 0;
    spotter->min_block_frames = 0;
    spotter->hit_streak = 0;
    spotter->hit_grace = 0;
    spotter->eval_phase = 0;
    spotter->vad_hangover = 0;
}

esp_err_t nearic_wake_spotter_init(nearic_wake_spotter_t *spotter, nearic_wake_word_store_t *store)
{
    if (spotter == NULL || store == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_mel_tables()) {
        return ESP_ERR_NO_MEM;
    }
    memset(spotter, 0, sizeof(*spotter));
    spotter->store = store;
    spotter->weights_buf = spotter_alloc_aligned16(NEARIC_WAKE_MAX_WEIGHTS_BYTES);
    spotter->tensor_arena = spotter_alloc_aligned16(NEARIC_SPOTTER_ARENA_BYTES);
    if (spotter->weights_buf == NULL || spotter->tensor_arena == NULL) {
        nearic_wake_spotter_deinit(spotter);
        return ESP_ERR_NO_MEM;
    }
    spotter_reset_frontend(spotter);
    spotter->initialized = true;
    esp_err_t err = nearic_wake_spotter_reload(spotter);
    if (err != ESP_OK) {
        nearic_wake_spotter_deinit(spotter);
        return err;
    }
    return ESP_OK;
}

void nearic_wake_spotter_deinit(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL) {
        return;
    }
    nearic_tflm_release();
    free(spotter->weights_buf);
    free(spotter->tensor_arena);
    memset(spotter, 0, sizeof(*spotter));
}

esp_err_t nearic_wake_spotter_reload(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL || !spotter->initialized || spotter->store == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* TFLM reads the old FlatBuffer during destruction. Release the
     * interpreter before the store reuses that buffer for a new graph. */
    if (spotter->tflm_graph_ready) {
        nearic_tflm_release();
        spotter->tflm_graph_ready = false;
    }
    spotter->weights_len = 0;
    size_t loaded = 0;
    esp_err_t err = nearic_wake_word_store_load_active_weights(
        spotter->store, spotter->weights_buf, NEARIC_WAKE_MAX_WEIGHTS_BYTES, &loaded);
    if (err != ESP_OK) {
        return err;
    }
    nearic_wake_word_model_t active = {0};
    nearic_wake_word_store_get_active(spotter->store, &active);
    spotter->active_threshold_scaled =
        (active.threshold_scaled >= NEARIC_WAKE_THRESHOLD_MIN && active.threshold_scaled <= NEARIC_WAKE_THRESHOLD_MAX)
            ? active.threshold_scaled
            : NEARIC_WAKE_THRESHOLD_DEFAULT;
    spotter->weights_len = loaded;
    spotter_reset_frontend(spotter);

    spotter->tflm_graph_ready = nearic_tflm_bind_model(
        spotter->weights_buf, loaded, spotter->tensor_arena, NEARIC_SPOTTER_ARENA_BYTES);
    if (!spotter->tflm_graph_ready) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled)
{
    if (out_score_scaled != NULL) {
        *out_score_scaled = 0;
    }
    if (spotter == NULL || !spotter->initialized || !spotter->tflm_graph_ready || pcm_frame == NULL) {
        return false;
    }

    memmove(&spotter->rel_q2_history[0],
            &spotter->rel_q2_history[1],
            (NEARIC_SPOTTER_WINDOW_FRAMES - 1U) * NEARIC_SPOTTER_MEL_BINS);
    extract_40bin_rel_q2(
        spotter, pcm_frame, vad_speech, speaker_active, spotter->rel_q2_history[NEARIC_SPOTTER_WINDOW_FRAMES - 1U]);
    if (spotter->frames_filled < NEARIC_SPOTTER_WINDOW_FRAMES) {
        ++spotter->frames_filled;
    }

    if (vad_speech) {
        spotter->vad_hangover = 6U; /* 120 ms hangover preserves trailing unvoiced stops (-k/-t/-d/-ks) */
    }

    if (spotter->cooldown_remaining > 0) {
        --spotter->cooldown_remaining;
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->vad_hangover = 0;
        return false;
    }
    if ((!vad_speech && spotter->vad_hangover == 0U) || spotter->frames_filled < 16U) {
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        return false;
    }
    if (!vad_speech && spotter->vad_hangover > 0U) {
        --spotter->vad_hangover;
    }

    /* Evaluate TFLM every 40 ms (stride = 2) in steady state, switching immediately to
     * 20 ms confirmation (stride = 1) right after an initial hit. */
    if (spotter->hit_streak == 0U) {
        if (spotter->eval_phase != 0U) {
            spotter->eval_phase = 0U;
            return false;
        }
        spotter->eval_phase = 1U;
    }

    if (!normalize_window_to_mel_int8(spotter)) {
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        return false;
    }

    uint8_t score = 0;
    if (!nearic_tflm_eval_window(
            &spotter->mel_history[0][0],
            NEARIC_SPOTTER_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS,
            &score)) {
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        return false;
    }

    if (out_score_scaled != NULL) {
        *out_score_scaled = score;
    }

    const uint8_t thr = spotter->active_threshold_scaled;
    const uint8_t confirm_thr = thr > 6U ? (uint8_t)(thr - 6U) : thr;
    const uint8_t grace_floor = thr > 37U ? (uint8_t)(thr - 37U) : 1U;
    if (spotter->hit_streak == 0U) {
        if (score >= thr) {
            spotter->hit_streak = 1U;
            spotter->hit_grace = 1U;
        }
    } else {
        if (score >= confirm_thr) {
            spotter->hit_streak = 0U;
            spotter->hit_grace = 0U;
            spotter->eval_phase = 0U;
            spotter->cooldown_remaining = NEARIC_SPOTTER_COOLDOWN_FRAMES;
            return true;
        }
        if (spotter->hit_grace > 0U && score >= grace_floor) {
            --spotter->hit_grace;
        } else {
            spotter->hit_streak = 0U;
            spotter->hit_grace = 0U;
            spotter->eval_phase = 1U;
        }
    }
    return false;
}

bool nearic_wake_spotter_process_frame(nearic_wake_spotter_t *spotter,
                                       const int16_t pcm_frame[320],
                                       bool vad_speech,
                                       uint8_t *out_score_scaled)
{
    return nearic_wake_spotter_process_frame_ex(spotter, pcm_frame, vad_speech, false, out_score_scaled);
}
