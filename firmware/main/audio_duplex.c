#include "audio_duplex.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "audio_volume.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "voice_audio.h"

#define DUPLEX_OUT_FRAME_SAMPLES 320 /* Exact 20 ms frame for spotter, pre-roll & WSS */
#define REF_RING_SAMPLES 8192        /* 512 ms fallback playback reference ring (allocated in PSRAM) */
#define FEED_STACK_BYTES 6144
#define FETCH_STACK_BYTES 16384 /* PSRAM first, internal SRAM fallback */
/* Free internal 8-bit SRAM that must remain after ESP-AFE init for Wi-Fi/LwIP and TLS. */
#define AFE_INTERNAL_RESERVE_BYTES (20U * 1024U)

static const char tag[] = "nearic_duplex";

static esp_codec_dev_handle_t mic_dev;
static const esp_afe_sr_iface_t *afe_iface;
static esp_afe_sr_data_t *afe_data;
static nearic_audio_duplex_frame_cb_t frame_cb;
static void *frame_cb_ctx;
static atomic_bool duplex_running;
static int afe_input_channels = 4;
static size_t feed_samples;
static atomic_bool feed_alive, fetch_alive;
static const char *afe_mode_name;
static const char *afe_type_name;

typedef struct {
    nearic_signal_energy_t raw[4], clean;
    uint64_t raw_samples;
    uint32_t rx_frames, rx_errors, afe_frames, afe_errors, vad_frames;
} duplex_interval_t;

static portMUX_TYPE stats_lock = portMUX_INITIALIZER_UNLOCKED;
static duplex_interval_t stats;

/* Only the fast disabled check is lock-free. Both AFE tasks publish under stats_lock. */
static atomic_bool profiling;
static int64_t profile_start_us, profile_end_us;
static nearic_duplex_timing_t timing;

void nearic_audio_duplex_profile_until(uint64_t until_ms)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&stats_lock);
    timing = (nearic_duplex_timing_t){0};
    profile_start_us = now;
    profile_end_us = (int64_t)until_ms * 1000;
    atomic_store(&profiling, now < profile_end_us);
    portEXIT_CRITICAL(&stats_lock);
}

nearic_duplex_timing_t nearic_audio_duplex_take_timing(void)
{
    portENTER_CRITICAL(&stats_lock);
    const nearic_duplex_timing_t snapshot = timing;
    timing = (nearic_duplex_timing_t){0};
    portEXIT_CRITICAL(&stats_lock);
    return snapshot;
}

static bool profiled_locked(int64_t start, int64_t end)
{
    if (end >= profile_end_us) {
        atomic_store(&profiling, false);
        return false;
    }
    return start >= profile_start_us;
}

static void merge_energy(nearic_signal_energy_t *total, nearic_signal_energy_t block)
{
    total->squares += block.squares;
    if (block.peak > total->peak) total->peak = block.peak;
}

void nearic_audio_duplex_take_diag_stats(nearic_audio_duplex_stats_t *out, bool reset)
{
    portENTER_CRITICAL(&stats_lock);
    const duplex_interval_t snapshot = stats;
    if (reset) memset(&stats, 0, sizeof(stats));
    portEXIT_CRITICAL(&stats_lock);
    if (out == NULL) return;

    for (size_t i = 0; i < 4; ++i) {
        out->raw_rms[i] = nearic_signal_rms(snapshot.raw[i], snapshot.raw_samples);
        out->raw_peak[i] = snapshot.raw[i].peak;
    }
    out->clean_rms = nearic_signal_rms(snapshot.clean, (uint64_t)snapshot.afe_frames * DUPLEX_OUT_FRAME_SAMPLES);
    out->clean_peak = snapshot.clean.peak;
    out->vad_frames = snapshot.vad_frames;
    out->rx_frames = snapshot.rx_frames;
    out->rx_errors = snapshot.rx_errors;
    out->afe_frames = snapshot.afe_frames;
    out->afe_errors = snapshot.afe_errors;
}

