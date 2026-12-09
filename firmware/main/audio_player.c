#include "audio_player.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "audio_volume.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SAMPLE_RATE_HZ 16000
#define CHUNK_SAMPLES 320 /* 20 ms at 16 kHz */
#define AUDIO_TASK_STACK 6144
#define STREAM_RING_BYTES (256 * 1024) /* ~8 seconds of 16 kHz 16-bit mono PCM in PSRAM */
#define STREAM_PREBUFFER_BYTES 22400   /* 700 ms jitter cushion before DAC open */
#define WARMUP_SILENCE_CHUNKS 2        /* 40 ms silence to settle ES8311/NS4150 amp cleanly */
#define TAIL_SILENCE_CHUNKS 3          /* 60 ms silence tail so DMA never clips last syllable */

static const char tag[] = "nearic_audio";
static SemaphoreHandle_t queue_lock;
static TaskHandle_t audio_task;
static uint8_t *pending_pcm;
static size_t pending_bytes;
static bool pending_is_speech;
static uint8_t *stream_ring;
static size_t ring_read;
static size_t ring_write;
static size_t ring_used;
static uint32_t stream_generation;
static bool stream_active;
static bool stream_eof;
static atomic_bool stop_requested;
static atomic_bool playing_now;
static portMUX_TYPE level_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t current_levels[9];

static void set_levels(const uint8_t levels[9])
{
    portENTER_CRITICAL(&level_lock);
    memcpy(current_levels, levels, sizeof(current_levels));
    portEXIT_CRITICAL(&level_lock);
}

static void clear_levels(void)
{
    static const uint8_t zeros[9] = {0};
    set_levels(zeros);
}

static void update_levels_from_chunk(const int16_t *samples, size_t count)
{
    if (count < 9) {
        clear_levels();
        return;
    }
    uint8_t next[9];
    const size_t bucket = count / 9;
    for (size_t b = 0; b < 9; ++b) {
        uint32_t peak = 0;
        const size_t start = b * bucket;
        for (size_t i = 0; i < bucket; ++i) {
            int32_t v = samples[start + i];
            uint32_t mag = (uint32_t)(v < 0 ? -v : v);
            if (mag > peak) {
                peak = mag;
            }
        }
        // Normalize speech amplitude directly into box_voice_bar pixel heights (4..24).
        uint32_t scaled = 4 + (peak * 20 / 12000);
        if (scaled > 24) {
            scaled = 24;
        }
        next[b] = (uint8_t)scaled;
    }
    set_levels(next);
}

static size_t find_speech_start(const int16_t *samples, size_t sample_count)
{
    // Trim leading encoder silence (up to 350 ms), keeping 10 ms lead-in so speech onset stays crisp.
    const size_t max_trim = SAMPLE_RATE_HZ * 350 / 1000;
    const size_t lead_in = SAMPLE_RATE_HZ * 10 / 1000;
    const size_t limit = sample_count < max_trim ? sample_count : max_trim;
    for (size_t i = 0; i < limit; ++i) {
        int32_t v = samples[i];
        if (v < -300 || v > 300) {
            return i > lead_in ? (i - lead_in) : 0;
        }
    }
    return 0;
}

