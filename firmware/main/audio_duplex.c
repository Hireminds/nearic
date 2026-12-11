#include "audio_duplex.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define DUPLEX_SAMPLE_RATE_HZ 16000
#define DUPLEX_OUT_FRAME_SAMPLES 320 /* Exact 20 ms frame for spotter, pre-roll & WSS */
#define REF_RING_SAMPLES 8192        /* 512 ms synchronous playback reference ring */
#define FEED_STACK_BYTES 8192
#define FETCH_STACK_BYTES 8192

static const char tag[] = "nearic_duplex";

static esp_codec_dev_handle_t mic_dev;
static const esp_afe_sr_iface_t *afe_iface;
static esp_afe_sr_data_t *afe_data;
static nearic_audio_duplex_frame_cb_t frame_cb;
static void *frame_cb_ctx;
static atomic_bool duplex_running;

static portMUX_TYPE ref_lock = portMUX_INITIALIZER_UNLOCKED;
static int16_t ref_ring[REF_RING_SAMPLES];
static size_t ref_read;
static size_t ref_write;
static size_t ref_used;

static portMUX_TYPE mic_level_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t mic_levels[9];

static void update_mic_levels(const int16_t samples[DUPLEX_OUT_FRAME_SAMPLES], uint32_t *out_peak)
{
    uint8_t next[9];
    uint32_t overall_peak = 0;
    const size_t bucket = DUPLEX_OUT_FRAME_SAMPLES / 9U;
    for (size_t b = 0; b < 9U; ++b) {
        uint32_t peak = 0;
        const size_t base = b * bucket;
        for (size_t i = 0; i < bucket; ++i) {
            const int32_t v = samples[base + i];
            const uint32_t mag = (uint32_t)(v < 0 ? -v : v);
            if (mag > peak) peak = mag;
        }
        if (peak > overall_peak) overall_peak = peak;
        uint32_t scaled = 4U + (peak * 20U / 10000U);
        if (scaled > 24U) scaled = 24U;
        next[b] = (uint8_t)scaled;
    }
    portENTER_CRITICAL(&mic_level_lock);
    memcpy(mic_levels, next, sizeof(mic_levels));
    portEXIT_CRITICAL(&mic_level_lock);
    if (out_peak != NULL) {
        *out_peak = overall_peak;
    }
}

void nearic_audio_duplex_push_playback_ref(const int16_t *mono_samples, size_t sample_count)
{
    if (mono_samples == NULL || sample_count == 0 || !atomic_load(&duplex_running)) {
        return;
    }
    portENTER_CRITICAL(&ref_lock);
    for (size_t i = 0; i < sample_count; ++i) {
        ref_ring[ref_write] = mono_samples[i];
        ref_write = (ref_write + 1U) % REF_RING_SAMPLES;
        if (ref_used < REF_RING_SAMPLES) {
            ++ref_used;
        } else {
            ref_read = (ref_read + 1U) % REF_RING_SAMPLES;
        }
    }
    portEXIT_CRITICAL(&ref_lock);
}

static void pop_playback_ref(int16_t *dst, size_t count)
{
    portENTER_CRITICAL(&ref_lock);
    for (size_t i = 0; i < count; ++i) {
        if (ref_used > 0) {
            dst[i] = ref_ring[ref_read];
            ref_read = (ref_read + 1U) % REF_RING_SAMPLES;
            --ref_used;
        } else {
            dst[i] = 0;
        }
    }
    portEXIT_CRITICAL(&ref_lock);
}

