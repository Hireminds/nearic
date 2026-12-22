#include "wake_spotter.h"
#include "esp_timer.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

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
static uint8_t *spotter_alloc_fast_aligned16(size_t bytes);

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
        g_hann_480 = (float *)spotter_alloc_fast_aligned16(480U * sizeof(float));
    }
    if (g_twiddle_cos == NULL) {
        g_twiddle_cos = (float *)spotter_alloc_fast_aligned16((NEARIC_SPOTTER_FFT_N / 2U) * sizeof(float));
    }
    if (g_twiddle_sin == NULL) {
        g_twiddle_sin = (float *)spotter_alloc_fast_aligned16((NEARIC_SPOTTER_FFT_N / 2U) * sizeof(float));
    }
    if (g_bitrev == NULL) {
        g_bitrev = (uint16_t *)spotter_alloc_fast_aligned16(NEARIC_SPOTTER_FFT_N * sizeof(uint16_t));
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
    nearic_spotter_fft_scratch_t *fft = spotter->fft_scratch;
    int16_t *win480 = fft->win480;
    if (spotter->prev_pcm_valid) {
        memcpy(win480, spotter->prev_pcm, 160U * sizeof(int16_t));
    } else {
        memcpy(win480, pcm320, 160U * sizeof(int16_t));
        spotter->prev_pcm_valid = true;
    }
    memcpy(win480 + 160U, pcm320, 320U * sizeof(int16_t));
    memcpy(spotter->prev_pcm, pcm320 + 160U, 160U * sizeof(int16_t));

    float *re = fft->re;
    float *im = fft->im;
    /* Load the window in FFT order directly. The imaginary input is all zeros. */
    for (size_t i = 480U; i < NEARIC_SPOTTER_FFT_N; ++i) re[g_bitrev[i]] = 0.0f;
    memset(im, 0, NEARIC_SPOTTER_FFT_N * sizeof(float));
    float prev = (float)win480[0];
    for (size_t i = 0; i < 480U; ++i) {
        const float cur = (float)win480[i];
        const float pre = cur - 0.97f * prev;
        prev = cur;
        re[g_bitrev[i]] = (pre / 32768.0f) * g_hann_480[i];
    }
    fft_512(re, im);

    float *power = fft->power;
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
            spotter->min_curr_db[m] = db;
            for (size_t b = 0; b < NEARIC_SPOTTER_MIN_BLOCKS; ++b) {
                spotter->min_ring_db[b][m] = db;
            }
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
        spotter->min_ring_filled = 1U;
        spotter->min_ring_idx = 1U % NEARIC_SPOTTER_MIN_BLOCKS;
    } else if (track_min) {
        ++spotter->min_block_frames;
        if (spotter->min_block_frames >= NEARIC_SPOTTER_MIN_BLOCK_FRAMES) {
            /* Four-block (1.20 s) Minimum-Statistics noise floor estimator: adapts cleanly when
             * stationary room noise rises and holds VAD active, without letting multi-syllable
             * human phrases ("Привет, Тамагент") self-cancel their own speech formants. */
            const uint8_t slot = spotter->min_ring_idx % NEARIC_SPOTTER_MIN_BLOCKS;
            for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
                spotter->min_ring_db[slot][m] = spotter->min_curr_db[m];
            }
            spotter->min_ring_idx = (uint8_t)((slot + 1U) % NEARIC_SPOTTER_MIN_BLOCKS);
            if (spotter->min_ring_filled < NEARIC_SPOTTER_MIN_BLOCKS) {
                ++spotter->min_ring_filled;
            }
            for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
                if (!spotter->noise_floor_seeded) {
                    float f0 = spotter->min_curr_db[m] + 3.2f;
                    if (f0 < -88.0f) f0 = -88.0f;
                    if (f0 > -15.0f) f0 = -15.0f;
                    spotter->noise_floor_db[m] = f0;
                } else if (spotter->min_ring_filled >= NEARIC_SPOTTER_MIN_BLOCKS) {
                    float min_all = spotter->min_ring_db[0][m];
                    for (size_t b = 1U; b < NEARIC_SPOTTER_MIN_BLOCKS; ++b) {
                        if (spotter->min_ring_db[b][m] < min_all) {
                            min_all = spotter->min_ring_db[b][m];
                        }
                    }
                    const float est = min_all + 3.2f;
                    if (est > spotter->noise_floor_db[m]) {
                        float f1 = 0.15f * spotter->noise_floor_db[m] + 0.85f * est;
                        if (f1 < -88.0f) f1 = -88.0f;
                        if (f1 > -15.0f) f1 = -15.0f;
                        spotter->noise_floor_db[m] = f1;
                    }
                }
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

#define TAIL_FRAMES 32U

static uint8_t peak_from_histogram(const uint16_t histogram[201], unsigned rank)
{
    unsigned count = 0;
    for (int v = 200; v > 0; --v) {
        count += histogram[v];
        if (count >= rank) return (uint8_t)v;
    }
    return 0;
}

/* The previous tail still lies immediately before the newest row after shifting
 * the history. Replace one outgoing row and one outgoing three-frame mean.
 * extract_40bin_rel_q2 clamps every value to 0..200. */
static void update_tail(nearic_wake_spotter_t *spotter)
{
    nearic_spotter_tail_t *t = &spotter->tail;
    const size_t end = NEARIC_SPOTTER_HISTORY_FRAMES - 1U;
    const uint8_t (*old)[NEARIC_SPOTTER_MEL_BINS] = &spotter->rel_q2_history[end - TAIL_FRAMES];
    const uint8_t (*add)[NEARIC_SPOTTER_MEL_BINS] = &spotter->rel_q2_history[end - 2U];
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        --t->raw[old[0][m]];
        ++t->raw[add[2][m]];
        --t->sustained[(old[0][m] + old[1][m] + old[2][m] + 1U) / 3U];
        ++t->sustained[(add[0][m] + add[1][m] + add[2][m] + 1U) / 3U];
    }
    /* Lookback must use the exact contrast of the earlier window. */
    for (size_t back = NEARIC_SPOTTER_LOOKBACK_FRAMES; back > 0; --back) {
        t->peak_q2[back] = t->peak_q2[back - 1U];
        t->sustained_q2[back] = t->sustained_q2[back - 1U];
    }
    t->peak_q2[0] = peak_from_histogram(t->raw, 16U);
    t->sustained_q2[0] = peak_from_histogram(t->sustained, 12U);
}

