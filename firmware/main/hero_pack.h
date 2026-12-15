#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEARIC_HERO_SHA256_BYTES      32U
#define NEARIC_HERO_STAGE_W           184U
#define NEARIC_HERO_STAGE_H           155U
#define NEARIC_HERO_MAX_PIXELS        (NEARIC_HERO_STAGE_W * NEARIC_HERO_STAGE_H)
#define NEARIC_HERO_MAX_CLIPS         16U
#define NEARIC_HERO_MAX_CLIP_FRAMES   24U
#define NEARIC_HERO_MAX_FPS           30U
#define NEARIC_HERO_HEADER_SIZE       128U
#define NEARIC_HERO_CLIP_ENTRY_SIZE   24U
#define NEARIC_HERO_MIN_PACK_BYTES    (NEARIC_HERO_HEADER_SIZE + NEARIC_HERO_CLIP_ENTRY_SIZE)
#define NEARIC_HERO_MAX_PACK_BYTES    1572864U /* 1.5 MiB */
#define NEARIC_HERO_MODE_COUNT        8U

#define NEARIC_HERO_CLIP_FLAG_LOOP        0x01U
#define NEARIC_HERO_CLIP_FLAG_ASK_GROUP   0x02U
#define NEARIC_HERO_CLIP_FLAG_ALERT_GROUP 0x04U
#define NEARIC_HERO_CLIP_FLAGS_VALID_MASK \
    (NEARIC_HERO_CLIP_FLAG_LOOP | NEARIC_HERO_CLIP_FLAG_ASK_GROUP | NEARIC_HERO_CLIP_FLAG_ALERT_GROUP)

typedef struct {
    uint8_t frame_count;
    uint8_t fps;
    uint8_t flags;
    uint8_t next_clip;
    const uint16_t *palette_rgb565;
    const uint8_t *deflate_data;
    uint32_t deflate_size;
    uint32_t raw_size;
} nearic_hero_clip_view_t;

typedef struct {
    char hero_id[32];
    char version[24];
    uint8_t sha256[NEARIC_HERO_SHA256_BYTES];
    uint16_t width;
    uint16_t height;
    uint16_t crop_x;
    uint16_t crop_y;
    uint8_t clip_count;
    uint8_t audio_speak_clip;
    uint8_t mode_clip[NEARIC_HERO_MODE_COUNT];
    bool is_builtin;
    nearic_hero_clip_view_t clips[NEARIC_HERO_MAX_CLIPS];
} nearic_hero_pack_view_t;

typedef enum {
    NEARIC_HERO_SYNC_SYNCED = 0,
    NEARIC_HERO_SYNC_PENDING,
    NEARIC_HERO_SYNC_DOWNLOADING,
    NEARIC_HERO_SYNC_FAILED,
} nearic_hero_sync_status_t;

typedef struct {
    bool present;
    char hero_id[32];
    char display_name[64];
    char version[24];
    uint8_t sha256[NEARIC_HERO_SHA256_BYTES];
    uint32_t size_bytes;
    bool is_builtin_fallback;
    char download_path[128];
} nearic_hero_desired_t;

typedef struct {
    char hero_id[32];
    char version[24];
    uint8_t sha256[NEARIC_HERO_SHA256_BYTES];
    nearic_hero_sync_status_t sync_status;
    char error_code[33];
} nearic_hero_active_report_t;

const char *nearic_hero_sync_status_str(nearic_hero_sync_status_t status);

bool nearic_hero_valid_id(const char *hero_id);
bool nearic_hero_valid_version(const char *version);
bool nearic_hero_valid_error_code(const char *error_code);

bool nearic_hero_decode_sha256_hex(const char *hex_str, uint8_t out_sha[NEARIC_HERO_SHA256_BYTES]);
void nearic_hero_encode_sha256_hex(const uint8_t sha[NEARIC_HERO_SHA256_BYTES], char out_hex[65]);

/*
 * Parse and strictly validate an NHP1 binary buffer.
 * On success, out->clips[*].palette_rgb565 and deflate_data point directly into buf
 * (buf must remain alive and 2-byte aligned while out is in use).
 */
bool nearic_hero_pack_parse(const uint8_t *buf,
                            size_t len,
                            const uint8_t sha256[NEARIC_HERO_SHA256_BYTES],
                            nearic_hero_pack_view_t *out);
