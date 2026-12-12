#include "voice_waiting_clips.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

static const nearic_waiting_clip_t k_clips[] = {
    {
        .clip_id = "hmm_soft_01",
        .sample_rate_hz = 16000,
        .duration_ms = 420,
        .loopable = false,
    },
    {
        .clip_id = "work_keys_loop",
        .sample_rate_hz = 16000,
        .duration_ms = 1200,
        .loopable = true,
    },
};

const nearic_waiting_clip_t *nearic_waiting_clip_find(const char *clip_id)
{
    if (clip_id == NULL || clip_id[0] == '\0') {
        return &k_clips[0];
    }
    for (size_t i = 0; i < sizeof(k_clips) / sizeof(k_clips[0]); ++i) {
        if (strcmp(k_clips[i].clip_id, clip_id) == 0) {
            return &k_clips[i];
        }
    }
    return NULL;
}

static uint8_t *alloc_clip_bytes(size_t byte_len)
{
#ifdef ESP_PLATFORM
    uint8_t *p = heap_caps_calloc(1, byte_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
#endif
    return calloc(1, byte_len);
}

uint8_t *nearic_waiting_clip_render_pcm(const char *clip_id, size_t *out_byte_len)
{
    if (out_byte_len != NULL) {
        *out_byte_len = 0;
    }
    const nearic_waiting_clip_t *spec = nearic_waiting_clip_find(clip_id);
    if (spec == NULL) {
        return NULL;
    }
    const size_t total_samples = ((size_t)spec->sample_rate_hz * spec->duration_ms) / 1000U;
    const size_t byte_len = total_samples * sizeof(int16_t);
    int16_t *pcm = (int16_t *)alloc_clip_bytes(byte_len);
    if (pcm == NULL) {
        return NULL;
    }

    if (strcmp(spec->clip_id, "hmm_soft_01") == 0) {
        /* Warm, gentle two-note contemplative hum (196 Hz -> 220 Hz) with soft attack/decay. */
        float phase = 0.0f;
        for (size_t i = 0; i < total_samples; ++i) {
            const float t = (float)i / (float)total_samples;
            const float f0 = 196.0f + 24.0f * t;
            phase += (6.2831853f * f0) / 16000.0f;
            float env = 1.0f;
            if (t < 0.15f) env = t / 0.15f;
            else if (t > 0.55f) env = expf(-5.0f * (t - 0.55f));
            const float sample = (0.72f * sinf(phase) + 0.28f * sinf(2.0f * phase)) * env * 4800.0f;
            pcm[i] = (int16_t)sample;
        }
    } else {
        /* Subtle tactile laptop-key micro-taps at 140, 310, 520, 760, 980 ms. */
        static const uint16_t tap_offsets_ms[] = {140, 310, 520, 760, 980};
        for (size_t k = 0; k < sizeof(tap_offsets_ms) / sizeof(tap_offsets_ms[0]); ++k) {
            const size_t start = ((size_t)spec->sample_rate_hz * tap_offsets_ms[k]) / 1000U;
            const size_t tap_len = (spec->sample_rate_hz * 18U) / 1000U;
            for (size_t i = 0; i < tap_len && start + i < total_samples; ++i) {
                const float env = expf(-7.5f * ((float)i / (float)tap_len));
                const float click = sinf(6.2831853f * 1350.0f * ((float)i / 16000.0f)) * env * 3200.0f;
                pcm[start + i] = (int16_t)click;
            }
        }
    }

    if (out_byte_len != NULL) {
        *out_byte_len = byte_len;
    }
    return (uint8_t *)pcm;
}