static void pack_window(nearic_wake_spotter_t *spotter, size_t win_frames, size_t lookback)
{
    const size_t start = NEARIC_SPOTTER_HISTORY_FRAMES - lookback - win_frames;
    const int peak_q2 = spotter->tail.peak_q2[lookback];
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

    for (size_t f = 0; f < win_frames; ++f) {
        for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
            spotter->mel_history[f][m] = lut[spotter->rel_q2_history[start + f][m]];
        }
    }
}

static bool evaluate_window(nearic_wake_spotter_t *spotter, size_t frames, size_t lookback,
                            uint8_t *score, nearic_spotter_timing_t *timing)
{
    const int64_t start = timing ? esp_timer_get_time() : 0;
    pack_window(spotter, frames, lookback);
    const int64_t packed = timing ? esp_timer_get_time() : 0;
    const bool ok = nearic_tflm_eval_window(&spotter->mel_history[0][0], frames * NEARIC_SPOTTER_MEL_BINS, score);
    if (timing) {
        timing->infer_us += (uint32_t)(esp_timer_get_time() - packed);
        ++timing->infer_calls;
        timing->norm_us += (uint32_t)(packed - start);
    }
    return ok;
}

static uint8_t *spotter_alloc_aligned16(size_t bytes)
{
    const size_t aligned_bytes = (bytes + 15U) & ~(size_t)15U;
    uint8_t *p = heap_caps_aligned_calloc(16U, 1U, aligned_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
    return heap_caps_aligned_calloc(16U, 1U, aligned_bytes, MALLOC_CAP_8BIT);
}

static uint8_t *spotter_alloc_fast_aligned16(size_t bytes)
{
    const size_t aligned_bytes = (bytes + 15U) & ~(size_t)15U;
    uint8_t *p = heap_caps_aligned_calloc(16U, 1U, aligned_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
    return spotter_alloc_aligned16(bytes);
}

static void spotter_reset_attempt(nearic_wake_spotter_t *spotter)
{
    spotter->attempt_frames = 0;
    spotter->attempt_eval_frames = 0;
    spotter->attempt_peak_score = 0;
    spotter->attempt_second_score = 0;
    spotter->attempt_sust_peak_q2 = 0;
    spotter->attempt_speaker_active = false;
    spotter->attempt_peak_pcm = 0;
    spotter->attempt_sum_sq = 0;
}

static void spotter_finalize_attempt(nearic_wake_spotter_t *spotter, bool triggered)
{
    if (!triggered && spotter->attempt_frames < 6U) {
        spotter_reset_attempt(spotter);
        return;
    }
    const uint64_t samples = (uint64_t)spotter->attempt_frames * 320ULL;
    const uint32_t rms = samples > 0 ? (uint32_t)sqrt((double)spotter->attempt_sum_sq / (double)samples) : 0U;
    spotter->pending_attempt = (nearic_spotter_attempt_t){
        .ready = true,
        .triggered = triggered,
        .speaker_active = spotter->attempt_speaker_active,
        .peak_score = spotter->attempt_peak_score,
        .second_score = spotter->attempt_second_score,
        .threshold = spotter->active_threshold_scaled,
        .sust_peak_q2 = spotter->attempt_sust_peak_q2,
        .speech_ms = (uint16_t)(spotter->attempt_frames * 20U),
        .eval_frames = spotter->attempt_eval_frames,
        .clean_rms = rms,
        .clean_peak = spotter->attempt_peak_pcm,
    };
    spotter_reset_attempt(spotter);
}

static void spotter_accum_attempt_pcm(nearic_wake_spotter_t *spotter, uint64_t frame_sum_sq, uint32_t frame_peak,
                                      bool speaker_active)
{
    spotter->attempt_sum_sq += frame_sum_sq;
    if (frame_peak > spotter->attempt_peak_pcm) {
        spotter->attempt_peak_pcm = frame_peak;
    }
    if (speaker_active) {
        spotter->attempt_speaker_active = true;
    }
    ++spotter->attempt_frames;
}

/* Integer energy of one 20 ms frame: sum of squares (for RMS without sqrt) and absolute peak. */
static uint64_t pcm_frame_sum_sq(const int16_t pcm_frame[320], uint32_t *out_peak)
{
    uint64_t sq = 0;
    uint32_t pk = 0;
    for (size_t i = 0; i < 320U; ++i) {
        const int32_t v = pcm_frame[i];
        const uint32_t mag = (uint32_t)(v < 0 ? -v : v);
        sq += (uint64_t)mag * (uint64_t)mag;
        if (mag > pk) pk = mag;
    }
    *out_peak = pk;
    return sq;
}

/* Everything derived from recent audio, but not the room noise floor or the cooldown. */
static void spotter_clear_context(nearic_wake_spotter_t *spotter)
{
    memset(spotter->mel_history, -128, sizeof(spotter->mel_history));
    memset(spotter->rel_q2_history, 0, sizeof(spotter->rel_q2_history));
    memset(&spotter->tail, 0, sizeof(spotter->tail));
    spotter->tail.raw[0] = TAIL_FRAMES * NEARIC_SPOTTER_MEL_BINS;
    spotter->tail.sustained[0] = (TAIL_FRAMES - 2U) * NEARIC_SPOTTER_MEL_BINS;
    memset(spotter->prev_pcm, 0, sizeof(spotter->prev_pcm));
    spotter->prev_pcm_valid = false;
    spotter->frames_filled = 0;
    spotter->hit_streak = 0;
    spotter->hit_grace = 0;
    spotter->eval_phase = 0;
    spotter->skipped_frames = 0;
    spotter->zoom_remaining = 0;
    spotter->vad_hangover = 0;
    spotter->last_sust_peak_q2 = 0;
    spotter->last_arm_score = 0;
    spotter->speaker_voice_hangover = 0;
    spotter_reset_attempt(spotter);
    memset(&spotter->pending_attempt, 0, sizeof(spotter->pending_attempt));
}

static void spotter_reset_frontend(nearic_wake_spotter_t *spotter)
{
    spotter_clear_context(spotter);
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        spotter->noise_floor_db[m] = -65.0f;
        spotter->min_curr_db[m] = -65.0f;
        for (size_t b = 0; b < NEARIC_SPOTTER_MIN_BLOCKS; ++b) {
            spotter->min_ring_db[b][m] = -65.0f;
        }
    }
    spotter->noise_floor_seeded = false;
    if (spotter->model_window_frames < 32U || spotter->model_window_frames > NEARIC_SPOTTER_MAX_WINDOW_FRAMES) {
        spotter->model_window_frames = NEARIC_SPOTTER_WINDOW_FRAMES;
    }
    spotter->cooldown_remaining = 0;
    spotter->min_block_frames = 0;
    spotter->min_ring_idx = 0;
    spotter->min_ring_filled = 0;
}

void nearic_wake_spotter_reset_frontend(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL || !spotter->initialized) {
        return;
    }
    spotter_clear_context(spotter);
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
    spotter->model_window_frames = NEARIC_SPOTTER_WINDOW_FRAMES;
    spotter->weights_buf = spotter_alloc_aligned16(NEARIC_WAKE_MAX_WEIGHTS_BYTES);
    spotter->tensor_arena = spotter_alloc_aligned16(NEARIC_SPOTTER_ARENA_BYTES);
    spotter->fft_scratch = (nearic_spotter_fft_scratch_t *)spotter_alloc_fast_aligned16(sizeof(*spotter->fft_scratch));
    if (spotter->weights_buf == NULL || spotter->tensor_arena == NULL || spotter->fft_scratch == NULL) {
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
    free(spotter->fft_scratch);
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

    spotter->tflm_graph_ready = nearic_tflm_bind_model(
        spotter->weights_buf, loaded, spotter->tensor_arena, NEARIC_SPOTTER_ARENA_BYTES);
    if (!spotter->tflm_graph_ready) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t bound_frames = nearic_tflm_input_frames();
    spotter->model_window_frames =
        (bound_frames >= 32U && bound_frames <= NEARIC_SPOTTER_MAX_WINDOW_FRAMES)
            ? (uint16_t)bound_frames
            : NEARIC_SPOTTER_WINDOW_FRAMES;
    spotter_reset_frontend(spotter);
    return ESP_OK;
}

bool nearic_wake_spotter_take_attempt(nearic_wake_spotter_t *spotter,
                                      nearic_spotter_attempt_t *out_attempt)
{
    if (spotter == NULL || out_attempt == NULL || !spotter->pending_attempt.ready) {
        return false;
    }
    *out_attempt = spotter->pending_attempt;
    memset(&spotter->pending_attempt, 0, sizeof(spotter->pending_attempt));
    return true;
}

uint8_t nearic_wake_spotter_current_voice_q2(const nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL || !spotter->initialized || spotter->frames_filled == 0U) {
        return 0U;
    }
    const uint8_t *row = spotter->rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES - 1U];
    uint8_t top[4] = {0, 0, 0, 0};
    /* Mel bins 4..28 span ~250..3800 Hz (core human speech formants, excluding low hum and HF hiss). */
    for (size_t m = 4U; m <= 28U && m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        uint8_t v = row[m];
        for (size_t k = 0; k < 4U; ++k) {
            if (v > top[k]) {
                const uint8_t tmp = top[k];
                top[k] = v;
                v = tmp;
            }
        }
    }
    return (uint8_t)(((uint16_t)top[0] + (uint16_t)top[1] + (uint16_t)top[2] + (uint16_t)top[3] + 2U) / 4U);
}

