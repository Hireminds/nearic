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

#define TAIL_FRAMES NEARIC_SPOTTER_TAIL_FRAMES
_Static_assert(TAIL_FRAMES >= 8U && TAIL_FRAMES + 3U <= NEARIC_SPOTTER_HISTORY_FRAMES,
               "Tail contrast must cover every lookback slot and stay inside rel_q2_history");
_Static_assert(sizeof(((nearic_spotter_tail_t *)0)->peak_q2) == NEARIC_SPOTTER_MAX_EVAL_SCORES &&
                   sizeof(((nearic_spotter_tail_t *)0)->sustained_q2) == NEARIC_SPOTTER_MAX_EVAL_SCORES &&
                   sizeof(((nearic_spotter_eval_job_t *)0)->scores) == NEARIC_SPOTTER_MAX_EVAL_SCORES,
               "Every lookback-indexed array holds the current window plus all lookback slots");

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

static void pack_window_snapshot(const uint8_t rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES][NEARIC_SPOTTER_MEL_BINS],
                                 int peak_q2,
                                 size_t win_frames,
                                 size_t lookback,
                                 int8_t *out_mel)
{
    const size_t start = NEARIC_SPOTTER_HISTORY_FRAMES - lookback - win_frames;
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
        int8_t *dst_row = out_mel + f * NEARIC_SPOTTER_MEL_BINS;
        const uint8_t *src_row = rel_q2_history[start + f];
        for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
            dst_row[m] = lut[src_row[m]];
        }
    }
}

static bool evaluate_snapshot_window(const nearic_spotter_eval_job_t *job,
                                     size_t lookback,
                                     int8_t *mel_buf,
                                     uint8_t *score,
                                     nearic_spotter_timing_t *timing)
{
    const int64_t start = timing ? esp_timer_get_time() : 0;
    pack_window_snapshot(job->rel_q2_history, job->peak_q2[lookback], job->win_frames, lookback, mel_buf);
    const int64_t packed = timing ? esp_timer_get_time() : 0;
    const bool ok = nearic_tflm_eval_window(mel_buf, (size_t)job->win_frames * NEARIC_SPOTTER_MEL_BINS, score);
    if (timing) {
        timing->infer_us += (uint32_t)(esp_timer_get_time() - packed);
        ++timing->infer_calls;
        timing->norm_us += (uint32_t)(packed - start);
    }
    return ok;
}

static uint8_t *spotter_alloc_aligned16(size_t bytes)
{
    const size_t aligned_size = (bytes + 15U) & ~((size_t)15U);
    void *ptr = heap_caps_aligned_calloc(16U, 1U, aligned_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        ptr = heap_caps_aligned_calloc(16U, 1U, aligned_size, MALLOC_CAP_8BIT);
    }
    return (uint8_t *)ptr;
}

/* Prefer internal 8-bit SRAM for hot FFT tables and per-frame scratch so bit-reversed butterfly
 * accesses never thrash the 32 KiB DCACHE against PSRAM weights and TFLM tensor_arena. */
