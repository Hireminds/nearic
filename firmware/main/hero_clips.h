#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEARIC_HERO_W 164
#define NEARIC_HERO_H 147
#define NEARIC_HERO_PIXELS (164 * 147)

typedef enum {
    NEARIC_CLIP_SLEEP = 0,
    NEARIC_CLIP_LISTEN,
    NEARIC_CLIP_WORK,
    NEARIC_CLIP_SPEAK,
    NEARIC_CLIP_ASK,
    NEARIC_CLIP_ASK_PEEK,
    NEARIC_CLIP_ASK_BOUNCE,
    NEARIC_CLIP_ALERT_ENTER,
    NEARIC_CLIP_ALERT,
    NEARIC_CLIP_OFFLINE,
    NEARIC_CLIP_COUNT,
} nearic_hero_clip_id_t;

typedef struct {
    uint8_t frame_count;
    uint8_t fps;
    bool loop;
    nearic_hero_clip_id_t next_clip;
    const uint16_t *palette_rgb565;
    const uint8_t *deflate_data;
    uint32_t deflate_size;
    uint32_t raw_size;
} nearic_hero_clip_t;

const nearic_hero_clip_t *nearic_hero_clip_get(nearic_hero_clip_id_t id);