#define SPOTTER_ZOOM_ARM_SCORE 18U
#define SPOTTER_LOOKBACK_ARM_SCORE 20U
#define SPOTTER_ZOOM_HOLD_FRAMES 6U
/* Coarse scan every 80 ms (stride = 4, 12.5 graph calls/s). The 3 skipped frames stay in
 * rel_q2_history for retroactive lookback (NEARIC_SPOTTER_LOOKBACK_FRAMES). */
#define SPOTTER_COARSE_STRIDE 4U
_Static_assert(SPOTTER_COARSE_STRIDE - 1U <= NEARIC_SPOTTER_LOOKBACK_FRAMES,
               "Every frame skipped between coarse steps must stay eligible for lookback");

/* Residual speaker echo gate while the speaker plays (speaker_active == true). Post-AEC residual
 * echo measures RMS ~15..170 and stays below +7 dB over the frozen per-band room floor, while
 * near-end speech measures RMS ~300..1500. Until near-end voice energy appears, the graph is not
 * called at all. Once it appears, a 240 ms window keeps evaluating through trailing unvoiced
 * consonants (e.g. the final "-t"). Quiet-room sensitivity (+4 dB, speaker idle) is unchanged. */
#define SPOTTER_SPEAKER_MIN_RMS 180U
#define SPOTTER_SPEAKER_MIN_SUST_Q2 28U /* +7.0 dB in 0.25 dB steps */
#define SPOTTER_SPEAKER_VOICE_HANGOVER_FRAMES 12U
#define SPOTTER_SPEAKER_MIN_SUM_SQ \
    ((uint64_t)SPOTTER_SPEAKER_MIN_RMS * (uint64_t)SPOTTER_SPEAKER_MIN_RMS * 320ULL)

