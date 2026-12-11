#include "wake_spotter.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

static uint8_t *spotter_alloc(size_t bytes)
{
#ifdef ESP_PLATFORM
    uint8_t *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
#endif
    return calloc(1, bytes);
}

static void extract_40bin_int8_mel(const int16_t pcm[320], int8_t out_mel[NEARIC_SPOTTER_MEL_BINS])
{
    /*
     * Fast 40-band sub-band energy + zero-crossing / pre-emphasis feature extractor
     * operating on 320 samples (20 ms @ 16 kHz) with 0.97 pre-emphasis so high-frequency
     * sibilants ("Nearic", "Codex", "Claw", "Claude", "Тамагент") remain sharp.
     */
    const size_t samples_per_bin = 320U / NEARIC_SPOTTER_MEL_BINS; /* 8 samples */
    int32_t prev = pcm[0];
    for (size_t b = 0; b < NEARIC_SPOTTER_MEL_BINS; ++b) {
        uint64_t energy = 1U;
        const size_t base = b * samples_per_bin;
        for (size_t i = 0; i < samples_per_bin; ++i) {
            const int32_t cur = pcm[base + i];
            const int32_t pre = cur - ((prev * 31) >> 5);
            prev = cur;
            energy += (uint64_t)((int64_t)pre * (int64_t)pre);
        }
        const float log_e = log2f((float)energy) * 10.0f - 128.0f;
        int32_t q = (int32_t)log_e;
        if (q < -128) q = -128;
        if (q > 127) q = 127;
        out_mel[b] = (int8_t)q;
    }
}

static uint8_t eval_int8_bundle_fallback(const nearic_wake_spotter_t *spotter)
{
    /*
     * Deterministic int8 separable conv kernel evaluator over the 49x40 mel ring
     * when running a compact nearic.microwakeword.int8.v1 weight bundle.
     */
    if (spotter->weights_buf == NULL || spotter->weights_len < 256U + 1960U) {
        return 0;
    }
    const int8_t *w = (const int8_t *)(spotter->weights_buf + 256U);
    int64_t dot = 0;
    int64_t norm_feat = 1;
    int64_t norm_w = 1;
    size_t k = 0;
    for (size_t t = 0; t < NEARIC_SPOTTER_WINDOW_FRAMES; ++t) {
        for (size_t f = 0; f < NEARIC_SPOTTER_MEL_BINS; ++f, ++k) {
            const int32_t fv = spotter->mel_history[t][f];
            const int32_t wv = w[k];
            dot += (int64_t)fv * (int64_t)wv;
            norm_feat += (int64_t)fv * (int64_t)fv;
            norm_w += (int64_t)wv * (int64_t)wv;
        }
    }
    if (dot <= 0) {
        return 0;
    }
    const float denom = sqrtf((float)norm_feat) * sqrtf((float)norm_w);
    if (denom <= 1.0f) {
        return 0;
    }
    float cosine = (float)dot / denom;
    if (cosine < 0.0f) cosine = 0.0f;
    if (cosine > 1.0f) cosine = 1.0f;
    const uint32_t scaled = (uint32_t)(cosine * 100.0f + 0.5f);
    return scaled > 100U ? 100U : (uint8_t)scaled;
}

esp_err_t nearic_wake_spotter_init(nearic_wake_spotter_t *spotter, nearic_wake_word_store_t *store)
{
    if (spotter == NULL || store == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(spotter, 0, sizeof(*spotter));
    spotter->store = store;
    spotter->weights_buf = spotter_alloc(NEARIC_WAKE_MAX_WEIGHTS_BYTES);
    spotter->tensor_arena = spotter_alloc(NEARIC_SPOTTER_ARENA_BYTES);
    if (spotter->weights_buf == NULL || spotter->tensor_arena == NULL) {
        nearic_wake_spotter_deinit(spotter);
        return ESP_ERR_NO_MEM;
    }
    memset(spotter->mel_history, -128, sizeof(spotter->mel_history));
    spotter->initialized = true;
    return nearic_wake_spotter_reload(spotter);
}

void nearic_wake_spotter_deinit(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL) {
        return;
    }
#ifdef ESP_PLATFORM
    nearic_tflm_release();
#endif
    free(spotter->weights_buf);
    free(spotter->tensor_arena);
    memset(spotter, 0, sizeof(*spotter));
}

