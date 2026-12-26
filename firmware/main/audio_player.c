#include "audio_player.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "audio_duplex.h"
#include "audio_volume.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ext_ram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "voice_audio.h"
#include "voice_earcon.h"

#define SAMPLE_RATE_HZ 16000
#define CHUNK_SAMPLES 320 /* 20 ms at 16 kHz */
#define AUDIO_TASK_STACK 6144
#define STREAM_RING_BYTES (1024 * 1024)      /* ~32 seconds of 16 kHz 16-bit mono PCM in PSRAM */
#define STREAM_RING_FALLBACK_BYTES (256 * 1024)
#define STREAM_WRITE_WAIT_TICKS pdMS_TO_TICKS(2000)
#define STREAM_PREBUFFER_BYTES 22400         /* 700 ms jitter cushion for legacy HTTP demo streams */
#define TAIL_SILENCE_CHUNKS 2                /* 40 ms clean tail on normal EOF */

typedef enum { CLIP_NONE, CLIP_SPEECH, CLIP_LOCAL, CLIP_LISTEN, CLIP_LISTEN_END } clip_kind_t;

static bool is_mic_cue(clip_kind_t clip)
{
    return clip == CLIP_LISTEN || clip == CLIP_LISTEN_END;
}

static const char tag[] = "nearic_audio";
static const int16_t silence_mono[CHUNK_SAMPLES] = {0};
static SemaphoreHandle_t queue_lock;
static TaskHandle_t audio_task;
static uint8_t *pending_pcm;
static size_t pending_bytes;
static clip_kind_t pending_clip;
static bool pending_loop;
static bool mic_cue_playing; /* Protected by queue_lock, from dequeue to the next worker iteration. */
/* Only the audio worker writes to this non-DMA scratch buffer, for both clips and streams. */
static EXT_RAM_BSS_ATTR int16_t out_mono[CHUNK_SAMPLES];
static uint8_t *stream_ring;
static size_t ring_capacity;
static TickType_t voice_wait_left;
static size_t ring_read;
static size_t ring_write;
static size_t ring_used;
static uint32_t stream_generation;
static uint32_t active_voice_stream_id;
static uint32_t active_voice_turn;
static size_t stream_prebuffer_target = STREAM_PREBUFFER_BYTES;
static bool stream_active;
static bool stream_eof;
static atomic_bool stop_requested;
static atomic_bool fast_barge_flush;
static atomic_bool playing_now;
static atomic_uint_fast32_t target_duck_permille = 1000;

static portMUX_TYPE progress_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t played_speech_samples;
static uint32_t tracked_stream_id;
static nearic_audio_player_stats_t stats;

nearic_audio_player_stats_t nearic_audio_player_take_diag_stats(bool reset)
{
    portENTER_CRITICAL(&progress_lock);
    const nearic_audio_player_stats_t snapshot = stats;
    if (reset) memset(&stats, 0, sizeof(stats));
    portEXIT_CRITICAL(&progress_lock);
    return snapshot;
}

/* Speech peak limiter state; owned by the audio worker. */
static uint32_t peak_limit_gain_q15 = 32768U;

static bool write_mono(esp_codec_dev_handle_t speaker, const int16_t *mono, size_t samples, bool earcon)
{
    /* Serialize reference insertion with flush, never hold the queue mutex across DAC I/O. */
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    const bool stopped = atomic_load(&stop_requested);
    if (!stopped) nearic_audio_duplex_push_playback_ref(mono, samples, earcon);
    xSemaphoreGive(queue_lock);
    if (stopped && mono != silence_mono) return false;
    if (esp_codec_dev_write(speaker, (void *)mono, (int)(samples * sizeof(*mono))) == ESP_CODEC_DEV_OK) {
        return true;
    }
    portENTER_CRITICAL(&progress_lock);
    ++stats.dac_write_errors;
    portEXIT_CRITICAL(&progress_lock);
    return false;
}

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

static void reset_progress_counter(uint32_t stream_id)
{
    portENTER_CRITICAL(&progress_lock);
    tracked_stream_id = stream_id;
    played_speech_samples = 0;
    portEXIT_CRITICAL(&progress_lock);
}

