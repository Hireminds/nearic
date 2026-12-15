#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "audio_duplex.h"
#include "audio_player.h"
#include "audio_volume.h"
#include "esp_codec_dev.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "voice_audio.h"
#include "voice_earcon.h"

#define FRAME 320U
#define LISTEN_SAMPLES (235U * 16U)
#define LISTEN_END_SAMPLES (225U * 16U)
#define REPLY_SAMPLES (80U * 16U)
#define PREFIX_SAMPLES (REPLY_SAMPLES + 20U * 16U)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static void check_tone(const int16_t *pcm, size_t length, int min_peak, int max_peak)
{
    int sum = 0, peak = 0;
    assert(pcm[0] == 0 && pcm[length - 1] == 0);
    for (size_t i = 0; i < length; ++i) {
        sum += pcm[i];
        int mag = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (mag > peak) peak = mag;
    }
    assert(sum == 0 && peak >= min_peak && peak <= max_peak);
}

/* Count fundamental cycles over a 30 ms window away from the fades. */
static unsigned cycles(const int16_t *pcm)
{
    unsigned count = 0;
    for (size_t i = 1; i < 30 * 16; ++i) {
        if (pcm[i - 1] < 0 && pcm[i] >= 0) ++count;
    }
    return count;
}

static void check_chunks(nearic_earcon_t cue, const int16_t *expected, size_t total)
{
    int16_t chunk[127];
    for (size_t offset = 0; offset < total;) {
        const size_t capacity = 1 + offset % ARRAY_LEN(chunk);
        const size_t n = nearic_earcon_render(cue, offset, chunk, capacity);
        assert(n == (total - offset < capacity ? total - offset : capacity));
        assert(!memcmp(chunk, expected + offset, n * sizeof(*chunk)));
        offset += n;
    }
    assert(nearic_earcon_render(cue, total, chunk, ARRAY_LEN(chunk)) == 0);
}

/* Drive the actual player task synchronously until it blocks awaiting its next notification. */
static TaskFunction_t worker;
static jmp_buf idle;
static bool notified;
static int16_t output[8192], ref[FRAME];
static size_t written, ref_samples, cue_samples;
static size_t interrupt_at;
static void (*after_first_write)(void);
static uint32_t pending_token;
static int16_t speech[VOICE_STREAM_PREBUFFER_BYTES / 2];

int xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack_bytes, void *context,
                            unsigned priority, TaskHandle_t *task, int core)
{
    (void)name; (void)stack_bytes; (void)context; (void)priority; (void)core;
    worker = fn;
    *task = &worker;
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == &worker);
    notified = true;
}

uint32_t ulTaskNotifyTake(int clear, TickType_t delay)
{
    assert(clear && delay == portMAX_DELAY);
    if (!notified) longjmp(idle, 1);
    notified = false;
    return 1;
}

static void run_worker(void)
{
    written = cue_samples = ref_samples = 0;
    if (setjmp(idle) == 0) worker(NULL);
}

int64_t esp_timer_get_time(void) { return 0; }
TickType_t xTaskGetTickCount(void) { return 0; }
void vTaskDelay(TickType_t ticks)
{
    /* Eleven TTS frames must still wait for the twelfth, even with a pending earcon. */
    assert(ticks && pending_token && written == 0);
    assert(nearic_audio_player_stream_write(pending_token, (uint8_t *)speech + sizeof(speech) - 640, 640));
    nearic_audio_player_stream_end(pending_token, true);
    pending_token = 0;
}

void *nearic_audio_volume_speaker_handle(void) { return output; }
uint8_t nearic_audio_volume_level(void) { return 65; }
uint8_t nearic_audio_volume_adjust(int step) { (void)step; assert(false); return 0; }
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t speaker, int volume)
{
    assert(speaker == output && volume == 65);
    return ESP_CODEC_DEV_OK;
}

void nearic_audio_duplex_reset_playback_ref(void) { ref_samples = 0; }
void nearic_audio_duplex_push_playback_ref(const int16_t *pcm, size_t count, bool earcon)
{
    assert(!ref_samples && count <= FRAME);
    ref_samples = count;
    memcpy(ref, pcm, count * sizeof(*pcm));
    if (earcon) {
        assert(nearic_audio_player_get_played_ms(NULL) == 0);
        cue_samples += count;
    }
}