static void play_buffer(esp_codec_dev_handle_t speaker, const int16_t *samples, size_t sample_count, bool is_speech)
{
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = SAMPLE_RATE_HZ,
    };
    if (esp_codec_dev_open(speaker, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Could not open speaker codec");
        return;
    }
    esp_codec_dev_set_out_vol(speaker, nearic_audio_volume_level());

    static int16_t stereo[CHUNK_SAMPLES * 2];
    size_t offset = is_speech ? find_speech_start(samples, sample_count) : 0;
    bool visual_started = false;
    while (offset < sample_count && !atomic_load(&stop_requested)) {
        size_t chunk = sample_count - offset;
        if (chunk > CHUNK_SAMPLES) {
            chunk = CHUNK_SAMPLES;
        }
        for (size_t i = 0; i < chunk; ++i) {
            const int16_t s = samples[offset + i];
            stereo[i * 2] = s;
            stereo[i * 2 + 1] = s;
        }
        if (is_speech && visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(samples + offset, chunk);
        }
        if (esp_codec_dev_write(speaker, stereo, (int)(chunk * 2 * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(tag, "Speaker write interrupted");
            break;
        }
        if (is_speech && !visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(samples + offset, chunk);
            atomic_store(&playing_now, true);
            visual_started = true;
        }
        offset += chunk;
    }

    if (is_speech) {
        atomic_store(&playing_now, false);
        clear_levels();
    }
    // Flush a brief silence tail to prevent speaker click and avoid DMA clipping on close.
    memset(stereo, 0, sizeof(stereo));
    for (int t = 0; t < TAIL_SILENCE_CHUNKS; ++t) {
        esp_codec_dev_write(speaker, stereo, (int)sizeof(stereo));
    }
    esp_codec_dev_close(speaker);
}

static size_t ring_pop_even_locked(uint8_t *dst, size_t max_bytes)
{
    size_t avail = ring_used < max_bytes ? ring_used : max_bytes;
    avail &= ~(size_t)1;
    if (avail == 0 || stream_ring == NULL) {
        return 0;
    }
    const size_t first = STREAM_RING_BYTES - ring_read;
    if (avail <= first) {
        memcpy(dst, stream_ring + ring_read, avail);
    } else {
        memcpy(dst, stream_ring + ring_read, first);
        memcpy(dst + first, stream_ring, avail - first);
    }
    ring_read = (ring_read + avail) % STREAM_RING_BYTES;
    ring_used -= avail;
    return avail;
}

static void play_stream(esp_codec_dev_handle_t speaker, uint32_t token)
{
    // Wait briefly until initial 100 ms pre-buffer arrives (or EOF for very short clips).
    for (int wait_step = 0; wait_step < 400; ++wait_step) {
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        const bool alive = stream_active && stream_generation == token;
        const bool ready = ring_used >= STREAM_PREBUFFER_BYTES || (stream_eof && ring_used >= 2);
        const bool done_empty = stream_eof && ring_used < 2;
        xSemaphoreGive(queue_lock);
        if (!alive || done_empty || atomic_load(&stop_requested)) {
            return;
        }
        if (ready) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = SAMPLE_RATE_HZ,
    };
    if (esp_codec_dev_open(speaker, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Could not open speaker codec for stream");
        return;
    }
    esp_codec_dev_set_out_vol(speaker, nearic_audio_volume_level());

    static int16_t mono[CHUNK_SAMPLES];
    static int16_t stereo[CHUNK_SAMPLES * 2];
    // Prime I2S DMA + speaker amp with 40 ms clean silence before the first syllable.
    memset(stereo, 0, sizeof(stereo));
    for (int w = 0; w < WARMUP_SILENCE_CHUNKS && !atomic_load(&stop_requested); ++w) {
        esp_codec_dev_write(speaker, stereo, (int)sizeof(stereo));
    }

    const size_t max_trim_samples = SAMPLE_RATE_HZ * 350 / 1000;
    const size_t lead_in_samples = SAMPLE_RATE_HZ * 20 / 1000;
    size_t trimmed_samples = 0;
    bool speech_started = false;
    bool visual_started = false;
    int stall_count = 0;

    while (!atomic_load(&stop_requested)) {
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        const bool alive = stream_generation == token;
        const size_t got_bytes = alive ? ring_pop_even_locked((uint8_t *)mono, sizeof(mono)) : 0;
        const bool eof = !alive || (stream_eof && ring_used < 2);
        xSemaphoreGive(queue_lock);

        if (!alive) {
            break;
        }
        if (got_bytes == 0) {
            if (eof || ++stall_count > 100) {
                break;
            }
            // Feed clean silence instead of stalling I2S DMA so transient Wi-Fi jitter never buzzes.
            memset(stereo, 0, sizeof(stereo));
            esp_codec_dev_write(speaker, stereo, (int)sizeof(stereo));
            continue;
        }
        stall_count = 0;

        size_t samples = got_bytes / 2;
        size_t start = 0;
        if (!speech_started) {
            for (size_t i = 0; i < samples; ++i) {
                int32_t v = mono[i];
                if (v < -300 || v > 300) {
                    start = i > lead_in_samples ? (i - lead_in_samples) : 0;
                    speech_started = true;
                    break;
                }
            }
            if (!speech_started) {
                trimmed_samples += samples;
                if (trimmed_samples < max_trim_samples) {
                    continue;
                }
                speech_started = true;
                start = 0;
            }
        }

        const size_t play_n = samples - start;
        for (size_t i = 0; i < play_n; ++i) {
            const int16_t s = mono[start + i];
            stereo[i * 2] = s;
            stereo[i * 2 + 1] = s;
        }
        if (visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(mono + start, play_n);
        }
        if (esp_codec_dev_write(speaker, stereo, (int)(play_n * 2 * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(tag, "Speaker stream write interrupted");
            break;
        }
        if (!visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(mono + start, play_n);
            atomic_store(&playing_now, true);
            visual_started = true;
        }
    }

    atomic_store(&playing_now, false);
    clear_levels();
    memset(stereo, 0, sizeof(stereo));
    for (int t = 0; t < TAIL_SILENCE_CHUNKS; ++t) {
        esp_codec_dev_write(speaker, stereo, (int)sizeof(stereo));
    }
    esp_codec_dev_close(speaker);
}

static void audio_worker(void *arg)
{
    (void)arg;
    uint32_t handled_stream_gen = 0;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            uint8_t *buf = NULL;
            size_t len = 0;
            bool is_speech = false;
            uint32_t next_stream = 0;

            xSemaphoreTake(queue_lock, portMAX_DELAY);
            if (stream_active && stream_generation != handled_stream_gen) {
                next_stream = stream_generation;
                handled_stream_gen = next_stream;
            } else if (pending_pcm != NULL) {
                buf = pending_pcm;
                len = pending_bytes;
                is_speech = pending_is_speech;
                pending_pcm = NULL;
                pending_bytes = 0;
                pending_is_speech = false;
            }
            xSemaphoreGive(queue_lock);

            esp_codec_dev_handle_t speaker = (esp_codec_dev_handle_t)nearic_audio_volume_speaker_handle();
            if (next_stream != 0) {
                if (speaker != NULL) {
                    atomic_store(&stop_requested, false);
                    play_stream(speaker, next_stream);
                    atomic_store(&playing_now, false);
                }
                continue;
            }
            if (buf == NULL || len < 2) {
                free(buf);
                break;
            }
            if (speaker == NULL) {
                free(buf);
                break;
            }
            atomic_store(&stop_requested, false);
            play_buffer(speaker, (const int16_t *)buf, len / 2, is_speech);
            atomic_store(&playing_now, false);
            free(buf);
        }
    }
}

esp_err_t nearic_audio_player_init(void)
{
    if (audio_task != NULL) {
        return ESP_OK;
    }
    queue_lock = xSemaphoreCreateMutex();
    if (queue_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    stream_ring = heap_caps_malloc(STREAM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (stream_ring == NULL) {
        ESP_LOGW(tag, "Could not allocate PSRAM stream ring buffer");
    }
    if (xTaskCreate(audio_worker, "nearic_audio", AUDIO_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 6, &audio_task) != pdPASS) {
        free(stream_ring);
        stream_ring = NULL;
        vSemaphoreDelete(queue_lock);
        queue_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void enqueue_pcm(uint8_t *pcm_bytes, size_t byte_len, bool is_speech)
{
    if (pcm_bytes == NULL || byte_len < 2 || queue_lock == NULL || audio_task == NULL) {
        free(pcm_bytes);
        return;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    ++stream_generation;
    stream_active = false;
    stream_eof = true;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    free(pending_pcm);
    pending_pcm = pcm_bytes;
    pending_bytes = byte_len & ~(size_t)1;
    pending_is_speech = is_speech;
    atomic_store(&stop_requested, true);
    if (!is_speech) {
        atomic_store(&playing_now, false);
        clear_levels();
    }
    xSemaphoreGive(queue_lock);
    xTaskNotifyGive(audio_task);
}

void nearic_audio_player_play_pcm(uint8_t *pcm_bytes, size_t byte_len)
{
    enqueue_pcm(pcm_bytes, byte_len, true);
}

uint32_t nearic_audio_player_stream_begin(void)
{
    if (queue_lock == NULL || audio_task == NULL || stream_ring == NULL) {
        return 0;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    free(pending_pcm);
    pending_pcm = NULL;
    pending_bytes = 0;
    pending_is_speech = false;
    ++stream_generation;
    if (stream_generation == 0) {
        ++stream_generation;
    }
    const uint32_t token = stream_generation;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    stream_active = true;
    stream_eof = false;
    atomic_store(&stop_requested, true);
    atomic_store(&playing_now, false);
    clear_levels();
    xSemaphoreGive(queue_lock);
    xTaskNotifyGive(audio_task);
    return token;
}

bool nearic_audio_player_stream_write(uint32_t token, const uint8_t *pcm_bytes, size_t byte_len)
{
    if (token == 0 || pcm_bytes == NULL || byte_len == 0 || queue_lock == NULL || stream_ring == NULL) {
        return false;
    }
    size_t offset = 0;
    while (offset < byte_len) {
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        if (!stream_active || stream_generation != token) {
            xSemaphoreGive(queue_lock);
            return false;
        }
        const size_t free_space = STREAM_RING_BYTES - ring_used;
        const size_t rem = byte_len - offset;
        const size_t to_write = rem < free_space ? rem : free_space;
        if (to_write > 0) {
            const size_t first = STREAM_RING_BYTES - ring_write;
            if (to_write <= first) {
                memcpy(stream_ring + ring_write, pcm_bytes + offset, to_write);
            } else {
                memcpy(stream_ring + ring_write, pcm_bytes + offset, first);
                memcpy(stream_ring, pcm_bytes + offset + first, to_write - first);
            }
            ring_write = (ring_write + to_write) % STREAM_RING_BYTES;
            ring_used += to_write;
            offset += to_write;
        }
        xSemaphoreGive(queue_lock);
        if (to_write == 0) {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    return true;
}

void nearic_audio_player_stream_end(uint32_t token, bool ok)
{
    if (token == 0 || queue_lock == NULL) {
        return;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    if (stream_generation == token) {
        stream_eof = true;
        if (!ok) {
            stream_active = false;
            atomic_store(&stop_requested, true);
        }
    }
    xSemaphoreGive(queue_lock);
}

static void add_tone(int16_t *pcm, size_t total, size_t start, size_t dur, float freq_hz, float gain)
{
    const float two_pi_f = 6.2831853f * freq_hz / (float)SAMPLE_RATE_HZ;
    for (size_t i = 0; i < dur && start + i < total; ++i) {
        float t = (float)i / (float)dur;
        float env = t < 0.08f ? (t / 0.08f) : expf(-4.5f * (t - 0.08f));
        float val = sinf(two_pi_f * (float)i) * env * gain * 16000.0f;
        int32_t mixed = (int32_t)pcm[start + i] + (int32_t)val;
        if (mixed > 32767) mixed = 32767;
        if (mixed < -32768) mixed = -32768;
        pcm[start + i] = (int16_t)mixed;
    }
}

void nearic_audio_player_play_chime(nearic_chime_t chime)
{
    if (queue_lock == NULL || audio_task == NULL) {
        return;
    }
    const size_t samples = SAMPLE_RATE_HZ * 260 / 1000;
    const size_t bytes = samples * sizeof(int16_t);
    int16_t *pcm = heap_caps_calloc(samples, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm == NULL) {
        pcm = calloc(samples, sizeof(int16_t));
    }
    if (pcm == NULL) {
        return;
    }
    switch (chime) {
    case NEARIC_CHIME_LISTEN:
        add_tone(pcm, samples, 0, samples / 2, 587.33f, 0.55f);
        add_tone(pcm, samples, samples / 3, samples * 2 / 3, 880.0f, 0.60f);
        break;
    case NEARIC_CHIME_ASK:
        add_tone(pcm, samples, 0, samples / 2, 659.25f, 0.50f);
        add_tone(pcm, samples, samples / 3, samples * 2 / 3, 783.99f, 0.55f);
        break;
    case NEARIC_CHIME_CONFIRM:
        add_tone(pcm, samples, 0, samples / 2, 523.25f, 0.48f);
        add_tone(pcm, samples, samples / 4, samples * 3 / 4, 1046.5f, 0.52f);
        break;
    case NEARIC_CHIME_ALERT:
        add_tone(pcm, samples, 0, samples / 2, 740.0f, 0.60f);
        add_tone(pcm, samples, samples / 2, samples / 2, 587.33f, 0.55f);
        break;
    }
    enqueue_pcm((uint8_t *)pcm, bytes, false);
}

void nearic_audio_player_stop(void)
{
    if (queue_lock == NULL) {
        return;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    ++stream_generation;
    stream_active = false;
    stream_eof = true;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    free(pending_pcm);
    pending_pcm = NULL;
    pending_bytes = 0;
    pending_is_speech = false;
    atomic_store(&stop_requested, true);
    atomic_store(&playing_now, false);
    clear_levels();
    xSemaphoreGive(queue_lock);
}

bool nearic_audio_player_is_playing(void)
{
    return atomic_load(&playing_now);
}

void nearic_audio_player_get_levels(uint8_t out_levels[9])
{
    portENTER_CRITICAL(&level_lock);
    memcpy(out_levels, current_levels, 9);
    portEXIT_CRITICAL(&level_lock);
}
