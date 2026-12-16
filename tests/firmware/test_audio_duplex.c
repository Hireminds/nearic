#include <assert.h>
#include <setjmp.h>
#include <string.h>

#include "audio_duplex.h"
#include "esp_timer.h"
#include "audio_volume.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"

static int64_t now_us;
int64_t esp_timer_get_time(void) { return now_us += 10; }
static TaskFunction_t feed_task, fetch_task;
static void *feed_buffer;
static unsigned psram_attempts, internal_attempts, block, recoveries;
static bool fail_psram, notified;
static jmp_buf done;
static afe_config_t config;
static unsigned afe_attempts, fail_first_profiles, destroy_count;

afe_config_t *afe_config_init(const char *format, void *models, afe_type_t type, afe_mode_t mode)
{
    assert(afe_attempts < 3 && !models && mode == AFE_MODE_LOW_COST);
    assert(type == (afe_attempts == 0 ? AFE_TYPE_FD : AFE_TYPE_SR));
    assert(!strcmp(format, afe_attempts == 2 ? "MR" : "RMNN"));
    ++afe_attempts;
    config = (afe_config_t){.afe_type = type, .afe_mode = mode};
    return &config;
}

static esp_afe_sr_data_t *create(afe_config_t *cfg)
{
    assert(!cfg->se_init && cfg->aec_init && cfg->ns_init && cfg->vad_init);
    return afe_attempts > fail_first_profiles ? cfg : NULL;
}
static void destroy(esp_afe_sr_data_t *data)
{
    assert(data == &config);
    ++destroy_count;
}
static int chunksize(esp_afe_sr_data_t *data) { assert(data == &config); return 1; }
static int feed(esp_afe_sr_data_t *data, const int16_t *pcm)
{
    assert(data == &config);
    if (block <= 3) assert(pcm[1] == 123); /* Firmware never zeroes valid ADC samples on GPIO1 level. */
    if (block == 7) assert(pcm[0] == 800 && nearic_audio_duplex_get_ref_rms() == 800); /* Prove hardware MIC3. */
    if (block == 8) assert(pcm[0] == 0 && nearic_audio_duplex_get_ref_rms() == 600);   /* Proven, so no immediate earcon substitution; held level decays. */
    if (block == 32) assert(pcm[0] == 500 && nearic_audio_duplex_get_ref_rms() == 500); /* Software ref can't mask the raw zero streak. */
    if (block == 33) assert(pcm[0] == 0 && nearic_audio_duplex_get_ref_rms() == 375);   /* Successful recovery reset silent_blocks; held level decays. */
    if (block == 34) assert(pcm[0] == 500 && nearic_audio_duplex_get_ref_rms() == 500); /* And mic3_proven, so substitute immediately. */
    return 1;
}

static afe_fetch_result_t *fetch(esp_afe_sr_data_t *data)
{
    assert(data == &config);
    static int16_t pcm[320];
    static afe_fetch_result_t out = {.data = pcm, .data_size = sizeof(pcm)};
    static unsigned calls;
    if (++calls % 3U == 0) longjmp(done, 1);
    now_us += 14000;
    return &out;
}

const esp_afe_sr_iface_t *esp_afe_handle_from_config(const afe_config_t *cfg)
{
    assert(cfg == &config);
    static const esp_afe_sr_iface_t iface = {
        .create_from_config = create, .get_feed_chunksize = chunksize, .feed = feed, .fetch = fetch, .destroy = destroy,
    };
    return &iface;
}

void *nearic_audio_volume_microphone_handle(void) { return &config; }
bool nearic_audio_volume_mic_init_deferred(void) { return true; }
bool nearic_audio_volume_is_hw_muted(void) { return block <= 3; }
esp_err_t nearic_audio_volume_recover_microphone(void)
{
    /* Block 2: initial deferred attempt while still muted (returns NACK).
     * Block 6: 2 settle blocks after unmute edge on block 4 (succeeds).
     * Block 32: 25 zero blocks after proven block 7 (succeeds & resets mic3_proven). */
    if (recoveries == 0) {
        assert(block == 2U);
        ++recoveries;
        return ESP_FAIL;
    }
    assert(block == (recoveries == 1 ? 6U : 32U));
    ++recoveries;
    return ESP_OK;
}

int esp_codec_dev_read(esp_codec_dev_handle_t mic, void *data, int bytes)
{
    assert(mic == &config && bytes == 8);
    if (++block == 35) longjmp(done, 1);
    int16_t *pcm = data;
    memset(pcm, 0, bytes);
    if (block <= 3) pcm[1] = 123;
    if (block == 7) pcm[0] = 800;
    if (block >= 7) {
        nearic_audio_duplex_push_playback_ref((int16_t[]){500}, 1, block == 8 || block == 34);
    }
    return ESP_CODEC_DEV_OK;
}

int xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t bytes, void *ctx,
                            unsigned priority, TaskHandle_t *task, int core)
{
    assert(core == 1 && fn);
    if (!strcmp(name, "nearic_afe_in")) {
        assert(bytes == 6144 && ctx && priority == 6 && task && !feed_task);
        /* Probe each fallback without leaving a running duplex between tests. */
        if (fail_first_profiles) {
            const nearic_audio_duplex_metadata_t meta = nearic_audio_duplex_get_metadata();
            assert(!strcmp(meta.afe_type, "SR") && !strcmp(meta.afe_mode, "LOW_COST"));
            assert(!strcmp(meta.afe_format, fail_first_profiles == 1 ? "RMNN" : "MR"));
            assert(meta.afe_channels == (fail_first_profiles == 1 ? 4U : 2U));
            return pdFAIL;
        }
        feed_task = fn;
        feed_buffer = ctx;
        *task = &feed_task;
    } else {
        assert(!strcmp(name, "nearic_afe_out") && bytes == 16384 && priority == 5 && !ctx && !task);
        assert(fail_psram && psram_attempts == 1 && !internal_attempts);
        ++internal_attempts;
    }
    return pdPASS;
}

int xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t bytes, void *ctx,
                                    unsigned priority, TaskHandle_t *task, int core, unsigned caps)
{
    assert(feed_task && !strcmp(name, "nearic_afe_out") && !psram_attempts && !internal_attempts);
    assert(fn && !ctx && !task && core == 1 && bytes == 16384 && priority == 5);
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    fetch_task = fn;
    ++psram_attempts;
    return fail_psram ? pdFAIL : pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task) { assert(task == &feed_task); notified = true; }
uint32_t ulTaskNotifyTake(int clear, TickType_t delay)
{
    assert(notified && clear && delay == portMAX_DELAY);
    return 1;
}
void vTaskDelay(TickType_t ticks) { (void)ticks; assert(false); }
void vTaskDelete(TaskHandle_t task) { (void)task; assert(false); }

int main(int argc, char **argv)
{
    fail_psram = argc == 2 && !strcmp(argv[1], "--fail-psram");
    for (fail_first_profiles = 1; fail_first_profiles <= 3; ++fail_first_profiles) {
        afe_attempts = 0;
        assert(nearic_audio_duplex_start(NULL, NULL) == ESP_ERR_NO_MEM);
        assert(!nearic_audio_duplex_is_running() && !notified);
        assert(afe_attempts == (fail_first_profiles < 3 ? fail_first_profiles + 1 : 3));
        assert(destroy_count == (fail_first_profiles < 3 ? fail_first_profiles : 2));
    }
    fail_first_profiles = afe_attempts = 0;
    assert(nearic_audio_duplex_start(NULL, NULL) == ESP_OK);
    assert(psram_attempts == 1 && internal_attempts == (unsigned)fail_psram);
    const nearic_audio_duplex_metadata_t meta = nearic_audio_duplex_get_metadata();
    assert(afe_attempts == 1 && !strcmp(meta.afe_type, "FD") && !strcmp(meta.afe_mode, "LOW_COST"));
    assert(!strcmp(meta.afe_format, "RMNN") && meta.afe_channels == 4);
    nearic_audio_duplex_profile_until(1000);
    if (setjmp(done) == 0) feed_task(feed_buffer);
    assert(recoveries == 3 && block == 35);
    nearic_audio_duplex_take_diag_stats(NULL, true); /* unrelated turn stats */
    if (setjmp(done) == 0) fetch_task(NULL);
    nearic_duplex_timing_t timing = nearic_audio_duplex_take_timing();
    assert(timing.feed_calls == 34 && timing.fetch_calls == 2);
    assert(timing.mic_read_us == 340 && timing.prepare_us == 340 && timing.feed_us == 340);
    assert(timing.fetch_us == 28020);
    timing = nearic_audio_duplex_take_timing();
    assert(!timing.feed_calls && !timing.fetch_calls);
    /* A blocking fetch crossing the deadline cannot enter the next interval. */
    nearic_audio_duplex_profile_until(now_us / 1000 + 2);
    if (setjmp(done) == 0) fetch_task(NULL);
    assert(!nearic_audio_duplex_take_timing().fetch_calls);
    nearic_audio_duplex_reset_playback_ref();
    assert(nearic_audio_duplex_get_ref_rms() == 0);
    free(feed_buffer);
    return 0;
}
