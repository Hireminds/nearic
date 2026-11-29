#include "audio_volume.h"

#include <stdatomic.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

enum {
    RECORD_VERSION = 1,
    HAS_LOCAL_EDIT = 1,
    HAS_SENT_CHANGE = 2,
};

typedef struct {
    uint64_t revision;
    uint8_t version;
    uint8_t value;
    uint8_t sent_value;
    uint8_t flags;
    char sent_id[NEARIC_VOLUME_CHANGE_ID_SIZE];
    uint8_t reserved[3];
} volume_record_t;

_Static_assert(sizeof(volume_record_t) == 48, "Volume NVS record layout changed");

static const char tag[] = "nearic_volume";
static const char partition[] = "nearic_cfg";
static const char name_space[] = "volume";
static const char record_key[] = "state";
static const char hex[] = "0123456789abcdef";
static SemaphoreHandle_t lock;
static esp_codec_dev_handle_t speaker;
static nearic_volume_state_t state = {.value = NEARIC_VOLUME_DEFAULT};

static esp_err_t read_volume(void)
{
    nvs_handle_t handle;
    esp_err_t error = nvs_open_from_partition(partition, name_space, NVS_READONLY, &handle);
    if (error != ESP_OK) {
        return error;
    }
    volume_record_t record = {0};
    size_t size = sizeof(record);
    error = nvs_get_blob(handle, record_key, &record, &size);
    nvs_close(handle);
    if (error != ESP_OK) {
        return error;
    }
    const bool active = (record.flags & HAS_SENT_CHANGE) != 0;
    if (size != sizeof(record) || record.version != RECORD_VERSION ||
        record.revision > NEARIC_VOLUME_MAX_REVISION || record.value > NEARIC_VOLUME_MAX ||
        (record.flags & ~(HAS_LOCAL_EDIT | HAS_SENT_CHANGE)) != 0 ||
        (active && (record.revision == NEARIC_VOLUME_MAX_REVISION || record.sent_value > NEARIC_VOLUME_MAX ||
                    record.sent_id[sizeof(record.sent_id) - 1] != '\0' ||
                    !nearic_volume_valid_change_id(record.sent_id)))) {
        return ESP_ERR_INVALID_STATE;
    }

    state = (nearic_volume_state_t){
        .revision = record.revision,
        .value = record.value,
        .dirty = (record.flags & HAS_LOCAL_EDIT) != 0,
    };
    if (active) {
        state.sent.active = true;
        state.sent.base_revision = state.revision;
        state.sent.value = record.sent_value;
        memcpy(state.sent.id, record.sent_id, sizeof(state.sent.id));
    }
    return ESP_OK;
}

