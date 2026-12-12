#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define NEARIC_WAKE_SHA256_BYTES 32U
#define NEARIC_WAKE_MIN_WEIGHTS_BYTES 8192U
#define NEARIC_WAKE_MAX_WEIGHTS_BYTES 122880U
#define NEARIC_WAKE_SLOT_CAPACITY_BYTES (128U * 1024U)
#define NEARIC_WAKE_FLASH_SLOT_A_OFFSET 0xE20000U
#define NEARIC_WAKE_FLASH_SLOT_B_OFFSET 0xE40000U
#define NEARIC_WAKE_THRESHOLD_DEFAULT 82U
#define NEARIC_WAKE_THRESHOLD_MIN 50U
#define NEARIC_WAKE_THRESHOLD_MAX 98U

/* Canonical WakeWordModel entity from specs/003-voice-core/data-model.md */
typedef struct {
    char word_id[32];
    char display_name[64];
    char version[24];
    uint8_t sha256[NEARIC_WAKE_SHA256_BYTES];
    uint32_t weights_size;
    uint8_t slot_index;       /* 0 = built-in .rodata fallback ("nearic"), 1 = Flash Slot A, 2 = Flash Slot B */
    uint8_t threshold_scaled; /* 50..98 (default 82) */
    bool staged_pending;
} nearic_wake_word_model_t;

typedef struct {
    esp_err_t (*slot_write)(uint8_t slot_index, const uint8_t *data, size_t len, void *ctx);
    esp_err_t (*slot_read)(uint8_t slot_index, size_t offset, uint8_t *dst, size_t len, void *ctx);
    esp_err_t (*meta_save)(const void *blob, size_t len, void *ctx);
    esp_err_t (*meta_load)(void *blob, size_t max_len, size_t *out_len, void *ctx);
    const uint8_t *builtin_nearic_weights;
    size_t builtin_nearic_size;
    void *ctx;
} nearic_wake_store_hal_t;

typedef struct {
    nearic_wake_store_hal_t hal;
    nearic_wake_word_model_t active;
    nearic_wake_word_model_t staged;
    bool initialized;
} nearic_wake_word_store_t;

/* Validate fields against data-model.md constraints. */
bool nearic_wake_word_valid_id(const char *word_id);
const char *nearic_wake_word_default_display_name(const char *word_id);
bool nearic_wake_word_decode_sha256_hex(const char *hex_str, uint8_t out_sha[NEARIC_WAKE_SHA256_BYTES]);
void nearic_wake_word_encode_sha256_hex(const uint8_t sha[NEARIC_WAKE_SHA256_BYTES], char out_hex[65]);

/* Initialize store, restoring verified slot from NVS or falling back to built-in "Nearic | Ниарик". */
esp_err_t nearic_wake_word_store_init(nearic_wake_word_store_t *store, const nearic_wake_store_hal_t *custom_hal);

/* Read active WakeWordModel snapshot. */
void nearic_wake_word_store_get_active(const nearic_wake_word_store_t *store, nearic_wake_word_model_t *out_model);

/* Check whether desired (word_id, sha256) already matches active or staged model. */
bool nearic_wake_word_store_matches(const nearic_wake_word_store_t *store,
                                    const char *word_id,
                                    const uint8_t expected_sha256[NEARIC_WAKE_SHA256_BYTES]);

/*
 * Verify TFL3 header + SHA-256 + size bounds (8..120 KiB), write to the inactive A/B external
 * Flash slot (1 or 2), and either activate immediately (when !defer_until_sleep) or mark
 * staged_pending = true so active turn is never disrupted.
 */
esp_err_t nearic_wake_word_store_stage_and_apply(nearic_wake_word_store_t *store,
                                                 const char *word_id,
                                                 const char *display_name,
                                                 const char *version,
                                                 const uint8_t expected_sha256[NEARIC_WAKE_SHA256_BYTES],
                                                 uint8_t threshold_scaled,
                                                 const uint8_t *weights,
                                                 size_t weights_size,
                                                 bool defer_until_sleep,
                                                 bool *out_activated_now);

/* Commit a staged_pending wake-word model immediately upon returning to sleep (< 50 ms). */
bool nearic_wake_word_store_commit_staged(nearic_wake_word_store_t *store);

/* Load raw .tflite bytes of the currently active model into caller buffer (up to max_len). */
esp_err_t nearic_wake_word_store_load_active_weights(const nearic_wake_word_store_t *store,
                                                     uint8_t *dst,
                                                     size_t max_len,
                                                     size_t *out_len);
