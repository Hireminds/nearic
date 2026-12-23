#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "wake_spotter.h"
#include "esp_timer.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int64_t clock_us;
int64_t esp_timer_get_time(void) { return ++clock_us; }

static bool g_fail_psram, g_fail_internal;
static int g_fail_after_success = -1;
static unsigned g_alloc_internal_calls, g_alloc_psram_calls, g_alloc_any8_calls;
static size_t g_alloc_internal_bytes, g_alloc_psram_bytes;

void *heap_caps_aligned_calloc(size_t alignment, size_t n, size_t size, unsigned caps)
{
    assert(alignment == 16U && n == 1U && size > 0U && (size & 15U) == 0U);
    if (caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        ++g_alloc_internal_calls;
        if (g_fail_internal) return NULL;
    } else if (caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        ++g_alloc_psram_calls;
        if (g_fail_psram) return NULL;
    } else {
        assert(caps == MALLOC_CAP_8BIT);
        ++g_alloc_any8_calls;
    }
    if (g_fail_after_success == 0) {
        return NULL;
    }
    void *ptr = NULL;
    assert(posix_memalign(&ptr, alignment, size) == 0 && ptr != NULL);
    assert(((uintptr_t)ptr & 15U) == 0U);
    memset(ptr, 0, size);
    if (caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        g_alloc_internal_bytes += size;
    } else if (caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        g_alloc_psram_bytes += size;
    }
    if (g_fail_after_success > 0) {
        --g_fail_after_success;
    }
    return ptr;
}

/* Reference calculation over a complete 32-frame tail, independent of incremental updates. */
static void check_tail(const nearic_wake_spotter_t *s)
{
    for (size_t back = 0; back <= NEARIC_SPOTTER_LOOKBACK_FRAMES; ++back) {
        uint16_t raw[201] = {0}, sustained[201] = {0};
        const size_t end = NEARIC_SPOTTER_HISTORY_FRAMES - back;
        for (size_t f = end - 32U; f < end; ++f) {
            for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
                const uint8_t v = s->rel_q2_history[f][m];
                assert(v <= 200);
                ++raw[v];
                if (f >= end - 30U) {
                    unsigned sum = v + s->rel_q2_history[f-1][m] + s->rel_q2_history[f-2][m];
                    ++sustained[(sum + 1U) / 3U];
                }
            }
        }
        if (!back) {
            assert(!memcmp(raw, s->tail.raw, sizeof(raw)));
            assert(!memcmp(sustained, s->tail.sustained, sizeof(sustained)));
        }
        unsigned a = 0, b = 0;
        for (int v = 200; v >= 0; --v) {
            a += raw[v];
            b += sustained[v];
            assert((a >= 16) == (s->tail.peak_q2[back] >= v));
            assert((b >= 12) == (s->tail.sustained_q2[back] >= v));
        }
    }
}

static bool g_stub_bound = false;
static const uint8_t *g_bound_last_byte;
static uint8_t g_bound_tail;
static uint8_t g_stub_next_prob = 0;
static unsigned g_eval_calls = 0;
static size_t g_stub_input_frames = NEARIC_SPOTTER_WINDOW_FRAMES;
static int8_t g_last_window[NEARIC_SPOTTER_MAX_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS];
/* Optional per-call score script (consumed in call order) and captured windows of scripted calls. */
static const uint8_t *g_score_script;
static size_t g_score_script_len, g_score_script_pos;
static int8_t g_script_windows[4][NEARIC_SPOTTER_MAX_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS];

size_t nearic_tflm_input_frames(void)
{
    return g_stub_input_frames;
}

bool nearic_tflm_bind_model(const uint8_t *weights, size_t weights_len, uint8_t *arena, size_t arena_len)
{
    if (weights == NULL || weights_len < NEARIC_WAKE_MIN_WEIGHTS_BYTES ||
        arena == NULL || arena_len < 16384U || ((uintptr_t)arena & 15U) != 0U ||
        memcmp(weights + 4, "TFL3", 4) != 0) {
        g_stub_bound = false;
        return false;
    }
    assert(!g_stub_bound);
    g_bound_last_byte = &weights[weights_len - 1U];
    g_bound_tail = weights[weights_len - 1U];
    g_stub_bound = true;
    return true;
}

bool nearic_tflm_eval_window(const int8_t *mel_flat, size_t elem_count, uint8_t *out_prob_scaled)
{
    const size_t expected = g_stub_input_frames * NEARIC_SPOTTER_MEL_BINS;
    if (!g_stub_bound || mel_flat == NULL || elem_count != expected) {
        return false;
    }
    memcpy(g_last_window, mel_flat, expected);
    ++g_eval_calls;
    uint8_t prob = g_stub_next_prob;
    if (g_score_script != NULL) {
        assert(g_score_script_pos < g_score_script_len);
        if (g_score_script_pos < 4U) memcpy(g_script_windows[g_score_script_pos], mel_flat, expected);
        prob = g_score_script[g_score_script_pos++];
    }
    if (out_prob_scaled != NULL) {
        *out_prob_scaled = prob;
    }
    return true;
}

void nearic_tflm_release(void)
{
    if (g_stub_bound) {
        assert(*g_bound_last_byte == g_bound_tail);
    }
    g_stub_bound = false;
}

static void fill_sine_pcm(int16_t pcm[320], float freq_hz, float amp, float *phase)
{
    const float step = (2.0f * (float)M_PI * freq_hz) / 16000.0f;
    for (size_t i = 0; i < 320U; ++i) {
        pcm[i] = (int16_t)(sinf(*phase) * amp);
        *phase += step;
    }
}

/* Uniform white noise in [-amp, amp]: RMS = amp / sqrt(3). */
static void fill_noise_pcm(int16_t pcm[320], int amp, uint32_t *lcg)
{
    for (size_t i = 0; i < 320U; ++i) {
        *lcg = *lcg * 1664525U + 1013904223U;
        pcm[i] = (int16_t)((int32_t)((*lcg >> 8) % (uint32_t)(2 * amp + 1)) - amp);
    }
}

static uint32_t frame_rms(const int16_t pcm[320])
{
    uint64_t sq = 0;
    for (size_t i = 0; i < 320U; ++i) sq += (uint64_t)((int32_t)pcm[i] * (int32_t)pcm[i]);
    return (uint32_t)sqrt((double)sq / 320.0);
}