int esp_codec_dev_write(esp_codec_dev_handle_t speaker, void *data, int bytes)
{
    assert(speaker == output && bytes > 0 && bytes % 2 == 0);
    size_t count = (size_t)bytes / 2;
    assert(written + count <= ARRAY_LEN(output));
    if (ref_samples) {
        assert(count == ref_samples && memcmp(ref, data, bytes) == 0);
        ref_samples = 0;
    } else {
        /* After flush only the stop tail may reach the codec without a reference. */
        assert(interrupt_at && count == FRAME);
        assert(memcmp(data, (int16_t[FRAME]){0}, bytes) == 0);
    }
    memcpy(output + written, data, bytes);
    written += count;
    if (written == FRAME && after_first_write) after_first_write();
    if (written == interrupt_at) {
        assert(nearic_audio_player_flush_barge_in(NULL) == 0);
    }
    return ESP_CODEC_DEV_OK;
}

static void queue_reply(void)
{
    const uint32_t token = nearic_audio_player_voice_stream_begin(7, 7);
    assert(token && nearic_audio_player_stream_write(token, (const uint8_t *)speech, FRAME * 2));
    nearic_audio_player_stream_end(token, true);
}

static void queue_wait(void)
{
    int16_t *wait = calloc(FRAME, sizeof(*wait));
    assert(wait);
    wait[0] = 123;
    nearic_audio_player_play_wait_clip((uint8_t *)wait, FRAME * 2, false);
}

static void play_short_stream(uint32_t stream, uint32_t turn, size_t count)
{
    uint32_t token = nearic_audio_player_voice_stream_begin(stream, turn);
    assert(token);
    if (count) assert(nearic_audio_player_stream_write(token, (const uint8_t *)speech, count * 2));
    nearic_audio_player_stream_end(token, true);
    run_worker();
}