static uint8_t *spotter_alloc_fast_aligned16(size_t bytes)
{
    const size_t aligned_size = (bytes + 15U) & ~((size_t)15U);
    void *ptr = heap_caps_aligned_calloc(16U, 1U, aligned_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        return spotter_alloc_aligned16(bytes);
    }
    return (uint8_t *)ptr;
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
    ++spotter->frontend_gen;
    memset(spotter->mel_history, -128, sizeof(spotter->mel_history));
    memset(spotter->rel_q2_history, 0, sizeof(spotter->rel_q2_history));
    memset(spotter->latched_rel_q2, 0, sizeof(spotter->latched_rel_q2));
    memset(spotter->latched_peak_q2, 0, sizeof(spotter->latched_peak_q2));
    memset(spotter->latched_sustained_q2, 0, sizeof(spotter->latched_sustained_q2));
    memset(&spotter->tail, 0, sizeof(spotter->tail));
    spotter->tail.raw[0] = TAIL_FRAMES * NEARIC_SPOTTER_MEL_BINS;
    spotter->tail.sustained[0] = (TAIL_FRAMES - 2U) * NEARIC_SPOTTER_MEL_BINS;
    memset(spotter->prev_pcm, 0, sizeof(spotter->prev_pcm));
    spotter->prev_pcm_valid = false;
    spotter->eval_due = false;
    spotter->latched_eval_due = false;
    spotter->latched_end_of_speech = false;
    spotter->frame_seq = 0;
    spotter->last_client_seq = 0;
    spotter->latched_frame_seq = 0;
    spotter->latched_client_seq = 0;
    spotter->latched_skipped_frames = 0;
    spotter->latched_frames_filled = 0;
    spotter->latched_hit_streak = 0;
    spotter->latched_hit_grace = 0;
    spotter->latched_last_arm_score = 0;
    spotter->latched_zoom_remaining = 0;
    spotter->latched_eval_phase = 0;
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

void nearic_wake_spotter_clear_pending(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL || !spotter->initialized) {
        return;
    }
    ++spotter->frontend_gen;
    spotter->hit_streak = 0U;
    spotter->hit_grace = 0U;
    spotter->last_arm_score = 0U;
    spotter->eval_phase = 0U;
    spotter->skipped_frames = 0U;
    spotter->zoom_remaining = 0U;
    spotter->speaker_voice_hangover = 0U;
    spotter->eval_due = false;
    spotter->latched_eval_due = false;
    spotter->latched_end_of_speech = false;
    spotter_reset_attempt(spotter);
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
/* Coarse scan every 80 ms (stride = 4, 12.5 graph calls/s). The 3 skipped frames plus a 32 ms
 * ESP-AFE double-frame burst stay in rel_q2_history for retroactive lookback
 * (NEARIC_SPOTTER_LOOKBACK_FRAMES). */
#define SPOTTER_COARSE_STRIDE 4U
_Static_assert(SPOTTER_COARSE_STRIDE - 1U + 2U <= NEARIC_SPOTTER_LOOKBACK_FRAMES,
               "Every frame skipped between coarse steps, plus one AFE burst, must stay eligible for lookback");

typedef struct {
    uint8_t hit_streak;
    uint8_t hit_grace;
    uint8_t last_arm_score;
    uint8_t zoom_remaining;
    uint8_t eval_phase;
    uint8_t threshold_scaled;
} spotter_fsm_state_t;

static bool spotter_fsm_step(spotter_fsm_state_t *fsm, uint8_t score, uint8_t coarse_stride)
{
    if (score >= SPOTTER_ZOOM_ARM_SCORE) {
        fsm->zoom_remaining = SPOTTER_ZOOM_HOLD_FRAMES;
    }
    const uint8_t thr = fsm->threshold_scaled;
    const uint8_t confirm_thr = thr > 8U ? (uint8_t)(thr - 8U) : thr;
    if (fsm->hit_streak == 0U) {
        if (score >= thr) {
            fsm->hit_streak = 1U;
            fsm->hit_grace = 1U;
            fsm->last_arm_score = score;
        }
        return false;
    }

    const uint16_t avg2 = (uint16_t)(((uint16_t)fsm->last_arm_score + (uint16_t)score + 1U) / 2U);
    const uint8_t soft_confirm = confirm_thr > 8U ? (uint8_t)(confirm_thr - 8U) : confirm_thr;
    if (score >= confirm_thr || (score >= soft_confirm && avg2 >= thr)) {
        return true;
    }
    if (fsm->hit_grace > 0U) {
        /* Bridge one 20 ms stop-consonant closure dip (e.g. before final "-t") without losing hit_streak. */
        --fsm->hit_grace;
    } else {
        fsm->hit_streak = 0U;
        fsm->hit_grace = 0U;
        fsm->eval_phase = (uint8_t)(coarse_stride - 1U);
    }
    return false;
}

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
    spotter_fsm_state_t fsm = {
        .hit_streak = spotter->hit_streak,
        .hit_grace = spotter->hit_grace,
        .last_arm_score = spotter->last_arm_score,
        .zoom_remaining = spotter->zoom_remaining,
        .eval_phase = spotter->eval_phase,
        .threshold_scaled = spotter->active_threshold_scaled,
    };
    const bool hit = spotter_fsm_step(&fsm, score, coarse_stride);
    spotter->hit_streak = fsm.hit_streak;
    spotter->hit_grace = fsm.hit_grace;
    spotter->last_arm_score = fsm.last_arm_score;
    spotter->zoom_remaining = fsm.zoom_remaining;
    spotter->eval_phase = fsm.eval_phase;
    return hit;
}

