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
    if (out_prob_scaled != NULL) {
        *out_prob_scaled = g_stub_next_prob;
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
    for (int i = 0; i < 6; ++i) {
        fill_sine_pcm(tone, 420.0f, 12000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    /* Background low-probability speech uses 40 ms coarse stride (3 of 6 frames -> 50% TFLM load!). */
    assert(g_eval_calls - eval_before_low == 3);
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
    /* During speaker playback (speaker_active=true), low-score echo scans at 40 ms stride (12 of 24 frames) for fast barge-in. */
    assert(g_eval_calls - eval_before_spk == 12);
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