nearic_audio_duplex_metadata_t nearic_audio_duplex_get_metadata(void)
{
    return (nearic_audio_duplex_metadata_t){
        .afe_format = afe_input_channels == 4 ? "RMNN" : "MR",
        .afe_channels = afe_input_channels,
        .afe_mode = afe_mode_name,
        .afe_type = afe_type_name,
        .feed_alive = atomic_load(&feed_alive),
        .fetch_alive = atomic_load(&fetch_alive),
    };
}

static portMUX_TYPE ref_lock = portMUX_INITIALIZER_UNLOCKED;
static int16_t *ref_ring;
static size_t ref_read;
static size_t ref_write;
static size_t ref_used;
static unsigned ref_generation;
static size_t ref_earcon_left; /* Distance from ref_read to the end of a queued earcon. */
static atomic_uint_fast16_t last_ref_rms;

void nearic_audio_duplex_reset_playback_ref(void)
{
    portENTER_CRITICAL(&ref_lock);
    ref_read = ref_write = ref_used = ref_earcon_left = 0;
    ++ref_generation;
    portEXIT_CRITICAL(&ref_lock);
    atomic_store(&last_ref_rms, 0);
}

uint16_t nearic_audio_duplex_get_ref_rms(void)
{
    return (uint16_t)atomic_load(&last_ref_rms);
}

static portMUX_TYPE mic_level_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t mic_levels[9];

static void update_mic_levels(const int16_t samples[DUPLEX_OUT_FRAME_SAMPLES], nearic_signal_energy_t *energy)
{
    uint8_t next[9];
    const size_t bucket = DUPLEX_OUT_FRAME_SAMPLES / 9U;
    for (size_t b = 0; b < 9U; ++b) {
        uint32_t peak = 0;
        const size_t base = b * bucket;
        const size_t end = b == 8U ? DUPLEX_OUT_FRAME_SAMPLES : base + bucket;
        for (size_t i = base; i < end; ++i) {
            const int32_t v = samples[i];
            const uint32_t mag = (uint32_t)(v < 0 ? -v : v);
            energy->squares += mag * mag;
            if (mag > peak) peak = mag;
        }
        if (peak > energy->peak) energy->peak = peak;
        uint32_t scaled = 4U + (peak * 20U / 10000U);
        if (scaled > 24U) scaled = 24U;
        next[b] = (uint8_t)scaled;
    }
    portENTER_CRITICAL(&mic_level_lock);
    memcpy(mic_levels, next, sizeof(mic_levels));
    portEXIT_CRITICAL(&mic_level_lock);
}

void nearic_audio_duplex_push_playback_ref(const int16_t *mono_samples, size_t sample_count, bool earcon)
{
    if (mono_samples == NULL || sample_count == 0 || !atomic_load(&duplex_running) || ref_ring == NULL) {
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
            if (ref_earcon_left) --ref_earcon_left;
        }
    }
    if (earcon) ref_earcon_left = ref_used;
    portEXIT_CRITICAL(&ref_lock);
}

static unsigned pop_playback_ref(int16_t *dst, size_t count, bool *earcon)
{
    portENTER_CRITICAL(&ref_lock);
    *earcon = ref_earcon_left > 0;
    ref_earcon_left = ref_earcon_left > count ? ref_earcon_left - count : 0;
    for (size_t i = 0; i < count; ++i) {
        if (ref_ring != NULL && ref_used > 0) {
            dst[i] = ref_ring[ref_read];
            ref_read = (ref_read + 1U) % REF_RING_SAMPLES;
            --ref_used;
        } else {
            dst[i] = 0;
        }
    }
    const unsigned generation = ref_generation;
    portEXIT_CRITICAL(&ref_lock);
    return generation;
}

