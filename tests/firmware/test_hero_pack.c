#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hero_clips.h"
#include "hero_pack.h"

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

static uint8_t *build_synthetic_nhp(const char *hero_id,
                                    const char *version,
                                    uint16_t width,
                                    uint16_t height,
                                    uint16_t crop_x,
                                    uint16_t crop_y,
                                    uint8_t clip_count,
                                    size_t *out_len)
{
    const size_t table_size = (size_t)clip_count * NEARIC_HERO_CLIP_ENTRY_SIZE;
    const size_t blob_offset = NEARIC_HERO_HEADER_SIZE + table_size;
    const size_t pal_size = 512U;
    const size_t def_size = 16U;
    const size_t total = blob_offset + (size_t)clip_count * (pal_size + def_size);
    uint8_t *buf = calloc(1U, total);
    assert(buf != NULL);

    memcpy(buf + 0, "NHP1", 4);
    put_u16_le(buf + 4, 1U);
    put_u16_le(buf + 6, NEARIC_HERO_HEADER_SIZE);
    put_u32_le(buf + 8, (uint32_t)total);
    strncpy((char *)(buf + 12), hero_id, 31);
    strncpy((char *)(buf + 44), version, 23);
    put_u16_le(buf + 68, width);
    put_u16_le(buf + 70, height);
    put_u16_le(buf + 72, crop_x);
    put_u16_le(buf + 74, crop_y);
    buf[76] = clip_count;
    buf[77] = clip_count > 1 ? 1U : 0U;
    for (size_t m = 0; m < NEARIC_HERO_MODE_COUNT; ++m) {
        buf[78 + m] = (uint8_t)(m % clip_count);
    }
    put_u16_le(buf + 86, 0U);
    put_u32_le(buf + 88, NEARIC_HERO_HEADER_SIZE);
    put_u32_le(buf + 92, (uint32_t)blob_offset);

    size_t cursor = blob_offset;
    for (uint8_t i = 0; i < clip_count; ++i) {
        uint8_t *entry = buf + NEARIC_HERO_HEADER_SIZE + (size_t)i * NEARIC_HERO_CLIP_ENTRY_SIZE;
        const uint8_t frames = (i == 0) ? 4U : 2U;
        entry[0] = frames;
        entry[1] = 12U;
        entry[2] = (i == 0) ? NEARIC_HERO_CLIP_FLAG_LOOP : NEARIC_HERO_CLIP_FLAG_ASK_GROUP;
        entry[3] = (uint8_t)((i + 1U) % clip_count);
        put_u32_le(entry + 4, (uint32_t)cursor);
        for (size_t p = 0; p < 256; ++p) {
            put_u16_le(buf + cursor + p * 2U, (uint16_t)(0x0041U + p));
        }
        cursor += pal_size;
        put_u32_le(entry + 8, (uint32_t)cursor);
        put_u32_le(entry + 12, (uint32_t)def_size);
        put_u32_le(entry + 16, (uint32_t)((size_t)frames * width * height));
        memset(buf + cursor, (int)(0xA0U + i), def_size);
        cursor += def_size;
    }
    assert(cursor == total);
    *out_len = total;
    return buf;
}