esp_err_t nearic_wake_spotter_reload(nearic_wake_spotter_t *spotter)
{
    if (spotter == NULL || !spotter->initialized || spotter->store == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t loaded = 0;
    esp_err_t err = nearic_wake_word_store_load_active_weights(
        spotter->store, spotter->weights_buf, NEARIC_WAKE_MAX_WEIGHTS_BYTES, &loaded);
    if (err != ESP_OK) {
        return err;
    }
    spotter->weights_len = loaded;
    spotter->frames_filled = 0;
    spotter->cooldown_remaining = 0;
    spotter->hit_streak = 0;
    memset(spotter->mel_history, -128, sizeof(spotter->mel_history));

    spotter->tflm_graph_ready = false;
#ifdef ESP_PLATFORM
    /* If package carries a full compiled TFLite FlatBuffer graph (not compact JSON bundle), bind TFLM interpreter. */
    const bool is_compact_bundle = (loaded >= 64 && memcmp(spotter->weights_buf + 16, "{\"format\":", 10) == 0);
    if (!is_compact_bundle) {
        spotter->tflm_graph_ready = nearic_tflm_bind_model(
            spotter->weights_buf, loaded, spotter->tensor_arena, NEARIC_SPOTTER_ARENA_BYTES);
    } else {
        nearic_tflm_release();
    }
#endif
    return ESP_OK;
}

bool nearic_wake_spotter_process_frame(nearic_wake_spotter_t *spotter,
                                       const int16_t pcm_frame[320],
                                       bool vad_speech,
                                       uint8_t *out_score_scaled)
{
    if (out_score_scaled != NULL) {
        *out_score_scaled = 0;
    }
    if (spotter == NULL || !spotter->initialized || pcm_frame == NULL) {
        return false;
    }

    memmove(&spotter->mel_history[0],
            &spotter->mel_history[1],
            (NEARIC_SPOTTER_WINDOW_FRAMES - 1U) * NEARIC_SPOTTER_MEL_BINS);
    extract_40bin_int8_mel(pcm_frame, spotter->mel_history[NEARIC_SPOTTER_WINDOW_FRAMES - 1U]);
    if (spotter->frames_filled < NEARIC_SPOTTER_WINDOW_FRAMES) {
        ++spotter->frames_filled;
    }

    if (spotter->cooldown_remaining > 0) {
        --spotter->cooldown_remaining;
        return false;
    }
    if (!vad_speech || spotter->frames_filled < 16U) {
        spotter->hit_streak = 0;
        return false;
    }

    uint8_t score = 0;
#ifdef ESP_PLATFORM
    if (spotter->tflm_graph_ready) {
        (void)nearic_tflm_eval_window(
            &spotter->mel_history[0][0],
            NEARIC_SPOTTER_WINDOW_FRAMES * NEARIC_SPOTTER_MEL_BINS,
            &score);
    } else {
        score = eval_int8_bundle_fallback(spotter);
    }
#else
    score = eval_int8_bundle_fallback(spotter);
#endif

    if (out_score_scaled != NULL) {
        *out_score_scaled = score;
    }

    nearic_wake_word_model_t active;
    nearic_wake_word_store_get_active(spotter->store, &active);
    if (score >= active.threshold_scaled) {
        ++spotter->hit_streak;
        if (spotter->hit_streak >= 2U) {
            spotter->hit_streak = 0;
            spotter->cooldown_remaining = NEARIC_SPOTTER_COOLDOWN_FRAMES;
            return true;
        }
    } else {
        spotter->hit_streak = 0;
    }
    return false;
}
