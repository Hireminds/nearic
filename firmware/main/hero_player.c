#include "hero_player.h"

#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "hero_pack.h"
#include "hero_palette.h"
#include "hero_store.h"
#include "miniz.h"
#include "service_runtime.h"
#include "voice_presence.h"
#include "voice_stream_client.h"

static const char tag[] = "nearic_hero";

static lv_obj_t *target_img;
static uint8_t *indices_buf;
static uint16_t *frame_rgb565;
static tinfl_decompressor *decomp;
static lv_image_dsc_t frame_dsc;
static bool initialized;

static uint32_t active_generation;
static uint16_t active_w;
static uint16_t active_h;
static size_t active_pixels;
static uint8_t active_clip_idx = UINT8_MAX;
static uint8_t active_frame_count;
static uint8_t active_fps;
static uint8_t active_flags;
static uint8_t active_next_clip;
/* Hot 512-byte lookup table read for every pixel of every frame: keep it in internal SRAM, never PSRAM. */
static uint16_t active_palette[256];
static uint8_t current_frame;
static int64_t next_frame_us;

static nearic_demo_mode_t desired_mode = NEARIC_DEMO_MODE_IDLE;
static bool desired_audio_playing;
/* While Home is covered, state changes are recorded and the clip is decoded once it is shown again. */
static bool hero_visible = true;
static bool clip_sync_pending;

static void render_current_frame(void)
{
    if (!initialized || target_img == NULL || active_pixels == 0U || active_frame_count == 0U) {
        return;
    }
    const uint8_t *src = indices_buf + (size_t)current_frame * active_pixels;
    nearic_hero_expand_indices(frame_rgb565, src, active_palette, active_pixels);
    lv_obj_invalidate(target_img);
}

static uint8_t select_clip_index(const nearic_hero_pack_view_t *pack,
                                 nearic_demo_mode_t mode,
                                 bool audio_playing,
                                 uint8_t current_idx,
                                 bool force_reload)
{
    if (audio_playing && pack->audio_speak_clip < pack->clip_count) {
        return pack->audio_speak_clip;
    }
    const unsigned mode_idx = ((unsigned)mode < NEARIC_HERO_MODE_COUNT)
        ? (unsigned)mode
        : (unsigned)NEARIC_DEMO_MODE_IDLE;
    uint8_t target = pack->mode_clip[mode_idx];
    if (target >= pack->clip_count) {
        target = 0U;
    }
    if (!force_reload && current_idx < pack->clip_count) {
        const uint8_t cur_flags = pack->clips[current_idx].flags;
        if ((mode == NEARIC_DEMO_MODE_ASK || mode == NEARIC_DEMO_MODE_BUSY) &&
            (cur_flags & NEARIC_HERO_CLIP_FLAG_ASK_GROUP) != 0U) {
            return current_idx;
        }
        if (mode == NEARIC_DEMO_MODE_ALERT &&
            (cur_flags & NEARIC_HERO_CLIP_FLAG_ALERT_GROUP) != 0U) {
            return current_idx;
        }
    }
    return target;
}

static void apply_pack_geometry(const nearic_hero_pack_view_t *pack)
{
    active_w = pack->width;
    active_h = pack->height;
    active_pixels = (size_t)pack->width * (size_t)pack->height;
    frame_dsc = (lv_image_dsc_t){
        .header = {
            .magic = LV_IMAGE_HEADER_MAGIC,
            .cf = LV_COLOR_FORMAT_RGB565,
            .w = pack->width,
            .h = pack->height,
            .stride = (uint32_t)pack->width * 2U,
        },
        .data_size = (uint32_t)(active_pixels * sizeof(uint16_t)),
        .data = (const uint8_t *)frame_rgb565,
    };
    if (target_img != NULL) {
        lv_obj_set_pos(target_img, (int32_t)pack->crop_x, (int32_t)pack->crop_y);
        lv_obj_set_size(target_img, pack->width, pack->height);
        /* Force LVGL to refresh image header dimensions when switching an already-bound &frame_dsc. */
        if (lv_image_get_src(target_img) != NULL) {
            lv_image_set_src(target_img, NULL);
        }
        lv_image_set_src(target_img, &frame_dsc);
    }
}

