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
/* Free internal SRAM left by the balanced placement; the PSRAM-heavy one always leaves enough. */
static size_t balance_free_internal = 64U * 1024U;
static afe_memory_alloc_mode_t created_memory;
static bool fail_feed_task;
static const char *expect_format;

/* Linear SR AEC only, never the full-duplex residual suppressor: RMNN balanced, RMNN PSRAM, MR PSRAM. */
afe_config_t *afe_config_init(const char *format, void *models, afe_type_t type, afe_mode_t mode)
{
    assert(afe_attempts < 3 && !models && mode == AFE_MODE_LOW_COST && type == AFE_TYPE_SR);
    assert(!strcmp(format, afe_attempts == 2 ? "MR" : "RMNN"));
    ++afe_attempts;
    config = (afe_config_t){.afe_type = type, .afe_mode = mode};
    return &config;
}

static esp_afe_sr_data_t *create(afe_config_t *cfg)
{
    assert(!cfg->se_init && cfg->aec_init && cfg->ns_init && cfg->vad_init);
    assert(cfg->memory_alloc_mode == (afe_attempts == 1 ? AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE
                                                        : AFE_MEMORY_ALLOC_MORE_PSRAM));
    created_memory = cfg->memory_alloc_mode;
    return afe_attempts > fail_first_profiles ? cfg : NULL;
}

size_t heap_caps_get_free_size(unsigned caps)
{
    assert(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return created_memory == AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE ? balance_free_internal : 64U * 1024U;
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
        if (fail_feed_task) {
            const nearic_audio_duplex_metadata_t meta = nearic_audio_duplex_get_metadata();
            assert(!strcmp(meta.afe_type, "SR") && !strcmp(meta.afe_mode, "LOW_COST"));
            assert(!strcmp(meta.afe_format, expect_format));
            assert(meta.afe_channels == (!strcmp(expect_format, "RMNN") ? 4U : 2U));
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
    static const struct {
        unsigned fail_first;
        size_t balance_free;
        unsigned attempts, destroys;
        afe_memory_alloc_mode_t memory;
        const char *format;
        esp_err_t result;
    } probes[] = {
        /* Balanced placement keeps the 20 KiB Wi-Fi/TLS reserve: the first profile is used. */
        {0, 20U * 1024U, 1, 1, AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE, "RMNN", ESP_ERR_NO_MEM},
        /* Balanced placement eats the reserve: destroyed at once, then PSRAM-heavy RMNN. */
        {0, 20U * 1024U - 1U, 2, 2, AFE_MEMORY_ALLOC_MORE_PSRAM, "RMNN", ESP_ERR_NO_MEM},
        {1, 64U * 1024U, 2, 1, AFE_MEMORY_ALLOC_MORE_PSRAM, "RMNN", ESP_ERR_NO_MEM},
        {2, 64U * 1024U, 3, 1, AFE_MEMORY_ALLOC_MORE_PSRAM, "MR", ESP_ERR_NO_MEM},
        {3, 64U * 1024U, 3, 0, AFE_MEMORY_ALLOC_MORE_PSRAM, NULL, ESP_ERR_NO_MEM},
    };
    fail_feed_task = true;
    for (size_t p = 0; p < sizeof(probes) / sizeof(probes[0]); ++p) {
        afe_attempts = destroy_count = 0;
        fail_first_profiles = probes[p].fail_first;
        balance_free_internal = probes[p].balance_free;
        expect_format = probes[p].format;
        assert(nearic_audio_duplex_start(NULL, NULL) == probes[p].result);
        assert(!nearic_audio_duplex_is_running() && !notified);
        assert(afe_attempts == probes[p].attempts && destroy_count == probes[p].destroys);
        assert(created_memory == probes[p].memory);
    }
    fail_feed_task = false;
    fail_first_profiles = afe_attempts = destroy_count = 0;
    balance_free_internal = 64U * 1024U;
    assert(nearic_audio_duplex_start(NULL, NULL) == ESP_OK);
    assert(psram_attempts == 1 && internal_attempts == (unsigned)fail_psram && !destroy_count);
    const nearic_audio_duplex_metadata_t meta = nearic_audio_duplex_get_metadata();
    assert(afe_attempts == 1 && !strcmp(meta.afe_type, "SR") && !strcmp(meta.afe_mode, "LOW_COST"));
    assert(created_memory == AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE);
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