/* 80 ms coarse stride skips 3 frames, and one 32 ms ESP-AFE burst can deliver 2 more before Core 0
 * wakes; all of them stay in the 64 + 5 frame history for lookback. */
_Static_assert(NEARIC_SPOTTER_LOOKBACK_FRAMES == 5U, "5-frame retroactive lookback");
_Static_assert(NEARIC_SPOTTER_HISTORY_FRAMES == 69U, "64-frame window + 5 lookback frames");
_Static_assert(NEARIC_SPOTTER_MAX_EVAL_SCORES == 6U, "current window + 5 lookback scores");
_Static_assert(NEARIC_SPOTTER_TAIL_FRAMES >= 8U, "tail contrast covers every lookback slot");

/* Push n voiced frames before Core 0 wakes, then prepare one evaluation job. */
static void push_voiced_burst(nearic_wake_spotter_t *spotter, unsigned n, uint32_t first_seq, uint16_t ref_rms,
                              float *phase, nearic_spotter_eval_job_t *job, uint32_t *overrun)
{
    int16_t pcm[320];
    for (unsigned i = 0; i < n; ++i) {
        nearic_spotter_push_result_t pr;
        fill_sine_pcm(pcm, 660.0f, 2500.0f, phase);
        nearic_wake_spotter_push_frame(spotter, pcm, true, true, ref_rms, first_seq + i, false, &pr);
        assert(pr.eval_due);
    }
    assert(nearic_wake_spotter_prepare_eval(spotter, job, overrun));
    assert(job->client_seq == first_seq + n - 1U && !job->is_latched);
}

