#include "update_journal.h"

#include <stdbool.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

enum { JOURNAL_FORMAT = 1 };

static const char *const partition = "nearic_cfg";
static const char *const journal_namespace = "ota_journal";
static const char *const journal_key = "state";

static const char *const reason_key = "startup_reason";

// The activation restart carries the attempt into the target. Only that boot
// may record a reason. The rollback boot checks the same attempt in otadata/NVS.
#define STARTUP_ARMED UINT32_C(0x4e525341)
#define STARTUP_FAILED UINT32_C(0x4e525346)

typedef struct {
    uint8_t source_slot;
    uint8_t target_slot;
    uint8_t reason;
    uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE];
} startup_observation_t;

static RTC_NOINIT_ATTR struct {
    uint32_t marker;
    startup_observation_t observation;
} startup_reboot;
static bool startup_armed;

void nearic_update_journal_arm_startup(const nearic_update_journal_t *journal)
{
    startup_reboot.observation = (startup_observation_t){
        .source_slot = journal->source_slot,
        .target_slot = journal->target_slot,
    };
    memcpy(startup_reboot.observation.sha256, journal->attempt_sha256,
           sizeof(startup_reboot.observation.sha256));
    startup_reboot.marker = STARTUP_ARMED;
}

void nearic_update_begin_startup(esp_partition_subtype_t slot)
{
    startup_armed = esp_reset_reason() == ESP_RST_SW &&
                    startup_reboot.marker == STARTUP_ARMED &&
                    startup_reboot.observation.target_slot == slot;
    startup_reboot.marker = 0;
}

void nearic_update_note_startup_failure(nearic_startup_reason_t reason)
{
    if (startup_armed) {
        startup_reboot.observation.reason = reason;
        startup_reboot.marker = STARTUP_FAILED;
    }
}

static const char *reason_name(uint8_t reason)
{
    switch (reason) {
    case NEARIC_STARTUP_TIMEOUT: return "startup_timeout";
    case NEARIC_STARTUP_DISPLAY_FAILED: return "display_init_failed";
    case NEARIC_STARTUP_STORAGE_FAILED: return "storage_init_failed";
    case NEARIC_STARTUP_NETWORK_FAILED: return "network_init_failed";
    case NEARIC_STARTUP_SETTINGS_MISSING: return "settings_missing";
    case NEARIC_STARTUP_VALIDATION_FAILED: return "validation_failed";
    default: return NULL;
    }
}

static bool valid_slot(uint8_t subtype)
{
    return subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN && subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
}

static esp_err_t open_journal(nvs_open_mode_t mode, nvs_handle_t *handle)
{
    esp_err_t error = nvs_flash_init_partition(partition);
    return error == ESP_OK ? nvs_open_from_partition(partition, journal_namespace, mode, handle) : error;
}