static void add_progress_samples(uint32_t stream_id, uint32_t sample_count)
{
    portENTER_CRITICAL(&progress_lock);
    if (tracked_stream_id == stream_id) {
        played_speech_samples += sample_count;
    }
    portEXIT_CRITICAL(&progress_lock);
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

static int16_t apply_duck_sample(int16_t s, uint32_t *cur_permille, uint32_t goal_permille)
{
    if (*cur_permille < goal_permille) {
        uint32_t next = *cur_permille + 4U;
        *cur_permille = next > goal_permille ? goal_permille : next;
    } else if (*cur_permille > goal_permille) {
        uint32_t step = *cur_permille > 6U ? (*cur_permille - 6U) : 0U;
        *cur_permille = step < goal_permille ? goal_permille : step;
    }
    if (*cur_permille >= 1000U) {
        return s;
    }
    const int32_t scaled = ((int32_t)s * (int32_t)(*cur_permille)) / 1000;
    if (scaled > 32767) return 32767;
    if (scaled < -32768) return -32768;
    return (int16_t)scaled;
}

static bool play_earcon(esp_codec_dev_handle_t speaker, nearic_earcon_t cue, uint32_t *cur_duck)
{
    size_t offset = 0;
    while (!atomic_load(&stop_requested)) {
        const size_t n = nearic_earcon_render(cue, offset, out_mono, CHUNK_SAMPLES);
        if (n == 0) return true;
        if (cur_duck != NULL) {
            const uint32_t goal = atomic_load(&target_duck_permille);
            for (size_t i = 0; i < n; ++i) {
                out_mono[i] = apply_duck_sample(out_mono[i], cur_duck, goal);
            }
        }
        if (!write_mono(speaker, out_mono, n, true)) return false;
        offset += n;
    }
    return false;
}

static void play_buffer(esp_codec_dev_handle_t speaker,
                        const int16_t *samples,
                        size_t sample_count,
                        bool is_speech,
                        bool loop_until_stopped)
{
    esp_codec_dev_set_out_vol(speaker, nearic_audio_volume_level());

    uint32_t cur_duck = atomic_load(&target_duck_permille);
    bool visual_started = false;

    do {
        size_t offset = is_speech ? find_speech_start(samples, sample_count) : 0;
        while (offset < sample_count && !atomic_load(&stop_requested)) {
            size_t chunk = sample_count - offset;
            if (chunk > CHUNK_SAMPLES) {
                chunk = CHUNK_SAMPLES;
            }
            const uint32_t goal_duck = atomic_load(&target_duck_permille);
            for (size_t i = 0; i < chunk; ++i) {
                out_mono[i] = apply_duck_sample(samples[offset + i], &cur_duck, goal_duck);
            }
            if (is_speech && visual_started && !atomic_load(&stop_requested)) {
                update_levels_from_chunk(out_mono, chunk);
            }
            if (!write_mono(speaker, out_mono, chunk, false)) {
                if (!atomic_load(&stop_requested)) ESP_LOGW(tag, "Speaker write interrupted");
                loop_until_stopped = false;
                break;
            }
            if (is_speech && !visual_started && !atomic_load(&stop_requested)) {
                update_levels_from_chunk(out_mono, chunk);
                atomic_store(&playing_now, true);
                visual_started = true;
            }
            offset += chunk;
        }
    } while (loop_until_stopped && !atomic_load(&stop_requested));

    if (is_speech) {
        atomic_store(&playing_now, false);
        clear_levels();
    }
    const int tail_chunks = atomic_load(&fast_barge_flush) ? 1 : TAIL_SILENCE_CHUNKS;
    for (int t = 0; t < tail_chunks; ++t) {
        (void)write_mono(speaker, silence_mono, CHUNK_SAMPLES, false);
    }
}

static size_t ring_pop_even_locked(uint8_t *dst, size_t max_bytes)
{
    size_t avail = ring_used < max_bytes ? ring_used : max_bytes;
    avail &= ~(size_t)1;
    if (avail == 0 || stream_ring == NULL) {
        return 0;
    }
    const size_t first = ring_capacity - ring_read;
    if (avail <= first) {
        memcpy(dst, stream_ring + ring_read, avail);
    } else {
        memcpy(dst, stream_ring + ring_read, first);
        memcpy(dst + first, stream_ring, avail - first);
    }
    ring_read = (ring_read + avail) % ring_capacity;
    ring_used -= avail;
    return avail;
}

static void mark_stream_inactive(uint32_t token)
{
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    if (stream_generation == token) {
        stream_active = false;
    }
    xSemaphoreGive(queue_lock);
}

static void play_stream(esp_codec_dev_handle_t speaker,
                        uint32_t token,
                        size_t prebuffer_bytes,
                        uint32_t voice_stream_id,
                        uint32_t voice_turn)
{
    static uint32_t last_cued_turn;
    const bool count_voice_samples = (voice_stream_id != 0);
    const int64_t deadline_us = esp_timer_get_time() + 2000000;
    const TickType_t delay = pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1;
    while (true) {
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        const bool alive = stream_active && stream_generation == token;
        const bool ready = ring_used >= prebuffer_bytes || (stream_eof && ring_used >= 2);
        const bool done_empty = stream_eof && ring_used < 2;
        xSemaphoreGive(queue_lock);
        if (!alive || done_empty || atomic_load(&stop_requested)) {
            mark_stream_inactive(token);
            return;
        }
        if (ready || esp_timer_get_time() >= deadline_us) {
            break;
        }
        vTaskDelay(delay);
    }

    esp_codec_dev_set_out_vol(speaker, nearic_audio_volume_level());

    static EXT_RAM_BSS_ATTR int16_t mono[CHUNK_SAMPLES];

    /* Never trim leading samples on WSS voice streams: preserves initial unvoiced consonants
     * and keeps DAC playedMs 1:1 aligned with server audioOffsetMs timeline! */
    const size_t max_trim_samples = count_voice_samples ? 0U : (SAMPLE_RATE_HZ * 350 / 1000);
    const size_t lead_in_samples = SAMPLE_RATE_HZ * 10 / 1000;
    size_t trimmed_samples = 0;
    bool speech_started = count_voice_samples;
    bool visual_started = false;
    bool rebuffering = false;
    int stall_count = 0;
    uint32_t cur_duck = atomic_load(&target_duck_permille);

    while (!atomic_load(&stop_requested)) {
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        const bool alive = stream_generation == token;
        const bool resume = nearic_voice_can_resume(rebuffering, ring_used, stream_eof);
        const size_t got_bytes = alive && resume ? ring_pop_even_locked((uint8_t *)mono, sizeof(mono)) : 0;
        const bool eof = !alive || (stream_eof && ring_used < 2);
        xSemaphoreGive(queue_lock);

        if (!alive) {
            break;
        }
        if (got_bytes == 0) {
            if (eof || (!count_voice_samples && ++stall_count > 100)) {
                break;
            }
            if (!rebuffering) {
                portENTER_CRITICAL(&progress_lock);
                ++stats.ring_underruns;
                portEXIT_CRITICAL(&progress_lock);
                rebuffering = count_voice_samples;
            }
            if (!write_mono(speaker, silence_mono, CHUNK_SAMPLES, false)) break;
            portENTER_CRITICAL(&progress_lock);
            stats.inserted_silence_ms += 20;
            portEXIT_CRITICAL(&progress_lock);
            continue;
        }
        rebuffering = false;
        stall_count = 0;

        /* Wait for real downlink data, even on a short EOF or prebuffer timeout.
         * Keep the first PCM chunk intact in mono. Only its subsequent DAC write
         * advances playedMs, so an interruption during the prefix reports zero. */
        if (count_voice_samples && voice_turn != 0U && voice_turn != last_cued_turn) {
            last_cued_turn = voice_turn;
            if (!play_earcon(speaker, NEARIC_EARCON_REPLY, &cur_duck)) break;
        }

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
        const uint32_t goal_duck = atomic_load(&target_duck_permille);
        const bool limit_peaks = nearic_audio_volume_level() >= VOICE_PEAK_LIMIT_MIN_VOLUME;
        for (size_t i = 0; i < play_n; ++i) {
            const int16_t ducked = apply_duck_sample(mono[start + i], &cur_duck, goal_duck);
            out_mono[i] = limit_peaks ? nearic_voice_peak_limit_sample(&peak_limit_gain_q15, ducked) : ducked;
        }
        if (visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(out_mono, play_n);
        }
        if (!write_mono(speaker, out_mono, play_n, false)) {
            if (!atomic_load(&stop_requested)) ESP_LOGW(tag, "Speaker stream write interrupted");
            break;
        }
        if (count_voice_samples && !atomic_load(&stop_requested)) {
            add_progress_samples(voice_stream_id, (uint32_t)play_n);
        }
        if (!visual_started && !atomic_load(&stop_requested)) {
            update_levels_from_chunk(out_mono, play_n);
            atomic_store(&playing_now, true);
            visual_started = true;
        }
    }

    atomic_store(&playing_now, false);
    clear_levels();
    /* On barge-in, queue one 20 ms zero frame behind up to 80 ms of audio in DMA.
     * auto_clear keeps the output silent afterwards. */
    const int tail_chunks = atomic_load(&fast_barge_flush) ? 1 : TAIL_SILENCE_CHUNKS;
    for (int t = 0; t < tail_chunks; ++t) {
        (void)write_mono(speaker, silence_mono, CHUNK_SAMPLES, false);
    }
    mark_stream_inactive(token);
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
            clip_kind_t clip = CLIP_NONE;
            bool loop_clip = false;
            uint32_t next_stream = 0;
            size_t prebuf = STREAM_PREBUFFER_BYTES;
            uint32_t voice_stream_id = 0;
            uint32_t voice_turn = 0;

            xSemaphoreTake(queue_lock, portMAX_DELAY);
            if (stream_active && stream_generation != handled_stream_gen) {
                next_stream = stream_generation;
                handled_stream_gen = next_stream;
                prebuf = stream_prebuffer_target;
                voice_stream_id = active_voice_stream_id;
                voice_turn = active_voice_turn;
            } else if (pending_clip != CLIP_NONE) {
                buf = pending_pcm;
                len = pending_bytes;
                clip = pending_clip;
                loop_clip = pending_loop;
                pending_pcm = NULL;
                pending_bytes = 0;
                pending_clip = CLIP_NONE;
                pending_loop = false;
            }
            mic_cue_playing = is_mic_cue(clip);
            if (next_stream || clip != CLIP_NONE) {
                /* A concurrent flush after dequeue must not be undone by this worker. */
                atomic_store(&stop_requested, false);
                atomic_store(&fast_barge_flush, false);
            }
            xSemaphoreGive(queue_lock);

            esp_codec_dev_handle_t speaker = (esp_codec_dev_handle_t)nearic_audio_volume_speaker_handle();
            /* Restoring zero volume writes NVS. Keep it on this internal stack,
             * outside queue_lock and off the PSRAM-backed AFE callback. */
            if (speaker && (clip == CLIP_LISTEN || voice_stream_id != 0) && nearic_audio_volume_level() == 0U) {
                (void)nearic_audio_volume_adjust(20);
            }
            if (next_stream != 0) {
                if (speaker != NULL) {
                    play_stream(speaker, next_stream, prebuf, voice_stream_id, voice_turn);
                    atomic_store(&playing_now, false);
                } else {
                    mark_stream_inactive(next_stream);
                }
                continue;
            }
            if (clip == CLIP_NONE) {
                /* Flush any lagged software AEC reference tail once playback drains to idle
                 * so post-playback silence never synthesizes phantom -W*sw_ref speech in AFE. */
                nearic_audio_duplex_reset_playback_ref();
                break;
            }
            if (speaker == NULL) {
                free(buf);
                continue;
            }
            if (is_mic_cue(clip)) {
                esp_codec_dev_set_out_vol(speaker, nearic_audio_volume_level());
                const nearic_earcon_t cue = clip == CLIP_LISTEN ? NEARIC_EARCON_LISTEN : NEARIC_EARCON_LISTEN_END;
                /* Microphone open/close cues always play at full unducked amplitude so they carry across rooms. */
                (void)play_earcon(speaker, cue, NULL);
                (void)write_mono(speaker, silence_mono, CHUNK_SAMPLES, false);
            } else {
                play_buffer(speaker, (const int16_t *)buf, len / 2, clip == CLIP_SPEECH, loop_clip);
            }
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
    ring_capacity = STREAM_RING_BYTES;
    stream_ring = heap_caps_malloc(ring_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (stream_ring == NULL) {
        ESP_LOGW(tag, "1 MiB stream ring unavailable, trying 256 KiB in PSRAM");
        ring_capacity = STREAM_RING_FALLBACK_BYTES;
        stream_ring = heap_caps_malloc(ring_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (stream_ring == NULL) ESP_LOGW(tag, "Could not allocate PSRAM stream ring buffer");
    }
    /* Core 1 above nearic_afe_in (+6) / nearic_afe_out (+5): DAC feeding stays isolated from
     * Core 0 Wi-Fi/TLS/LVGL bursts. The worker mostly blocks in I2S writes. */
    if (xTaskCreatePinnedToCore(audio_worker, "nearic_audio", AUDIO_TASK_STACK, NULL,
                                tskIDLE_PRIORITY + 7, &audio_task, 1) != pdPASS) {
        free(stream_ring);
        stream_ring = NULL;
        vSemaphoreDelete(queue_lock);
        queue_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void enqueue_pcm(uint8_t *pcm_bytes, size_t byte_len, clip_kind_t clip, bool loop_until_stopped)
{
    if ((!is_mic_cue(clip) && (pcm_bytes == NULL || byte_len < 2)) ||
        queue_lock == NULL || audio_task == NULL) {
        free(pcm_bytes);
        return;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    ++stream_generation;
    active_voice_stream_id = 0;
    stream_active = false;
    stream_eof = true;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    free(pending_pcm);
    pending_pcm = pcm_bytes;
    pending_bytes = byte_len & ~(size_t)1;
    pending_clip = clip;
    pending_loop = loop_until_stopped;
    atomic_store(&target_duck_permille, 1000);
    if (!mic_cue_playing) atomic_store(&stop_requested, true);
    if (clip != CLIP_SPEECH) {
        atomic_store(&playing_now, false);
        clear_levels();
    }
    xSemaphoreGive(queue_lock);
    xTaskNotifyGive(audio_task);
}

void nearic_audio_player_play_pcm(uint8_t *pcm_bytes, size_t byte_len)
{
    enqueue_pcm(pcm_bytes, byte_len, CLIP_SPEECH, false);
}

void nearic_audio_player_play_wait_clip(uint8_t *pcm_bytes, size_t byte_len, bool loop_until_stopped)
{
    enqueue_pcm(pcm_bytes, byte_len, CLIP_LOCAL, loop_until_stopped);
}

void nearic_audio_player_play_listen_earcon(void)
{
    enqueue_pcm(NULL, 0, CLIP_LISTEN, false);
}

void nearic_audio_player_play_listen_end_earcon(void)
{
    enqueue_pcm(NULL, 0, CLIP_LISTEN_END, false);
}

static uint32_t begin_stream_internal(size_t prebuffer_bytes, uint32_t playback_stream_id, uint32_t voice_turn)
{
    if (queue_lock == NULL || audio_task == NULL || stream_ring == NULL) {
        return 0;
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    free(pending_pcm);
    pending_pcm = NULL;
    pending_bytes = 0;
    pending_clip = CLIP_NONE;
    pending_loop = false;
    ++stream_generation;
    if (stream_generation == 0) {
        ++stream_generation;
    }
    const uint32_t token = stream_generation;
    active_voice_stream_id = playback_stream_id;
    active_voice_turn = voice_turn;
    voice_wait_left = STREAM_WRITE_WAIT_TICKS;
    stream_prebuffer_target = prebuffer_bytes;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    stream_active = true;
    stream_eof = false;
    atomic_store(&target_duck_permille, 1000);
    if (playback_stream_id != 0) {
        reset_progress_counter(playback_stream_id);
    }
    if (!mic_cue_playing) atomic_store(&stop_requested, true);
    atomic_store(&playing_now, false);
    clear_levels();
    xSemaphoreGive(queue_lock);
    xTaskNotifyGive(audio_task);
    return token;
}

uint32_t nearic_audio_player_stream_begin(void)
{
    return begin_stream_internal(STREAM_PREBUFFER_BYTES, 0, 0);
}

uint32_t nearic_audio_player_voice_stream_begin(uint32_t playback_stream_id, uint32_t turn_generation)
{
    return begin_stream_internal(VOICE_STREAM_PREBUFFER_BYTES,
                                 playback_stream_id == 0 ? 1U : playback_stream_id, turn_generation);
}

bool nearic_audio_player_stream_write(uint32_t token, const uint8_t *pcm_bytes, size_t byte_len)
{
    if (token == 0 || pcm_bytes == NULL || byte_len == 0 || queue_lock == NULL || stream_ring == NULL) {
        return false;
    }
    const TickType_t start = xTaskGetTickCount();
    size_t offset = 0;
    while (offset < byte_len) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= STREAM_WRITE_WAIT_TICKS ||
            xSemaphoreTake(queue_lock, STREAM_WRITE_WAIT_TICKS - elapsed) != pdTRUE) {
            return false;
        }
        if (!stream_active || stream_generation != token) {
            xSemaphoreGive(queue_lock);
            return false;
        }
        const size_t free_space = ring_capacity - ring_used;
        const size_t rem = byte_len - offset;
        const size_t to_write = rem < free_space ? rem : free_space;
        if (to_write == 0) {
            /* Consecutive WSS callbacks share a delay budget. Even short waits per frame
             * can otherwise leave a pong queued behind seconds of cached audio. */
            TickType_t delay = pdMS_TO_TICKS(15);
            if (delay == 0) delay = 1;
            const TickType_t waited = xTaskGetTickCount() - start;
            if (waited >= STREAM_WRITE_WAIT_TICKS) delay = 0;
            else if (delay > STREAM_WRITE_WAIT_TICKS - waited) delay = STREAM_WRITE_WAIT_TICKS - waited;
            if (active_voice_stream_id != 0) {
                if (delay > voice_wait_left) delay = voice_wait_left;
                voice_wait_left -= delay;
            }
            xSemaphoreGive(queue_lock);
            if (delay == 0) return false;
            vTaskDelay(delay);
            continue;
        }
        const size_t first = ring_capacity - ring_write;
        if (to_write <= first) {
            memcpy(stream_ring + ring_write, pcm_bytes + offset, to_write);
        } else {
            memcpy(stream_ring + ring_write, pcm_bytes + offset, first);
            memcpy(stream_ring, pcm_bytes + offset + first, to_write - first);
        }
        ring_write = (ring_write + to_write) % ring_capacity;
        ring_used += to_write;
        offset += to_write;
        xSemaphoreGive(queue_lock);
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
            if (!mic_cue_playing) atomic_store(&stop_requested, true);
        }
    }
    xSemaphoreGive(queue_lock);
}

void nearic_audio_player_set_duck_gain(uint16_t gain_permille)
{
    if (gain_permille < 200U) gain_permille = 200U;
    if (gain_permille > 1000U) gain_permille = 1000U;
    atomic_store(&target_duck_permille, gain_permille);
}

uint32_t nearic_audio_player_get_played_ms(uint32_t *out_playback_stream_id)
{
    uint32_t id = 0;
    uint32_t samples = 0;
    portENTER_CRITICAL(&progress_lock);
    id = tracked_stream_id;
    samples = played_speech_samples;
    portEXIT_CRITICAL(&progress_lock);
    if (out_playback_stream_id != NULL) {
        *out_playback_stream_id = id;
    }
    return samples / (SAMPLE_RATE_HZ / 1000U);
}

uint32_t nearic_audio_player_flush_barge_in(uint32_t *out_playback_stream_id)
{
    const uint32_t played_ms = nearic_audio_player_get_played_ms(out_playback_stream_id);
    if (queue_lock == NULL) {
        nearic_audio_duplex_reset_playback_ref();
        return played_ms;
    }
    atomic_store(&fast_barge_flush, true);
    atomic_store(&target_duck_permille, 1000);
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    ++stream_generation;
    active_voice_stream_id = 0;
    stream_active = false;
    stream_eof = true;
    ring_read = 0;
    ring_write = 0;
    ring_used = 0;
    free(pending_pcm);
    pending_pcm = NULL;
    pending_bytes = 0;
    pending_clip = CLIP_NONE;
    pending_loop = false;
    atomic_store(&stop_requested, true);
    atomic_store(&playing_now, false);
    clear_levels();
    nearic_audio_duplex_reset_playback_ref();
    xSemaphoreGive(queue_lock);
    return played_ms;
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
    enqueue_pcm((uint8_t *)pcm, bytes, CLIP_LOCAL, false);
}

void nearic_audio_player_stop(void)
{
    (void)nearic_audio_player_flush_barge_in(NULL);
}

bool nearic_audio_player_is_playing(void)
{
    return atomic_load(&playing_now);
}

bool nearic_audio_player_voice_stream_busy(uint32_t playback_stream_id)
{
    if (queue_lock == NULL || playback_stream_id == 0) {
        return atomic_load(&playing_now);
    }
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    const bool active = stream_active && active_voice_stream_id == playback_stream_id;
    xSemaphoreGive(queue_lock);
    return active || atomic_load(&playing_now);
}

void nearic_audio_player_get_levels(uint8_t out_levels[9])
{
    portENTER_CRITICAL(&level_lock);
    memcpy(out_levels, current_levels, 9);
    portEXIT_CRITICAL(&level_lock);
}
