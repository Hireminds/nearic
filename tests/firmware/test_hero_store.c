#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hero_store.h"
#include "mbedtls/sha256.h"

typedef struct {
    uint8_t flash[NEARIC_HERO_FLASH_SLOT_CAPACITY];
    uint8_t nvs_blob[512];
    size_t nvs_len;
    bool has_nvs;
    unsigned flash_writes;
    unsigned nvs_saves;
    unsigned nvs_loads;
    bool fail_flash_write;
} mock_hw_t;

static void put_u16_le(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_u32_le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8) & 0xFFU);
    dst[2] = (uint8_t)((v >> 16) & 0xFFU);
    dst[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static esp_err_t mock_slot_write(const uint8_t *data, size_t len, void *ctx)
{
    mock_hw_t *hw = ctx;
    if (hw->fail_flash_write) {
        return ESP_FAIL;
    }
    if (len > sizeof(hw->flash)) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(hw->flash, data, len);
    hw->flash_writes++;
    return ESP_OK;
}

static esp_err_t mock_slot_read(size_t offset, uint8_t *dst, size_t len, void *ctx)
{
    mock_hw_t *hw = ctx;
    if (offset + len > sizeof(hw->flash)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(dst, hw->flash + offset, len);
    return ESP_OK;
}

static esp_err_t mock_meta_save(const void *blob, size_t len, void *ctx)
{
    mock_hw_t *hw = ctx;
    assert(len <= sizeof(hw->nvs_blob));
    memcpy(hw->nvs_blob, blob, len);
    hw->nvs_len = len;
    hw->has_nvs = true;
    hw->nvs_saves++;
    return ESP_OK;
}

static esp_err_t mock_meta_load(void *blob, size_t max_len, size_t *out_len, void *ctx)
{
    mock_hw_t *hw = ctx;
    hw->nvs_loads++;
    if (!hw->has_nvs) {
        return ESP_ERR_NOT_FOUND;
    }
    assert(hw->nvs_len <= max_len);
    memcpy(blob, hw->nvs_blob, hw->nvs_len);
    if (out_len != NULL) {
        *out_len = hw->nvs_len;
    }
    return ESP_OK;
}

static uint16_t builtin_pal[256];
static uint8_t builtin_def[16] = {1, 2, 3, 4};

static nearic_hero_pack_view_t make_builtin_explorer(void)
{
    nearic_hero_pack_view_t v = {0};
    strcpy(v.hero_id, "explorer");
    strcpy(v.version, "1.0.0");
    assert(nearic_hero_decode_sha256_hex(
        "0fbe942fbe5104378ff45eeb1afc0271dd5257d10ca8d4e6314434601da80959", v.sha256));
    v.width = 164;
    v.height = 147;
    v.crop_x = 10;
    v.crop_y = 4;
    v.clip_count = 1;
    v.is_builtin = true;
    v.clips[0] = (nearic_hero_clip_view_t){
        .frame_count = 1,
        .fps = 1,
        .flags = NEARIC_HERO_CLIP_FLAG_LOOP,
        .next_clip = 0,
        .palette_rgb565 = builtin_pal,
        .deflate_data = builtin_def,
        .deflate_size = sizeof(builtin_def),
        .raw_size = 164U * 147U,
    };
    return v;
}

static uint8_t *make_pack(const char *hero_id,
                          const char *version,
                          uint8_t salt,
                          size_t *out_len,
                          uint8_t out_sha[NEARIC_HERO_SHA256_BYTES])
{
    const uint16_t w = 168, h = 140;
    const size_t pal_size = 512U;
    const size_t def_size = 64U;
    const size_t total = NEARIC_HERO_HEADER_SIZE + NEARIC_HERO_CLIP_ENTRY_SIZE + pal_size + def_size;
    uint8_t *buf = calloc(1U, total);
    assert(buf != NULL);

    memcpy(buf, "NHP1", 4);
    put_u16_le(buf + 4, 1U);
    put_u16_le(buf + 6, NEARIC_HERO_HEADER_SIZE);
    put_u32_le(buf + 8, (uint32_t)total);
    strncpy((char *)(buf + 12), hero_id, 31);
    strncpy((char *)(buf + 44), version, 23);
    put_u16_le(buf + 68, w);
    put_u16_le(buf + 70, h);
    put_u16_le(buf + 72, 8);
    put_u16_le(buf + 74, 6);
    buf[76] = 1;
    buf[77] = 0;
    put_u16_le(buf + 86, 0U);
    put_u32_le(buf + 88, NEARIC_HERO_HEADER_SIZE);
    put_u32_le(buf + 92, NEARIC_HERO_HEADER_SIZE + NEARIC_HERO_CLIP_ENTRY_SIZE);

    uint8_t *entry = buf + NEARIC_HERO_HEADER_SIZE;
    entry[0] = 2;
    entry[1] = 12;
    entry[2] = NEARIC_HERO_CLIP_FLAG_LOOP;
    entry[3] = 0;
    const uint32_t pal_off = NEARIC_HERO_HEADER_SIZE + NEARIC_HERO_CLIP_ENTRY_SIZE;
    const uint32_t def_off = pal_off + (uint32_t)pal_size;
    put_u32_le(entry + 4, pal_off);
    put_u32_le(entry + 8, def_off);
    put_u32_le(entry + 12, (uint32_t)def_size);
    put_u32_le(entry + 16, (uint32_t)(2U * w * h));
    memset(buf + def_off, salt, def_size);

    mbedtls_sha256(buf, total, out_sha, 0);
    *out_len = total;
    return buf;
}

static nearic_hero_desired_t make_desired(const char *hero_id,
                                          const char *version,
                                          const uint8_t sha[NEARIC_HERO_SHA256_BYTES],
                                          size_t size_bytes,
                                          bool is_builtin)
{
    nearic_hero_desired_t d = {0};
    d.present = true;
    strcpy(d.hero_id, hero_id);
    strcpy(d.display_name, hero_id);
    strcpy(d.version, version);
    memcpy(d.sha256, sha, NEARIC_HERO_SHA256_BYTES);
    d.size_bytes = (uint32_t)size_bytes;
    d.is_builtin_fallback = is_builtin;
    strcpy(d.download_path, "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp");
    return d;
}

int main(void)
{
    static mock_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    const nearic_hero_pack_view_t builtin = make_builtin_explorer();
    const nearic_hero_store_hal_t hal = {
        .slot_write = mock_slot_write,
        .slot_read = mock_slot_read,
        .meta_save = mock_meta_save,
        .meta_load = mock_meta_load,
        .builtin_pack = &builtin,
        .ctx = &hw,
    };

    /* 1. Fresh boot starts on built-in explorer with 0 Flash writes. */
    nearic_hero_store_t store;
    assert(nearic_hero_store_init(&store, &hal) == ESP_OK);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "explorer") == 0);
    assert(nearic_hero_store_get_active(&store)->is_builtin);
    assert(hw.flash_writes == 0);

    nearic_hero_active_report_t rep = {0};
    nearic_hero_store_get_report(&store, &rep);
    assert(strcmp(rep.hero_id, "explorer") == 0 && rep.sync_status == NEARIC_HERO_SYNC_SYNCED);

    /* 2. Desired gyrobot requires network download. */
    size_t gyro_len = 0;
    uint8_t gyro_sha[NEARIC_HERO_SHA256_BYTES];
    uint8_t *gyro_bytes = make_pack("gyrobot", "1.0.0", 0x33, &gyro_len, gyro_sha);
    const nearic_hero_desired_t d_gyro = make_desired("gyrobot", "1.0.0", gyro_sha, gyro_len, false);

    bool needs_dl = false;
    assert(nearic_hero_store_set_desired(&store, &d_gyro, true, &needs_dl) == ESP_OK);
    assert(needs_dl);

    /* 3. Corrupt download (SHA-256 mismatch) is rejected, preserving explorer and writing 0 Flash bytes. */
    uint8_t *corrupt = malloc(gyro_len);
    assert(corrupt != NULL);
    memcpy(corrupt, gyro_bytes, gyro_len);
    corrupt[gyro_len - 1] ^= 0xFFU;
    assert(nearic_hero_store_stage_downloaded(&store, &d_gyro, corrupt, gyro_len, true, NULL) == ESP_ERR_INVALID_CRC);
    nearic_hero_store_get_report(&store, &rep);
    assert(strcmp(rep.hero_id, "explorer") == 0);
    assert(rep.sync_status == NEARIC_HERO_SYNC_FAILED && strcmp(rep.error_code, "sha256_mismatch") == 0);
    assert(hw.flash_writes == 0);
    free(corrupt);

    /* 4. Valid download stages while busy (defer_until_idle=true), writes Flash + NVS, waits for commit. */
    bool activated_now = true;
    assert(nearic_hero_store_stage_downloaded(&store, &d_gyro, gyro_bytes, gyro_len, true, &activated_now) == ESP_OK);
    assert(!activated_now);
    assert(hw.flash_writes == 1 && hw.has_nvs);
    assert(nearic_hero_store_has_staged(&store));
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "explorer") == 0);

    const uint32_t gen_before = nearic_hero_store_get_generation(&store);
    assert(nearic_hero_store_commit_staged(&store));
    assert(!nearic_hero_store_has_staged(&store));
    assert(nearic_hero_store_get_generation(&store) == gen_before + 1U);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "gyrobot") == 0);
    nearic_hero_store_get_report(&store, &rep);
    assert(strcmp(rep.hero_id, "gyrobot") == 0 && rep.sync_status == NEARIC_HERO_SYNC_SYNCED && rep.error_code[0] == '\0');

    /* 5. Simulated reboot restores gyrobot cleanly from external Flash 0xE60000 with 0 network downloads. */
    nearic_hero_store_deinit(&store);
    assert(nearic_hero_store_init(&store, &hal) == ESP_OK);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "gyrobot") == 0);
    assert(!nearic_hero_store_get_active(&store)->is_builtin);
    nearic_hero_store_get_report(&store, &rep);
    assert(rep.sync_status == NEARIC_HERO_SYNC_SYNCED);

    /* 6. Fast switch back to built-in explorer does 0 Flash writes and 0 network downloads. */
    const unsigned writes_before_builtin = hw.flash_writes;
    const nearic_hero_desired_t d_explorer = make_desired("explorer", "1.0.0", builtin.sha256, 1190682, true);
    assert(nearic_hero_store_set_desired(&store, &d_explorer, false, &needs_dl) == ESP_OK);
    assert(!needs_dl);
    assert(hw.flash_writes == writes_before_builtin);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "explorer") == 0);

    /* 7. Switching back to gyrobot hits PSRAM LRU cache (0 network downloads, 0 Flash rewrites). */
    assert(nearic_hero_store_set_desired(&store, &d_gyro, false, &needs_dl) == ESP_OK);
    assert(!needs_dl);
    assert(hw.flash_writes == writes_before_builtin);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "gyrobot") == 0);

    /* 8. Corrupting 1 byte in Flash causes automatic fallback to explorer on reboot with flash_corrupt. */
    nearic_hero_store_deinit(&store);
    hw.flash[gyro_len - 5] ^= 0x01U;
    assert(nearic_hero_store_init(&store, &hal) == ESP_OK);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "explorer") == 0);
    nearic_hero_store_get_report(&store, &rep);
    assert(rep.sync_status == NEARIC_HERO_SYNC_FAILED && strcmp(rep.error_code, "flash_corrupt") == 0);

    /* 9. 4-slot PSRAM LRU eviction with 5 packs keeps active/staged pinned and never overflows 4 slots. */
    for (unsigned idx = 1; idx <= 5; ++idx) {
        char id[16];
        id[0] = 'h';
        id[1] = (char)('0' + idx);
        id[2] = '\0';
        size_t plen = 0;
        uint8_t psha[NEARIC_HERO_SHA256_BYTES];
        uint8_t *pbytes = make_pack(id, "1.0.0", (uint8_t)(0x40 + idx), &plen, psha);
        const nearic_hero_desired_t pd = make_desired(id, "1.0.0", psha, plen, false);
        assert(nearic_hero_store_stage_downloaded(&store, &pd, pbytes, plen, false, NULL) == ESP_OK);
        assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, id) == 0);
        free(pbytes);
    }
    unsigned used_slots = 0;
    for (size_t i = 0; i < NEARIC_HERO_CACHE_MAX_SLOTS; ++i) {
        if (store.cache[i].in_use) {
            used_slots++;
        }
    }
    assert(used_slots == NEARIC_HERO_CACHE_MAX_SLOTS);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "h5") == 0);

    /* 10. Two-phase boot: init_builtin performs 0 NVS/Flash reads, load_persisted restores after NVS init. */
    nearic_hero_store_deinit(&store);
    const unsigned loads_before = hw.nvs_loads;
    assert(nearic_hero_store_init_builtin(&store, &hal) == ESP_OK);
    assert(hw.nvs_loads == loads_before);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "explorer") == 0);
    assert(nearic_hero_store_get_generation(&store) == 1U);
    nearic_hero_store_load_persisted(&store);
    assert(hw.nvs_loads == loads_before + 1U);
    assert(strcmp(nearic_hero_store_get_active(&store)->hero_id, "h5") == 0);
    assert(nearic_hero_store_get_generation(&store) == 2U);
    /* Second call is idempotent (0 extra NVS reads). */
    nearic_hero_store_load_persisted(&store);
    assert(hw.nvs_loads == loads_before + 1U);

    nearic_hero_store_deinit(&store);

    /* 11. Runtime wrappers: WSS sequence tracking, immediate confirm, voice-busy defer, and stale download rejection. */
    memset(&hw, 0, sizeof(hw));
    assert(nearic_hero_runtime_init_with_hal(&hal) == ESP_OK);
    assert(nearic_hero_runtime_ready());
    assert(nearic_hero_runtime_ws_seq() == 0U);
    assert(!nearic_hero_runtime_has_deferred());

    /* Already active built-in explorer confirms immediately even when voice_busy=true. */
    bool report_now = false;
    nearic_hero_runtime_set_desired_ws(&d_explorer, true, &report_now);
    assert(nearic_hero_runtime_ws_seq() == 1U);
    assert(report_now);
    assert(!nearic_hero_runtime_has_deferred());
    assert(nearic_hero_runtime_get_report(&rep));
    assert(strcmp(rep.hero_id, "explorer") == 0 && rep.sync_status == NEARIC_HERO_SYNC_SYNCED);

    /* Assigning gyrobot during an active voice turn defers with PENDING and sets has_deferred. */
    report_now = true;
    nearic_hero_runtime_set_desired_ws(&d_gyro, true, &report_now);
    const uint32_t gyro_seq = nearic_hero_runtime_ws_seq();
    assert(gyro_seq == 2U);
    assert(!report_now);
    assert(nearic_hero_runtime_has_deferred());
    assert(nearic_hero_runtime_has_pending_work());
    assert(nearic_hero_runtime_get_report(&rep) && rep.sync_status == NEARIC_HERO_SYNC_PENDING);

    /* Once voice becomes idle, process_pending promotes deferred gyrobot into a download job. */
    nearic_hero_desired_t dl_job = {0};
    assert(nearic_hero_runtime_process_pending(false, &dl_job));
    assert(!nearic_hero_runtime_has_deferred());
    assert(strcmp(dl_job.hero_id, "gyrobot") == 0);

    /* Superseding with sberkot bumps ws_seq so staging stale gyrobot is rejected cleanly. */
    size_t sber_len = 0;
    uint8_t sber_sha[NEARIC_HERO_SHA256_BYTES];
    uint8_t *sber_bytes = make_pack("sberkot", "1.0.0", 0x77, &sber_len, sber_sha);
    const nearic_hero_desired_t d_sber = make_desired("sberkot", "1.0.0", sber_sha, sber_len, false);
    nearic_hero_runtime_set_desired_ws(&d_sber, false, &report_now);
    const uint32_t sber_seq = nearic_hero_runtime_ws_seq();
    assert(sber_seq == 3U && !report_now);
    assert(nearic_hero_runtime_stage_downloaded_if_current(&dl_job, gyro_bytes, gyro_len, gyro_seq, NULL)
           == ESP_ERR_INVALID_STATE);

    /* Staging sberkot with current ws_seq succeeds, and acquire_for_render commits it. */
    assert(nearic_hero_runtime_stage_downloaded_if_current(&d_sber, sber_bytes, sber_len, sber_seq, NULL) == ESP_OK);
    bool switched = false;
    uint32_t gen = 0U;
    const nearic_hero_pack_view_t *active = nearic_hero_runtime_acquire_for_render(true, &gen, &switched);
    assert(active != NULL && switched && strcmp(active->hero_id, "sberkot") == 0);
    nearic_hero_runtime_release_render();
    assert(nearic_hero_runtime_get_report(&rep));
    assert(strcmp(rep.hero_id, "sberkot") == 0 && rep.sync_status == NEARIC_HERO_SYNC_SYNCED);

    nearic_hero_runtime_deinit();
    free(sber_bytes);
    free(gyro_bytes);
    return 0;
}
