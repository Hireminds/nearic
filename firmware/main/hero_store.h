#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "hero_pack.h"

#define NEARIC_HERO_FLASH_SLOT_OFFSET   0xE60000U
#define NEARIC_HERO_FLASH_SLOT_CAPACITY 0x1A0000U /* 1,664 KiB free tail after wake_b */
#define NEARIC_HERO_CACHE_MAX_SLOTS     4U
#define NEARIC_HERO_CACHE_MAX_BYTES     5767168U  /* 5.5 MiB PSRAM LRU cache budget */

typedef struct {
    bool in_use;
    uint64_t last_used_seq;
    char hero_id[32];
    char version[24];
    uint8_t sha256[NEARIC_HERO_SHA256_BYTES];
    uint8_t *data;
    size_t size;
    nearic_hero_pack_view_t view;
} nearic_hero_cache_entry_t;

typedef struct {
    esp_err_t (*slot_write)(const uint8_t *data, size_t len, void *ctx);
    esp_err_t (*slot_read)(size_t offset, uint8_t *dst, size_t len, void *ctx);
    esp_err_t (*meta_save)(const void *blob, size_t len, void *ctx);
    esp_err_t (*meta_load)(void *blob, size_t max_len, size_t *out_len, void *ctx);
    void *(*alloc_psram)(size_t size, void *ctx);
    void (*free_psram)(void *ptr, void *ctx);
    const nearic_hero_pack_view_t *builtin_pack;
    void *ctx;
} nearic_hero_store_hal_t;

typedef struct {
    nearic_hero_store_hal_t hal;
    const nearic_hero_pack_view_t *builtin;
    const nearic_hero_pack_view_t *active_pack;
    const nearic_hero_pack_view_t *staged_pack;
    uint32_t active_generation;
    bool initialized;
    bool persisted_checked;

    bool flash_valid;
    char flash_hero_id[32];
    char flash_version[24];
    uint8_t flash_sha256[NEARIC_HERO_SHA256_BYTES];
    uint32_t flash_size;

    nearic_hero_desired_t desired;
    nearic_hero_sync_status_t sync_status;
    char error_code[33];

    uint64_t lru_clock;
    size_t cache_total_bytes;
    nearic_hero_cache_entry_t cache[NEARIC_HERO_CACHE_MAX_SLOTS];
} nearic_hero_store_t;

esp_err_t nearic_hero_store_init_builtin(nearic_hero_store_t *store, const nearic_hero_store_hal_t *custom_hal);
void nearic_hero_store_load_persisted(nearic_hero_store_t *store);
esp_err_t nearic_hero_store_init(nearic_hero_store_t *store, const nearic_hero_store_hal_t *custom_hal);
void nearic_hero_store_deinit(nearic_hero_store_t *store);

const nearic_hero_pack_view_t *nearic_hero_store_get_active(const nearic_hero_store_t *store);
uint32_t nearic_hero_store_get_generation(const nearic_hero_store_t *store);
bool nearic_hero_store_has_staged(const nearic_hero_store_t *store);

void nearic_hero_store_get_report(const nearic_hero_store_t *store, nearic_hero_active_report_t *out_report);
void nearic_hero_store_set_status(nearic_hero_store_t *store,
                                  nearic_hero_sync_status_t status,
                                  const char *error_code);

/*
 * Apply a desired hero assignment from sync or WSS.
 * Resolves built-in fallback, PSRAM LRU cache, or verified Flash slot locally when possible;
 * sets *out_needs_download = true only when the pack must be fetched over HTTPS.
 */
esp_err_t nearic_hero_store_set_desired(nearic_hero_store_t *store,
                                        const nearic_hero_desired_t *desired,
                                        bool defer_until_idle,
                                        bool *out_needs_download);

/*
 * Verify SHA-256 and NHP1 structure of downloaded bytes, cache in PSRAM, persist and
 * verify in external Flash slot 0xE60000, commit NVS metadata, and activate or stage.
 */
esp_err_t nearic_hero_store_stage_downloaded(nearic_hero_store_t *store,
                                             const nearic_hero_desired_t *desired,
                                             const uint8_t *bytes,
                                             size_t len,
                                             bool defer_until_idle,
                                             bool *out_activated_now);

/* Promote staged_pack to active_pack (call on LVGL thread when voice is idle). */
bool nearic_hero_store_commit_staged(nearic_hero_store_t *store);

/* Global thread-safe runtime wrappers used by hero_player, service_runtime, and voice_stream_client. */
esp_err_t nearic_hero_runtime_init(void);
esp_err_t nearic_hero_runtime_init_with_hal(const nearic_hero_store_hal_t *custom_hal);
void nearic_hero_runtime_deinit(void);
void nearic_hero_runtime_load_persisted(void);
bool nearic_hero_runtime_ready(void);
uint32_t nearic_hero_runtime_ws_seq(void);
bool nearic_hero_runtime_has_deferred(void);
void nearic_hero_runtime_set_desired(const nearic_hero_desired_t *desired, bool voice_busy);
void nearic_hero_runtime_set_desired_ws(const nearic_hero_desired_t *desired,
                                        bool voice_busy,
                                        bool *out_report_now);
bool nearic_hero_runtime_has_pending_work(void);
bool nearic_hero_runtime_process_pending(bool voice_busy, nearic_hero_desired_t *out_desired);
bool nearic_hero_runtime_peek_download(nearic_hero_desired_t *out_desired);
void nearic_hero_runtime_set_status(nearic_hero_sync_status_t status, const char *error_code);
esp_err_t nearic_hero_runtime_stage_downloaded(const nearic_hero_desired_t *desired,
                                               const uint8_t *bytes,
                                               size_t len,
                                               bool voice_busy,
                                               bool *out_activated_now);
esp_err_t nearic_hero_runtime_stage_downloaded_if_current(const nearic_hero_desired_t *desired,
                                                          const uint8_t *bytes,
                                                          size_t len,
                                                          uint32_t expected_ws_seq,
                                                          bool *out_activated_now);
bool nearic_hero_runtime_get_report(nearic_hero_active_report_t *out_report);
/* Acquires the runtime lock ONLY when returning non-NULL. Call release_render() iff return != NULL. */
const nearic_hero_pack_view_t *nearic_hero_runtime_acquire_for_render(bool allow_commit,
                                                                      uint32_t *out_generation,
                                                                      bool *out_switched);
void nearic_hero_runtime_release_render(void);