int main(void)
{
    assert(nearic_audio_player_init() == ESP_OK);
    /* Active ducking must never muffle microphone open/close cues. */
    nearic_audio_player_set_duck_gain(280);
    nearic_audio_player_play_listen_earcon();
    run_worker();
    assert(cue_samples == LISTEN_SAMPLES);
    check_tone(output, LISTEN_SAMPLES, 20000, 23500);
    check_chunks(NEARIC_EARCON_LISTEN, output, LISTEN_SAMPLES);
    unsigned low = cycles(output + 10 * 16), high = cycles(output + 110 * 16);
    assert(low >= 23 && low <= 25 && high >= 34 && high <= 36);

    nearic_audio_player_play_listen_end_earcon();
    run_worker();
    nearic_audio_player_set_duck_gain(1000);
    assert(cue_samples == LISTEN_END_SAMPLES);
    check_tone(output, LISTEN_END_SAMPLES, 17000, 19800);
    check_chunks(NEARIC_EARCON_LISTEN_END, output, LISTEN_END_SAMPLES);
    high = cycles(output + 10 * 16);
    low = cycles(output + 110 * 16);
    assert(high >= 30 && high <= 32 && low >= 20 && low <= 22);

    /* A local wait clip is neither speech nor a reply cue. */
    queue_wait();
    run_worker();
    assert(!cue_samples && written >= FRAME && nearic_audio_player_get_played_ms(NULL) == 0);

    /* A quiet leading consonant followed by higher-amplitude speech. */
    for (size_t i = 0; i < ARRAY_LEN(speech); ++i) speech[i] = i < FRAME ? 7 : (int16_t)i;
    /* Once dequeued, both mic cues finish before the next clip or reply. */
    after_first_write = queue_wait;
    nearic_audio_player_play_listen_earcon();
    run_worker();
    assert(cue_samples == LISTEN_SAMPLES && output[LISTEN_SAMPLES + FRAME] == 123);
    check_chunks(NEARIC_EARCON_LISTEN, output, LISTEN_SAMPLES);

    after_first_write = queue_reply;
    nearic_audio_player_play_listen_end_earcon();
    run_worker();
    after_first_write = NULL;
    assert(cue_samples == LISTEN_END_SAMPLES + PREFIX_SAMPLES);
    check_chunks(NEARIC_EARCON_LISTEN_END, output, LISTEN_END_SAMPLES);
    assert(!memcmp(output + LISTEN_END_SAMPLES + FRAME + PREFIX_SAMPLES, speech, FRAME * 2));
    assert(nearic_audio_player_get_played_ms(NULL) == 20);

    play_short_stream(9, 1, 0);
    assert(written == 0);

    for (interrupt_at = FRAME; interrupt_at <= LISTEN_END_SAMPLES; interrupt_at += FRAME) {
        nearic_audio_player_play_listen_end_earcon();
        run_worker();
        assert(cue_samples == interrupt_at && written == interrupt_at + FRAME);
    }
    interrupt_at = 0;

    /* A cue still in the queue may yield to a fast reply before any DAC write. */
    nearic_audio_player_play_listen_end_earcon();
    pending_token = nearic_audio_player_voice_stream_begin(10, 1);
    assert(nearic_audio_player_stream_write(pending_token, (uint8_t *)speech, sizeof(speech) - 640));
    run_worker();
    assert(!pending_token && cue_samples == PREFIX_SAMPLES);
    check_tone(output, REPLY_SAMPLES, 2600, 3600);
    check_chunks(NEARIC_EARCON_REPLY, output, PREFIX_SAMPLES);
    unsigned reply = cycles(output + 5 * 16);
    assert(reply >= 16 && reply <= 17);
    for (size_t i = REPLY_SAMPLES; i < PREFIX_SAMPLES; ++i) assert(output[i] == 0);
    assert(!memcmp(output + PREFIX_SAMPLES, speech, sizeof(speech)));
    nearic_audio_player_stats_t stats = nearic_audio_player_take_diag_stats(false);
    assert(!stats.ring_underruns && !stats.inserted_silence_ms && !stats.dac_write_errors);
    uint32_t id = 0;
    assert(nearic_audio_player_get_played_ms(&id) == VOICE_STREAM_PREBUFFER_BYTES / 32U && id == 10);

    /* A second stream in this turn (e.g. acknowledgement then final answer). */
    play_short_stream(11, 1, FRAME);
    assert(cue_samples == 0 && !memcmp(output, speech, FRAME * 2));
    assert(nearic_audio_player_get_played_ms(&id) == 20 && id == 11);

    /* A barge-in after playback.start but before the player opens stream 12
     * must not report the previous stream's position. */
    const uint32_t played = nearic_audio_player_flush_barge_in(&id);
    assert(nearic_voice_played_ms(11, id, played) == 20);
    assert(nearic_voice_played_ms(12, id, played) == 0);

    /* A new turn with a short EOF still gets the full prefix, exactly once. */
    play_short_stream(12, 2, FRAME);
    assert(cue_samples == PREFIX_SAMPLES && !memcmp(output + PREFIX_SAMPLES, speech, FRAME * 2));
    assert(nearic_audio_player_get_played_ms(&id) == 20 && id == 12);

    /* Interrupt at every DAC boundary, including the end of the quiet gap. */
    for (interrupt_at = FRAME; interrupt_at <= PREFIX_SAMPLES; interrupt_at += FRAME) {
        const uint32_t stream = 12 + interrupt_at / FRAME;
        play_short_stream(stream, stream, FRAME);
        assert(cue_samples == interrupt_at && written == interrupt_at + FRAME);
        assert(nearic_audio_player_get_played_ms(&id) == 0 && id == stream);
        assert(!nearic_audio_player_voice_stream_busy(stream));
    }
    interrupt_at = 0;

    /* Cancelling before the worker runs must not consume the new turn's cue. */
    uint32_t cancelled = nearic_audio_player_voice_stream_begin(18, 18);
    assert(nearic_audio_player_stream_write(cancelled, (const uint8_t *)speech, FRAME * 2));
    nearic_audio_player_stream_end(cancelled, false);
    run_worker();
    assert(!written && !nearic_audio_player_voice_stream_busy(18));
    play_short_stream(19, 18, FRAME);
    assert(cue_samples == PREFIX_SAMPLES && nearic_audio_player_get_played_ms(&id) == 20 && id == 19);
    nearic_audio_player_stop();
    play_short_stream(20, 19, FRAME);
    assert(cue_samples == PREFIX_SAMPLES && nearic_audio_player_get_played_ms(&id) == 20 && id == 20);
    return 0;
}