static void duplex_feed_task(void *arg)
{
    /* Startup owns the allocation until both tasks exist. */
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const size_t n = feed_samples;
    int16_t *rx_4ch = arg;
    int16_t *sw_ref = rx_4ch + n * 4U;
    int16_t *mr_2ch = afe_input_channels == 2 ? sw_ref + n : NULL;
    unsigned silent_blocks = 0, generation = 0;
    uint32_t ref_env_rms = 0;
    bool mic3_proven = false;
    nearic_mic_recovery_t recovery = {
        .settle_blocks = nearic_audio_volume_mic_init_deferred() ? 2U : 0U,
    };
    atomic_store(&feed_alive, true);
    while (atomic_load(&duplex_running)) {
        const bool measure = atomic_load(&profiling);
        const int64_t start = measure ? esp_timer_get_time() : 0;
        const int read_bytes = (int)(n * 4U * sizeof(int16_t));
        const int read = esp_codec_dev_read(mic_dev, rx_4ch, read_bytes);
        const int64_t read_done = measure ? esp_timer_get_time() : 0;
        if (read != ESP_CODEC_DEV_OK) {
            portENTER_CRITICAL(&stats_lock);
            if (measure) (void)profiled_locked(start, read_done);
            ++stats.rx_errors;
            portEXIT_CRITICAL(&stats_lock);
            silent_blocks = 0;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        const bool hw_muted = nearic_audio_volume_is_hw_muted();
        bool earcon;
        const unsigned current = pop_playback_ref(sw_ref, n, &earcon);
        if (current != generation) {
            silent_blocks = 0;
            ref_env_rms = 0;
        }
        generation = current;
        nearic_signal_energy_t raw[4] = {0};
        nearic_prepare_afe_block(rx_4ch, sw_ref, mr_2ch, n, earcon, &mic3_proven, &silent_blocks, raw);
        nearic_signal_energy_t eff_ref = {0};
        for (size_t i = 0; i < n; ++i) {
            nearic_signal_add(&eff_ref, rx_4ch[i * 4U]);
        }
        /* Hold the speaker level through short gaps between words: the room echo and the AEC output
         * lag the reference, so an instantaneous dip would make the echo tail look like a person. */
        ref_env_rms = nearic_voice_ref_envelope_step(ref_env_rms, nearic_signal_rms(eff_ref, n));
        atomic_store(&last_ref_rms, (uint16_t)(ref_env_rms > 65535U ? 65535U : ref_env_rms));
        const int64_t prepared = measure ? esp_timer_get_time() : 0;
        const int fed = afe_iface->feed(afe_data, mr_2ch != NULL ? mr_2ch : rx_4ch);
        const int64_t end = measure ? esp_timer_get_time() : 0;
        portENTER_CRITICAL(&stats_lock);
        if (measure && profiled_locked(start, end)) {
            timing.mic_read_us += read_done - start;
            timing.prepare_us += prepared - read_done;
            timing.feed_us += end - prepared;
            ++timing.feed_calls;
        }
        for (size_t i = 0; i < 4; ++i) merge_energy(&stats.raw[i], raw[i]);
        stats.raw_samples += n;
        ++stats.rx_frames;
        if (fed <= 0) ++stats.afe_errors;
        portEXIT_CRITICAL(&stats_lock);

        if (nearic_mic_recovery_step(&recovery, hw_muted, raw)) {
            if (nearic_audio_volume_recover_microphone() == ESP_OK) {
                mic3_proven = false;
                silent_blocks = 0;
            }
        }
    }

    atomic_store(&feed_alive, false);
    free(rx_4ch);
    vTaskDelete(NULL);
}

static void duplex_fetch_task(void *arg)
{
    (void)arg;
    int16_t accum[DUPLEX_OUT_FRAME_SAMPLES];
    size_t accum_len = 0;
    const TickType_t delay = pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1;
    atomic_store(&fetch_alive, true);

    while (atomic_load(&duplex_running)) {
        const bool measure = atomic_load(&profiling);
        const int64_t start = measure ? esp_timer_get_time() : 0;
        afe_fetch_result_t *res = afe_iface->fetch(afe_data);
        if (measure) {
            const int64_t end = esp_timer_get_time();
            portENTER_CRITICAL(&stats_lock);
            if (profiled_locked(start, end)) {
                timing.fetch_us += end - start;
                ++timing.fetch_calls;
            }
            portEXIT_CRITICAL(&stats_lock);
        }
        if (res == NULL || res->ret_value == ESP_FAIL || res->data == NULL || res->data_size <= 0) {
            portENTER_CRITICAL(&stats_lock);
            ++stats.afe_errors;
            portEXIT_CRITICAL(&stats_lock);
            vTaskDelay(delay);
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
                nearic_signal_energy_t clean = {0};
                update_mic_levels(accum, &clean);
                portENTER_CRITICAL(&stats_lock);
                merge_energy(&stats.clean, clean);
                ++stats.afe_frames;
                if (vad_speech) ++stats.vad_frames;
                portEXIT_CRITICAL(&stats_lock);
                if (frame_cb != NULL) {
                    frame_cb(accum, vad_speech, clean.peak, frame_cb_ctx);
                }
                accum_len = 0;
            }
        }
    }
    atomic_store(&fetch_alive, false);
    vTaskDelete(NULL);
}

