#include "audio_volume.h"

#include <stdatomic.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

enum {
    RECORD_VERSION = 1,
    HAS_LOCAL_EDIT = 1,
    HAS_SENT_CHANGE = 2,
    DUPLEX_RATE_HZ = 16000,
    /* 8 x 160 frames @ 16 kHz = 80 ms in DMA. Gives 48 ms of RX slack above 32 ms
     * (512-sample) AFE feed reads so duplex capture sustains 50 fps during TTS playback,
     * while staying within the < 80 ms barge-in flush budget. */
    DUPLEX_DMA_DESC_NUM = 8,
    DUPLEX_DMA_FRAME_NUM = 160,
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
static i2s_chan_handle_t duplex_tx_chan;
static i2s_chan_handle_t duplex_rx_chan;
static const audio_codec_data_if_t *duplex_i2s_data_if;
static esp_codec_dev_handle_t speaker;
static esp_codec_dev_handle_t microphone;
static const audio_codec_if_t *mic_codec_if;
static es7210_codec_cfg_t mic_cfg;
static const esp_codec_dev_sample_info_t mic_format = {
    .bits_per_sample = 16,
    .channel = 4,
    .sample_rate = DUPLEX_RATE_HZ,
};
static bool mic_init_deferred;
static _Atomic uint32_t mic_recoveries;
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
    if (state.value != next->value && speaker != NULL &&
        esp_codec_dev_set_out_vol(speaker, next->value) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(tag, "Could not set speaker volume");
    }
    state = *next;
    return true;
}

bool nearic_audio_volume_is_hw_muted(void)
{
    return gpio_get_level(BSP_MUTE_STATUS) == 0;
}

bool nearic_audio_volume_mic_init_deferred(void)
{
    /* Preserve the boot edge even if Mute is released before the feed task starts. */
    return mic_init_deferred;
}

uint32_t nearic_audio_volume_mic_recoveries(void)
{
    return atomic_load(&mic_recoveries);
}

/* Only the ES7210 control interface may be cycled. Reopening the device would
 * disable/reformat I2S0, which also clocks the live ES8311. */
