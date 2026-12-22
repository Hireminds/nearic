#include "hero_store.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/sha256.h"

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hero_clips.h"
#include "nvs.h"
#include "nvs_flash.h"
#define HERO_EXT_BSS_ATTR EXT_RAM_BSS_ATTR
#else
#define HERO_EXT_BSS_ATTR
#endif

#define HERO_NVS_MAGIC 0x4E485031U /* "NHP1" */

typedef struct {
    uint32_t magic;
    uint8_t active_is_builtin;
    uint8_t flash_valid;
    uint8_t reserved[2];
    char hero_id[32];
    char version[24];
    uint8_t sha256[NEARIC_HERO_SHA256_BYTES];
    char flash_hero_id[32];
    char flash_version[24];
    uint8_t flash_sha256[NEARIC_HERO_SHA256_BYTES];
    uint32_t flash_size;
} nearic_hero_nvs_record_t;

static void compute_sha256(const uint8_t *data, size_t len, uint8_t out_sha[NEARIC_HERO_SHA256_BYTES])
{
    mbedtls_sha256(data, len, out_sha, 0);
}

static void copy_str_bounded(char *dst, size_t dst_cap, const char *src)
{
    if (dst == NULL || dst_cap == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    const size_t n = strnlen(src, dst_cap - 1U);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void set_error_code(nearic_hero_store_t *store, const char *error_code)
{
    if (error_code != NULL && nearic_hero_valid_error_code(error_code)) {
        copy_str_bounded(store->error_code, sizeof(store->error_code), error_code);
    } else {
        store->error_code[0] = '\0';
    }
}

static void *default_alloc(size_t size, void *ctx)
{
    (void)ctx;
#ifdef ESP_PLATFORM
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(size);
#endif
}

static void default_free(void *ptr, void *ctx)
{
    (void)ctx;
    free(ptr);
}

#ifdef ESP_PLATFORM
static const char hero_tag[] = "nearic_hero_store";
static const esp_partition_t *ext_hero_part;

static esp_err_t ensure_hero_partition_registered(void)
{
    if (ext_hero_part == NULL) {
        ext_hero_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x42, "hero_a");
        if (ext_hero_part == NULL) {
            esp_err_t err = esp_partition_register_external(
                esp_flash_default_chip,
                NEARIC_HERO_FLASH_SLOT_OFFSET,
                NEARIC_HERO_FLASH_SLOT_CAPACITY,
                "hero_a",
                ESP_PARTITION_TYPE_DATA,
                0x42,
                &ext_hero_part);
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    return ESP_OK;
}

static esp_err_t esp_hal_slot_write(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    if (ensure_hero_partition_registered() != ESP_OK || ext_hero_part == NULL || len > ext_hero_part->size) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t erase_len = (len + 4095U) & ~(size_t)4095U;
    esp_err_t err = esp_partition_erase_range(ext_hero_part, 0, erase_len);
    if (err != ESP_OK) {
        return err;
    }
    return esp_partition_write(ext_hero_part, 0, data, len);
}

static esp_err_t esp_hal_slot_read(size_t offset, uint8_t *dst, size_t len, void *ctx)
{
    (void)ctx;
    if (ensure_hero_partition_registered() != ESP_OK || ext_hero_part == NULL || offset + len > ext_hero_part->size) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_partition_read(ext_hero_part, offset, dst, len);
}

static esp_err_t esp_hal_meta_save(const void *blob, size_t len, void *ctx)
{
    (void)ctx;
    (void)nvs_flash_init_partition("nearic_cfg");
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition("nearic_cfg", "hero_pack", NVS_READWRITE, &h);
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
    esp_err_t err = nvs_open_from_partition("nearic_cfg", "hero_pack", NVS_READONLY, &h);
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

static bool pack_matches(const nearic_hero_pack_view_t *pack,
                         const char *hero_id,
                         const uint8_t sha256[NEARIC_HERO_SHA256_BYTES])
{
    if (pack == NULL || hero_id == NULL || sha256 == NULL) {
        return false;
    }
    return strcmp(pack->hero_id, hero_id) == 0 &&
           memcmp(pack->sha256, sha256, NEARIC_HERO_SHA256_BYTES) == 0;
}

static nearic_hero_cache_entry_t *cache_find(nearic_hero_store_t *store,
                                             const char *hero_id,
                                             const uint8_t sha256[NEARIC_HERO_SHA256_BYTES])
{
    for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
        nearic_hero_cache_entry_t *entry = &store->cache[i];
        if (entry->in_use &&
            strcmp(entry->hero_id, hero_id) == 0 &&
            memcmp(entry->sha256, sha256, NEARIC_HERO_SHA256_BYTES) == 0) {
            return entry;
        }
    }
    return NULL;
}

static bool cache_entry_pinned(const nearic_hero_store_t *store, const nearic_hero_cache_entry_t *entry)
{
    return (&entry->view == store->active_pack) || (&entry->view == store->staged_pack);
}

static bool cache_evict_one(nearic_hero_store_t *store)
{
    int victim = -1;
    uint64_t oldest_seq = UINT64_MAX;
    for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
        const nearic_hero_cache_entry_t *entry = &store->cache[i];
        if (!entry->in_use || cache_entry_pinned(store, entry)) {
            continue;
        }
        if (entry->last_used_seq <= oldest_seq) {
            oldest_seq = entry->last_used_seq;
            victim = (int)i;
        }
    }
    if (victim < 0) {
        return false;
    }
    nearic_hero_cache_entry_t *entry = &store->cache[victim];
    if (entry->data != NULL) {
        store->hal.free_psram(entry->data, store->hal.ctx);
    }
    if (store->cache_total_bytes >= entry->size) {
        store->cache_total_bytes -= entry->size;
    } else {
        store->cache_total_bytes = 0U;
    }
    memset(entry, 0, sizeof(*entry));
    return true;
}

static nearic_hero_cache_entry_t *cache_insert(nearic_hero_store_t *store,
                                               const uint8_t *bytes,
                                               size_t len,
                                               const uint8_t sha256[NEARIC_HERO_SHA256_BYTES],
                                               const nearic_hero_pack_view_t *validated_view)
{
    nearic_hero_cache_entry_t *existing = cache_find(store, validated_view->hero_id, sha256);
    if (existing != NULL) {
        existing->last_used_seq = ++store->lru_clock;
        return existing;
    }
    if (len > NEARIC_HERO_CACHE_MAX_BYTES) {
        return NULL;
    }

    int free_idx = -1;
    for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
        if (!store->cache[i].in_use) {
            free_idx = (int)i;
            break;
        }
    }
    while (free_idx < 0 || store->cache_total_bytes + len > NEARIC_HERO_CACHE_MAX_BYTES) {
        if (!cache_evict_one(store)) {
            return NULL;
        }
        if (free_idx < 0) {
            for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
                if (!store->cache[i].in_use) {
                    free_idx = (int)i;
                    break;
                }
            }
        }
    }

    uint8_t *copy = store->hal.alloc_psram(len, store->hal.ctx);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, bytes, len);

    nearic_hero_pack_view_t reparsed = {0};
    if (!nearic_hero_pack_parse(copy, len, sha256, &reparsed)) {
        store->hal.free_psram(copy, store->hal.ctx);
        return NULL;
    }

    nearic_hero_cache_entry_t *slot = &store->cache[free_idx];
    memset(slot, 0, sizeof(*slot));
    slot->in_use = true;
    slot->last_used_seq = ++store->lru_clock;
    copy_str_bounded(slot->hero_id, sizeof(slot->hero_id), reparsed.hero_id);
    copy_str_bounded(slot->version, sizeof(slot->version), reparsed.version);
    memcpy(slot->sha256, sha256, NEARIC_HERO_SHA256_BYTES);
    slot->data = copy;
    slot->size = len;
    slot->view = reparsed;
    store->cache_total_bytes += len;
    return slot;
}