static void spotter_record_score(nearic_wake_spotter_t *spotter, uint8_t score)
{
    ++spotter->attempt_eval_frames;
    if (score >= spotter->attempt_peak_score) {
        spotter->attempt_second_score = spotter->attempt_peak_score;
        spotter->attempt_peak_score = score;
    } else if (score > spotter->attempt_second_score) {
        spotter->attempt_second_score = score;
    }
}

static bool spotter_step_fsm(nearic_wake_spotter_t *spotter, uint8_t score, uint8_t coarse_stride)
{
    if (score >= SPOTTER_ZOOM_ARM_SCORE) {
        spotter->zoom_remaining = SPOTTER_ZOOM_HOLD_FRAMES;
    }
    const uint8_t thr = spotter->active_threshold_scaled;
    const uint8_t confirm_thr = thr > 8U ? (uint8_t)(thr - 8U) : thr;
    if (spotter->hit_streak == 0U) {
        if (score >= thr) {
            spotter->hit_streak = 1U;
            spotter->hit_grace = 1U;
            spotter->last_arm_score = score;
        }
        return false;
    }

    const uint16_t avg2 = (uint16_t)(((uint16_t)spotter->last_arm_score + (uint16_t)score + 1U) / 2U);
    const uint8_t soft_confirm = confirm_thr > 8U ? (uint8_t)(confirm_thr - 8U) : confirm_thr;
    if (score >= confirm_thr || (score >= soft_confirm && avg2 >= thr)) {
        return true;
    }
    if (spotter->hit_grace > 0U) {
        /* Bridge one 20 ms stop-consonant closure dip (e.g. before final "-t") without losing hit_streak. */
        --spotter->hit_grace;
    } else {
        spotter->hit_streak = 0U;
        spotter->hit_grace = 0U;
        spotter->eval_phase = (uint8_t)(coarse_stride - 1U);
    }
    return false;
}

