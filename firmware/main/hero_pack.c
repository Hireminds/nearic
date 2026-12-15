#include "hero_pack.h"

#include <string.h>

static const char hex_digits[] = "0123456789abcdef";

const char *nearic_hero_sync_status_str(nearic_hero_sync_status_t status)
{
    switch (status) {
    case NEARIC_HERO_SYNC_SYNCED: return "synced";
    case NEARIC_HERO_SYNC_DOWNLOADING: return "downloading";
    case NEARIC_HERO_SYNC_FAILED: return "failed";
    case NEARIC_HERO_SYNC_PENDING:
    default:
        return "pending";
    }
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

bool nearic_hero_valid_id(const char *hero_id)
{
    if (hero_id == NULL) {
        return false;
    }
    const size_t len = strlen(hero_id);
    if (len < 2U || len >= 32U) {
        return false;
    }
    if (!((hero_id[0] >= 'a' && hero_id[0] <= 'z') || (hero_id[0] >= '0' && hero_id[0] <= '9'))) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = hero_id[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool nearic_hero_valid_version(const char *version)
{
    if (version == NULL) {
        return false;
    }
    const size_t len = strlen(version);
    if (len < 1U || len >= 24U) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = version[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool nearic_hero_valid_error_code(const char *error_code)
{
    if (error_code == NULL) {
        return false;
    }
    const size_t len = strlen(error_code);
    if (len < 1U || len > 32U) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = error_code[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool nearic_hero_decode_sha256_hex(const char *hex_str, uint8_t out_sha[NEARIC_HERO_SHA256_BYTES])
{
    if (hex_str == NULL || out_sha == NULL || strlen(hex_str) != NEARIC_HERO_SHA256_BYTES * 2U) {
        return false;
    }
    for (size_t i = 0; i < NEARIC_HERO_SHA256_BYTES; ++i) {
        int hi = -1;
        int lo = -1;
        for (int pair = 0; pair < 2; ++pair) {
            const char c = hex_str[i * 2U + (size_t)pair];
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

void nearic_hero_encode_sha256_hex(const uint8_t sha[NEARIC_HERO_SHA256_BYTES], char out_hex[65])
{
    if (sha == NULL || out_hex == NULL) {
        return;
    }
    for (size_t i = 0; i < NEARIC_HERO_SHA256_BYTES; ++i) {
        out_hex[i * 2U] = hex_digits[(sha[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = hex_digits[sha[i] & 0x0FU];
    }
    out_hex[64] = '\0';
}

static bool extract_nul_string(const uint8_t *field, size_t field_len, char *dst, size_t dst_cap)
{
    const void *nul = memchr(field, '\0', field_len);
    if (nul == NULL) {
        return false;
    }
    const size_t slen = (size_t)((const uint8_t *)nul - field);
    if (slen >= dst_cap) {
        return false;
    }
    memcpy(dst, field, slen);
    dst[slen] = '\0';
    return true;
}

bool nearic_hero_pack_parse(const uint8_t *buf,
                            size_t len,
                            const uint8_t sha256[NEARIC_HERO_SHA256_BYTES],
                            nearic_hero_pack_view_t *out)
{
    if (buf == NULL || out == NULL || len < NEARIC_HERO_MIN_PACK_BYTES || len > NEARIC_HERO_MAX_PACK_BYTES) {
        return false;
    }
    if (((uintptr_t)buf & 1U) != 0U) {
        return false;
    }
    if (memcmp(buf, "NHP1", 4) != 0) {
        return false;
    }

    const uint16_t format_version = read_le16(buf + 4);
    const uint16_t header_size = read_le16(buf + 6);
    const uint32_t total_size = read_le32(buf + 8);
    if (format_version != 1U || header_size != NEARIC_HERO_HEADER_SIZE || (size_t)total_size != len) {
        return false;
    }

    nearic_hero_pack_view_t parsed = {0};
    if (!extract_nul_string(buf + 12, 32, parsed.hero_id, sizeof(parsed.hero_id)) ||
        !extract_nul_string(buf + 44, 24, parsed.version, sizeof(parsed.version))) {
        return false;
    }
    if (!nearic_hero_valid_id(parsed.hero_id) || !nearic_hero_valid_version(parsed.version)) {
        return false;
    }

    parsed.width = read_le16(buf + 68);
    parsed.height = read_le16(buf + 70);
    parsed.crop_x = read_le16(buf + 72);
    parsed.crop_y = read_le16(buf + 74);
    if (parsed.width == 0U || parsed.height == 0U ||
        parsed.width > NEARIC_HERO_STAGE_W || parsed.height > NEARIC_HERO_STAGE_H ||
        (uint32_t)parsed.crop_x + (uint32_t)parsed.width > NEARIC_HERO_STAGE_W ||
        (uint32_t)parsed.crop_y + (uint32_t)parsed.height > NEARIC_HERO_STAGE_H) {
        return false;
    }

    parsed.clip_count = buf[76];
    parsed.audio_speak_clip = buf[77];
    if (parsed.clip_count == 0U || parsed.clip_count > NEARIC_HERO_MAX_CLIPS ||
        parsed.audio_speak_clip >= parsed.clip_count) {
        return false;
    }

    for (size_t i = 0; i < NEARIC_HERO_MODE_COUNT; ++i) {
        parsed.mode_clip[i] = buf[78 + i];
        if (parsed.mode_clip[i] >= parsed.clip_count) {
            return false;
        }
    }

    const uint16_t flags = read_le16(buf + 86);
    const uint32_t clip_table_offset = read_le32(buf + 88);
    const uint32_t blob_offset = read_le32(buf + 92);
    const uint32_t expected_blob_offset =
        NEARIC_HERO_HEADER_SIZE + (uint32_t)parsed.clip_count * NEARIC_HERO_CLIP_ENTRY_SIZE;
    if (flags != 0U || clip_table_offset != NEARIC_HERO_HEADER_SIZE ||
        blob_offset != expected_blob_offset || blob_offset > total_size) {
        return false;
    }

    const uint32_t frame_pixels = (uint32_t)parsed.width * (uint32_t)parsed.height;
    for (uint8_t i = 0; i < parsed.clip_count; ++i) {
        const uint8_t *entry = buf + clip_table_offset + (size_t)i * NEARIC_HERO_CLIP_ENTRY_SIZE;
        const uint8_t frame_count = entry[0];
        const uint8_t fps = entry[1];
        const uint8_t cflags = entry[2];
        const uint8_t next_clip = entry[3];
        const uint32_t palette_offset = read_le32(entry + 4);
        const uint32_t deflate_offset = read_le32(entry + 8);
        const uint32_t deflate_size = read_le32(entry + 12);
        const uint32_t raw_size = read_le32(entry + 16);
        const uint32_t reserved = read_le32(entry + 20);

        if (frame_count == 0U || frame_count > NEARIC_HERO_MAX_CLIP_FRAMES ||
            fps == 0U || fps > NEARIC_HERO_MAX_FPS ||
            (cflags & ~NEARIC_HERO_CLIP_FLAGS_VALID_MASK) != 0U ||
            next_clip >= parsed.clip_count ||
            reserved != 0U) {
            return false;
        }
        if (raw_size != (uint32_t)frame_count * frame_pixels) {
            return false;
        }
        if (palette_offset < blob_offset || (palette_offset & 1U) != 0U ||
            palette_offset > total_size || total_size - palette_offset < 512U) {
            return false;
        }
        if (deflate_size == 0U || deflate_offset < blob_offset ||
            deflate_offset > total_size || total_size - deflate_offset < deflate_size) {
            return false;
        }

        parsed.clips[i] = (nearic_hero_clip_view_t){
            .frame_count = frame_count,
            .fps = fps,
            .flags = cflags,
            .next_clip = next_clip,
            .palette_rgb565 = (const uint16_t *)(const void *)(buf + palette_offset),
            .deflate_data = buf + deflate_offset,
            .deflate_size = deflate_size,
            .raw_size = raw_size,
        };
    }

    if (sha256 != NULL) {
        memcpy(parsed.sha256, sha256, NEARIC_HERO_SHA256_BYTES);
    }
    parsed.is_builtin = false;
    *out = parsed;
    return true;
}