esp_err_t nearic_update_journal_store(const nearic_update_journal_t *journal)
{
    nvs_handle_t handle;
    esp_err_t error = open_journal(NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_blob(handle, journal_key, journal, sizeof(*journal));
        if (error == ESP_OK) {
            error = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return error;
}

static esp_err_t save_reason(const startup_observation_t *observation)
{
    nvs_handle_t handle;
    esp_err_t error = open_journal(NVS_READWRITE, &handle);
    if (error != ESP_OK) {
        return error;
    }
    if (observation != NULL) {
        error = nvs_set_blob(handle, reason_key, observation, sizeof(*observation));
    } else {
        error = nvs_erase_key(handle, reason_key);
        if (error == ESP_ERR_NVS_NOT_FOUND) {
            error = ESP_OK;
        }
    }
    if (error == ESP_OK) {
        error = nvs_commit(handle);
    }
    nvs_close(handle);
    return error;
}

esp_err_t nearic_update_journal_clear_reason(void)
{
    return save_reason(NULL);
}

const char *nearic_update_journal_read_reason(const nearic_update_journal_t *journal)
{
    nvs_handle_t handle;
    if (open_journal(NVS_READONLY, &handle) != ESP_OK) {
        return NULL;
    }
    startup_observation_t observation;
    size_t size = sizeof(observation);
    esp_err_t error = nvs_get_blob(handle, reason_key, &observation, &size);
    nvs_close(handle);
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (error != ESP_OK || size != sizeof(observation) || running == NULL ||
        observation.source_slot != running->subtype ||
        memcmp(observation.sha256, journal->rejected_sha256, sizeof(observation.sha256)) != 0) {
        return NULL;
    }
    return reason_name(observation.reason);
}

static void reconcile_reason(const nearic_update_journal_t *journal, bool rolled_back)
{
    const startup_observation_t *observation = &startup_reboot.observation;
    bool matched = rolled_back && esp_reset_reason() == ESP_RST_SW &&
                   startup_reboot.marker == STARTUP_FAILED &&
                   observation->source_slot == journal->source_slot &&
                   observation->target_slot == journal->target_slot &&
                   memcmp(observation->sha256, journal->attempt_sha256, sizeof(observation->sha256)) == 0 &&
                   reason_name(observation->reason) != NULL;
    save_reason(matched ? observation : NULL);
}

static esp_err_t reconcile_attempt(nearic_update_journal_t *journal)
{
    const esp_partition_t *target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, journal->target_slot, NULL);
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (target == NULL || running == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_ota_img_states_t state;
    esp_err_t error = esp_ota_get_state_partition(target, &state);
    if (error != ESP_OK && error != ESP_ERR_NOT_FOUND) {
        return error;
    }
    if (running == target) {
        if (error != ESP_OK || (state != ESP_OTA_IMG_VALID && state != ESP_OTA_IMG_PENDING_VERIFY)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            return ESP_OK;
        }
    } else if (running->subtype != journal->source_slot) {
        return ESP_ERR_INVALID_STATE;
    } else if (error == ESP_OK) {
        if (state == ESP_OTA_IMG_NEW && esp_ota_get_boot_partition() == target) {
            return ESP_OK;
        }
        if (state != ESP_OTA_IMG_ABORTED && state != ESP_OTA_IMG_INVALID) {
            return ESP_ERR_INVALID_STATE;
        }
        journal->rollback = NEARIC_ROLLBACK_PENDING;
        memcpy(journal->rejected_sha256, journal->attempt_sha256, sizeof(journal->rejected_sha256));
    } else if (esp_ota_get_boot_partition() != running) {
        return ESP_ERR_INVALID_STATE;
    }

    reconcile_reason(journal, journal->rollback == NEARIC_ROLLBACK_PENDING);

    // The new image is confirmed, the rollback is known, or the slot was never selected.
    journal->source_slot = 0;
    journal->target_slot = 0;
    memset(journal->attempt_sha256, 0, sizeof(journal->attempt_sha256));
    error = nearic_update_journal_store(journal);
    if (error == ESP_OK) {
        startup_reboot.marker = 0;
    }
    return error;
}

esp_err_t nearic_update_journal_load(nearic_update_journal_t *journal)
{
    nvs_handle_t handle;
    size_t size = sizeof(*journal);
    esp_err_t error = open_journal(NVS_READONLY, &handle);
    if (error == ESP_OK) {
        error = nvs_get_blob(handle, journal_key, journal, &size);
        nvs_close(handle);
    }
    if (error == ESP_ERR_NVS_NOT_FOUND) {
        *journal = (nearic_update_journal_t){.format_version = JOURNAL_FORMAT};
        return ESP_OK;
    }
    if (error != ESP_OK) {
        return error;
    }
    if (size != sizeof(*journal) || journal->format_version != JOURNAL_FORMAT ||
        journal->rollback > NEARIC_ROLLBACK_ACKNOWLEDGED) {
        return ESP_ERR_INVALID_STATE;
    }
    if (journal->target_slot == 0) {
        startup_reboot.marker = 0;
        return journal->source_slot == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (!valid_slot(journal->target_slot) || !valid_slot(journal->source_slot) ||
        journal->target_slot == journal->source_slot || journal->rollback == NEARIC_ROLLBACK_PENDING) {
        return ESP_ERR_INVALID_STATE;
    }
    return reconcile_attempt(journal);
}