static void spotter_complete_trigger(nearic_wake_spotter_t *spotter)
{
    spotter->hit_streak = 0U;
    spotter->hit_grace = 0U;
    spotter->eval_phase = 0U;
    spotter->skipped_frames = 0U;
    spotter->zoom_remaining = 0U;
    spotter->eval_due = false;
    spotter->latched_eval_due = false;
    spotter->latched_end_of_speech = false;
    spotter->speaker_voice_hangover = 0U;
    spotter->cooldown_remaining = NEARIC_SPOTTER_COOLDOWN_FRAMES;
    spotter_finalize_attempt(spotter, true);
}

static void harvest_push_attempt(nearic_wake_spotter_t *spotter, nearic_spotter_push_result_t *out)
{
    if (out != NULL && spotter->pending_attempt.ready) {
        out->has_attempt = nearic_wake_spotter_take_attempt(spotter, &out->attempt);
    }
}

static void save_pre_shift_eval_state(nearic_wake_spotter_t *spotter)
{
    memcpy(spotter->latched_rel_q2, spotter->rel_q2_history, sizeof(spotter->rel_q2_history));
    memcpy(spotter->latched_peak_q2, spotter->tail.peak_q2, sizeof(spotter->tail.peak_q2));
    memcpy(spotter->latched_sustained_q2, spotter->tail.sustained_q2, sizeof(spotter->tail.sustained_q2));
    spotter->latched_frame_seq = spotter->frame_seq;
    spotter->latched_client_seq = spotter->last_client_seq;
    spotter->latched_skipped_frames = spotter->skipped_frames;
    spotter->latched_frames_filled = spotter->frames_filled;
    spotter->latched_hit_streak = spotter->hit_streak;
    spotter->latched_hit_grace = spotter->hit_grace;
    spotter->latched_last_arm_score = spotter->last_arm_score;
    spotter->latched_zoom_remaining = spotter->zoom_remaining;
    spotter->latched_eval_phase = spotter->eval_phase;
}