static esp_err_t program_microphone(void)
{
    if (mic_codec_if != NULL) {
        /* Always recreate from a clean driver instance so no cached register state
         * survives an ES7210 power-rail cut; mic_cfg.ctrl_if remains owned separately. */
        (void)mic_codec_if->close(mic_codec_if);
        audio_codec_delete_codec_if(mic_codec_if);
        mic_codec_if = NULL;
    }
    mic_codec_if = es7210_codec_new(&mic_cfg);
    if (mic_codec_if == NULL) {
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = mic_format;
    const uint16_t mics = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    const uint16_t reference = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3);
    if (mic_codec_if->set_fs(mic_codec_if, &fs) != ESP_CODEC_DEV_OK ||
        mic_codec_if->enable(mic_codec_if, true) != ESP_CODEC_DEV_OK ||
        mic_codec_if->set_mic_channel_gain(mic_codec_if, mics, 36.0f) != ESP_CODEC_DEV_OK ||
        mic_codec_if->set_mic_channel_gain(mic_codec_if, reference, 0.0f) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t nearic_audio_volume_recover_microphone(void)
{
    if (lock == NULL || microphone == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    /* Let ES7210 I2C ACK be the ground truth of power availability rather than
     * gating on GPIO1 polarity; suppress warning noise while GPIO1 reports Mute. */
    const esp_err_t err = program_microphone();
    if (err == ESP_OK) {
        atomic_fetch_add(&mic_recoveries, 1);
    } else if (!nearic_audio_volume_is_hw_muted()) {
        ESP_LOGW(tag, "Could not restore ES7210");
    }
    xSemaphoreGive(lock);
    return err;
}

static esp_err_t init_low_latency_duplex_codecs(void)
{
    /* Match the BSP's active-low input. Never drive the external Mute latch. */
    const gpio_config_t mute_input = {
        .pin_bit_mask = 1ULL << BSP_MUTE_STATUS,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&mute_input);
    if (err != ESP_OK) {
        return err;
    }

    err = bsp_i2c_init();
    if (err != ESP_OK) {
        return err;
    }
    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (i2c_bus == NULL) {
        return ESP_FAIL;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = DUPLEX_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = DUPLEX_DMA_FRAME_NUM;
    chan_cfg.auto_clear = true;
    err = i2s_new_channel(&chan_cfg, &duplex_tx_chan, &duplex_rx_chan);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(DUPLEX_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    if (i2s_channel_init_std_mode(duplex_tx_chan, &std_cfg) != ESP_OK ||
        i2s_channel_enable(duplex_tx_chan) != ESP_OK ||
        i2s_channel_init_std_mode(duplex_rx_chan, &std_cfg) != ESP_OK ||
        i2s_channel_enable(duplex_rx_chan) != ESP_OK) {
        return ESP_FAIL;
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = CONFIG_BSP_I2S_NUM,
        .rx_handle = duplex_rx_chan,
        .tx_handle = duplex_tx_chan,
    };
    duplex_i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (duplex_i2s_data_if == NULL) {
        return ESP_FAIL;
    }

    /* Set the 4-channel RX frame width before opening TX. A data-only input
     * stays readable even when Mute has removed ES7210 power at boot. */
    audio_codec_i2c_cfg_t in_i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES7210_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_bus,
    };
    mic_cfg = (es7210_codec_cfg_t){
        .ctrl_if = audio_codec_new_i2c_ctrl(&in_i2c_cfg),
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    };
    if (mic_cfg.ctrl_if != NULL) {
        esp_codec_dev_cfg_t in_dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN,
            .codec_if = NULL,
            .data_if = duplex_i2s_data_if,
        };
        esp_codec_dev_sample_info_t in_fs = mic_format;
        esp_codec_dev_handle_t rx = esp_codec_dev_new(&in_dev_cfg);
        if (rx != NULL && esp_codec_dev_open(rx, &in_fs) == ESP_CODEC_DEV_OK) {
            microphone = rx;
            mic_init_deferred = program_microphone() != ESP_OK;
            if (mic_init_deferred) ESP_LOGI(tag, "ES7210 setup deferred, I2S RX active");
        } else {
            esp_codec_dev_delete(rx);
            ESP_LOGW(tag, "Could not open 4-channel I2S RX");
        }
    }

    /* Opening ES8311 second aligns TX to the 64*fs RX clock. Keep both open. */
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    audio_codec_i2c_cfg_t out_i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_bus,
    };
    const audio_codec_ctrl_if_t *out_ctrl_if = audio_codec_new_i2c_ctrl(&out_i2c_cfg);
    if (out_ctrl_if == NULL || gpio_if == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_hw_gain_t hw_gain = {
        .pa_voltage = 5.0f,
        .codec_dac_voltage = 3.3f,
    };
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = out_ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BSP_POWER_AMP_IO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = hw_gain,
    };
    const audio_codec_if_t *out_codec_if = es8311_codec_new(&es8311_cfg);
    if (out_codec_if == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t out_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if,
        .data_if = duplex_i2s_data_if,
    };
    speaker = esp_codec_dev_new(&out_dev_cfg);
    if (speaker == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_sample_info_t out_fs = {
        .bits_per_sample = 16,
        .channel = 1,
        .sample_rate = DUPLEX_RATE_HZ,
    };
    if (esp_codec_dev_open(speaker, &out_fs) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_set_out_vol(speaker, state.value) != ESP_CODEC_DEV_OK) {
        esp_codec_dev_delete(speaker);
        speaker = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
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
    if (init_low_latency_duplex_codecs() != ESP_OK) {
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

void *nearic_audio_volume_speaker_handle(void)
{
    return speaker;
}

void *nearic_audio_volume_microphone_handle(void)
{
    return microphone;
}