static bool save_volume(const nearic_volume_state_t *next)
{
    volume_record_t record = {
        .revision = next->revision,
        .version = RECORD_VERSION,
        .value = next->value,
        .sent_value = next->sent.value,
        .flags = (next->dirty ? HAS_LOCAL_EDIT : 0) | (next->sent.active ? HAS_SENT_CHANGE : 0),
    };
    memcpy(record.sent_id, next->sent.id, sizeof(record.sent_id));
    nvs_handle_t handle;
    esp_err_t error = nvs_open_from_partition(partition, name_space, NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_blob(handle, record_key, &record, sizeof(record));
        if (error == ESP_OK) {
            error = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (error != ESP_OK) {
        ESP_LOGW(tag, "Could not store volume state: %s", esp_err_to_name(error));
        return false;
    }
    if (state.value != next->value && esp_codec_dev_set_out_vol(speaker, next->value) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Could not set speaker volume");
    }
    state = *next;
    return true;
}

esp_err_t nearic_audio_volume_init(void)
{
    if (lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t error = nvs_flash_init_partition(partition);
    if (error == ESP_OK) {
        error = read_volume();
    }
    if (error != ESP_OK && error != ESP_ERR_NVS_NOT_FOUND) {
        return error;
    }
    SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    speaker = bsp_audio_codec_speaker_init();
    if (speaker == NULL || esp_codec_dev_set_out_vol(speaker, state.value) != ESP_CODEC_DEV_OK) {
        if (speaker != NULL) {
            esp_codec_dev_delete(speaker);
            speaker = NULL;
        }
        vSemaphoreDelete(mutex);
        return ESP_FAIL;
    }
    lock = mutex;
    return ESP_OK;
}

bool nearic_audio_volume_available(void)
{
    return lock != NULL;
}

uint8_t nearic_audio_volume_level(void)
{
    if (!nearic_audio_volume_available()) {
        return NEARIC_VOLUME_DEFAULT;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    const uint8_t value = state.value;
    xSemaphoreGive(lock);
    return value;
}

uint8_t nearic_audio_volume_adjust(int step)
{
    if (!nearic_audio_volume_available()) {
        return NEARIC_VOLUME_DEFAULT;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    nearic_volume_state_t next = state;
    const int64_t shifted = (int64_t)state.value + step;
    const int value = shifted < 0 ? 0 : shifted > NEARIC_VOLUME_MAX ? NEARIC_VOLUME_MAX : (int)shifted;
    if (nearic_volume_set(&next, (uint8_t)value)) {
        save_volume(&next);
    }
    const uint8_t actual = state.value;
    xSemaphoreGive(lock);
    return actual;
}

bool nearic_audio_volume_prepare(nearic_volume_change_t *change)
{
    if (!nearic_audio_volume_available()) {
        return false;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (state.dirty && !state.sent.active) {
        uint8_t bytes[(NEARIC_VOLUME_CHANGE_ID_SIZE - 1) / 2];
        char id[NEARIC_VOLUME_CHANGE_ID_SIZE] = {0};
        esp_fill_random(bytes, sizeof(bytes));
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            id[2 * i] = hex[bytes[i] >> 4];
            id[2 * i + 1] = hex[bytes[i] & 15];
        }
        nearic_volume_state_t next = state;
        if (nearic_volume_begin(&next, id)) {
            save_volume(&next);
        }
    }
    const bool pending = state.sent.active;
    if (pending) {
        *change = state.sent;
    }
    xSemaphoreGive(lock);
    return pending;
}

void nearic_audio_volume_receive(const nearic_volume_snapshot_t *snapshot)
{
    if (!nearic_audio_volume_available()) {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    nearic_volume_state_t next = state;
    if (nearic_volume_reconcile(&next, snapshot)) {
        save_volume(&next);
    }
    xSemaphoreGive(lock);
}

static atomic_bool playing_test_sound;

static void play_test_sound(void *context)
{
    (void)context;
    // A fixed 1 kHz PCM signal makes successive gain settings comparable.
    static const int16_t cycle[16] = {
        0, 500, 920, 1200, 1300, 1200, 920, 500,
        0, -500, -920, -1200, -1300, -1200, -920, -500,
    };
    int16_t block[160];
    for (size_t i = 0; i < sizeof(block) / sizeof(block[0]); ++i) {
        block[i] = cycle[i % (sizeof(cycle) / sizeof(cycle[0]))];
    }
    esp_codec_dev_sample_info_t format = {
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
    };
    xSemaphoreTake(lock, portMAX_DELAY);
    int result = esp_codec_dev_open(speaker, &format);
    if (result == ESP_CODEC_DEV_OK) {
        for (unsigned i = 0; i < 15 && result == ESP_CODEC_DEV_OK; ++i) {
            result = esp_codec_dev_write(speaker, block, sizeof(block));
        }
        vTaskDelay(pdMS_TO_TICKS(160));
        esp_codec_dev_close(speaker);
    }
    xSemaphoreGive(lock);
    if (result != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Hardware qualification sound failed: %d", result);
    }
    atomic_store(&playing_test_sound, false);
    vTaskDelete(NULL);
}

void nearic_audio_volume_test_sound(void)
{
    if (!nearic_audio_volume_available() || atomic_exchange(&playing_test_sound, true)) {
        return;
    }
    if (xTaskCreate(play_test_sound, "volume_test", 4096, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        atomic_store(&playing_test_sound, false);
    }
}