static void spotter_complete_trigger(nearic_wake_spotter_t *spotter)
{
    spotter->hit_streak = 0U;
    spotter->hit_grace = 0U;
    spotter->eval_phase = 0U;
    spotter->skipped_frames = 0U;
    spotter->zoom_remaining = 0U;
    spotter->speaker_voice_hangover = 0U;
    spotter->cooldown_remaining = NEARIC_SPOTTER_COOLDOWN_FRAMES;
    spotter_finalize_attempt(spotter, true);
}

bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled)
{
    return nearic_wake_spotter_process_frame_profiled(spotter, pcm_frame, vad_speech, speaker_active, out_score_scaled, NULL);
}

bool nearic_wake_spotter_process_frame_profiled(nearic_wake_spotter_t *spotter,
                                               const int16_t pcm_frame[320],
                                               bool vad_speech,
                                               bool speaker_active,
                                               uint8_t *out_score_scaled,
                                               nearic_spotter_timing_t *timing)
{
    if (timing) *timing = (nearic_spotter_timing_t){0};
    if (out_score_scaled != NULL) {
        *out_score_scaled = 0;
    }
    if (spotter == NULL || !spotter->initialized || !spotter->tflm_graph_ready ||
        spotter->fft_scratch == NULL || pcm_frame == NULL) {
        return false;
    }

    const int64_t start = timing ? esp_timer_get_time() : 0;
    memmove(&spotter->rel_q2_history[0],
            &spotter->rel_q2_history[1],
            (NEARIC_SPOTTER_HISTORY_FRAMES - 1U) * NEARIC_SPOTTER_MEL_BINS);
    extract_40bin_rel_q2(
        spotter, pcm_frame, vad_speech, speaker_active, spotter->rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES - 1U]);
    const int64_t extracted = timing ? esp_timer_get_time() : 0;
    update_tail(spotter);
    if (timing) {
        timing->feature_us = (uint32_t)(extracted - start);
        timing->norm_us = (uint32_t)(esp_timer_get_time() - extracted);
    }
    if (spotter->frames_filled < NEARIC_SPOTTER_HISTORY_FRAMES) {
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
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->vad_hangover = 0;
        spotter->speaker_voice_hangover = 0;
        spotter_reset_attempt(spotter);
        return false;
    }
    if ((!vad_speech && spotter->vad_hangover == 0U) || spotter->frames_filled < 16U) {
        if (spotter->attempt_frames > 0U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->speaker_voice_hangover = 0;
        return false;
    }
    if (!vad_speech && spotter->vad_hangover > 0U) {
        --spotter->vad_hangover;
    }

    uint32_t frame_peak = 0;
    const uint64_t frame_sum_sq = pcm_frame_sum_sq(pcm_frame, &frame_peak);
    spotter_accum_attempt_pcm(spotter, frame_sum_sq, frame_peak, speaker_active);

    const size_t win_frames =
        (spotter->model_window_frames >= 32U && spotter->model_window_frames <= NEARIC_SPOTTER_MAX_WINDOW_FRAMES)
            ? (size_t)spotter->model_window_frames
            : NEARIC_SPOTTER_WINDOW_FRAMES;

    spotter->last_sust_peak_q2 = spotter->tail.sustained_q2[0];
    if (spotter->last_sust_peak_q2 > spotter->attempt_sust_peak_q2) {
        spotter->attempt_sust_peak_q2 = spotter->last_sust_peak_q2;
    }
    if (!speaker_active) {
        spotter->speaker_voice_hangover = 0U;
    } else if (frame_sum_sq >= SPOTTER_SPEAKER_MIN_SUM_SQ ||
               spotter->last_sust_peak_q2 >= SPOTTER_SPEAKER_MIN_SUST_Q2) {
        spotter->speaker_voice_hangover = SPOTTER_SPEAKER_VOICE_HANGOVER_FRAMES;
    } else if (spotter->speaker_voice_hangover > 0U) {
        --spotter->speaker_voice_hangover;
    }
    if (spotter->last_sust_peak_q2 < 16U) { /* +4 dB energy gate even on a skipped frame. */
        if (spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        return false;
    }
    if (speaker_active && spotter->speaker_voice_hangover == 0U &&
        spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
        /* Quiet residual AEC echo: keep the Mel history, call no graph. The first voiced frame
         * evaluates at once (eval_phase == 0); later skipped frames remain eligible for lookback. */
        if (spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        return false;
    }
    /* Adaptive stride: coarse scan every 80 ms (stride=4) both in background and during speaker
     * playback, immediately zooming to 20 ms (stride=1) + retroactively checking the up to 3
     * skipped Mel frames in rel_q2_history (-60, -40, -20 ms) whenever a wake candidate rises. */
    const uint8_t coarse_stride = SPOTTER_COARSE_STRIDE;
    if (spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
        if (spotter->eval_phase > 0U) {
            --spotter->eval_phase;
            if (spotter->skipped_frames < NEARIC_SPOTTER_LOOKBACK_FRAMES) {
                ++spotter->skipped_frames;
            }
            if (spotter->attempt_frames >= 150U) {
                spotter_finalize_attempt(spotter, false);
            }
            return false;
        }
        spotter->eval_phase = (uint8_t)(coarse_stride - 1U);
    } else if (spotter->zoom_remaining > 0U) {
        --spotter->zoom_remaining;
    }

    uint8_t score_now = 0;
    if (!evaluate_window(spotter, win_frames, 0U, &score_now, timing)) {
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        return false;
    }

    if (spotter->skipped_frames > 0U &&
        spotter->hit_streak == 0U &&
        score_now >= SPOTTER_LOOKBACK_ARM_SCORE) {
        for (size_t back = spotter->skipped_frames; back >= 1U; --back) {
            if (spotter->frames_filled >= 16U + back &&
                spotter->tail.sustained_q2[back] >= 16U) {
                uint8_t score_back = 0;
                if (evaluate_window(spotter, win_frames, back, &score_back, timing)) {
                    spotter_record_score(spotter, score_back);
                    if (spotter_step_fsm(spotter, score_back, coarse_stride)) {
                        spotter_record_score(spotter, score_now);
                        if (out_score_scaled != NULL) {
                            *out_score_scaled = score_now >= score_back ? score_now : score_back;
                        }
                        spotter_complete_trigger(spotter);
                        return true;
                    }
                }
            }
        }
    }
    spotter->skipped_frames = 0U;

    spotter_record_score(spotter, score_now);
    if (out_score_scaled != NULL) {
        *out_score_scaled = score_now;
    }
    if (spotter_step_fsm(spotter, score_now, coarse_stride)) {
        spotter_complete_trigger(spotter);
        return true;
    }

    if (spotter->attempt_frames >= 150U) {
        spotter_finalize_attempt(spotter, false);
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