static bool try_create_afe(const char *format, afe_type_t type, afe_memory_alloc_mode_t memory_mode)
{
    afe_config_t *cfg = afe_config_init(format, NULL, type, AFE_MODE_LOW_COST);
    if (cfg == NULL) {
        return false;
    }
    cfg->aec_init = true;
    cfg->se_init = false;
    cfg->ns_init = true;
    cfg->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    cfg->vad_init = true;
    cfg->vad_mode = VAD_MODE_2;
    cfg->vad_min_speech_ms = 64;
    cfg->vad_min_noise_ms = 400;
    cfg->wakenet_init = false;
    cfg->agc_init = false;
    cfg->memory_alloc_mode = memory_mode;
    cfg->afe_perferred_core = 1;
    cfg->afe_perferred_priority = tskIDLE_PRIORITY + 5;
    afe_config_t *checked = afe_config_check(cfg);
    if (checked == NULL) {
        afe_config_free(cfg);
        return false;
    }
    afe_iface = esp_afe_handle_from_config(checked);
    afe_data = (afe_iface != NULL) ? afe_iface->create_from_config(checked) : NULL;
    if (afe_data != NULL && memory_mode == AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE) {
        /* Hot AFE buffers in internal SRAM keep AEC + NS inside the 32 ms block budget, but never at the
         * cost of starving Wi-Fi/TLS: give the memory back and retry with PSRAM-heavy placement. */
        const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (free_int < AFE_INTERNAL_RESERVE_BYTES) {
            ESP_LOGW(tag, "ESP-AFE %s balanced placement left free_int=%u < %u, falling back to PSRAM",
                     format, (unsigned)free_int, (unsigned)AFE_INTERNAL_RESERVE_BYTES);
            afe_iface->destroy(afe_data);
            afe_data = NULL;
        }
    }
    if (afe_data != NULL) {
        /* ESP-SR may resolve conflicting settings during configuration checks. */
        afe_mode_name = checked->afe_mode == AFE_MODE_HIGH_PERF ? "HIGH_PERF" : "LOW_COST";
        afe_type_name = checked->afe_type == AFE_TYPE_FD ? "FD" : "SR";
    }
    afe_config_free(checked);
    return afe_data != NULL;
}