void nearic_wake_spotter_push_frame(nearic_wake_spotter_t *spotter,
                                    const int16_t pcm_frame[320],
                                    bool vad_speech,
                                    bool speaker_active,
                                    uint16_t ref_rms,
                                    uint32_t client_seq,
                                    bool profile,
                                    nearic_spotter_push_result_t *out)
{
    if (out != NULL) {
        *out = (nearic_spotter_push_result_t){0};
    }
    if (spotter == NULL || !spotter->initialized || !spotter->tflm_graph_ready ||
        spotter->fft_scratch == NULL || pcm_frame == NULL) {
        return;
    }

    /* If Core 0 has not consumed the last armed voiced window yet, preserve its exact unshifted
     * spectrogram in case this incoming frame ends the utterance (trailing silence / echo gate close). */
    const bool had_unlatched_due = spotter->eval_due && !spotter->latched_eval_due;
    if (had_unlatched_due) {
        save_pre_shift_eval_state(spotter);
    }

    const int64_t start = profile ? esp_timer_get_time() : 0;
    memmove(&spotter->rel_q2_history[0],
            &spotter->rel_q2_history[1],
            (NEARIC_SPOTTER_HISTORY_FRAMES - 1U) * NEARIC_SPOTTER_MEL_BINS);
    extract_40bin_rel_q2(
        spotter, pcm_frame, vad_speech, speaker_active, spotter->rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES - 1U]);
    const int64_t extracted = profile ? esp_timer_get_time() : 0;
    update_tail(spotter);
    if (profile && out != NULL) {
        out->feature_us = (uint32_t)(extracted - start);
        out->norm_us = (uint32_t)(esp_timer_get_time() - extracted);
    }
    if (spotter->frames_filled < NEARIC_SPOTTER_HISTORY_FRAMES) {
        ++spotter->frames_filled;
    }
    ++spotter->frame_seq;
    spotter->last_client_seq = client_seq;
    if (out != NULL) {
        out->voice_q2 = nearic_wake_spotter_current_voice_q2(spotter);
    }

    if (vad_speech) {
        spotter->vad_hangover = 6U; /* 120 ms hangover preserves trailing unvoiced stops (-k/-t/-d/-ks) */
    }

    if (spotter->cooldown_remaining > 0U) {
        --spotter->cooldown_remaining;
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->vad_hangover = 0;
        spotter->speaker_voice_hangover = 0;
        spotter->eval_due = false;
        spotter->latched_eval_due = false;
        spotter->latched_end_of_speech = false;
        spotter_reset_attempt(spotter);
        return;
    }
    if ((!vad_speech && spotter->vad_hangover == 0U) || spotter->frames_filled < 16U) {
        if (had_unlatched_due) {
            spotter->latched_eval_due = true;
            spotter->latched_end_of_speech = true;
        } else if (spotter->latched_eval_due) {
            spotter->latched_end_of_speech = true;
        } else if (spotter->attempt_frames > 0U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->speaker_voice_hangover = 0;
        spotter->eval_due = spotter->latched_eval_due;
        if (out != NULL) {
            out->eval_due = spotter->eval_due;
        }
        harvest_push_attempt(spotter, out);
        return;
    }
    if (!vad_speech && spotter->vad_hangover > 0U) {
        --spotter->vad_hangover;
    }

    uint32_t frame_peak = 0;
    const uint64_t frame_sum_sq = pcm_frame_sum_sq(pcm_frame, &frame_peak);
    spotter_accum_attempt_pcm(spotter, frame_sum_sq, frame_peak, speaker_active);

    spotter->last_sust_peak_q2 = spotter->tail.sustained_q2[0];
    if (spotter->last_sust_peak_q2 > spotter->attempt_sust_peak_q2) {
        spotter->attempt_sust_peak_q2 = spotter->last_sust_peak_q2;
    }

    /* Speaker-referenced residual AEC echo gate: never compare residual echo against the quiet
     * room floor (-75 dBFS), which would open on RMS ~20. Require real near-end energy over ref_rms. */
    const uint32_t min_ref_rms = ((uint32_t)ref_rms * NEARIC_SPOTTER_SPEAKER_MIN_REF_RATIO_PCT + 99U) / 100U;
    const uint32_t eff_min_rms = min_ref_rms > NEARIC_SPOTTER_SPEAKER_MIN_RMS
        ? min_ref_rms
        : NEARIC_SPOTTER_SPEAKER_MIN_RMS;
    const uint64_t min_speaker_sum_sq = (uint64_t)eff_min_rms * (uint64_t)eff_min_rms * 320ULL;
    const bool speaker_near_voice = vad_speech && frame_sum_sq >= min_speaker_sum_sq;
    if (!speaker_active) {
        spotter->speaker_voice_hangover = 0U;
    } else if (speaker_near_voice) {
        spotter->speaker_voice_hangover = NEARIC_SPOTTER_SPEAKER_HANGOVER_FRAMES;
    } else if (spotter->speaker_voice_hangover > 0U) {
        --spotter->speaker_voice_hangover;
    }

    uint8_t frame_max_q2 = 0U;
    const uint8_t *cur_row = spotter->rel_q2_history[NEARIC_SPOTTER_HISTORY_FRAMES - 1U];
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        if (cur_row[m] > frame_max_q2) {
            frame_max_q2 = cur_row[m];
        }
    }
    const bool unvoiced_consonant = !vad_speech && frame_sum_sq >= (320ULL * 40ULL * 40ULL) && frame_max_q2 >= 16U;
    const bool frame_has_near_voice = speaker_active ? speaker_near_voice : (vad_speech || unvoiced_consonant);
    if ((had_unlatched_due || spotter->latched_eval_due) && !frame_has_near_voice) {
        /* Do not overwrite an unconsumed real voice window with trailing silence or residual speaker echo. */
        spotter->latched_eval_due = true;
        if (!vad_speech) {
            spotter->latched_end_of_speech = true;
        }
        spotter->eval_due = true;
        if (out != NULL) {
            out->eval_due = true;
        }
        return;
    }

    if (spotter->last_sust_peak_q2 < 16U) { /* +4 dB energy gate even on a skipped frame. */
        if (had_unlatched_due) {
            spotter->latched_eval_due = true;
        }
        if (!spotter->latched_eval_due && spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->eval_due = spotter->latched_eval_due;
        if (out != NULL) {
            out->eval_due = spotter->eval_due;
        }
        harvest_push_attempt(spotter, out);
        return;
    }
    if (speaker_active && spotter->speaker_voice_hangover == 0U &&
        spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
        /* Quiet residual AEC echo: keep the Mel history warm, call no graph. */
        if (had_unlatched_due) {
            spotter->latched_eval_due = true;
        }
        if (!spotter->latched_eval_due && spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
        spotter->eval_phase = 0;
        spotter->skipped_frames = 0;
        spotter->eval_due = spotter->latched_eval_due;
        if (out != NULL) {
            out->eval_due = spotter->eval_due;
        }
        harvest_push_attempt(spotter, out);
        return;
    }

    /* Live speech continues: supersede any earlier latched end-of-utterance window,
     * preserving lookback distance across any brief intermediate quiet frames. */
    if (spotter->latched_eval_due) {
        spotter->skipped_frames = spotter->latched_skipped_frames +
                                  (spotter->frame_seq - spotter->latched_frame_seq);
        spotter->latched_eval_due = false;
        spotter->latched_end_of_speech = false;
        if (spotter->eval_phase > 0U && spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
            --spotter->eval_phase;
        }
        spotter->eval_due = true;
        if (out != NULL) {
            out->eval_due = true;
        }
        return;
    }

    if (had_unlatched_due) {
        /* Core 0 has not picked up the pending evaluation yet: coalesce onto the newest window
         * so the previous window becomes an intermediate lookback slot (or an honest overrun drop). */
        ++spotter->skipped_frames;
        if (spotter->eval_phase > 0U && spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
            --spotter->eval_phase;
        }
        spotter->eval_due = true;
        if (out != NULL) {
            out->eval_due = true;
        }
        return;
    }

    /* Adaptive stride: coarse scan every 80 ms (stride=4) both in background and during speaker
     * playback, immediately zooming to 20 ms (stride=1) + retroactively checking up to
     * NEARIC_SPOTTER_LOOKBACK_FRAMES skipped Mel frames in rel_q2_history whenever a wake candidate rises. */
    if (spotter->hit_streak == 0U && spotter->zoom_remaining == 0U) {
        if (spotter->eval_phase > 0U) {
            --spotter->eval_phase;
            ++spotter->skipped_frames;
            if (spotter->attempt_frames >= 150U) {
                spotter_finalize_attempt(spotter, false);
                harvest_push_attempt(spotter, out);
            }
            return;
        }
        spotter->eval_phase = (uint8_t)(SPOTTER_COARSE_STRIDE - 1U);
    } else if (spotter->zoom_remaining > 0U) {
        --spotter->zoom_remaining;
    }

    spotter->eval_due = true;
    if (out != NULL) {
        out->eval_due = true;
    }
}

bool nearic_wake_spotter_prepare_eval(nearic_wake_spotter_t *spotter,
                                      nearic_spotter_eval_job_t *job,
                                      uint32_t *out_overrun_drops)
{
    if (out_overrun_drops != NULL) {
        *out_overrun_drops = 0U;
    }
    if (spotter == NULL || job == NULL || !spotter->initialized ||
        !spotter->tflm_graph_ready || (!spotter->eval_due && !spotter->latched_eval_due)) {
        return false;
    }
    const uint16_t win_frames =
        (spotter->model_window_frames >= 32U && spotter->model_window_frames <= NEARIC_SPOTTER_MAX_WINDOW_FRAMES)
            ? spotter->model_window_frames
            : (uint16_t)NEARIC_SPOTTER_WINDOW_FRAMES;

    const bool use_latched = spotter->latched_eval_due;
    uint32_t skipped = use_latched ? spotter->latched_skipped_frames : spotter->skipped_frames;
    if (skipped > NEARIC_SPOTTER_LOOKBACK_FRAMES) {
        if (out_overrun_drops != NULL) {
            *out_overrun_drops = skipped - NEARIC_SPOTTER_LOOKBACK_FRAMES;
        }
        skipped = NEARIC_SPOTTER_LOOKBACK_FRAMES;
    }

    if (use_latched) {
        memcpy(job->rel_q2_history, spotter->latched_rel_q2, sizeof(spotter->latched_rel_q2));
        memcpy(job->peak_q2, spotter->latched_peak_q2, sizeof(job->peak_q2));
        memcpy(job->sustained_q2, spotter->latched_sustained_q2, sizeof(job->sustained_q2));
        job->eval_frame_seq = spotter->latched_frame_seq;
        job->client_seq = spotter->latched_client_seq;
        job->frames_filled = spotter->latched_frames_filled;
        job->hit_streak = spotter->latched_hit_streak;
        job->hit_grace = spotter->latched_hit_grace;
        job->last_arm_score = spotter->latched_last_arm_score;
        job->zoom_remaining = spotter->latched_zoom_remaining;
        job->eval_phase = spotter->latched_eval_phase;
        job->was_unarmed = (spotter->latched_hit_streak == 0U);
        job->is_latched = true;
        job->from_latched_end = spotter->latched_end_of_speech;
    } else {
        memcpy(job->rel_q2_history, spotter->rel_q2_history, sizeof(spotter->rel_q2_history));
        memcpy(job->peak_q2, spotter->tail.peak_q2, sizeof(job->peak_q2));
        memcpy(job->sustained_q2, spotter->tail.sustained_q2, sizeof(job->sustained_q2));
        job->eval_frame_seq = spotter->frame_seq;
        job->client_seq = spotter->last_client_seq;
        job->frames_filled = spotter->frames_filled;
        job->hit_streak = spotter->hit_streak;
        job->hit_grace = spotter->hit_grace;
        job->last_arm_score = spotter->last_arm_score;
        job->zoom_remaining = spotter->zoom_remaining;
        job->eval_phase = spotter->eval_phase;
        job->was_unarmed = (spotter->hit_streak == 0U);
        job->is_latched = false;
        job->from_latched_end = false;
        spotter->skipped_frames = 0U;
    }

    job->frontend_gen = spotter->frontend_gen;
    job->win_frames = win_frames;
    job->lookback_count = (uint8_t)skipped;
    job->threshold_scaled = spotter->active_threshold_scaled;
    job->ok = false;
    job->triggered = false;
    job->out_score = 0U;
    job->eval_count = 0U;

    spotter->eval_due = false;
    spotter->latched_eval_due = false;
    spotter->latched_end_of_speech = false;
    return true;
}

static bool lookback_eligible(const nearic_spotter_eval_job_t *job, size_t back)
{
    return back >= 1U && back <= job->lookback_count && back <= NEARIC_SPOTTER_LOOKBACK_FRAMES &&
           job->frames_filled >= 16U + back && job->sustained_q2[back] >= 16U;
}

bool nearic_wake_spotter_run_eval(const nearic_wake_spotter_t *spotter,
                                  nearic_spotter_eval_job_t *job,
                                  nearic_spotter_timing_t *timing)
{
    if (spotter == NULL || job == NULL || !spotter->initialized || !spotter->tflm_graph_ready) {
        return false;
    }
    if (job->lookback_count > NEARIC_SPOTTER_LOOKBACK_FRAMES) {
        job->lookback_count = (uint8_t)NEARIC_SPOTTER_LOOKBACK_FRAMES;
    }
    job->eval_count = 0U;
    uint8_t score_now = 0;
    if (!evaluate_snapshot_window(job, 0U, job->packed_mel, &score_now, timing)) {
        job->ok = false;
        return false;
    }

    const bool now_at_threshold = score_now >= job->threshold_scaled;
    if (job->lookback_count > 0U &&
        job->was_unarmed &&
        (score_now >= SPOTTER_LOOKBACK_ARM_SCORE || now_at_threshold)) {
        const spotter_fsm_state_t base = {
            .hit_streak = job->hit_streak,
            .hit_grace = job->hit_grace,
            .last_arm_score = job->last_arm_score,
            .zoom_remaining = job->zoom_remaining,
            .eval_phase = job->eval_phase,
            .threshold_scaled = job->threshold_scaled,
        };
        /* Neighbour-first confirmation: a window already at threshold needs only its -20 ms
         * predecessor to confirm the series, one graph call instead of replaying every slot. */
        bool back1_done = false;
        bool back1_ok = false;
        uint8_t score_back1 = 0;
        if (now_at_threshold && lookback_eligible(job, 1U)) {
            back1_done = true;
            back1_ok = evaluate_snapshot_window(job, 1U, job->packed_mel, &score_back1, timing);
            if (back1_ok) {
                spotter_fsm_state_t sim = base;
                if (spotter_fsm_step(&sim, score_back1, SPOTTER_COARSE_STRIDE) ||
                    spotter_fsm_step(&sim, score_now, SPOTTER_COARSE_STRIDE)) {
                    job->scores[0] = score_back1;
                    job->scores[1] = score_now;
                    job->eval_count = 2U;
                    job->out_score = score_now >= score_back1 ? score_now : score_back1;
                    job->triggered = true;
                    job->ok = true;
                    return true;
                }
            }
        }

        /* Narrow peaks between 80 ms steps: replay the older slots chronologically (-N .. -20 ms),
         * reusing the cached -20 ms score so no window is evaluated twice. */
        spotter_fsm_state_t sim = base;
        for (size_t back = job->lookback_count; back >= 1U; --back) {
            if (!lookback_eligible(job, back)) {
                continue;
            }
            uint8_t score_back = 0;
            bool ok;
            if (back == 1U && back1_done) {
                ok = back1_ok;
                score_back = score_back1;
            } else {
                ok = evaluate_snapshot_window(job, back, job->packed_mel, &score_back, timing);
            }
            if (!ok) {
                continue;
            }
            job->scores[job->eval_count++] = score_back;
            if (spotter_fsm_step(&sim, score_back, SPOTTER_COARSE_STRIDE)) {
                job->scores[job->eval_count++] = score_now;
                job->out_score = score_now >= score_back ? score_now : score_back;
                job->triggered = true;
                job->ok = true;
                return true;
            }
        }
    }

    job->scores[job->eval_count++] = score_now;
    job->out_score = score_now;
    job->ok = true;
    return true;
}

bool nearic_wake_spotter_commit_eval(nearic_wake_spotter_t *spotter,
                                     const nearic_spotter_eval_job_t *job,
                                     uint8_t *out_score_scaled,
                                     nearic_spotter_attempt_t *out_attempt,
                                     bool *out_has_attempt,
                                     bool *out_more_due)
{
    if (out_score_scaled != NULL) {
        *out_score_scaled = 0U;
    }
    if (out_has_attempt != NULL) {
        *out_has_attempt = false;
    }
    if (out_more_due != NULL) {
        *out_more_due = false;
    }
    if (spotter == NULL || job == NULL || !spotter->initialized ||
        job->frontend_gen != spotter->frontend_gen) {
        return false;
    }
    /* Preserve legacy mel_history snapshot visibility for diagnostics/tests. */
    memcpy(spotter->mel_history,
           job->packed_mel,
           (size_t)job->win_frames * NEARIC_SPOTTER_MEL_BINS);

    if (!job->ok || job->eval_count == 0U) {
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->skipped_frames = 0;
        spotter->zoom_remaining = 0;
        spotter->eval_due = false;
        spotter->latched_eval_due = false;
        return false;
    }

    if (job->is_latched) {
        /* Reconstruct the FSM state of the latched pre-silence/pre-gate window before replaying its scores. */
        spotter->hit_streak = job->hit_streak;
        spotter->hit_grace = job->hit_grace;
        spotter->last_arm_score = job->last_arm_score;
        spotter->zoom_remaining = job->zoom_remaining;
        spotter->eval_phase = job->eval_phase;
    }

    for (uint8_t i = 0; i < job->eval_count; ++i) {
        const uint8_t s = job->scores[i];
        spotter_record_score(spotter, s);
        if (spotter_step_fsm(spotter, s, SPOTTER_COARSE_STRIDE)) {
            if ((uint8_t)(i + 1U) < job->eval_count) {
                spotter_record_score(spotter, job->scores[i + 1U]);
            }
            if (out_score_scaled != NULL) {
                *out_score_scaled = job->out_score;
            }
            spotter_complete_trigger(spotter);
            if (out_attempt != NULL && out_has_attempt != NULL && spotter->pending_attempt.ready) {
                *out_has_attempt = nearic_wake_spotter_take_attempt(spotter, out_attempt);
            }
            return true;
        }
    }

    if (out_score_scaled != NULL) {
        *out_score_scaled = job->out_score;
    }
    if (job->is_latched) {
        /* A post-window quiet/echo frame already followed the latched window and it did not trigger. */
        spotter->hit_streak = 0;
        spotter->hit_grace = 0;
        spotter->eval_phase = 0;
        spotter->zoom_remaining = 0;
        if (job->from_latched_end && spotter->attempt_frames > 0U && !spotter->eval_due) {
            spotter_finalize_attempt(spotter, false);
        } else if (spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
    } else {
        if (!spotter->eval_due && !spotter->latched_eval_due &&
            (spotter->hit_streak > 0U || spotter->zoom_remaining > 0U) &&
            spotter->skipped_frames > 0U) {
            /* A new frame arrived in rel_q2_history while TFLM was running and candidate zoom is now armed. */
            if (spotter->hit_streak == 0U && spotter->zoom_remaining > 0U) {
                --spotter->zoom_remaining;
            }
            --spotter->skipped_frames;
            spotter->eval_due = true;
        }
        if (spotter->attempt_frames >= 150U) {
            spotter_finalize_attempt(spotter, false);
        }
    }
    if (out_attempt != NULL && out_has_attempt != NULL && spotter->pending_attempt.ready) {
        *out_has_attempt = nearic_wake_spotter_take_attempt(spotter, out_attempt);
    }
    if (out_more_due != NULL) {
        *out_more_due = spotter->eval_due || spotter->latched_eval_due;
    }
    return false;
}

bool nearic_wake_spotter_process_frame_ref_profiled(nearic_wake_spotter_t *spotter,
                                                    const int16_t pcm_frame[320],
                                                    bool vad_speech,
                                                    bool speaker_active,
                                                    uint16_t ref_rms,
                                                    uint8_t *out_score_scaled,
                                                    nearic_spotter_timing_t *timing)
{
    if (timing != NULL) {
        *timing = (nearic_spotter_timing_t){0};
    }
    if (out_score_scaled != NULL) {
        *out_score_scaled = 0U;
    }
    if (spotter == NULL) {
        return false;
    }
    nearic_spotter_push_result_t pushed = {0};
    nearic_wake_spotter_push_frame(spotter, pcm_frame, vad_speech, speaker_active, ref_rms, 0U, timing != NULL, &pushed);
    if (pushed.has_attempt) {
        /* Keep pending_attempt available for callers of the single-thread API via take_attempt(). */
        spotter->pending_attempt = pushed.attempt;
    }
    if (timing != NULL) {
        timing->feature_us = pushed.feature_us;
        timing->norm_us = pushed.norm_us;
    }
    if (!pushed.eval_due) {
        return false;
    }
    nearic_spotter_eval_job_t job;
    if (!nearic_wake_spotter_prepare_eval(spotter, &job, NULL)) {
        return false;
    }
    (void)nearic_wake_spotter_run_eval(spotter, &job, timing);
    return nearic_wake_spotter_commit_eval(spotter, &job, out_score_scaled, NULL, NULL, NULL);
}

bool nearic_wake_spotter_process_frame_profiled(nearic_wake_spotter_t *spotter,
                                               const int16_t pcm_frame[320],
                                               bool vad_speech,
                                               bool speaker_active,
                                               uint8_t *out_score_scaled,
                                               nearic_spotter_timing_t *timing)
{
    return nearic_wake_spotter_process_frame_ref_profiled(
        spotter, pcm_frame, vad_speech, speaker_active, 0U, out_score_scaled, timing);
}

bool nearic_wake_spotter_process_frame_ex(nearic_wake_spotter_t *spotter,
                                          const int16_t pcm_frame[320],
                                          bool vad_speech,
                                          bool speaker_active,
                                          uint8_t *out_score_scaled)
{
    return nearic_wake_spotter_process_frame_ref_profiled(
        spotter, pcm_frame, vad_speech, speaker_active, 0U, out_score_scaled, NULL);
}

bool nearic_wake_spotter_process_frame(nearic_wake_spotter_t *spotter,
                                       const int16_t pcm_frame[320],
                                       bool vad_speech,
                                       uint8_t *out_score_scaled)
{
    return nearic_wake_spotter_process_frame_ref_profiled(
        spotter, pcm_frame, vad_speech, false, 0U, out_score_scaled, NULL);
}