static bool load_clip_from_pack(const nearic_hero_pack_view_t *pack, uint32_t pack_gen, uint8_t clip_idx)
{
    if (pack == NULL || clip_idx >= pack->clip_count || decomp == NULL) {
        return false;
    }
    const nearic_hero_clip_view_t *spec = &pack->clips[clip_idx];
    if (spec->frame_count == 0U || spec->frame_count > NEARIC_HERO_MAX_CLIP_FRAMES) {
        return false;
    }
    const size_t pixels = (size_t)pack->width * (size_t)pack->height;
    const size_t max_bytes = (size_t)NEARIC_HERO_MAX_CLIP_FRAMES * (size_t)NEARIC_HERO_MAX_PIXELS;
    if (pixels == 0U || pixels > NEARIC_HERO_MAX_PIXELS || spec->raw_size > max_bytes ||
        spec->raw_size != (uint32_t)((size_t)spec->frame_count * pixels)) {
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
        ESP_LOGW(tag, "Failed to decompress hero=%s clip=%u (status=%d, out=%u, expected=%u)",
                 pack->hero_id, (unsigned)clip_idx, (int)status, (unsigned)out_bytes, (unsigned)spec->raw_size);
        return false;
    }

    if (active_generation != pack_gen || active_w != pack->width || active_h != pack->height) {
        apply_pack_geometry(pack);
    }
    active_generation = pack_gen;
    active_clip_idx = clip_idx;
    active_frame_count = spec->frame_count;
    active_fps = spec->fps;
    active_flags = spec->flags;
    active_next_clip = spec->next_clip < pack->clip_count ? spec->next_clip : clip_idx;
    memcpy(active_palette, spec->palette_rgb565, sizeof(active_palette));
    current_frame = 0U;
    const int64_t interval_us = active_fps > 0U ? (INT64_C(1000000) / active_fps) : INT64_C(1000000);
    next_frame_us = esp_timer_get_time() + interval_us;
    render_current_frame();
    return true;
}

static void notify_hero_switched(void)
{
    nearic_hero_active_report_t report = {0};
    if (nearic_hero_runtime_get_report(&report)) {
        ESP_LOGI(tag, "Activated hero pack: %s@%s", report.hero_id, report.version);
        nearic_voice_stream_client_notify_hero_status(&report);
        nearic_service_runtime_wake();
    }
}