esp_err_t nearic_audio_duplex_start(nearic_audio_duplex_frame_cb_t on_frame, void *user_ctx)
{
    if (atomic_load(&duplex_running)) {
        return ESP_OK;
    }

    mic_dev = (esp_codec_dev_handle_t)nearic_audio_volume_microphone_handle();
    if (mic_dev == NULL) {
        ESP_LOGW(tag, "ES7210 4-channel microphone handle unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    if (ref_ring == NULL) {
        ref_ring = heap_caps_calloc(REF_RING_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ref_ring == NULL) {
            ref_ring = calloc(REF_RING_SAMPLES, sizeof(int16_t));
        }
        if (ref_ring == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    /*
     * Configure ESP-AFE in 4-slot BOX-3B DMA order as "RMNN" (slot 0: MIC3 reference,
     * slot 1: omnidirectional MIC1 with MIC2 failover in nearic_prepare_afe_block,
     * slots 2..3: ignored). Selecting 1-mic "RMNN" routes to esp_afe_sr_1mic, which:
     *   1) disables the narrow 65 mm frontal MASE beamformer for true 360-degree pickup,
     *   2) runs WebRTC NS alongside LOW_COST AEC + VAD, and
     *   3) avoids esp-sr 2.6.2's multi-mic `esp_aec3_hps16fft_process(..., out=NULL)`
     *      NULL-memcpy panic when `se_init == false` on 2-mic "RMNM".
     * The last fallback repacks the same microphone and reference into "MR".
     */
    afe_input_channels = 4;
    /* Linear speech-recognition AEC + WebRTC NS + VAD. The full-duplex (FD) residual echo suppressor with
     * PSRAM placement took ~30.6 ms per 32 ms block during playback and starved fetch, so it is not used.
     * Prefer hot buffers in internal SRAM when the 20 KiB reserve survives, then PSRAM-heavy placement. */
    if (!try_create_afe("RMNN", AFE_TYPE_SR, AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE) &&
        !try_create_afe("RMNN", AFE_TYPE_SR, AFE_MEMORY_ALLOC_MORE_PSRAM)) {
        afe_input_channels = 2;
        if (!try_create_afe("MR", AFE_TYPE_SR, AFE_MEMORY_ALLOC_MORE_PSRAM)) {
            ESP_LOGW(tag, "ESP-AFE initialization failed (free_int=%u)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            return ESP_ERR_NO_MEM;
        }
    }

    /* Fail synchronously before advertising duplex or starting a fetch task with no input. */
    const int chunk_samples = afe_iface->get_feed_chunksize(afe_data);
    feed_samples = chunk_samples > 0 ? (size_t)chunk_samples : 512U;
    const size_t channels = 4U + 1U + (afe_input_channels == 2 ? 2U : 0U);
    int16_t *feed_buffer = heap_caps_calloc(feed_samples * channels, sizeof(int16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (feed_buffer == NULL) {
        atomic_store(&feed_alive, false);
        afe_iface->destroy(afe_data);
        afe_data = NULL;
        return ESP_ERR_NO_MEM;
    }
    frame_cb = on_frame;
    frame_cb_ctx = user_ctx;
    atomic_store(&duplex_running, true);

    TaskHandle_t feed_handle = NULL;
    const BaseType_t feed_ok = xTaskCreatePinnedToCore(
        duplex_feed_task, "nearic_afe_in", FEED_STACK_BYTES, feed_buffer, tskIDLE_PRIORITY + 6, &feed_handle, 1);
    BaseType_t fetch_ok = pdFAIL;
    if (feed_ok == pdPASS) {
        fetch_ok = xTaskCreatePinnedToCoreWithCaps(
            duplex_fetch_task, "nearic_afe_out", FETCH_STACK_BYTES, NULL, tskIDLE_PRIORITY + 5, NULL, 1,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fetch_ok != pdPASS) {
            fetch_ok = xTaskCreatePinnedToCore(
                duplex_fetch_task, "nearic_afe_out", FETCH_STACK_BYTES, NULL, tskIDLE_PRIORITY + 5, NULL, 1);
        }
    }
    if (fetch_ok != pdPASS) {
        atomic_store(&duplex_running, false);
        if (feed_ok == pdPASS) vTaskDelete(feed_handle);
        free(feed_buffer);
        afe_iface->destroy(afe_data);
        afe_data = NULL;
        return ESP_ERR_NO_MEM;
    }
    xTaskNotifyGive(feed_handle);

    ESP_LOGI(tag, "Full-duplex 16 kHz ES7210(%dch)+ES8311 ESP-AFE active on Core 1 (free_int=%u)",
             afe_input_channels, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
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