static bool verify_flash_readback_sha256(const nearic_hero_store_t *store,
                                         size_t len,
                                         const uint8_t expected_sha[NEARIC_HERO_SHA256_BYTES])
{
    if (store->hal.slot_read == NULL || len < NEARIC_HERO_MIN_PACK_BYTES || len > NEARIC_HERO_MAX_PACK_BYTES) {
        return false;
    }
    uint8_t chunk[1024];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        return false;
    }
    size_t offset = 0U;
    while (offset < len) {
        const size_t n = (len - offset < sizeof(chunk)) ? (len - offset) : sizeof(chunk);
        if (store->hal.slot_read(offset, chunk, n, store->hal.ctx) != ESP_OK) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        if (mbedtls_sha256_update(&ctx, chunk, n) != 0) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        offset += n;
    }
    uint8_t actual[NEARIC_HERO_SHA256_BYTES];
    const int rc = mbedtls_sha256_finish(&ctx, actual);
    mbedtls_sha256_free(&ctx);
    return rc == 0 && memcmp(actual, expected_sha, NEARIC_HERO_SHA256_BYTES) == 0;
}

static esp_err_t save_nvs_record(const nearic_hero_store_t *store,
                                 const nearic_hero_pack_view_t *target_active)
{
    if (store->hal.meta_save == NULL || target_active == NULL) {
        return ESP_OK;
    }
    nearic_hero_nvs_record_t rec = {0};
    rec.magic = HERO_NVS_MAGIC;
    rec.active_is_builtin = target_active->is_builtin ? 1U : 0U;
    rec.flash_valid = store->flash_valid ? 1U : 0U;
    copy_str_bounded(rec.hero_id, sizeof(rec.hero_id), target_active->hero_id);
    copy_str_bounded(rec.version, sizeof(rec.version), target_active->version);
    memcpy(rec.sha256, target_active->sha256, NEARIC_HERO_SHA256_BYTES);
    if (store->flash_valid) {
        copy_str_bounded(rec.flash_hero_id, sizeof(rec.flash_hero_id), store->flash_hero_id);
        copy_str_bounded(rec.flash_version, sizeof(rec.flash_version), store->flash_version);
        memcpy(rec.flash_sha256, store->flash_sha256, NEARIC_HERO_SHA256_BYTES);
        rec.flash_size = store->flash_size;
    }
    return store->hal.meta_save(&rec, sizeof(rec), store->hal.ctx);
}

