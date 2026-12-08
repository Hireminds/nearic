#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_partition.h"

enum { NEARIC_UPDATE_SHA256_SIZE = 32 };

typedef struct {
    const char *version;
    size_t size;
    uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE];
} nearic_update_image_t;

// Return at most capacity bytes, using zero bytes only at clean end of stream.
typedef esp_err_t (*nearic_update_read_t)(void *context, uint8_t *buffer, size_t capacity,
                                         size_t *received);

// Verify a complete signed image in the inactive slot without selecting it for boot.
esp_err_t nearic_update_stage(const nearic_update_image_t *image, nearic_update_read_t read,
                              void *context, esp_partition_subtype_t *slot);

// Call when activation is safe. Records the attempt before changing the boot partition.
// The caller owns the restart.
esp_err_t nearic_update_activate(void);

// Release an unactivated candidate, for example when the update owner loses access.
esp_err_t nearic_update_discard(void);

typedef enum {
    NEARIC_STARTUP_UNKNOWN,
    NEARIC_STARTUP_TIMEOUT,
    NEARIC_STARTUP_DISPLAY_FAILED,
    NEARIC_STARTUP_STORAGE_FAILED,
    NEARIC_STARTUP_NETWORK_FAILED,
    NEARIC_STARTUP_SETTINGS_MISSING,
    NEARIC_STARTUP_VALIDATION_FAILED,
} nearic_startup_reason_t;

// Track a software reboot across slots without waiting for flash in the failure path.
void nearic_update_begin_startup(esp_partition_subtype_t slot);
void nearic_update_note_startup_failure(nearic_startup_reason_t reason);

// Reconcile the journal with the boot state. ESP_OK means a rollback needs to be sent.
// Either output can be NULL. A missing observation returns a NULL reason.
// ESP_ERR_NOT_FOUND means no report.
esp_err_t nearic_update_read_rollback(uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE],
                                     const char **reason);

// Accept only the digest returned in an authenticated acknowledgement for this BOX.
esp_err_t nearic_update_acknowledge_rollback(const uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE]);