static void duplex_feed_task(void *arg)
{
    (void)arg;
    const int chunk_samples = afe_iface->get_feed_chunksize(afe_data);
    const size_t n = chunk_samples > 0 ? (size_t)chunk_samples : 512U;
    int16_t *rx_stereo = heap_caps_calloc(n * 2U, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *ref_mono = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *mmr_interleaved = heap_caps_calloc(n * 3U, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rx_stereo == NULL || ref_mono == NULL || mmr_interleaved == NULL) {
        ESP_LOGE(tag, "Failed to allocate AFE feed buffers");
        free(rx_stereo);
        free(ref_mono);
        free(mmr_interleaved);
        vTaskDelete(NULL);
        return;
    }

    while (atomic_load(&duplex_running)) {
        const int read_bytes = (int)(n * 2U * sizeof(int16_t));
        if (esp_codec_dev_read(mic_dev, rx_stereo, read_bytes) != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        pop_playback_ref(ref_mono, n);
        /* Interleave "MMR" = [Mic1, Mic2, SpeakerRef] for ESP-AFE AEC + 2-mic MASE/SE. */
        for (size_t i = 0; i < n; ++i) {
            mmr_interleaved[i * 3U + 0U] = rx_stereo[i * 2U + 0U];
            mmr_interleaved[i * 3U + 1U] = rx_stereo[i * 2U + 1U];
            mmr_interleaved[i * 3U + 2U] = ref_mono[i];
        }
        afe_iface->feed(afe_data, mmr_interleaved);
    }

    free(rx_stereo);
    free(ref_mono);
    free(mmr_interleaved);
    vTaskDelete(NULL);
}

static void duplex_fetch_task(void *arg)
{
    (void)arg;
    int16_t accum[DUPLEX_OUT_FRAME_SAMPLES];
    size_t accum_len = 0;

    while (atomic_load(&duplex_running)) {
        afe_fetch_result_t *res = afe_iface->fetch(afe_data);
        if (res == NULL || res->ret_value == ESP_FAIL || res->data == NULL || res->data_size <= 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        const bool vad_speech = (res->vad_state == VAD_SPEECH);
        const size_t got_samples = (size_t)res->data_size / sizeof(int16_t);
        size_t pos = 0;
        while (pos < got_samples) {
            size_t need = DUPLEX_OUT_FRAME_SAMPLES - accum_len;
            size_t take = (got_samples - pos) < need ? (got_samples - pos) : need;
            memcpy(accum + accum_len, res->data + pos, take * sizeof(int16_t));
            accum_len += take;
            pos += take;
            if (accum_len == DUPLEX_OUT_FRAME_SAMPLES) {
                uint32_t peak = 0;
                update_mic_levels(accum, &peak);
                if (frame_cb != NULL) {
                    frame_cb(accum, vad_speech, peak, frame_cb_ctx);
                }
                accum_len = 0;
            }
        }
    }
    vTaskDelete(NULL);
}

esp_err_t nearic_audio_duplex_start(nearic_audio_duplex_frame_cb_t on_frame, void *user_ctx)
{
    if (atomic_load(&duplex_running)) {
        return ESP_OK;
    }

    mic_dev = bsp_audio_codec_microphone_init();
    if (mic_dev == NULL) {
        ESP_LOGW(tag, "ES7210 microphone codec init failed");
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = DUPLEX_SAMPLE_RATE_HZ,
    };
    if (esp_codec_dev_open(mic_dev, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Could not open ES7210 at 16 kHz stereo");
        return ESP_FAIL;
    }
    (void)esp_codec_dev_set_in_gain(mic_dev, 30.0f);

    /*
     * Configure ESP-AFE in "MMR" (2 microphones + 1 playback reference) on Core 1:
     * - AEC enabled (cancels ES8311 speaker output during simultaneous speech)
     * - 2-mic SE/MASE enabled (far-field 1.5-2 m speech focus)
     * - Moderate WebRTC NS (AFE_NS_MODE_WEBRTC) deliberately chosen instead of aggressive
     *   deep neural noise gating so soft English consonants ("mcp", "git", "branch") are preserved
     * - WebRTC VAD (VAD_MODE_2) + PSRAM buffer allocation (~1.5 MiB budget)
     */
    afe_config_t *cfg = afe_config_init("MMR", NULL, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (cfg == NULL) {
        esp_codec_dev_close(mic_dev);
        return ESP_ERR_NO_MEM;
    }
    cfg->aec_init = true;
    cfg->se_init = true;
    cfg->ns_init = true;
    cfg->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    cfg->vad_init = true;
    cfg->vad_mode = VAD_MODE_2;
    cfg->vad_min_speech_ms = 64;
    cfg->vad_min_noise_ms = 400;
    cfg->wakenet_init = false;
    cfg->agc_init = false;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    cfg->afe_perferred_core = 1;
    cfg->afe_perferred_priority = tskIDLE_PRIORITY + 5;
    cfg = afe_config_check(cfg);

    afe_iface = esp_afe_handle_from_config(cfg);
    afe_data = (afe_iface != NULL) ? afe_iface->create_from_config(cfg) : NULL;
    afe_config_free(cfg);

    if (afe_iface == NULL || afe_data == NULL) {
        ESP_LOGW(tag, "ESP-AFE initialization failed");
        esp_codec_dev_close(mic_dev);
        return ESP_FAIL;
    }

    frame_cb = on_frame;
    frame_cb_ctx = user_ctx;
    atomic_store(&duplex_running, true);

    if (xTaskCreatePinnedToCore(duplex_feed_task, "nearic_afe_in", FEED_STACK_BYTES,
                                NULL, tskIDLE_PRIORITY + 6, NULL, 1) != pdPASS ||
        xTaskCreatePinnedToCore(duplex_fetch_task, "nearic_afe_out", FETCH_STACK_BYTES,
                                NULL, tskIDLE_PRIORITY + 5, NULL, 1) != pdPASS) {
        atomic_store(&duplex_running, false);
        afe_iface->destroy(afe_data);
        afe_data = NULL;
        esp_codec_dev_close(mic_dev);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(tag, "Full-duplex 16 kHz ES7210+ES8311 ESP-AFE active on Core 1");
    return ESP_OK;
}

bool nearic_audio_duplex_is_running(void)
{
    return atomic_load(&duplex_running);
}

void nearic_audio_duplex_get_mic_levels(uint8_t out_levels[9])
{
    if (out_levels == NULL) {
        return;
    }
    portENTER_CRITICAL(&mic_level_lock);
    memcpy(out_levels, mic_levels, 9);
    portEXIT_CRITICAL(&mic_level_lock);
}
