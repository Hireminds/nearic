#include "hero_player.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "hero_clips.h"
#include "miniz.h"

enum {
    MAX_CLIP_FRAMES = 24,
};

static const char tag[] = "nearic_hero";

static lv_obj_t *target_img;
static uint8_t *indices_buf;
static uint16_t *frame_rgb565;
static tinfl_decompressor *decomp;
static lv_image_dsc_t frame_dsc;
static bool initialized;

static nearic_hero_clip_id_t active_clip = NEARIC_CLIP_COUNT;
static const nearic_hero_clip_t *active_spec;
static uint8_t current_frame;
static int64_t next_frame_us;

static void render_current_frame(void)
{
    if (!initialized || active_spec == NULL || target_img == NULL) {
        return;
    }
    const uint8_t *src = indices_buf + (size_t)current_frame * NEARIC_HERO_PIXELS;
    const uint16_t *pal = active_spec->palette_rgb565;
    uint16_t *dst = frame_rgb565;
    for (size_t i = 0; i < NEARIC_HERO_PIXELS; ++i) {
        dst[i] = pal[src[i]];
    }
    lv_obj_invalidate(target_img);
}

static bool load_clip(nearic_hero_clip_id_t clip_id)
{
    const nearic_hero_clip_t *spec = nearic_hero_clip_get(clip_id);
    if (spec == NULL || spec->frame_count == 0 || spec->frame_count > MAX_CLIP_FRAMES || decomp == NULL) {
        return false;
    }
    const size_t max_bytes = (size_t)MAX_CLIP_FRAMES * NEARIC_HERO_PIXELS;
    if (spec->raw_size > max_bytes) {
        return false;
    }
    // Use the heap-allocated decompressor (~11 KB) instead of tinfl_decompress_mem_to_mem,
    // which places tinfl_decompressor on the caller's stack and overflows app_main/LVGL stacks.
    tinfl_init(decomp);
    size_t in_bytes = spec->deflate_size;
    size_t out_bytes = max_bytes;
    const tinfl_status status = tinfl_decompress(
        decomp,
        spec->deflate_data, &in_bytes,
        indices_buf, indices_buf, &out_bytes,
        TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (status != TINFL_STATUS_DONE || out_bytes < spec->raw_size) {
        ESP_LOGW(tag, "Failed to decompress hero clip %d (status=%d, out=%u, expected=%u)",
                 (int)clip_id, (int)status, (unsigned)out_bytes, (unsigned)spec->raw_size);
        return false;
    }
    active_clip = clip_id;
    active_spec = spec;
    current_frame = 0;
    const int64_t interval_us = spec->fps > 0 ? (INT64_C(1000000) / spec->fps) : INT64_C(1000000);
    next_frame_us = esp_timer_get_time() + interval_us;
    render_current_frame();
    return true;
}

bool nearic_hero_player_init(lv_obj_t *img)
{
    if (img == NULL) {
        return false;
    }
    target_img = img;
    if (!initialized) {
        indices_buf = heap_caps_malloc((size_t)MAX_CLIP_FRAMES * NEARIC_HERO_PIXELS,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        frame_rgb565 = heap_caps_malloc((size_t)NEARIC_HERO_PIXELS * sizeof(uint16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        decomp = heap_caps_malloc(sizeof(tinfl_decompressor),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (indices_buf == NULL || frame_rgb565 == NULL || decomp == NULL) {
            ESP_LOGE(tag, "PSRAM allocation failed for hero player");
            free(indices_buf);
            free(frame_rgb565);
            free(decomp);
            indices_buf = NULL;
            frame_rgb565 = NULL;
            decomp = NULL;
            return false;
        }
        frame_dsc = (lv_image_dsc_t){
            .header = {
                .magic = LV_IMAGE_HEADER_MAGIC,
                .cf = LV_COLOR_FORMAT_RGB565,
                .w = NEARIC_HERO_W,
                .h = NEARIC_HERO_H,
                .stride = NEARIC_HERO_W * 2,
            },
            .data_size = (uint32_t)(NEARIC_HERO_PIXELS * sizeof(uint16_t)),
            .data = (const uint8_t *)frame_rgb565,
        };
        initialized = true;
    }
    lv_image_set_src(target_img, &frame_dsc);
    return load_clip(NEARIC_CLIP_SLEEP);
}

static bool is_ask_clip(nearic_hero_clip_id_t clip)
{
    return clip == NEARIC_CLIP_ASK || clip == NEARIC_CLIP_ASK_PEEK || clip == NEARIC_CLIP_ASK_BOUNCE;
}

static bool is_alert_clip(nearic_hero_clip_id_t clip)
{
    return clip == NEARIC_CLIP_ALERT_ENTER || clip == NEARIC_CLIP_ALERT;
}

void nearic_hero_player_set_state(nearic_demo_mode_t mode, bool audio_playing)
{
    if (!initialized) {
        return;
    }
    if (audio_playing) {
        if (active_clip != NEARIC_CLIP_SPEAK) {
            load_clip(NEARIC_CLIP_SPEAK);
        }
        return;
    }

    switch (mode) {
    case NEARIC_DEMO_MODE_LISTEN:
        if (active_clip != NEARIC_CLIP_LISTEN) load_clip(NEARIC_CLIP_LISTEN);
        break;
    case NEARIC_DEMO_MODE_WORK:
        if (active_clip != NEARIC_CLIP_WORK) load_clip(NEARIC_CLIP_WORK);
        break;
    case NEARIC_DEMO_MODE_SPEAK:
        if (active_clip != NEARIC_CLIP_SPEAK) load_clip(NEARIC_CLIP_SPEAK);
        break;
    case NEARIC_DEMO_MODE_ASK:
    case NEARIC_DEMO_MODE_BUSY:
        if (!is_ask_clip(active_clip)) load_clip(NEARIC_CLIP_ASK);
        break;
    case NEARIC_DEMO_MODE_ALERT:
        if (!is_alert_clip(active_clip)) load_clip(NEARIC_CLIP_ALERT_ENTER);
        break;
    case NEARIC_DEMO_MODE_OFFLINE:
        if (active_clip != NEARIC_CLIP_OFFLINE) load_clip(NEARIC_CLIP_OFFLINE);
        break;
    case NEARIC_DEMO_MODE_IDLE:
    default:
        if (active_clip != NEARIC_CLIP_SLEEP) load_clip(NEARIC_CLIP_SLEEP);
        break;
    }
}

void nearic_hero_player_tick(void)
{
    if (!initialized || active_spec == NULL || active_spec->frame_count <= 1) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now < next_frame_us) {
        return;
    }
    const int64_t interval_us = active_spec->fps > 0 ? (INT64_C(1000000) / active_spec->fps) : INT64_C(100000);
    next_frame_us = now + interval_us;

    if (current_frame + 1 < active_spec->frame_count) {
        ++current_frame;
        render_current_frame();
    } else if (active_spec->loop) {
        current_frame = 0;
        render_current_frame();
    } else if (active_spec->next_clip != active_clip) {
        load_clip(active_spec->next_clip);
    }
}