int main(int argc, char **argv)
{
    g_fail_psram = argc == 2 && !strcmp(argv[1], "--fail-psram");
    g_fail_internal = argc == 2 && !strcmp(argv[1], "--fail-internal");

    FILE *fp = fopen("firmware/main/models/wake_nearic_default.tflite", "rb");
    assert(fp != NULL);
    static uint8_t builtin_nearic[58768];
    assert(fread(builtin_nearic, 1, sizeof(builtin_nearic), fp) == sizeof(builtin_nearic));
    fclose(fp);

    nearic_wake_store_hal_t hal = {
        .builtin_nearic_weights = builtin_nearic,
        .builtin_nearic_size = sizeof(builtin_nearic),
    };
    nearic_wake_word_store_t store;
    assert(nearic_wake_word_store_init(&store, &hal) == ESP_OK);

    nearic_wake_spotter_t spotter;
    assert(nearic_wake_spotter_init(&spotter, &store) == ESP_OK);
    assert(spotter.tflm_graph_ready && g_stub_bound);
    assert(spotter.fft_scratch != NULL && (((uintptr_t)spotter.fft_scratch & 15U) == 0U));
    assert(g_alloc_internal_calls == 5U);
    if (!g_fail_internal) {
        /* 4 static FFT/Mel tables (~5.0 KiB) + per-frame FFT scratch (~6.0 KiB) <= 12 KiB internal SRAM. */
        assert(g_alloc_internal_bytes == 4992U + ((sizeof(nearic_spotter_fft_scratch_t) + 15U) & ~(size_t)15U));
        assert(g_alloc_internal_bytes <= 12U * 1024U);
        assert(g_alloc_psram_calls == 2U);
    } else {
        assert(g_alloc_internal_bytes == 0U);
        assert(g_alloc_psram_calls == 7U);
    }
    if (g_fail_psram) {
        assert(g_alloc_psram_bytes == 0U && g_alloc_any8_calls == (g_fail_internal ? 7U : 2U));
    } else {
        assert(g_alloc_psram_bytes >= NEARIC_WAKE_MAX_WEIGHTS_BYTES + NEARIC_SPOTTER_ARENA_BYTES);
    }

    /* 1. Verify 512-pt Hann FFT log-mel frontend separates low (420 Hz) vs high (3800 Hz) formants! */
    int16_t silence[320] = {0};
    for (int i = 0; i < 16; ++i) {
        assert(!nearic_wake_spotter_process_frame(&spotter, silence, false, NULL));
    }

    int16_t tone[320];
    float phase = 0.0f;
    g_stub_next_prob = 10;
    const unsigned eval_before_low = g_eval_calls;
    for (int i = 0; i < 8; ++i) {
        fill_sine_pcm(tone, 420.0f, 12000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    /* Background low-probability speech uses 80 ms coarse stride (2 of 8 frames -> 25% TFLM load!). */
    assert(g_eval_calls - eval_before_low == 2);
    const int8_t *last_mel = &g_last_window[(g_stub_input_frames - 1U) * NEARIC_SPOTTER_MEL_BINS];
    int low_peak = -128, high_peak = -128;
    for (size_t b = 2; b <= 8; ++b) {
        if ((int)last_mel[b] > low_peak) low_peak = (int)last_mel[b];
    }
    for (size_t b = 26; b <= 35; ++b) {
        if ((int)last_mel[b] > high_peak) high_peak = (int)last_mel[b];
    }
    assert(low_peak > high_peak + 80);

    for (int i = 0; i < 6; ++i) {
        fill_sine_pcm(tone, 3800.0f, 12000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    /* Ensure latest frame was evaluated so g_last_window reflects 3800 Hz. */
    spotter.eval_phase = 0;
    fill_sine_pcm(tone, 3800.0f, 12000.0f, &phase);
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    low_peak = -128;
    high_peak = -128;
    for (size_t b = 2; b <= 8; ++b) {
        if ((int)last_mel[b] > low_peak) low_peak = (int)last_mel[b];
    }
    for (size_t b = 26; b <= 35; ++b) {
        if ((int)last_mel[b] > high_peak) high_peak = (int)last_mel[b];
    }
    assert(high_peak > low_peak + 80);

    /* 2. Verify 2-frame hit streak (immediate 20 ms confirmation on frame 2!) & 45-frame refractory cooldown! */
    spotter.eval_phase = 0;
    g_stub_next_prob = 90;
    uint8_t score = 0;
    const unsigned eval_before_hit = g_eval_calls;
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, &score) && score == 90);
    assert(nearic_wake_spotter_process_frame(&spotter, tone, true, &score) && score == 90);
    assert(g_eval_calls - eval_before_hit == 2);
    /* Cooldown suppresses immediate re-triggers for 45 frames (900 ms). */
    for (size_t c = 0; c < NEARIC_SPOTTER_COOLDOWN_FRAMES; ++c) {
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    /* Trailing unvoiced consonant hangover: frame 1 has vad=true, frame 2 has vad=false -> still confirms! */
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    assert(nearic_wake_spotter_process_frame(&spotter, tone, false, NULL));

    /* 3. Verify broadband room-hiss gate, speaker-echo noise-floor freeze & far-field normalization! */
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    uint32_t lcg = 0x12345678U;
    for (int i = 0; i < 30; ++i) {
        for (size_t s = 0; s < 320U; ++s) {
            lcg = lcg * 1664525U + 1013904223U;
            tone[s] = (int16_t)(((int32_t)(lcg >> 16) % 49) - 24);
        }
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, false, false, NULL));
    }
    /* Stationary broadband room hiss below +5.5 dB vocal gate skips TFLM completely even if VAD flickers. */
    const unsigned eval_before_hiss = g_eval_calls;
    for (int i = 0; i < 6; ++i) {
        for (size_t s = 0; s < 320U; ++s) {
            lcg = lcg * 1664525U + 1013904223U;
            tone[s] = (int16_t)(((int32_t)(lcg >> 16) % 49) - 24);
        }
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    assert(g_eval_calls == eval_before_hiss);

    float floor_before_echo[NEARIC_SPOTTER_MEL_BINS];
    memcpy(floor_before_echo, spotter.noise_floor_db, sizeof(floor_before_echo));
    g_stub_next_prob = 10;
    spotter.eval_phase = 0;
    spotter.zoom_remaining = 0;
    const unsigned eval_before_spk = g_eval_calls;
    for (int i = 0; i < 24; ++i) {
        fill_sine_pcm(tone, 900.0f, 6000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, true, NULL));
    }
    /* During speaker playback (speaker_active=true), loud near-end voice (RMS ~4200 >= 180) passes the
     * residual echo gate and low-score frames scan at 80 ms stride (6 of 24 frames) for barge-in. */
    assert(g_eval_calls - eval_before_spk == 6);
    assert(spotter.speaker_voice_hangover == 12U);
    assert(nearic_wake_spotter_current_voice_q2(&spotter) >= 44U);
    for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) {
        assert(spotter.noise_floor_db[m] <= floor_before_echo[m] + 1e-4f);
    }

    /* Far-field low-amplitude speech (amp = 150 over settled room floor) still produces full formant contrast. */
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    for (int i = 0; i < 20; ++i) {
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, silence, false, false, NULL));
    }
    for (int i = 0; i < 16; ++i) {
        fill_sine_pcm(tone, 420.0f, 150.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    low_peak = -128;
    high_peak = -128;
    for (size_t b = 2; b <= 8; ++b) {
        if ((int)last_mel[b] > low_peak) low_peak = (int)last_mel[b];
    }
    for (size_t b = 26; b <= 35; ++b) {
        if ((int)last_mel[b] > high_peak) high_peak = (int)last_mel[b];
    }
    assert(low_peak > high_peak + 80);

    /* 4. Loud broadband noise starting after a quiet boot adapts via 2-block Minimum Statistics even
     * while VAD stays true continuously, and loud leading speech does not crush wake-word contrast. */
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    for (int i = 0; i < 8; ++i) {
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, silence, false, false, NULL));
    }
    const float quiet_bin10 = spotter.noise_floor_db[10];
    g_stub_next_prob = 5;
    for (int i = 0; i < 70; ++i) {
        for (size_t s = 0; s < 320U; ++s) {
            lcg = lcg * 1664525U + 1013904223U;
            tone[s] = (int16_t)(((int32_t)(lcg >> 16) % 801) - 400);
        }
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    assert(spotter.noise_floor_db[10] > quiet_bin10 + 15.0f);

    check_tail(&spotter);

    /* Loud prefix word in frames 0..16 followed by softer 420 Hz formant in tail 32 frames. */
    for (int i = 0; i < 17; ++i) {
        fill_sine_pcm(tone, 1800.0f, 14000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    for (int i = 0; i < 32; ++i) {
        fill_sine_pcm(tone, 420.0f, 900.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    low_peak = -128;
    for (size_t b = 2; b <= 8; ++b) {
        if ((int)last_mel[b] > low_peak) low_peak = (int)last_mel[b];
    }
    assert(low_peak > 80);

    /* 5. Hysteresis + 1-frame stop-consonant grace confirms [90, 12, 78] while rejecting isolated [90, 12, 15]
     * and two-frame dip [90, 12, 12, 78]. */
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    for (int i = 0; i < 20; ++i) {
        fill_sine_pcm(tone, 420.0f, 2000.0f, &phase);
        g_stub_next_prob = 0;
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    /* Ensure next frame lands on eval_phase == 0: 2-frame dip [90, 12, 12, 78] must NOT confirm! */
    spotter.eval_phase = 0;
    spotter.hit_streak = 0;
    g_stub_next_prob = 90;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    g_stub_next_prob = 12;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    assert(spotter.hit_streak == 1 && spotter.hit_grace == 0);
    g_stub_next_prob = 12;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    assert(spotter.hit_streak == 0);
    g_stub_next_prob = 78;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));

    /* Single 20 ms stop-consonant dip [90, 12, 78] DOES confirm! */
    spotter.eval_phase = 0;
    spotter.hit_streak = 0;
    g_stub_next_prob = 90;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    g_stub_next_prob = 12;
    assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    g_stub_next_prob = 78;
    assert(nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    nearic_spotter_attempt_t att = {0};
    assert(nearic_wake_spotter_take_attempt(&spotter, &att));
    assert(att.ready && att.triggered && att.peak_score == 90 && att.second_score == 90 && att.clean_rms > 0);
    assert(!nearic_wake_spotter_take_attempt(&spotter, &att));

    /* 6. Verify 64-frame (1280 ms) 2.x model binding, instant 20 ms zoom, retroactive lookback on skipped
     * coarse frame, and missed-attempt diagnostic harvest on VAD silence! */
    g_stub_input_frames = 64U;
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    assert(spotter.model_window_frames == 64U);
    for (int i = 0; i < 16; ++i) {
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, silence, false, false, NULL));
    }
    g_stub_next_prob = 64; /* >= 18 arms instant 20 ms stride-1 zoom */
    for (int i = 0; i < 10; ++i) {
        fill_sine_pcm(tone, 420.0f, 1800.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL));
    }
    for (int i = 0; i < 8; ++i) {
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, silence, false, false, NULL));
    }
    assert(nearic_wake_spotter_take_attempt(&spotter, &att));
    assert(att.ready && !att.triggered && att.peak_score == 64 && att.eval_frames >= 10U);

    /* A rising candidate during playback rechecks the preceding skipped frame. */
    for (int i = 0; i < 20; ++i) {
        fill_sine_pcm(tone, 420.0f, 1800.0f, &phase);
        g_stub_next_prob = 5;
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, true, true, NULL));
    }
    /* Force next frame to be skipped (eval_phase = 1), then next frame evaluated with lookback! */
    spotter.eval_phase = 1;
    spotter.zoom_remaining = 0;
    spotter.hit_streak = 0;
    spotter.skipped_frames = 0;
    fill_sine_pcm(tone, 420.0f, 1800.0f, &phase);
    /* Compare the later lookback input to an immediate inference on this same frame. */
    nearic_wake_spotter_t immediate = spotter;
    immediate.eval_phase = 0;
    assert(!nearic_wake_spotter_process_frame_ex(&immediate, tone, true, true, NULL));
    int8_t expected[sizeof(g_last_window)];
    memcpy(expected, g_last_window, sizeof(expected));

    nearic_spotter_timing_t timing;
    assert(!clock_us); /* unprofiled processing does not read the timer */
    memset(spotter.mel_history, 42, sizeof(spotter.mel_history));
    assert(!nearic_wake_spotter_process_frame_profiled(&spotter, tone, true, true, NULL, &timing));
    assert(spotter.skipped_frames == 1 && spotter.last_sust_peak_q2 >= 16);
    assert(timing.feature_us == 1 && timing.norm_us == 1 && !timing.infer_calls && !timing.infer_us);
    for (size_t f = 0; f < g_stub_input_frames; ++f)
        for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m)
            assert(spotter.mel_history[f][m] == 42);
    check_tail(&spotter);
    fill_sine_pcm(tone, 420.0f, 1800.0f, &phase);
    g_stub_next_prob = 88; /* coarse frame hits 88 -> retroactively evaluates skipped frame + confirms immediately! */
    assert(nearic_wake_spotter_process_frame_profiled(&spotter, tone, true, true, &score, &timing));
    assert(score == 88 && timing.feature_us == 1 && timing.norm_us == 3);
    assert(timing.infer_calls == 2 && timing.infer_us == 2);
    assert(!memcmp(g_last_window, expected, sizeof(expected)));
    check_tail(&spotter);

    /* Verify both histograms and both lookback windows during silence, cooldown, VAD,
     * alternating speech levels and reload. A silent coarse step still resets the gate. */
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    check_tail(&spotter);
    for (unsigned t = 0; t < 320; ++t) {
        for (size_t k = 0; k < 320; ++k) {
            lcg = lcg * 1664525U + 1013904223U;
            tone[k] = t < 32 ? 0 : (int16_t)((int)(lcg >> 16) - 32768) / (1 << ((t / 3) % 11));
        }
        if (t == 31) spotter.eval_phase = 1;
        g_stub_next_prob = (t % 97 < 2) ? 90 : 4;
        (void)nearic_wake_spotter_process_frame_ex(&spotter, tone, t >= 31 && t % 17 != 0, t % 35 > 5, NULL);
        if (t == 31) assert(!spotter.eval_phase && !spotter.skipped_frames);
        check_tail(&spotter);
    }

    /* A gap in the frame sequence clears the audio context, never the room noise floor or the
     * cooldown. The copies share weights and arena with the original and are never deinitialised. */
    g_stub_next_prob = 4;
    nearic_wake_spotter_t a = spotter, b = spotter;
    float phase_b = 0.3f;
    for (int i = 0; i < 20; ++i) {
        fill_sine_pcm(tone, 3800.0f, 9000.0f, &phase);
        (void)nearic_wake_spotter_process_frame_ex(&a, tone, true, true, NULL);
        fill_sine_pcm(tone, 420.0f, 9000.0f, &phase_b);
        (void)nearic_wake_spotter_process_frame_ex(&b, tone, true, true, NULL);
    }
    a.hit_streak = a.hit_grace = a.zoom_remaining = a.skipped_frames = a.vad_hangover = 1;
    a.speaker_voice_hangover = 9;
    a.eval_phase = 1;
    a.attempt_frames = 12;
    a.pending_attempt.ready = true;
    a.cooldown_remaining = 5;
    assert(a.frames_filled == NEARIC_SPOTTER_HISTORY_FRAMES && a.prev_pcm_valid);
    float floor_db[NEARIC_SPOTTER_MEL_BINS], ring_db[NEARIC_SPOTTER_MIN_BLOCKS][NEARIC_SPOTTER_MEL_BINS];
    memcpy(floor_db, a.noise_floor_db, sizeof(floor_db));
    memcpy(ring_db, a.min_ring_db, sizeof(ring_db));
    const bool seeded = a.noise_floor_seeded;
    const uint8_t ring_filled = a.min_ring_filled;
    nearic_wake_spotter_reset_frontend(&a);
    nearic_wake_spotter_reset_frontend(&b);
    nearic_wake_spotter_reset_frontend(NULL);
    assert(!a.frames_filled && !a.prev_pcm_valid && !a.hit_streak && !a.hit_grace && !a.zoom_remaining);
    assert(!a.skipped_frames && !a.vad_hangover && !a.eval_phase && !a.attempt_frames && !a.pending_attempt.ready);
    assert(!a.speaker_voice_hangover);
    assert(a.cooldown_remaining == 5 && a.initialized && a.tflm_graph_ready && a.fft_scratch == spotter.fft_scratch);
    assert(!memcmp(floor_db, a.noise_floor_db, sizeof(floor_db)) && !memcmp(ring_db, a.min_ring_db, sizeof(ring_db)));
    assert(a.noise_floor_seeded == seeded && a.min_ring_filled == ring_filled);
    for (size_t f = 0; f < NEARIC_SPOTTER_HISTORY_FRAMES; ++f)
        for (size_t m = 0; m < NEARIC_SPOTTER_MEL_BINS; ++m) assert(!a.rel_q2_history[f][m]);
    for (size_t i = 0; i < 160U; ++i) assert(!a.prev_pcm[i]);
    check_tail(&a);
    /* With equal noise floors the next row cannot depend on audio before the gap. */
    memcpy(b.noise_floor_db, a.noise_floor_db, sizeof(a.noise_floor_db));
    a.cooldown_remaining = b.cooldown_remaining = 0;
    const unsigned evals_after_gap = g_eval_calls;
    for (int i = 0; i < 15; ++i) {
        fill_sine_pcm(tone, 1000.0f, 9000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame_ex(&a, tone, true, true, NULL));
        assert(!nearic_wake_spotter_process_frame_ex(&b, tone, true, true, NULL));
        assert(!memcmp(a.rel_q2_history, b.rel_q2_history, sizeof(a.rel_q2_history)));
        check_tail(&a);
    }
    /* A fresh window needs 16 frames before the first inference. */
    assert(g_eval_calls == evals_after_gap && a.frames_filled == 15);
    g_stub_input_frames = NEARIC_SPOTTER_WINDOW_FRAMES;

    /* 7. Speaker-referenced residual AEC echo gate (speaker_active == true, FR-015):
     * Loud post-AEC residual echo (+20..+30 dB above the quiet room floor, RMS ~170..220 under
     * ref_rms = 1580 where 0.25 * ref_rms = 395) must NEVER open the gate or call TFLM even with
     * a would-be hit score; a real near-end voice frame (clean_rms >= max(250, 0.25 * ref_rms))
     * evaluates immediately, holds for 12 frames (240 ms) across quiet trailing consonants, and
     * confirms a narrow 2-frame peak between 80 ms steps via 3-frame lookback. */
    _Static_assert(NEARIC_SPOTTER_SPEAKER_MIN_RMS == 250U, "250 RMS floor during playback");
    _Static_assert(NEARIC_SPOTTER_SPEAKER_MIN_REF_RATIO_PCT == 25U, "25% of ref_rms floor during playback");
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    uint32_t echo_lcg = 0xC0FFEEU;
    for (int i = 0; i < 80; ++i) { /* Quiet room noise RMS ~20 seeds and settles the per-band floor. */
        fill_noise_pcm(tone, 35, &echo_lcg);
        assert(!nearic_wake_spotter_process_frame_ex(&spotter, tone, false, false, NULL));
    }
    const uint16_t tts_ref_rms = 1580U; /* 25% threshold = 395 RMS */
    static const int echo_amps[3] = {315, 350, 385};  /* RMS ~182 / ~202 / ~222: > old 180 & >> +7 dB, < 395 */
    static const int trail_amps[3] = {260, 290, 320}; /* RMS ~150 / ~167 / ~185: < 395, >> +4 dB room floor */
    unsigned echo_frames_over_7db = 0;
    g_stub_next_prob = 95; /* Any graph call on residual echo would confirm a false wake. */
    const unsigned eval_before_echo = g_eval_calls;
    for (int i = 0; i < 60; ++i) {
        fill_noise_pcm(tone, echo_amps[i % 3], &echo_lcg);
        const uint32_t rms = frame_rms(tone);
        assert(rms >= 170U && rms < 395U);
        assert(!nearic_wake_spotter_process_frame_ref_profiled(
            &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
        assert(spotter.speaker_voice_hangover == 0U);
        assert(!spotter.eval_phase && !spotter.skipped_frames && !spotter.hit_streak);
        if (spotter.last_sust_peak_q2 >= 28U) ++echo_frames_over_7db;
        check_tail(&spotter);
    }
    /* Also reject sub-250 RMS residual echo when ref_rms == 0 (e.g. wait clip / tail drain). */
    fill_noise_pcm(tone, 380, &echo_lcg);
    assert(frame_rms(tone) < NEARIC_SPOTTER_SPEAKER_MIN_RMS);
    assert(!nearic_wake_spotter_process_frame_ref_profiled(&spotter, tone, true, true, 0U, NULL, NULL));
    assert(g_eval_calls == eval_before_echo && echo_frames_over_7db == 60U);

    /* One near-end voice frame (RMS >= 395 = 0.25 * 1580) opens the window and evaluates immediately. */
    g_stub_next_prob = 5;
    fill_noise_pcm(tone, 760, &echo_lcg); /* RMS ~439 >= 395 */
    assert(frame_rms(tone) >= 395U);
    assert(!nearic_wake_spotter_process_frame_ref_profiled(
        &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
    assert(g_eval_calls == eval_before_echo + 1U && spotter.speaker_voice_hangover == 12U);
    assert(spotter.eval_phase == 3U);
    /* Quiet trailing frames (an unvoiced final consonant) keep the 80 ms scan for 240 ms. */
    for (unsigned k = 1; k <= 11; ++k) {
        fill_noise_pcm(tone, trail_amps[k % 3], &echo_lcg);
        assert(frame_rms(tone) < 395U);
        assert(!nearic_wake_spotter_process_frame_ref_profiled(
            &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
        assert(spotter.last_sust_peak_q2 >= 16U);
        assert(spotter.speaker_voice_hangover == 12U - k);
        assert(g_eval_calls == eval_before_echo + 1U + k / 4U);
    }
    /* The window closes exactly 12 frames after the voice: the coarse step at +240 ms is skipped. */
    fill_noise_pcm(tone, trail_amps[0], &echo_lcg);
    assert(!nearic_wake_spotter_process_frame_ref_profiled(
        &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
    assert(spotter.speaker_voice_hangover == 0U && !spotter.eval_phase && !spotter.skipped_frames);
    assert(g_eval_calls == eval_before_echo + 3U);
    for (int i = 0; i < 8; ++i) {
        fill_noise_pcm(tone, trail_amps[i % 3], &echo_lcg);
        assert(!nearic_wake_spotter_process_frame_ref_profiled(
            &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
    }
    assert(g_eval_calls == eval_before_echo + 3U && !spotter.speaker_voice_hangover);
    while (nearic_wake_spotter_take_attempt(&spotter, &att)) {
    }

    /* "Та-" onset opens the window; the name's 2-frame peak lands on the next two skipped frames. */
    static const uint8_t onset_script[1] = {5};
    g_score_script = onset_script, g_score_script_len = 1, g_score_script_pos = 0;
    fill_sine_pcm(tone, 420.0f, 900.0f, &phase);
    assert(!nearic_wake_spotter_process_frame_ref_profiled(
        &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
    assert(g_score_script_pos == 1 && spotter.eval_phase == 3U && spotter.speaker_voice_hangover == 12U);
    g_score_script = NULL;
    const unsigned eval_before_peak = g_eval_calls;
    int8_t expected_peak[2][sizeof(g_last_window)];
    for (int k = 0; k < 2; ++k) {
        fill_sine_pcm(tone, 1200.0f, 1500.0f, &phase);
        nearic_wake_spotter_t probe = spotter;
        probe.eval_phase = 0;
        assert(!nearic_wake_spotter_process_frame_ref_profiled(
            &probe, tone, true, true, tts_ref_rms, NULL, NULL));
        memcpy(expected_peak[k], g_last_window, sizeof(g_last_window));
        assert(!nearic_wake_spotter_process_frame_ref_profiled(
            &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
        assert(spotter.skipped_frames == (uint8_t)(k + 1));
    }
    fill_noise_pcm(tone, echo_amps[1], &echo_lcg); /* quiet closure, still inside the window */
    assert(frame_rms(tone) < 395U);
    assert(!nearic_wake_spotter_process_frame_ref_profiled(
        &spotter, tone, true, true, tts_ref_rms, NULL, NULL));
    assert(spotter.skipped_frames == 3U && spotter.speaker_voice_hangover > 0U);
    assert(g_eval_calls == eval_before_peak + 2U); /* only the two discarded probes */
    for (size_t back = 1; back <= 3U; ++back) assert(spotter.tail.sustained_q2[back] >= 16U);
    /* Coarse step at +80 ms: 24 arms lookback, then -60 ms (90) arms and -40 ms (88) confirms. */
    static const uint8_t peak_script[3] = {24, 90, 88};
    g_score_script = peak_script, g_score_script_len = 3, g_score_script_pos = 0;
    fill_noise_pcm(tone, echo_amps[2], &echo_lcg);
    assert(nearic_wake_spotter_process_frame_ref_profiled(
        &spotter, tone, true, true, tts_ref_rms, &score, NULL));
    g_score_script = NULL;
    assert(score == 88 && g_score_script_pos == 3 && g_eval_calls == eval_before_peak + 5U);
    const size_t win_bytes = g_stub_input_frames * NEARIC_SPOTTER_MEL_BINS;
    /* Both lookback inputs equal immediate inferences on the -60 ms and -40 ms frames. */
    assert(!memcmp(g_script_windows[1], expected_peak[0], win_bytes));
    assert(!memcmp(g_script_windows[2], expected_peak[1], win_bytes));
    assert(spotter.cooldown_remaining == NEARIC_SPOTTER_COOLDOWN_FRAMES && !spotter.speaker_voice_hangover);
    assert(nearic_wake_spotter_take_attempt(&spotter, &att));
    assert(att.triggered && att.speaker_active && att.peak_score == 90 && att.second_score == 88);
    check_tail(&spotter);

    /* Without playback the window is cleared and the quiet-room +4 dB path is unchanged. */
    spotter.cooldown_remaining = 0;
    spotter.speaker_voice_hangover = 7U;
    fill_noise_pcm(tone, echo_amps[1], &echo_lcg);
    (void)nearic_wake_spotter_process_frame_ex(&spotter, tone, true, false, NULL);
    assert(spotter.speaker_voice_hangover == 0U);

    /* 8. Two-stage live Mel ring (FR-006): synchronous Stage 1 push_frame + lock-free Stage 2
     * latest-window evaluation coalesces bursts without wiping rel_q2_history and preserves
     * latched end-of-utterance windows across trailing silence or residual speaker echo. */
    g_stub_input_frames = 64U;
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    for (int i = 0; i < 69; ++i) {
        fill_noise_pcm(tone, 35, &echo_lcg);
        nearic_spotter_push_result_t pr;
        nearic_wake_spotter_push_frame(&spotter, tone, false, false, 0U, (uint32_t)(100 + i), false, &pr);
        assert(!pr.eval_due);
    }
    assert(spotter.frames_filled == NEARIC_SPOTTER_HISTORY_FRAMES);

    /* 8a. 4 voiced frames pushed before Core 0 wakes -> 0 overrun drops, 3-frame lookback intact. */
    nearic_spotter_eval_job_t job;
    uint32_t overrun = 99U;
    for (uint32_t seq = 501U; seq <= 504U; ++seq) {
        nearic_spotter_push_result_t pr;
        fill_sine_pcm(tone, 620.0f, 2400.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, true, tts_ref_rms, seq, false, &pr);
        assert(pr.eval_due);
    }
    assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
    assert(overrun == 0U && job.client_seq == 504U && job.lookback_count == 3U && !job.is_latched);
    g_stub_next_prob = 5;
    assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
    bool has_att = false, more_due = false;
    assert(!nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
    assert(score == 5U && !more_due);

    /* 8b. 10 voiced frames pushed while Core 0 is busy -> overrun_drops == 4 (9 skipped - 5 lookback),
     * rel_q2_history stays full (frames_filled == 69, NO reset wipe!), and wake word confirms at once. */
    for (uint32_t seq = 601U; seq <= 610U; ++seq) {
        nearic_spotter_push_result_t pr;
        fill_sine_pcm(tone, 740.0f, 2600.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, true, tts_ref_rms, seq, false, &pr);
    }
    assert(spotter.frames_filled == NEARIC_SPOTTER_HISTORY_FRAMES);
    assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
    assert(overrun == 4U && job.client_seq == 610U && job.lookback_count == 5U);
    for (size_t back = 1; back <= 5U; ++back) assert(job.sustained_q2[back] >= 16U);
    static const uint8_t coalesced_hit[3] = {24, 92, 86};
    g_score_script = coalesced_hit, g_score_script_len = 3, g_score_script_pos = 0;
    assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
    g_score_script = NULL;
    assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
    assert(score == 86U && has_att && att.triggered && spotter.cooldown_remaining == NEARIC_SPOTTER_COOLDOWN_FRAMES);
    assert(spotter.frames_filled == NEARIC_SPOTTER_HISTORY_FRAMES);
    spotter.cooldown_remaining = 0U;

    /* 8b'. A 32 ms AFE double-frame burst on top of the 80 ms stride (4 or 5 skipped frames) keeps every
     * skipped frame eligible: zero overrun drops. Only a sixth skipped frame is an honest drop. */
    {
        static const unsigned bursts[3] = {5U, 6U, 7U};
        for (unsigned b = 0; b < 3U; ++b) {
            push_voiced_burst(&spotter, bursts[b], 1000U + 10U * b, tts_ref_rms, &phase, &job, &overrun);
            const unsigned skipped = bursts[b] - 1U;
            assert(overrun == (skipped > 5U ? skipped - 5U : 0U));
            assert(job.lookback_count == (skipped > 5U ? 5U : skipped));
            g_stub_next_prob = 5; /* below the lookback arm score: no retroactive graph calls */
            nearic_spotter_timing_t t = {0};
            assert(nearic_wake_spotter_run_eval(&spotter, &job, &t));
            assert(t.infer_calls == 1U && job.eval_count == 1U);
            assert(!nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
            assert(!spotter.hit_streak && !spotter.zoom_remaining && !more_due);
        }
    }

    /* 8b''. Neighbour-first confirmation: the current window already reaches the threshold, so the
     * -20 ms neighbour is evaluated first and confirms with ONE extra graph call even though five
     * older slots are eligible (the chronological replay would need six calls). */
    {
        push_voiced_burst(&spotter, 6U, 1100U, tts_ref_rms, &phase, &job, &overrun);
        assert(overrun == 0U && job.lookback_count == 5U && job.was_unarmed);
        const uint8_t thr = job.threshold_scaled;
        assert(thr >= 40U && thr <= 88U);
        static const uint8_t neighbour_hit[2] = {90, 88}; /* now, then -20 ms */
        g_score_script = neighbour_hit, g_score_script_len = 2, g_score_script_pos = 0;
        nearic_spotter_timing_t t = {0};
        assert(nearic_wake_spotter_run_eval(&spotter, &job, &t));
        g_score_script = NULL;
        assert(t.infer_calls == 2U && g_score_script_pos == 2U);
        assert(job.triggered && job.ok && job.eval_count == 2U && job.out_score == 90U);
        assert(job.scores[0] == 88U && job.scores[1] == 90U);
        assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(score == 90U && has_att && att.triggered);
        spotter.cooldown_remaining = 0U;

        /* Narrow 2-frame peak between 80 ms steps (-60/-40 ms) while -20 ms and the current window
         * dipped below the threshold: the chronological replay still confirms at -40 ms. */
        push_voiced_burst(&spotter, 4U, 1200U, tts_ref_rms, &phase, &job, &overrun);
        assert(overrun == 0U && job.lookback_count == 3U);
        static const uint8_t narrow_peak[3] = {24, 90, 88}; /* now, -60 ms, -40 ms */
        g_score_script = narrow_peak, g_score_script_len = 3, g_score_script_pos = 0;
        memset(&t, 0, sizeof(t));
        assert(nearic_wake_spotter_run_eval(&spotter, &job, &t));
        g_score_script = NULL;
        assert(t.infer_calls == 3U && job.triggered && job.eval_count == 3U && job.out_score == 88U);
        assert(job.scores[0] == 90U && job.scores[1] == 88U && job.scores[2] == 24U);
        assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(score == 88U && has_att && att.triggered && att.peak_score == 90U);
        spotter.cooldown_remaining = 0U;

        /* The current window is at threshold but -20 ms dipped: the neighbour does not confirm, the older
         * slots are replayed in order and the cached -20 ms score is reused, never evaluated twice. */
        push_voiced_burst(&spotter, 4U, 1300U, tts_ref_rms, &phase, &job, &overrun);
        const uint8_t cached_back1[4] = {90, 25, 5, thr}; /* now, -20 ms, -60 ms, -40 ms */
        g_score_script = cached_back1, g_score_script_len = 4, g_score_script_pos = 0;
        memset(&t, 0, sizeof(t));
        assert(nearic_wake_spotter_run_eval(&spotter, &job, &t));
        g_score_script = NULL;
        assert(t.infer_calls == 4U && g_score_script_pos == 4U && !job.triggered && job.eval_count == 4U);
        assert(job.scores[0] == 5U && job.scores[1] == thr && job.scores[2] == 25U && job.scores[3] == 90U);
        /* -40 ms arms, -20 ms is bridged as a closure dip, and the current window confirms. */
        assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(score == 90U && has_att && att.triggered);
        spotter.cooldown_remaining = 0U;
    }

    /* 8c. Latched end-of-utterance window: arm hit_streak = 1 on frame 701, push confirming frame 702,
     * then push 20 silent frames (703..722) BEFORE Core 0 runs prepare_eval -> still triggers at 702! */
    {
        nearic_spotter_push_result_t pr;
        fill_sine_pcm(tone, 800.0f, 2500.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, false, 0U, 701U, false, &pr);
        assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
        g_stub_next_prob = 90;
        assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
        assert(!nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(spotter.hit_streak == 1U);

        fill_sine_pcm(tone, 800.0f, 2500.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, false, 0U, 702U, false, &pr);
        assert(pr.eval_due);
        for (uint32_t seq = 703U; seq <= 722U; ++seq) {
            nearic_wake_spotter_push_frame(&spotter, silence, false, false, 0U, seq, false, &pr);
        }
        assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
        assert(job.is_latched && job.from_latched_end && job.client_seq == 702U && overrun == 0U);
        g_stub_next_prob = 84;
        assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
        assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(score == 84U && has_att && att.triggered);
        spotter.cooldown_remaining = 0U;
    }

    /* Same latched confirmation when trailing residual speaker echo closes speaker_voice_hangover before Core 0 wakes. */
    {
        nearic_spotter_push_result_t pr;
        fill_sine_pcm(tone, 880.0f, 2600.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, true, tts_ref_rms, 801U, false, &pr);
        assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
        g_stub_next_prob = 91;
        assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
        assert(!nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(spotter.hit_streak == 1U);

        fill_sine_pcm(tone, 880.0f, 2600.0f, &phase);
        nearic_wake_spotter_push_frame(&spotter, tone, true, true, tts_ref_rms, 802U, false, &pr);
        assert(pr.eval_due);
        for (uint32_t seq = 803U; seq <= 818U; ++seq) {
            fill_noise_pcm(tone, echo_amps[seq % 3U], &echo_lcg);
            nearic_wake_spotter_push_frame(&spotter, tone, true, true, tts_ref_rms, seq, false, &pr);
        }
        assert(spotter.speaker_voice_hangover == 0U);
        assert(nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun));
        assert(job.is_latched && job.client_seq == 802U && overrun == 0U);
        g_stub_next_prob = 85;
        assert(nearic_wake_spotter_run_eval(&spotter, &job, NULL));
        assert(nearic_wake_spotter_commit_eval(&spotter, &job, &score, &att, &has_att, &more_due));
        assert(score == 85U && has_att && att.triggered);
        spotter.cooldown_remaining = 0U;

        /* Epoch change clears pending evaluation/overrun state without wiping rel_q2_history. */
        const uint32_t gen_before_clear = spotter.frontend_gen;
        for (uint32_t seq = 901U; seq <= 908U; ++seq) {
            fill_sine_pcm(tone, 880.0f, 2600.0f, &phase);
            nearic_wake_spotter_push_frame(&spotter, tone, true, false, 0U, seq, false, &pr);
        }
        assert(spotter.eval_due && spotter.skipped_frames == 7U);
        nearic_wake_spotter_clear_pending(&spotter);
        assert(!spotter.eval_due && !spotter.latched_eval_due && spotter.skipped_frames == 0U);
        assert(spotter.frontend_gen == gen_before_clear + 1U);
        assert(spotter.frames_filled == NEARIC_SPOTTER_HISTORY_FRAMES);
        assert(!nearic_wake_spotter_prepare_eval(&spotter, &job, &overrun) && overrun == 0U);
    }

    /* 8d. Verify 1D Hx1 NHWC->mult8_1x1 im2col tiling bit-exactness for SE-BCResNet stem
     * ([1, 64, 1, 40] x [48, 5, 1, 40] -> [1, 60, 1, 48], 7 full 8-pos tiles + 4-pos padded tail). */
    {
        int8_t in_nhwc[64 * 40], filt_ohwi[48 * 5 * 40], in_tile[8 * 200];
        int32_t bias32[48], ref_acc[60 * 48], tiled_acc[60 * 48];
        const int32_t in_offset = 128;
        uint32_t conv_lcg = 0x5EED1234U;
        for (size_t i = 0; i < sizeof(in_nhwc); ++i) {
            conv_lcg = conv_lcg * 1664525U + 1013904223U;
            in_nhwc[i] = (int8_t)(conv_lcg >> 24);
        }
        for (size_t i = 0; i < sizeof(filt_ohwi); ++i) {
            conv_lcg = conv_lcg * 1664525U + 1013904223U;
            filt_ohwi[i] = (int8_t)(conv_lcg >> 24);
        }
        for (size_t oc = 0; oc < 48U; ++oc) bias32[oc] = (int32_t)(oc * 131U) - 1500;

        for (size_t y = 0; y < 60U; ++y) {
            for (size_t oc = 0; oc < 48U; ++oc) {
                int32_t acc = bias32[oc];
                for (size_t fy = 0; fy < 5U; ++fy) {
                    for (size_t ic = 0; ic < 40U; ++ic) {
                        const int32_t xv = (int32_t)in_nhwc[(y + fy) * 40U + ic] + in_offset;
                        const int32_t wv = (int32_t)filt_ohwi[(oc * 5U + fy) * 40U + ic];
                        acc += xv * wv;
                    }
                }
                ref_acc[y * 48U + oc] = acc;
            }
        }

        const size_t win_len = 5U * 40U;
        const int8_t pad_fill = (int8_t)(-in_offset);
        for (size_t pos0 = 0; pos0 < 60U; pos0 += 8U) {
            const size_t chunk = (60U - pos0 < 8U) ? (60U - pos0) : 8U;
            for (size_t p = 0; p < chunk; ++p) {
                memcpy(in_tile + p * win_len, in_nhwc + (pos0 + p) * 40U, win_len);
            }
            if (chunk < 8U) {
                memset(in_tile + chunk * win_len, pad_fill, (8U - chunk) * win_len);
            }
            int32_t out_tile[8 * 48];
            for (size_t p = 0; p < 8U; ++p) {
                for (size_t oc = 0; oc < 48U; ++oc) {
                    int32_t acc = bias32[oc];
                    for (size_t k = 0; k < win_len; ++k) {
                        acc += ((int32_t)in_tile[p * win_len + k] + in_offset) *
                               (int32_t)filt_ohwi[oc * win_len + k];
                    }
                    out_tile[p * 48U + oc] = acc;
                }
            }
            /* Padded tail positions (p >= chunk) contribute zero feature product (bias only) and are discarded. */
            if (chunk < 8U) {
                for (size_t p = chunk; p < 8U; ++p)
                    for (size_t oc = 0; oc < 48U; ++oc)
                        assert(out_tile[p * 48U + oc] == bias32[oc]);
            }
            memcpy(tiled_acc + pos0 * 48U, out_tile, chunk * 48U * sizeof(int32_t));
        }
        assert(!memcmp(ref_acc, tiled_acc, sizeof(ref_acc)));
    }
    g_stub_input_frames = NEARIC_SPOTTER_WINDOW_FRAMES;

    /* The previous interpreter must be released with its original bytes intact. */
    builtin_nearic[sizeof(builtin_nearic) - 1U] ^= 1;
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);
    assert(g_stub_bound && spotter.tflm_graph_ready);
    assert(!spotter.frames_filled && !spotter.hit_streak && !spotter.cooldown_remaining);
    store.hal.builtin_nearic_weights = NULL;
    assert(nearic_wake_spotter_reload(&spotter) == ESP_ERR_NOT_FOUND);
    assert(!g_stub_bound && !spotter.tflm_graph_ready && spotter.weights_len == 0);
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, &score) && score == 0);
    store.hal.builtin_nearic_weights = builtin_nearic;
    assert(nearic_wake_spotter_reload(&spotter) == ESP_OK);

    nearic_wake_spotter_deinit(&spotter);
    assert(!g_stub_bound && spotter.weights_buf == NULL && spotter.tensor_arena == NULL &&
           spotter.fft_scratch == NULL && !spotter.initialized);

    /* Verify internal-SRAM fallback for fft_scratch and leak-free partial OOM cleanup. */
    const bool prev_fail_internal = g_fail_internal;
    g_fail_internal = true;
    const unsigned psram_before_fb = g_alloc_psram_calls;
    assert(nearic_wake_spotter_init(&spotter, &store) == ESP_OK);
    assert(spotter.fft_scratch != NULL && g_alloc_psram_calls == psram_before_fb + 3U);
    assert(!nearic_wake_spotter_process_frame(&spotter, silence, false, NULL));
    nearic_wake_spotter_deinit(&spotter);
    assert(!g_stub_bound && spotter.fft_scratch == NULL);
    g_fail_internal = prev_fail_internal;

    /* Partial OOM: weights_buf and tensor_arena succeed, fft_scratch fails -> no leaks. */
    g_fail_after_success = 2;
    assert(nearic_wake_spotter_init(&spotter, &store) == ESP_ERR_NO_MEM);
    assert(!g_stub_bound && spotter.weights_buf == NULL && spotter.tensor_arena == NULL &&
           spotter.fft_scratch == NULL && !spotter.initialized);
    g_fail_after_success = -1;
    return 0;
}