static esp_err_t persist_pack_to_flash(nearic_hero_store_t *store,
                                       const nearic_hero_pack_view_t *view,
                                       const uint8_t *bytes,
                                       size_t len)
{
    if (store->flash_valid &&
        store->flash_size == (uint32_t)len &&
        strcmp(store->flash_hero_id, view->hero_id) == 0 &&
        memcmp(store->flash_sha256, view->sha256, NEARIC_HERO_SHA256_BYTES) == 0) {
        return save_nvs_record(store, view);
    }
    if (store->hal.slot_write == NULL || store->hal.slot_read == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t err = store->hal.slot_write(bytes, len, store->hal.ctx);
    if (err != ESP_OK) {
        return err;
    }
    if (!verify_flash_readback_sha256(store, len, view->sha256)) {
        return ESP_ERR_INVALID_CRC;
    }
    store->flash_valid = true;
    copy_str_bounded(store->flash_hero_id, sizeof(store->flash_hero_id), view->hero_id);
    copy_str_bounded(store->flash_version, sizeof(store->flash_version), view->version);
    memcpy(store->flash_sha256, view->sha256, NEARIC_HERO_SHA256_BYTES);
    store->flash_size = (uint32_t)len;
    return save_nvs_record(store, view);
}

static nearic_hero_cache_entry_t *load_flash_slot_into_cache(nearic_hero_store_t *store,
                                                             const char *expected_hero_id,
                                                             const char *expected_version,
                                                             const uint8_t expected_sha[NEARIC_HERO_SHA256_BYTES],
                                                             uint32_t flash_size)
{
    if (store->hal.slot_read == NULL ||
        flash_size < NEARIC_HERO_MIN_PACK_BYTES ||
        flash_size > NEARIC_HERO_MAX_PACK_BYTES ||
        flash_size > NEARIC_HERO_FLASH_SLOT_CAPACITY) {
        return NULL;
    }
    uint8_t *tmp = store->hal.alloc_psram(flash_size, store->hal.ctx);
    if (tmp == NULL) {
        return NULL;
    }
    if (store->hal.slot_read(0U, tmp, flash_size, store->hal.ctx) != ESP_OK) {
        store->hal.free_psram(tmp, store->hal.ctx);
        return NULL;
    }
    uint8_t actual_sha[NEARIC_HERO_SHA256_BYTES];
    compute_sha256(tmp, flash_size, actual_sha);
    if (memcmp(actual_sha, expected_sha, NEARIC_HERO_SHA256_BYTES) != 0) {
        store->hal.free_psram(tmp, store->hal.ctx);
        return NULL;
    }
    nearic_hero_pack_view_t parsed = {0};
    if (!nearic_hero_pack_parse(tmp, flash_size, actual_sha, &parsed) ||
        strcmp(parsed.hero_id, expected_hero_id) != 0 ||
        strcmp(parsed.version, expected_version) != 0) {
        store->hal.free_psram(tmp, store->hal.ctx);
        return NULL;
    }
    nearic_hero_cache_entry_t *entry = cache_insert(store, tmp, flash_size, actual_sha, &parsed);
    store->hal.free_psram(tmp, store->hal.ctx);
    return entry;
}

esp_err_t nearic_hero_store_init_builtin(nearic_hero_store_t *store, const nearic_hero_store_hal_t *custom_hal)
{
    if (store == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(store, 0, sizeof(*store));
    if (custom_hal != NULL) {
        store->hal = *custom_hal;
    }
#ifdef ESP_PLATFORM
    if (store->hal.slot_write == NULL && custom_hal == NULL) {
        store->hal.slot_write = esp_hal_slot_write;
        store->hal.slot_read = esp_hal_slot_read;
        store->hal.meta_save = esp_hal_meta_save;
        store->hal.meta_load = esp_hal_meta_load;
    }
    if (store->hal.builtin_pack == NULL) {
        store->hal.builtin_pack = nearic_hero_builtin_explorer_pack();
    }
#endif
    if (store->hal.alloc_psram == NULL) {
        store->hal.alloc_psram = default_alloc;
    }
    if (store->hal.free_psram == NULL) {
        store->hal.free_psram = default_free;
    }
    if (store->hal.builtin_pack == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    store->builtin = store->hal.builtin_pack;
    store->active_pack = store->builtin;
    store->active_generation = 1U;
    store->sync_status = NEARIC_HERO_SYNC_SYNCED;
    store->initialized = true;
    store->persisted_checked = false;
    return ESP_OK;
}

void nearic_hero_store_load_persisted(nearic_hero_store_t *store)
{
    if (store == NULL || !store->initialized || store->persisted_checked) {
        return;
    }
    store->persisted_checked = true;
    if (store->hal.meta_load != NULL) {
        nearic_hero_nvs_record_t rec = {0};
        size_t len = 0U;
        if (store->hal.meta_load(&rec, sizeof(rec), &len, store->hal.ctx) == ESP_OK &&
            len == sizeof(rec) &&
            rec.magic == HERO_NVS_MAGIC) {
            if (rec.flash_valid != 0U &&
                nearic_hero_valid_id(rec.flash_hero_id) &&
                nearic_hero_valid_version(rec.flash_version) &&
                rec.flash_size >= NEARIC_HERO_MIN_PACK_BYTES &&
                rec.flash_size <= NEARIC_HERO_MAX_PACK_BYTES) {
                store->flash_valid = true;
                copy_str_bounded(store->flash_hero_id, sizeof(store->flash_hero_id), rec.flash_hero_id);
                copy_str_bounded(store->flash_version, sizeof(store->flash_version), rec.flash_version);
                memcpy(store->flash_sha256, rec.flash_sha256, NEARIC_HERO_SHA256_BYTES);
                store->flash_size = rec.flash_size;
            }
            if (rec.active_is_builtin == 0U) {
                nearic_hero_cache_entry_t *loaded = store->flash_valid
                    ? load_flash_slot_into_cache(store, rec.flash_hero_id, rec.flash_version,
                                                 rec.flash_sha256, rec.flash_size)
                    : NULL;
                if (loaded != NULL &&
                    strcmp(loaded->hero_id, rec.hero_id) == 0 &&
                    memcmp(loaded->sha256, rec.sha256, NEARIC_HERO_SHA256_BYTES) == 0) {
                    store->active_pack = &loaded->view;
                    store->active_generation++;
                    store->sync_status = NEARIC_HERO_SYNC_SYNCED;
                    store->error_code[0] = '\0';
                } else {
                    /* Automatic fallback to built-in explorer on Flash corruption. */
                    store->flash_valid = false;
                    store->active_pack = store->builtin;
                    store->sync_status = NEARIC_HERO_SYNC_FAILED;
                    set_error_code(store, "flash_corrupt");
                }
            }
        }
    }
}

esp_err_t nearic_hero_store_init(nearic_hero_store_t *store, const nearic_hero_store_hal_t *custom_hal)
{
    esp_err_t err = nearic_hero_store_init_builtin(store, custom_hal);
    if (err == ESP_OK) {
        nearic_hero_store_load_persisted(store);
    }
    return err;
}

void nearic_hero_store_deinit(nearic_hero_store_t *store)
{
    if (store == NULL) {
        return;
    }
    for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
        if (store->cache[i].in_use && store->cache[i].data != NULL) {
            store->hal.free_psram(store->cache[i].data, store->hal.ctx);
        }
    }
    memset(store, 0, sizeof(*store));
}

const nearic_hero_pack_view_t *nearic_hero_store_get_active(const nearic_hero_store_t *store)
{
    if (store == NULL || !store->initialized) {
        return NULL;
    }
    return store->active_pack;
}

uint32_t nearic_hero_store_get_generation(const nearic_hero_store_t *store)
{
    if (store == NULL || !store->initialized) {
        return 0U;
    }
    return store->active_generation;
}

bool nearic_hero_store_has_staged(const nearic_hero_store_t *store)
{
    return store != NULL && store->initialized && store->staged_pack != NULL;
}

void nearic_hero_store_get_report(const nearic_hero_store_t *store, nearic_hero_active_report_t *out_report)
{
    if (store == NULL || !store->initialized || out_report == NULL || store->active_pack == NULL) {
        return;
    }
    memset(out_report, 0, sizeof(*out_report));
    copy_str_bounded(out_report->hero_id, sizeof(out_report->hero_id), store->active_pack->hero_id);
    copy_str_bounded(out_report->version, sizeof(out_report->version), store->active_pack->version);
    memcpy(out_report->sha256, store->active_pack->sha256, NEARIC_HERO_SHA256_BYTES);
    out_report->sync_status = store->sync_status;
    copy_str_bounded(out_report->error_code, sizeof(out_report->error_code), store->error_code);
}

void nearic_hero_store_set_status(nearic_hero_store_t *store,
                                  nearic_hero_sync_status_t status,
                                  const char *error_code)
{
    if (store == NULL || !store->initialized) {
        return;
    }
    store->sync_status = status;
    set_error_code(store, error_code);
}

static void apply_or_stage(nearic_hero_store_t *store,
                           const nearic_hero_pack_view_t *pack,
                           bool defer_until_idle)
{
    if (defer_until_idle) {
        store->staged_pack = pack;
        store->sync_status = NEARIC_HERO_SYNC_PENDING;
        store->error_code[0] = '\0';
    } else {
        store->staged_pack = NULL;
        if (store->active_pack != pack) {
            store->active_pack = pack;
            store->active_generation++;
        }
        store->sync_status = NEARIC_HERO_SYNC_SYNCED;
        store->error_code[0] = '\0';
    }
}

esp_err_t nearic_hero_store_set_desired(nearic_hero_store_t *store,
                                        const nearic_hero_desired_t *desired,
                                        bool defer_until_idle,
                                        bool *out_needs_download)
{
    if (out_needs_download != NULL) {
        *out_needs_download = false;
    }
    if (store == NULL || !store->initialized || desired == NULL || !desired->present) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!nearic_hero_valid_id(desired->hero_id) ||
        !nearic_hero_valid_version(desired->version) ||
        desired->size_bytes < NEARIC_HERO_MIN_PACK_BYTES ||
        desired->size_bytes > NEARIC_HERO_MAX_PACK_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }

    store->desired = *desired;

    /* Already active with matching ID and SHA-256 -> no-op. */
    if (pack_matches(store->active_pack, desired->hero_id, desired->sha256)) {
        store->staged_pack = NULL;
        store->desired.present = false;
        store->sync_status = NEARIC_HERO_SYNC_SYNCED;
        store->error_code[0] = '\0';
        return ESP_OK;
    }

    /* Already staged for activation -> wait for idle commit. */
    if (pack_matches(store->staged_pack, desired->hero_id, desired->sha256)) {
        store->desired.present = false;
        if (!defer_until_idle) {
            nearic_hero_store_commit_staged(store);
        }
        return ESP_OK;
    }

    /* Fast path 1: built-in fallback hero (0 network bytes, 0 Flash erase). */
    if (desired->is_builtin_fallback && strcmp(desired->hero_id, store->builtin->hero_id) == 0) {
        (void)save_nvs_record(store, store->builtin);
        store->desired.present = false;
        apply_or_stage(store, store->builtin, defer_until_idle);
        return ESP_OK;
    }

    /* Fast path 2: hit in PSRAM LRU cache (0 network bytes). */
    nearic_hero_cache_entry_t *cached = cache_find(store, desired->hero_id, desired->sha256);
    if (cached != NULL) {
        cached->last_used_seq = ++store->lru_clock;
        esp_err_t perr = persist_pack_to_flash(store, &cached->view, cached->data, cached->size);
        if (perr != ESP_OK && store->hal.slot_write != NULL) {
            store->desired.present = false;
            store->staged_pack = NULL;
            store->sync_status = NEARIC_HERO_SYNC_FAILED;
            set_error_code(store, "flash_error");
            return perr;
        }
        store->desired.present = false;
        apply_or_stage(store, &cached->view, defer_until_idle);
        return ESP_OK;
    }

    /* Fast path 3: hit in persistent Flash slot 0xE60000 (0 network bytes). */
    if (store->flash_valid &&
        store->flash_size == desired->size_bytes &&
        strcmp(store->flash_hero_id, desired->hero_id) == 0 &&
        memcmp(store->flash_sha256, desired->sha256, NEARIC_HERO_SHA256_BYTES) == 0) {
        nearic_hero_cache_entry_t *loaded = load_flash_slot_into_cache(
            store, store->flash_hero_id, store->flash_version, store->flash_sha256, store->flash_size);
        if (loaded != NULL) {
            (void)save_nvs_record(store, &loaded->view);
            store->desired.present = false;
            apply_or_stage(store, &loaded->view, defer_until_idle);
            return ESP_OK;
        }
        store->flash_valid = false;
    }

    /* Network download required. */
    if (desired->download_path[0] != '/') {
        store->desired.present = false;
        store->staged_pack = NULL;
        store->sync_status = NEARIC_HERO_SYNC_FAILED;
        set_error_code(store, "invalid_path");
        return ESP_ERR_INVALID_ARG;
    }
    store->staged_pack = NULL;
    store->sync_status = NEARIC_HERO_SYNC_PENDING;
    store->error_code[0] = '\0';
    if (out_needs_download != NULL) {
        *out_needs_download = true;
    }
    return ESP_OK;
}

esp_err_t nearic_hero_store_stage_downloaded(nearic_hero_store_t *store,
                                             const nearic_hero_desired_t *desired,
                                             const uint8_t *bytes,
                                             size_t len,
                                             bool defer_until_idle,
                                             bool *out_activated_now)
{
    if (out_activated_now != NULL) {
        *out_activated_now = false;
    }
    if (store == NULL || !store->initialized || desired == NULL || bytes == NULL ||
        len < NEARIC_HERO_MIN_PACK_BYTES || len > NEARIC_HERO_MAX_PACK_BYTES ||
        len != desired->size_bytes) {
        if (store != NULL && store->initialized) {
            store->sync_status = NEARIC_HERO_SYNC_FAILED;
            set_error_code(store, "invalid_size");
        }
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t actual_sha[NEARIC_HERO_SHA256_BYTES];
    compute_sha256(bytes, len, actual_sha);
    if (memcmp(actual_sha, desired->sha256, NEARIC_HERO_SHA256_BYTES) != 0) {
        store->sync_status = NEARIC_HERO_SYNC_FAILED;
        set_error_code(store, "sha256_mismatch");
        return ESP_ERR_INVALID_CRC;
    }

    nearic_hero_pack_view_t validated = {0};
    if (!nearic_hero_pack_parse(bytes, len, actual_sha, &validated) ||
        strcmp(validated.hero_id, desired->hero_id) != 0 ||
        strcmp(validated.version, desired->version) != 0) {
        store->sync_status = NEARIC_HERO_SYNC_FAILED;
        set_error_code(store, "invalid_pack");
        return ESP_ERR_INVALID_ARG;
    }

    nearic_hero_cache_entry_t *cached = cache_insert(store, bytes, len, actual_sha, &validated);
    if (cached == NULL) {
        store->sync_status = NEARIC_HERO_SYNC_FAILED;
        set_error_code(store, "oom");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t flash_err = persist_pack_to_flash(store, &cached->view, cached->data, cached->size);
    if (flash_err != ESP_OK && store->hal.slot_write != NULL) {
        store->sync_status = NEARIC_HERO_SYNC_FAILED;
        set_error_code(store, "flash_error");
        return flash_err;
    }

    if (store->desired.present &&
        strcmp(store->desired.hero_id, desired->hero_id) == 0 &&
        memcmp(store->desired.sha256, desired->sha256, NEARIC_HERO_SHA256_BYTES) == 0) {
        store->desired.present = false;
    }

    apply_or_stage(store, &cached->view, defer_until_idle);
    if (out_activated_now != NULL) {
        *out_activated_now = !defer_until_idle;
    }
    return ESP_OK;
}

bool nearic_hero_store_commit_staged(nearic_hero_store_t *store)
{
    if (store == NULL || !store->initialized || store->staged_pack == NULL) {
        return false;
    }
    store->active_pack = store->staged_pack;
    store->staged_pack = NULL;
    store->active_generation++;
    store->sync_status = NEARIC_HERO_SYNC_SYNCED;
    store->error_code[0] = '\0';
    return true;
}

/* --- Global thread-safe runtime singleton --- */

static HERO_EXT_BSS_ATTR nearic_hero_store_t g_hero_store;
static HERO_EXT_BSS_ATTR nearic_hero_desired_t g_deferred_desired;
static atomic_uint g_ws_assign_seq;
static atomic_bool g_has_deferred;
#ifdef ESP_PLATFORM
static SemaphoreHandle_t g_hero_lock;
#endif

static void hero_lock_take(void)
{
#ifdef ESP_PLATFORM
    if (g_hero_lock != NULL) {
        xSemaphoreTake(g_hero_lock, portMAX_DELAY);
    }
#endif
}

static void hero_lock_give(void)
{
#ifdef ESP_PLATFORM
    if (g_hero_lock != NULL) {
        xSemaphoreGive(g_hero_lock);
    }
#endif
}

esp_err_t nearic_hero_runtime_init_with_hal(const nearic_hero_store_hal_t *custom_hal)
{
#ifdef ESP_PLATFORM
    if (g_hero_lock == NULL) {
        g_hero_lock = xSemaphoreCreateMutex();
        if (g_hero_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
#endif
    hero_lock_take();
    esp_err_t err = ESP_OK;
    if (!g_hero_store.initialized) {
        /* Pure in-memory builtin setup during display init (before backlight on & nvs_flash_init). */
        err = nearic_hero_store_init_builtin(&g_hero_store, custom_hal);
    }
    hero_lock_give();
    return err;
}

esp_err_t nearic_hero_runtime_init(void)
{
    return nearic_hero_runtime_init_with_hal(NULL);
}

void nearic_hero_runtime_deinit(void)
{
    hero_lock_take();
    nearic_hero_store_deinit(&g_hero_store);
    memset(&g_deferred_desired, 0, sizeof(g_deferred_desired));
    atomic_store(&g_has_deferred, false);
    atomic_store(&g_ws_assign_seq, 0U);
    hero_lock_give();
}

void nearic_hero_runtime_load_persisted(void)
{
    if (nearic_hero_runtime_init() != ESP_OK) {
        return;
    }
    hero_lock_take();
    nearic_hero_store_load_persisted(&g_hero_store);
#ifdef ESP_PLATFORM
    const nearic_hero_pack_view_t *act = nearic_hero_store_get_active(&g_hero_store);
#endif
    hero_lock_give();
#ifdef ESP_PLATFORM
    ESP_LOGI(hero_tag, "Hero store ready: active=%s@%s (builtin=%d)",
             act ? act->hero_id : "none", act ? act->version : "", act ? (int)act->is_builtin : 0);
#endif
}

bool nearic_hero_runtime_ready(void)
{
    hero_lock_take();
    const bool ready = g_hero_store.initialized;
    hero_lock_give();
    return ready;
}

uint32_t nearic_hero_runtime_ws_seq(void)
{
    return (uint32_t)atomic_load(&g_ws_assign_seq);
}

bool nearic_hero_runtime_has_deferred(void)
{
    return atomic_load(&g_has_deferred);
}

static void set_desired_runtime_locked(const nearic_hero_desired_t *desired,
                                       bool voice_busy,
                                       bool *out_report_now)
{
    if (out_report_now != NULL) {
        *out_report_now = false;
    }
    if (!g_hero_store.initialized || desired == NULL || !desired->present) {
        return;
    }
    /* Already active with matching ID and SHA-256: confirm immediately even during a voice turn. */
    if (pack_matches(g_hero_store.active_pack, desired->hero_id, desired->sha256)) {
        g_deferred_desired.present = false;
        atomic_store(&g_has_deferred, false);
        g_hero_store.desired.present = false;
        g_hero_store.staged_pack = NULL;
        g_hero_store.sync_status = NEARIC_HERO_SYNC_SYNCED;
        g_hero_store.error_code[0] = '\0';
        if (out_report_now != NULL) {
            *out_report_now = true;
        }
        return;
    }
    if (voice_busy) {
        if (pack_matches(g_hero_store.staged_pack, desired->hero_id, desired->sha256)) {
            g_deferred_desired.present = false;
            atomic_store(&g_has_deferred, false);
            g_hero_store.desired.present = false;
            return;
        }
        /* Never erase SPI Flash during an active voice turn; defer until idle. */
        g_deferred_desired = *desired;
        atomic_store(&g_has_deferred, true);
        g_hero_store.desired.present = false;
        g_hero_store.staged_pack = NULL;
        g_hero_store.sync_status = NEARIC_HERO_SYNC_PENDING;
        g_hero_store.error_code[0] = '\0';
        return;
    }
    g_deferred_desired.present = false;
    atomic_store(&g_has_deferred, false);
    /* Always stage for LVGL render thread so LVGL objects are only updated on the UI thread. */
    bool needs_dl = false;
    const esp_err_t err = nearic_hero_store_set_desired(&g_hero_store, desired, true, &needs_dl);
    if (out_report_now != NULL && (err != ESP_OK || (!needs_dl && g_hero_store.staged_pack == NULL))) {
        *out_report_now = true;
    }
}

void nearic_hero_runtime_set_desired(const nearic_hero_desired_t *desired, bool voice_busy)
{
    hero_lock_take();
    set_desired_runtime_locked(desired, voice_busy, NULL);
    hero_lock_give();
}

void nearic_hero_runtime_set_desired_ws(const nearic_hero_desired_t *desired,
                                        bool voice_busy,
                                        bool *out_report_now)
{
    hero_lock_take();
    if (desired != NULL && desired->present) {
        atomic_fetch_add(&g_ws_assign_seq, 1U);
    }
    set_desired_runtime_locked(desired, voice_busy, out_report_now);
    hero_lock_give();
}

bool nearic_hero_runtime_has_pending_work(void)
{
    bool pending = false;
    hero_lock_take();
    if (g_hero_store.initialized) {
        pending = g_deferred_desired.present || g_hero_store.desired.present || g_hero_store.staged_pack != NULL;
    }
    hero_lock_give();
    return pending;
}

bool nearic_hero_runtime_process_pending(bool voice_busy, nearic_hero_desired_t *out_desired)
{
    bool needs_download = false;
    hero_lock_take();
    if (g_hero_store.initialized) {
        if (!voice_busy && g_deferred_desired.present) {
            nearic_hero_desired_t pending = g_deferred_desired;
            g_deferred_desired.present = false;
            atomic_store(&g_has_deferred, false);
            bool dl = false;
            (void)nearic_hero_store_set_desired(&g_hero_store, &pending, true, &dl);
        }
        if (g_hero_store.desired.present) {
            if (out_desired != NULL) {
                *out_desired = g_hero_store.desired;
            }
            needs_download = true;
        }
    }
    hero_lock_give();
    return needs_download;
}

bool nearic_hero_runtime_peek_download(nearic_hero_desired_t *out_desired)
{
    return nearic_hero_runtime_process_pending(true, out_desired);
}

void nearic_hero_runtime_set_status(nearic_hero_sync_status_t status, const char *error_code)
{
    hero_lock_take();
    if (g_hero_store.initialized) {
        nearic_hero_store_set_status(&g_hero_store, status, error_code);
    }
    hero_lock_give();
}

esp_err_t nearic_hero_runtime_stage_downloaded(const nearic_hero_desired_t *desired,
                                               const uint8_t *bytes,
                                               size_t len,
                                               bool voice_busy,
                                               bool *out_activated_now)
{
    (void)voice_busy;
    hero_lock_take();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (g_hero_store.initialized) {
        /* Always stage for LVGL thread commit when idle; never mutate LVGL off-thread. */
        err = nearic_hero_store_stage_downloaded(&g_hero_store, desired, bytes, len, true, out_activated_now);
    }
    hero_lock_give();
    return err;
}

esp_err_t nearic_hero_runtime_stage_downloaded_if_current(const nearic_hero_desired_t *desired,
                                                          const uint8_t *bytes,
                                                          size_t len,
                                                          uint32_t expected_ws_seq,
                                                          bool *out_activated_now)
{
    hero_lock_take();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (g_hero_store.initialized && (uint32_t)atomic_load(&g_ws_assign_seq) == expected_ws_seq) {
        /* Always stage for LVGL thread commit when idle; never mutate LVGL off-thread. */
        err = nearic_hero_store_stage_downloaded(&g_hero_store, desired, bytes, len, true, out_activated_now);
    }
    hero_lock_give();
    return err;
}

bool nearic_hero_runtime_get_report(nearic_hero_active_report_t *out_report)
{
    bool ok = false;
    hero_lock_take();
    if (g_hero_store.initialized && out_report != NULL) {
        nearic_hero_store_get_report(&g_hero_store, out_report);
        ok = true;
    }
    hero_lock_give();
    return ok;
}

const nearic_hero_pack_view_t *nearic_hero_runtime_acquire_for_render(bool allow_commit,
                                                                      uint32_t *out_generation,
                                                                      bool *out_switched)
{
    hero_lock_take();
    if (out_switched != NULL) {
        *out_switched = false;
    }
    if (!g_hero_store.initialized || g_hero_store.active_pack == NULL) {
        if (out_generation != NULL) {
            *out_generation = 0U;
        }
        hero_lock_give();
        return NULL;
    }
    if (allow_commit && g_hero_store.staged_pack != NULL) {
        const bool switched = nearic_hero_store_commit_staged(&g_hero_store);
        if (out_switched != NULL) {
            *out_switched = switched;
        }
    }
    if (out_generation != NULL) {
        *out_generation = g_hero_store.active_generation;
    }
    return g_hero_store.active_pack;
}

void nearic_hero_runtime_release_render(void)
{
    hero_lock_give();
}
