#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/sha256.h"
#include "voice_hal_stub.h"
#include "wake_word_store.h"

static esp_err_t stub_slot_write(uint8_t slot_index, const uint8_t *data, size_t len, void *ctx)
{
    nearic_voice_hal_flash_stub_t *s = ctx;
    uint8_t *dst = nearic_voice_hal_flash_slot_ptr(s, slot_index);
    if (dst == NULL || len > NEARIC_VOICE_STUB_SLOT_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    ++s->erase_calls;
    ++s->write_calls;
    memset(dst, 0xFF, NEARIC_VOICE_STUB_SLOT_BYTES);
    memcpy(dst, data, len);
    return ESP_OK;
}

static esp_err_t stub_slot_read(uint8_t slot_index, size_t offset, uint8_t *dst, size_t len, void *ctx)
{
    nearic_voice_hal_flash_stub_t *s = ctx;
    const uint8_t *src = nearic_voice_hal_flash_slot_ptr(s, slot_index);
    if (src == NULL || offset + len > NEARIC_VOICE_STUB_SLOT_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    ++s->read_calls;
    memcpy(dst, src + offset, len);
    return ESP_OK;
}

static esp_err_t stub_meta_save(const void *blob, size_t len, void *ctx)
{
    nearic_voice_hal_flash_stub_t *s = ctx;
    if (len > sizeof(s->nvs_blob)) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(s->nvs_blob, blob, len);
    s->nvs_blob_len = len;
    s->has_nvs_blob = true;
    return ESP_OK;
}

static esp_err_t stub_meta_load(void *blob, size_t max_len, size_t *out_len, void *ctx)
{
    nearic_voice_hal_flash_stub_t *s = ctx;
    if (!s->has_nvs_blob || s->nvs_blob_len > max_len) {
        return ESP_ERR_NOT_FOUND;
    }
    memcpy(blob, s->nvs_blob, s->nvs_blob_len);
    if (out_len != NULL) {
        *out_len = s->nvs_blob_len;
    }
    return ESP_OK;
}

static void make_synthetic_tflite(const char *word_id,
                                  uint8_t *buf,
                                  size_t len,
                                  uint8_t out_sha[NEARIC_WAKE_SHA256_BYTES])
{
    memset(buf, 0, len);
    buf[0] = 0x18;
    memcpy(buf + 4, "TFL3", 4);
    snprintf((char *)(buf + 16), 128, "{\"wordId\":\"%s\",\"version\":\"1.0.0\"}", word_id);
    for (size_t i = 256; i < len; ++i) {
        buf[i] = (uint8_t)((i * 31U + (uint8_t)word_id[0]) & 0xFFU);
    }
    mbedtls_sha256(buf, len, out_sha, 0);
}

int main(void)
{
    /* 1. Verify embedded default model file on disk matches nearic-service nearic@1.0.0 SHA-256! */
    FILE *fp = fopen("firmware/main/models/wake_nearic_default.tflite", "rb");
    assert(fp != NULL);
    static uint8_t builtin_nearic[60536];
    assert(fread(builtin_nearic, 1, sizeof(builtin_nearic), fp) == sizeof(builtin_nearic));
    assert(fgetc(fp) == EOF);
    fclose(fp);

    nearic_voice_hal_flash_stub_t flash;
    nearic_voice_hal_flash_stub_init(&flash);
    nearic_wake_store_hal_t hal = {
        .slot_write = stub_slot_write,
        .slot_read = stub_slot_read,
        .meta_save = stub_meta_save,
        .meta_load = stub_meta_load,
        .builtin_nearic_weights = builtin_nearic,
        .builtin_nearic_size = sizeof(builtin_nearic),
        .ctx = &flash,
    };

    nearic_wake_word_store_t store;
    assert(nearic_wake_word_store_init(&store, &hal) == ESP_OK);

    nearic_wake_word_model_t active;
    nearic_wake_word_store_get_active(&store, &active);
    assert(strcmp(active.word_id, "nearic") == 0);
    assert(strcmp(active.display_name, "Nearic | Ниарик") == 0);
    assert(active.slot_index == 0);
    assert(active.weights_size == 60536);
    char sha_hex[65];
    nearic_wake_word_encode_sha256_hex(active.sha256, sha_hex);
    assert(strcmp(sha_hex, "dd68900d5601217f82bdac22dbdfbb5d473355b6e81d57e0f1daa5abff30f3c0") == 0);

    /* 2. Immediate hot-swap in sleep to "Тамагент" (tamagent) -> writes to Slot A (slot_index = 1). */
    static uint8_t tamagent_pkg[61440];
    uint8_t tamagent_sha[NEARIC_WAKE_SHA256_BYTES];
    make_synthetic_tflite("tamagent", tamagent_pkg, sizeof(tamagent_pkg), tamagent_sha);

    bool activated_now = false;
    assert(nearic_wake_word_store_stage_and_apply(
        &store, "tamagent", "Тамагент", "1.0.0", tamagent_sha, 82,
        tamagent_pkg, sizeof(tamagent_pkg), false, &activated_now) == ESP_OK);
    assert(activated_now);

    nearic_wake_word_store_get_active(&store, &active);
    assert(strcmp(active.word_id, "tamagent") == 0);
    assert(strcmp(active.display_name, "Тамагент") == 0);
    assert(active.slot_index == 1);
    assert(!active.staged_pending);

    /* 3. Bad SHA-256 tampering must be rejected and preserve active "Тамагент" in Slot A! */
    static uint8_t corrupted_pkg[61440];
    memcpy(corrupted_pkg, tamagent_pkg, sizeof(corrupted_pkg));
    corrupted_pkg[512] ^= 0x5AU;
    assert(nearic_wake_word_store_stage_and_apply(
        &store, "claw", "Claw", "1.0.0", tamagent_sha, 82,
        corrupted_pkg, sizeof(corrupted_pkg), false, &activated_now) == ESP_ERR_INVALID_RESPONSE);
    assert(!activated_now);
    nearic_wake_word_store_get_active(&store, &active);
    assert(strcmp(active.word_id, "tamagent") == 0 && active.slot_index == 1);

    /* 4. Mid-conversation switch to "Claw" -> staged_pending in Slot B (slot_index = 2) until sleep! */
    static uint8_t claw_pkg[61440];
    uint8_t claw_sha[NEARIC_WAKE_SHA256_BYTES];
    make_synthetic_tflite("claw", claw_pkg, sizeof(claw_pkg), claw_sha);
    assert(nearic_wake_word_store_stage_and_apply(
        &store, "claw", "Claw", "1.0.0", claw_sha, 84,
        claw_pkg, sizeof(claw_pkg), true, &activated_now) == ESP_OK);
    assert(!activated_now);
    nearic_wake_word_store_get_active(&store, &active);
    assert(strcmp(active.word_id, "tamagent") == 0);
    assert(active.staged_pending);

    /* Commit staged model upon returning to sleep -> now Slot B ("claw") is active! */
    assert(nearic_wake_word_store_commit_staged(&store));
    nearic_wake_word_store_get_active(&store, &active);
    assert(strcmp(active.word_id, "claw") == 0);
    assert(active.slot_index == 2);
    assert(active.threshold_scaled == 84);
    assert(!active.staged_pending);

    /* 5. Power-cycle persistence: re-initializing store from NVS + Flash restores "claw" from Slot B! */
    nearic_wake_word_store_t rebooted;
    assert(nearic_wake_word_store_init(&rebooted, &hal) == ESP_OK);
    nearic_wake_word_store_get_active(&rebooted, &active);
    assert(strcmp(active.word_id, "claw") == 0 && active.slot_index == 2);

    /* 6. Corrupted Flash slot on boot automatically falls back to built-in "Nearic | Ниарик" (slot 0)! */
    flash.slot_b[300] ^= 0xFFU;
    nearic_wake_word_store_t recovered;
    assert(nearic_wake_word_store_init(&recovered, &hal) == ESP_OK);
    nearic_wake_word_store_get_active(&recovered, &active);
    assert(strcmp(active.word_id, "nearic") == 0 && active.slot_index == 0);

    return 0;
}