int main(void)
{
    /* 1. Helper validators and SHA-256 hex round-trip. */
    assert(nearic_hero_valid_id("gyrobot"));
    assert(nearic_hero_valid_id("hero_v2-beta"));
    assert(!nearic_hero_valid_id(""));
    assert(!nearic_hero_valid_id("UpperCase"));
    assert(!nearic_hero_valid_id("../escape"));
    assert(!nearic_hero_valid_id("-leading-dash"));
    assert(nearic_hero_valid_version("1.0.0"));
    assert(nearic_hero_valid_version("2.1.0-rc.1"));
    assert(!nearic_hero_valid_version("1.0 0"));
    assert(nearic_hero_valid_error_code("sha256_mismatch"));
    assert(!nearic_hero_valid_error_code("bad code!"));

    const char *hex = "d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca";
    uint8_t sha[NEARIC_HERO_SHA256_BYTES];
    char roundtrip[65];
    assert(nearic_hero_decode_sha256_hex(hex, sha));
    nearic_hero_encode_sha256_hex(sha, roundtrip);
    assert(strcmp(roundtrip, hex) == 0);
    assert(!nearic_hero_decode_sha256_hex("short", sha));
    assert(!nearic_hero_decode_sha256_hex(
        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", sha));

    assert(strcmp(nearic_hero_sync_status_str(NEARIC_HERO_SYNC_SYNCED), "synced") == 0);
    assert(strcmp(nearic_hero_sync_status_str(NEARIC_HERO_SYNC_PENDING), "pending") == 0);
    assert(strcmp(nearic_hero_sync_status_str(NEARIC_HERO_SYNC_DOWNLOADING), "downloading") == 0);
    assert(strcmp(nearic_hero_sync_status_str(NEARIC_HERO_SYNC_FAILED), "failed") == 0);

    /* 2. Valid synthetic NHP1 parse. */
    size_t len = 0;
    uint8_t *buf = build_synthetic_nhp("gyrobot", "1.0.0", 168, 140, 8, 6, 3, &len);
    nearic_hero_pack_view_t view = {0};
    assert(nearic_hero_pack_parse(buf, len, sha, &view));
    assert(strcmp(view.hero_id, "gyrobot") == 0);
    assert(strcmp(view.version, "1.0.0") == 0);
    assert(memcmp(view.sha256, sha, NEARIC_HERO_SHA256_BYTES) == 0);
    assert(view.width == 168 && view.height == 140 && view.crop_x == 8 && view.crop_y == 6);
    assert(view.clip_count == 3 && view.audio_speak_clip == 1 && !view.is_builtin);
    assert(view.clips[0].frame_count == 4 && view.clips[0].fps == 12);
    assert(view.clips[0].palette_rgb565[0] == 0x0041U);
    assert(view.clips[2].deflate_data[0] == 0xA2U);

    /* 3. Negative bounds and malformed header checks. */
    uint8_t *bad = malloc(len);
    assert(bad != NULL);

    /* Bad magic. */
    memcpy(bad, buf, len);
    bad[0] = 'X';
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Bad version. */
    memcpy(bad, buf, len);
    put_u16_le(bad + 4, 2U);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Truncated / total_size mismatch. */
    memcpy(bad, buf, len);
    assert(!nearic_hero_pack_parse(bad, len - 1U, sha, &view));
    put_u32_le(bad + 8, (uint32_t)(len + 4U));
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Out-of-stage crop box (crop_x + width > 184). */
    memcpy(bad, buf, len);
    put_u16_le(bad + 72, 20U);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Invalid clip_count. */
    memcpy(bad, buf, len);
    bad[76] = 0U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));
    bad[76] = 17U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Out-of-range mode_clip. */
    memcpy(bad, buf, len);
    bad[78] = 9U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Out-of-range audio_speak_clip. */
    memcpy(bad, buf, len);
    bad[77] = 3U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Bad hero_id (non-terminated). */
    memcpy(bad, buf, len);
    memset(bad + 12, 'a', 32);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Invalid clip flags. */
    memcpy(bad, buf, len);
    bad[NEARIC_HERO_HEADER_SIZE + 2] = 0x80U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Invalid clip fps and frame_count. */
    memcpy(bad, buf, len);
    bad[NEARIC_HERO_HEADER_SIZE + 1] = 31U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));
    memcpy(bad, buf, len);
    bad[NEARIC_HERO_HEADER_SIZE + 0] = 25U;
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Invalid raw_size mismatch. */
    memcpy(bad, buf, len);
    put_u32_le(bad + NEARIC_HERO_HEADER_SIZE + 16, 12345U);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Palette offset misaligned or out of bounds. */
    memcpy(bad, buf, len);
    put_u32_le(bad + NEARIC_HERO_HEADER_SIZE + 4, (uint32_t)(NEARIC_HERO_HEADER_SIZE + 3U * NEARIC_HERO_CLIP_ENTRY_SIZE + 1U));
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));
    memcpy(bad, buf, len);
    put_u32_le(bad + NEARIC_HERO_HEADER_SIZE + 4, (uint32_t)len);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    /* Deflate offset + size overflow. */
    memcpy(bad, buf, len);
    put_u32_le(bad + NEARIC_HERO_HEADER_SIZE + 8, 0xFFFFFFF0U);
    put_u32_le(bad + NEARIC_HERO_HEADER_SIZE + 12, 32U);
    assert(!nearic_hero_pack_parse(bad, len, sha, &view));

    free(bad);
    free(buf);

    /* 4. Built-in explorer pack metadata matches canonical hero_clips[] specs for all 10 clips. */
    const nearic_hero_pack_view_t *builtin = nearic_hero_builtin_explorer_pack();
    assert(builtin != NULL && builtin->is_builtin);
    assert(builtin->width == NEARIC_HERO_W && builtin->height == NEARIC_HERO_H);
    assert(builtin->clip_count == NEARIC_CLIP_COUNT);
    for (uint8_t i = 0; i < builtin->clip_count; ++i) {
        const nearic_hero_clip_t *legacy = nearic_hero_clip_get((nearic_hero_clip_id_t)i);
        const nearic_hero_clip_view_t *spec = &builtin->clips[i];
        assert(legacy != NULL);
        assert(spec->frame_count == legacy->frame_count);
        assert(spec->fps == legacy->fps);
        assert(((spec->flags & NEARIC_HERO_CLIP_FLAG_LOOP) != 0U) == legacy->loop);
        assert(spec->next_clip == (uint8_t)legacy->next_clip);
        assert(spec->palette_rgb565 == legacy->palette_rgb565);
        assert(spec->deflate_data == legacy->deflate_data);
        assert(spec->deflate_size == legacy->deflate_size);
        assert(spec->raw_size == legacy->raw_size);
        assert(spec->raw_size == (uint32_t)spec->frame_count * builtin->width * builtin->height);
    }

    return 0;
}