bool nearic_hero_player_init(lv_obj_t *img)
{
    if (img == NULL) {
        return false;
    }
    target_img = img;
    if (nearic_hero_runtime_init() != ESP_OK) {
        ESP_LOGE(tag, "Hero store initialization failed");
        return false;
    }
    if (!initialized) {
        indices_buf = heap_caps_malloc((size_t)NEARIC_HERO_MAX_CLIP_FRAMES * (size_t)NEARIC_HERO_MAX_PIXELS,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        frame_rgb565 = heap_caps_malloc((size_t)NEARIC_HERO_MAX_PIXELS * sizeof(uint16_t),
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
        initialized = true;
    }

    uint32_t gen = 0U;
    const nearic_hero_pack_view_t *pack = nearic_hero_runtime_acquire_for_render(false, &gen, NULL);
    if (pack == NULL) {
        return false;
    }
    const uint8_t start_clip = select_clip_index(pack, desired_mode, desired_audio_playing, UINT8_MAX, true);
    const bool ok = load_clip_from_pack(pack, gen, start_clip);
    nearic_hero_runtime_release_render();
    return ok;
}

/* Load the clip for the desired state if the pack or the target clip changed. */
static void sync_desired_clip(void)
{
    clip_sync_pending = false;
    uint32_t gen = 0U;
    bool switched = false;
    const bool allow_commit = !nearic_voice_presence_ota_locked();
    const nearic_hero_pack_view_t *pack = nearic_hero_runtime_acquire_for_render(allow_commit, &gen, &switched);
    if (pack == NULL) {
        return;
    }
    const bool pack_changed = (gen != active_generation) || (active_clip_idx == UINT8_MAX);
    const uint8_t target = select_clip_index(pack, desired_mode, desired_audio_playing, active_clip_idx,
                                             pack_changed);
    if (pack_changed || target != active_clip_idx) {
        (void)load_clip_from_pack(pack, gen, target);
    }
    nearic_hero_runtime_release_render();

    if (switched) {
        notify_hero_switched();
    }
}

void nearic_hero_player_set_state(nearic_demo_mode_t mode, bool audio_playing)
{
    desired_mode = mode;
    desired_audio_playing = audio_playing;
    if (!initialized) {
        return;
    }
    if (!hero_visible) {
        /* Decompressing a clip into PSRAM nobody can see only competes with touch and audio. */
        clip_sync_pending = true;
        return;
    }
    sync_desired_clip();
}

void nearic_hero_player_set_visible(bool visible)
{
    if (visible == hero_visible) {
        return;
    }
    hero_visible = visible;
    if (visible && initialized && clip_sync_pending) {
        sync_desired_clip();
    }
}

bool nearic_hero_player_is_visible(void)
{
    return hero_visible;
}

void nearic_hero_player_commit_pending(void)
{
    if (!initialized || nearic_voice_presence_ota_locked()) {
        return;
    }
    uint32_t gen = 0U;
    bool switched = false;
    const nearic_hero_pack_view_t *pack = nearic_hero_runtime_acquire_for_render(true, &gen, &switched);
    if (pack != NULL) {
        nearic_hero_runtime_release_render();
        if (switched) {
            notify_hero_switched();
        }
    }
}

void nearic_hero_player_tick(void)
{
    if (!initialized || !hero_visible) {
        return;
    }
    if (clip_sync_pending) {
        sync_desired_clip();
        return;
    }

    uint32_t gen = 0U;
    bool switched = false;
    const bool allow_commit = !nearic_voice_presence_ota_locked();
    const nearic_hero_pack_view_t *pack = nearic_hero_runtime_acquire_for_render(allow_commit, &gen, &switched);
    if (pack != NULL) {
        if (gen != active_generation || active_clip_idx == UINT8_MAX) {
            const uint8_t target = select_clip_index(pack, desired_mode, desired_audio_playing, UINT8_MAX, true);
            (void)load_clip_from_pack(pack, gen, target);
            nearic_hero_runtime_release_render();
            if (switched) {
                notify_hero_switched();
            }
            return;
        }
        nearic_hero_runtime_release_render();
        if (switched) {
            notify_hero_switched();
        }
    }

    if (active_frame_count <= 1U) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now < next_frame_us) {
        return;
    }
    const int64_t interval_us = active_fps > 0U ? (INT64_C(1000000) / active_fps) : INT64_C(100000);
    next_frame_us = now + interval_us;

    if (current_frame + 1U < active_frame_count) {
        ++current_frame;
        render_current_frame();
    } else if ((active_flags & NEARIC_HERO_CLIP_FLAG_LOOP) != 0U) {
        current_frame = 0U;
        render_current_frame();
    } else if (active_next_clip != active_clip_idx) {
        const nearic_hero_pack_view_t *cur = nearic_hero_runtime_acquire_for_render(false, &gen, NULL);
        if (cur != NULL) {
            if (gen == active_generation) {
                (void)load_clip_from_pack(cur, gen, active_next_clip);
            }
            nearic_hero_runtime_release_render();
        }
    }
}
