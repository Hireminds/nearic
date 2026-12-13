#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "wake_spotter.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static bool g_stub_bound = false;
static const uint8_t *g_bound_last_byte;
static uint8_t g_bound_tail;
static uint8_t g_stub_next_prob = 0;
static int8_t g_last_window[NEARIC_SPOTTER_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS];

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
    if (!g_stub_bound || mel_flat == NULL || elem_count != sizeof(g_last_window)) {
        return false;
    }
    memcpy(g_last_window, mel_flat, sizeof(g_last_window));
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

int main(void)
{
    FILE *fp = fopen("firmware/main/models/wake_nearic_default.tflite", "rb");
    assert(fp != NULL);
    static uint8_t builtin_nearic[60536];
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

    /* 1. Verify 512-pt Hann FFT log-mel frontend separates low (420 Hz) vs high (3800 Hz) formants! */
    int16_t silence[320] = {0};
    for (int i = 0; i < 16; ++i) {
        assert(!nearic_wake_spotter_process_frame(&spotter, silence, false, NULL));
    }

    int16_t tone[320];
    float phase = 0.0f;
    g_stub_next_prob = 10;
    for (int i = 0; i < 6; ++i) {
        fill_sine_pcm(tone, 420.0f, 12000.0f, &phase);
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    const int8_t *last_mel = &g_last_window[(NEARIC_SPOTTER_WINDOW_FRAMES - 1U) * NEARIC_SPOTTER_MEL_BINS];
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
    low_peak = -128;
    high_peak = -128;
    for (size_t b = 2; b <= 8; ++b) {
        if ((int)last_mel[b] > low_peak) low_peak = (int)last_mel[b];
    }
    for (size_t b = 26; b <= 35; ++b) {
        if ((int)last_mel[b] > high_peak) high_peak = (int)last_mel[b];
    }
    assert(high_peak > low_peak + 80);

    /* 2. Verify 2-frame hit streak & 45-frame refractory cooldown! */
    g_stub_next_prob = 90;
    uint8_t score = 0;
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, &score) && score == 90);
    assert(nearic_wake_spotter_process_frame(&spotter, tone, true, &score) && score == 90);
    /* Cooldown suppresses immediate re-triggers for 45 frames (900 ms). */
    for (size_t c = 0; c < NEARIC_SPOTTER_COOLDOWN_FRAMES; ++c) {
        assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    }
    assert(!nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));
    assert(nearic_wake_spotter_process_frame(&spotter, tone, true, NULL));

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
    assert(!g_stub_bound);
    return 0;
}
