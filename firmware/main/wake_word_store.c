#include "wake_word_store.h"

#include <string.h>

#include "mbedtls/sha256.h"

#ifdef ESP_PLATFORM
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

extern const uint8_t wake_nearic_default_tflite_start[] asm("_binary_wake_nearic_default_tflite_start");
extern const uint8_t wake_nearic_default_tflite_end[] asm("_binary_wake_nearic_default_tflite_end");
#endif

#define WAKE_RECORD_MAGIC 0x4E574B31U /* "NWK1" */

typedef struct {
    uint32_t magic;
    char word_id[32];
    char display_name[64];
    char version[24];
    uint8_t sha256[NEARIC_WAKE_SHA256_BYTES];
    uint32_t weights_size;
    uint8_t slot_index;
    uint8_t threshold_scaled;
    uint8_t reserved[2];
} wake_nvs_record_t;

static const char hex_digits[] = "0123456789abcdef";

static void compute_sha256(const uint8_t *data, size_t len, uint8_t out_sha[NEARIC_WAKE_SHA256_BYTES])
{
    mbedtls_sha256(data, len, out_sha, 0);
}

bool nearic_wake_word_valid_id(const char *word_id)
{
    if (word_id == NULL) {
        return false;
    }
    const size_t len = strlen(word_id);
    if (len < 2 || len >= 32) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = word_id[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

const char *nearic_wake_word_default_display_name(const char *word_id)
{
    if (word_id == NULL) {
        return "Nearic | Ниарик";
    }
    if (strcmp(word_id, "nearic") == 0) return "Nearic | Ниарик";
    if (strcmp(word_id, "claw") == 0) return "Claw";
    if (strcmp(word_id, "claude") == 0) return "Claude";
    if (strcmp(word_id, "codex") == 0) return "Codex";
    if (strcmp(word_id, "tamagent") == 0) return "Тамагент";
    return word_id;
}

bool nearic_wake_word_decode_sha256_hex(const char *hex_str, uint8_t out_sha[NEARIC_WAKE_SHA256_BYTES])
{
    if (hex_str == NULL || out_sha == NULL || strlen(hex_str) != NEARIC_WAKE_SHA256_BYTES * 2U) {
        return false;
    }
    for (size_t i = 0; i < NEARIC_WAKE_SHA256_BYTES; ++i) {
        int hi = -1;
        int lo = -1;
        for (int pair = 0; pair < 2; ++pair) {
            char c = hex_str[i * 2U + (size_t)pair];
            int v = -1;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F') v = 10 + (c - 'A');
            if (v < 0) return false;
            if (pair == 0) hi = v;
            else lo = v;
        }
        out_sha[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

void nearic_wake_word_encode_sha256_hex(const uint8_t sha[NEARIC_WAKE_SHA256_BYTES], char out_hex[65])
{
    if (sha == NULL || out_hex == NULL) {
        return;
    }
    for (size_t i = 0; i < NEARIC_WAKE_SHA256_BYTES; ++i) {
        out_hex[i * 2U] = hex_digits[(sha[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = hex_digits[sha[i] & 0x0FU];
    }
    out_hex[64] = '\0';
}

static bool valid_tflite_header(const uint8_t *weights, size_t weights_size)
{
    if (weights == NULL ||
        weights_size < NEARIC_WAKE_MIN_WEIGHTS_BYTES ||
        weights_size > NEARIC_WAKE_MAX_WEIGHTS_BYTES) {
        return false;
    }
    return memcmp(weights + 4, "TFL3", 4) == 0;
}

#ifdef ESP_PLATFORM
static const esp_partition_t *ext_slot_a;
static const esp_partition_t *ext_slot_b;

static esp_err_t ensure_external_slots_registered(void)
{
    if (ext_slot_a == NULL) {
        ext_slot_a = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "wake_a");
        if (ext_slot_a == NULL) {
            esp_err_t err = esp_partition_register_external(
                esp_flash_default_chip,
                NEARIC_WAKE_FLASH_SLOT_A_OFFSET,
                NEARIC_WAKE_SLOT_CAPACITY_BYTES,
                "wake_a",
                ESP_PARTITION_TYPE_DATA,
                0x40,
                &ext_slot_a);
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    if (ext_slot_b == NULL) {
        ext_slot_b = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "wake_b");
        if (ext_slot_b == NULL) {
            esp_err_t err = esp_partition_register_external(
                esp_flash_default_chip,
                NEARIC_WAKE_FLASH_SLOT_B_OFFSET,
                NEARIC_WAKE_SLOT_CAPACITY_BYTES,
                "wake_b",
                ESP_PARTITION_TYPE_DATA,
                0x41,
                &ext_slot_b);
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    return ESP_OK;
}

static const esp_partition_t *partition_for_slot(uint8_t slot_index)
{
    if (ensure_external_slots_registered() != ESP_OK) {
        return NULL;
    }
    if (slot_index == 1) return ext_slot_a;
    if (slot_index == 2) return ext_slot_b;
    return NULL;
}

static esp_err_t esp_hal_slot_write(uint8_t slot_index, const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    const esp_partition_t *part = partition_for_slot(slot_index);
    if (part == NULL || len > part->size) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t erase_len = (len + 4095U) & ~(size_t)4095U;
    esp_err_t err = esp_partition_erase_range(part, 0, erase_len);
    if (err != ESP_OK) {
        return err;
    }
    return esp_partition_write(part, 0, data, len);
}

static esp_err_t esp_hal_slot_read(uint8_t slot_index, size_t offset, uint8_t *dst, size_t len, void *ctx)
{
    (void)ctx;
    const esp_partition_t *part = partition_for_slot(slot_index);
    if (part == NULL || offset + len > part->size) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_partition_read(part, offset, dst, len);
}

static esp_err_t esp_hal_meta_save(const void *blob, size_t len, void *ctx)
{
    (void)ctx;
    (void)nvs_flash_init_partition("nearic_cfg");
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition("nearic_cfg", "wake_word", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "active", blob, len);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static esp_err_t esp_hal_meta_load(void *blob, size_t max_len, size_t *out_len, void *ctx)
{
    (void)ctx;
    (void)nvs_flash_init_partition("nearic_cfg");
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition("nearic_cfg", "wake_word", NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    size_t sz = max_len;
    err = nvs_get_blob(h, "active", blob, &sz);
    nvs_close(h);
    if (err == ESP_OK && out_len != NULL) {
        *out_len = sz;
    }
    return err;
}
#endif

static void populate_builtin_fallback(nearic_wake_word_store_t *store)
{
    nearic_wake_word_model_t fallback = {0};
    strcpy(fallback.word_id, "nearic");
    strcpy(fallback.display_name, "Nearic | Ниарик");
    strcpy(fallback.version, "1.0.2");
    fallback.slot_index = 0;
    fallback.threshold_scaled = NEARIC_WAKE_THRESHOLD_DEFAULT;
    fallback.staged_pending = false;

    if (store->hal.builtin_nearic_weights != NULL &&
        store->hal.builtin_nearic_size >= NEARIC_WAKE_MIN_WEIGHTS_BYTES &&
        store->hal.builtin_nearic_size <= NEARIC_WAKE_MAX_WEIGHTS_BYTES) {
        fallback.weights_size = (uint32_t)store->hal.builtin_nearic_size;
        compute_sha256(store->hal.builtin_nearic_weights, store->hal.builtin_nearic_size, fallback.sha256);
    } else {
        /* Deterministic SHA-256 of nearic@1.0.2 default 16-byte-aligned DS-CNN package. */
        (void)nearic_wake_word_decode_sha256_hex(
            "e7e76b48f67f196f66cabb1781e7a2571c613f948200cda34ac3e4f11169abfb",
            fallback.sha256);
        fallback.weights_size = 58768U;
    }
    store->active = fallback;
}

static bool verify_slot_sha256(const nearic_wake_word_store_t *store,
                               uint8_t slot_index,
                               uint32_t weights_size,
                               const uint8_t expected_sha[NEARIC_WAKE_SHA256_BYTES])
{
    if (store->hal.slot_read == NULL ||
        (slot_index != 1 && slot_index != 2) ||
        weights_size < NEARIC_WAKE_MIN_WEIGHTS_BYTES ||
        weights_size > NEARIC_WAKE_MAX_WEIGHTS_BYTES) {
        return false;
    }
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        return false;
    }
    uint8_t chunk[1024];
    size_t offset = 0;
    bool header_ok = false;
    while (offset < weights_size) {
        size_t n = weights_size - offset;
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        if (store->hal.slot_read(slot_index, offset, chunk, n, store->hal.ctx) != ESP_OK) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        if (offset == 0) {
            header_ok = n >= 8 && memcmp(chunk + 4, "TFL3", 4) == 0;
            if (!header_ok) {
                mbedtls_sha256_free(&ctx);
                return false;
            }
        }
        if (mbedtls_sha256_update(&ctx, chunk, n) != 0) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        offset += n;
    }
    uint8_t actual[NEARIC_WAKE_SHA256_BYTES];
    const int rc = mbedtls_sha256_finish(&ctx, actual);
    mbedtls_sha256_free(&ctx);
    return rc == 0 && memcmp(actual, expected_sha, NEARIC_WAKE_SHA256_BYTES) == 0;
}

static esp_err_t persist_model_meta(nearic_wake_word_store_t *store, const nearic_wake_word_model_t *model)
{
    if (store->hal.meta_save == NULL) {
        return ESP_OK;
    }
    wake_nvs_record_t rec = {0};
    rec.magic = WAKE_RECORD_MAGIC;
    memcpy(rec.word_id, model->word_id, sizeof(rec.word_id));
    memcpy(rec.display_name, model->display_name, sizeof(rec.display_name));
    memcpy(rec.version, model->version, sizeof(rec.version));
    memcpy(rec.sha256, model->sha256, sizeof(rec.sha256));
    rec.weights_size = model->weights_size;
    rec.slot_index = model->slot_index;
    rec.threshold_scaled = model->threshold_scaled;
    return store->hal.meta_save(&rec, sizeof(rec), store->hal.ctx);
}

esp_err_t nearic_wake_word_store_init(nearic_wake_word_store_t *store, const nearic_wake_store_hal_t *custom_hal)
{
    if (store == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(store, 0, sizeof(*store));
    if (custom_hal != NULL) {
        store->hal = *custom_hal;
    }
#ifdef ESP_PLATFORM
    if (custom_hal == NULL) {
        store->hal.slot_write = esp_hal_slot_write;
        store->hal.slot_read = esp_hal_slot_read;
        store->hal.meta_save = esp_hal_meta_save;
        store->hal.meta_load = esp_hal_meta_load;
        store->hal.builtin_nearic_weights = wake_nearic_default_tflite_start;
        store->hal.builtin_nearic_size =
            (size_t)(wake_nearic_default_tflite_end - wake_nearic_default_tflite_start);
    }
#endif

    populate_builtin_fallback(store);

    if (store->hal.meta_load != NULL) {
        wake_nvs_record_t rec = {0};
        size_t got = 0;
        if (store->hal.meta_load(&rec, sizeof(rec), &got, store->hal.ctx) == ESP_OK &&
            got == sizeof(rec) && rec.magic == WAKE_RECORD_MAGIC) {
            rec.word_id[sizeof(rec.word_id) - 1] = '\0';
            rec.display_name[sizeof(rec.display_name) - 1] = '\0';
            rec.version[sizeof(rec.version) - 1] = '\0';
            const bool valid_meta =
                nearic_wake_word_valid_id(rec.word_id) &&
                rec.display_name[0] != '\0' &&
                rec.version[0] != '\0' &&
                rec.threshold_scaled >= NEARIC_WAKE_THRESHOLD_MIN &&
                rec.threshold_scaled <= NEARIC_WAKE_THRESHOLD_MAX;
            if (valid_meta && rec.slot_index == 0 && strcmp(rec.word_id, "nearic") == 0) {
                store->active.threshold_scaled = rec.threshold_scaled;
            } else if (valid_meta && (rec.slot_index == 1 || rec.slot_index == 2) &&
                       verify_slot_sha256(store, rec.slot_index, rec.weights_size, rec.sha256)) {
                memset(&store->active, 0, sizeof(store->active));
                strcpy(store->active.word_id, rec.word_id);
                strcpy(store->active.display_name, rec.display_name);
                strcpy(store->active.version, rec.version);
                memcpy(store->active.sha256, rec.sha256, NEARIC_WAKE_SHA256_BYTES);
                store->active.weights_size = rec.weights_size;
                store->active.slot_index = rec.slot_index;
                store->active.threshold_scaled = rec.threshold_scaled;
                store->active.staged_pending = false;
            }
        }
    }

    store->initialized = true;
    return ESP_OK;
}

void nearic_wake_word_store_get_active(const nearic_wake_word_store_t *store, nearic_wake_word_model_t *out_model)
{
    if (store == NULL || out_model == NULL) {
        return;
    }
    *out_model = store->active;
    out_model->staged_pending = store->staged.staged_pending;
}

bool nearic_wake_word_store_matches(const nearic_wake_word_store_t *store,
                                    const char *word_id,
                                    const uint8_t expected_sha256[NEARIC_WAKE_SHA256_BYTES])
{
    if (store == NULL || !store->initialized || word_id == NULL || expected_sha256 == NULL) {
        return false;
    }
    if (strcmp(store->active.word_id, word_id) == 0 &&
        memcmp(store->active.sha256, expected_sha256, NEARIC_WAKE_SHA256_BYTES) == 0 &&
        !store->staged.staged_pending) {
        return true;
    }
    if (store->staged.staged_pending &&
        strcmp(store->staged.word_id, word_id) == 0 &&
        memcmp(store->staged.sha256, expected_sha256, NEARIC_WAKE_SHA256_BYTES) == 0) {
        return true;
    }
    return false;
}

esp_err_t nearic_wake_word_store_stage_and_apply(nearic_wake_word_store_t *store,
                                                 const char *word_id,
                                                 const char *display_name,
                                                 const char *version,
                                                 const uint8_t expected_sha256[NEARIC_WAKE_SHA256_BYTES],
                                                 uint8_t threshold_scaled,
                                                 const uint8_t *weights,
                                                 size_t weights_size,
                                                 bool defer_until_sleep,
                                                 bool *out_activated_now)
{
    if (out_activated_now != NULL) {
        *out_activated_now = false;
    }
    if (store == NULL || !store->initialized || !nearic_wake_word_valid_id(word_id) ||
        version == NULL || version[0] == '\0' || strlen(version) >= 24 ||
        expected_sha256 == NULL || !valid_tflite_header(weights, weights_size)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (threshold_scaled < NEARIC_WAKE_THRESHOLD_MIN || threshold_scaled > NEARIC_WAKE_THRESHOLD_MAX) {
        threshold_scaled = NEARIC_WAKE_THRESHOLD_DEFAULT;
    }

    uint8_t actual_sha[NEARIC_WAKE_SHA256_BYTES];
    compute_sha256(weights, weights_size, actual_sha);
    if (memcmp(actual_sha, expected_sha256, NEARIC_WAKE_SHA256_BYTES) != 0) {
        /* Reject tampered/corrupted payload without touching active slot! */
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Built-in fallback match optimization: if returning to built-in nearic@1.0.0 with identical SHA-256, slot 0 works directly. */
    uint8_t target_slot = 0;
    if (strcmp(word_id, "nearic") == 0 &&
        store->hal.builtin_nearic_weights != NULL &&
        store->hal.builtin_nearic_size == weights_size) {
        uint8_t builtin_sha[NEARIC_WAKE_SHA256_BYTES];
        compute_sha256(store->hal.builtin_nearic_weights, store->hal.builtin_nearic_size, builtin_sha);
        if (memcmp(builtin_sha, actual_sha, NEARIC_WAKE_SHA256_BYTES) == 0) {
            target_slot = 0;
        } else {
            target_slot = (store->active.slot_index == 1) ? 2 : 1;
        }
    } else {
        /* Always write to the INACTIVE A/B slot so active inference weights stay untouched. */
        target_slot = (store->active.slot_index == 1) ? 2 : 1;
    }

    if (target_slot != 0) {
        if (store->hal.slot_write == NULL || store->hal.slot_read == NULL) {
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t write_err = store->hal.slot_write(target_slot, weights, weights_size, store->hal.ctx);
        if (write_err != ESP_OK) {
            return write_err;
        }
        if (!verify_slot_sha256(store, target_slot, (uint32_t)weights_size, actual_sha)) {
            return ESP_FAIL;
        }
    }

    const char *resolved_display = (display_name != NULL && display_name[0] != '\0')
        ? display_name
        : nearic_wake_word_default_display_name(word_id);
    if (strlen(resolved_display) >= sizeof(store->staged.display_name)) {
        return ESP_ERR_INVALID_ARG;
    }

    nearic_wake_word_model_t next = {0};
    strcpy(next.word_id, word_id);
    strcpy(next.display_name, resolved_display);
    strcpy(next.version, version);
    memcpy(next.sha256, actual_sha, NEARIC_WAKE_SHA256_BYTES);
    next.weights_size = (uint32_t)weights_size;
    next.slot_index = target_slot;
    next.threshold_scaled = threshold_scaled;

    if (defer_until_sleep) {
        next.staged_pending = true;
        store->staged = next;
        store->active.staged_pending = true;
        return ESP_OK;
    }

    next.staged_pending = false;
    esp_err_t save_err = persist_model_meta(store, &next);
    if (save_err != ESP_OK) {
        return save_err;
    }
    store->active = next;
    memset(&store->staged, 0, sizeof(store->staged));
    if (out_activated_now != NULL) {
        *out_activated_now = true;
    }
    return ESP_OK;
}

bool nearic_wake_word_store_commit_staged(nearic_wake_word_store_t *store)
{
    if (store == NULL || !store->initialized || !store->staged.staged_pending) {
        return false;
    }
    if (store->staged.slot_index != 0 &&
        !verify_slot_sha256(store, store->staged.slot_index, store->staged.weights_size, store->staged.sha256)) {
        memset(&store->staged, 0, sizeof(store->staged));
        store->active.staged_pending = false;
        return false;
    }
    nearic_wake_word_model_t next = store->staged;
    next.staged_pending = false;
    if (persist_model_meta(store, &next) != ESP_OK) {
        return false;
    }
    store->active = next;
    memset(&store->staged, 0, sizeof(store->staged));
    return true;
}

esp_err_t nearic_wake_word_store_load_active_weights(const nearic_wake_word_store_t *store,
                                                     uint8_t *dst,
                                                     size_t max_len,
                                                     size_t *out_len)
{
    if (store == NULL || !store->initialized || dst == NULL || max_len < store->active.weights_size) {
        return ESP_ERR_INVALID_ARG;
    }
    if (store->active.slot_index == 0) {
        if (store->hal.builtin_nearic_weights == NULL ||
            store->hal.builtin_nearic_size != store->active.weights_size) {
            return ESP_ERR_NOT_FOUND;
        }
        memcpy(dst, store->hal.builtin_nearic_weights, store->active.weights_size);
    } else {
        if (store->hal.slot_read == NULL) {
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t err = store->hal.slot_read(
            store->active.slot_index, 0, dst, store->active.weights_size, store->hal.ctx);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (out_len != NULL) {
        *out_len = store->active.weights_size;
    }
    return ESP_OK;
}
