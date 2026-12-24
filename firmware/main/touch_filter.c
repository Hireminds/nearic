#include "touch_filter.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

static int32_t clamp_coord(int32_t v, int32_t limit)
{
    if (limit <= 0 || v < 0) {
        return 0;
    }
    if (v >= limit) {
        return limit - 1;
    }
    return v;
}

static void eval_active_offset(nearic_touch_filter_t *filter, int64_t now_us,
                               float *out_ox, float *out_oy)
{
    if (!filter->offset_active) {
        *out_ox = 0.0f;
        *out_oy = 0.0f;
        return;
    }
    const int64_t dt = now_us - filter->offset_start_us;
    if (dt >= NEARIC_TOUCH_HOLD_RELEASE_US) {
        filter->offset_active = false;
        filter->offset_x = 0.0f;
        filter->offset_y = 0.0f;
        *out_ox = 0.0f;
        *out_oy = 0.0f;
        return;
    }
    float scale = 1.0f;
    if (dt > 0) {
        const float u = (float)dt / (float)NEARIC_TOUCH_HOLD_RELEASE_US;
        scale = 1.0f - (u * u * (3.0f - 2.0f * u));
    }
    *out_ox = filter->offset_x * scale;
    *out_oy = filter->offset_y * scale;
}

void nearic_touch_filter_reset(nearic_touch_filter_t *filter)
{
    if (filter == NULL) {
        return;
    }
    memset(filter, 0, sizeof(*filter));
}

void nearic_touch_filter_step(nearic_touch_filter_t *filter,
                              bool pressed,
                              int32_t raw_x,
                              int32_t raw_y,
                              int64_t now_us,
                              int32_t max_x,
                              int32_t max_y,
                              int32_t *out_x,
                              int32_t *out_y)
{
    if (filter == NULL) {
        if (out_x != NULL) {
            *out_x = 0;
        }
        if (out_y != NULL) {
            *out_y = 0;
        }
        return;
    }

    if (!pressed) {
        filter->have_last = false;
        filter->still_count = 0U;
        filter->offset_active = false;
        filter->offset_x = 0.0f;
        filter->offset_y = 0.0f;
        filter->offset_start_us = 0;
        if (out_x != NULL) {
            *out_x = filter->last_out_x;
        }
        if (out_y != NULL) {
            *out_y = filter->last_out_y;
        }
        return;
    }

    const int32_t rx = clamp_coord(raw_x, max_x);
    const int32_t ry = clamp_coord(raw_y, max_y);

    if (!filter->have_last) {
        filter->have_last = true;
        filter->last_raw_x = rx;
        filter->last_raw_y = ry;
        filter->still_count = 1U;
        filter->offset_active = false;
        filter->offset_x = 0.0f;
        filter->offset_y = 0.0f;
        filter->offset_start_us = 0;
        filter->last_out_x = rx;
        filter->last_out_y = ry;
        if (out_x != NULL) {
            *out_x = rx;
        }
        if (out_y != NULL) {
            *out_y = ry;
        }
        return;
    }

    const int64_t dx = (int64_t)rx - (int64_t)filter->last_raw_x;
    const int64_t dy = (int64_t)ry - (int64_t)filter->last_raw_y;
    const int64_t manhattan = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);

    if (manhattan <= 1) {
        if (filter->still_count < UINT32_MAX) {
            ++filter->still_count;
        }
    } else {
        const float d = sqrtf((float)dx * (float)dx + (float)dy * (float)dy);
        if (filter->still_count >= NEARIC_TOUCH_HOLD_REPORTS &&
            d > NEARIC_TOUCH_HOLD_JUMP_MIN_PX &&
            d <= NEARIC_TOUCH_HOLD_JUMP_MAX_PX) {
            float res_x = 0.0f;
            float res_y = 0.0f;
            eval_active_offset(filter, now_us, &res_x, &res_y);
            const float absorb = (d - NEARIC_TOUCH_HOLD_KEEP_PX) / d;
            filter->offset_x = res_x + (float)dx * absorb;
            filter->offset_y = res_y + (float)dy * absorb;
            filter->offset_start_us = now_us;
            filter->offset_active = true;
        }
        filter->still_count = 0U;
    }

    filter->last_raw_x = rx;
    filter->last_raw_y = ry;

    float ox = 0.0f;
    float oy = 0.0f;
    eval_active_offset(filter, now_us, &ox, &oy);

    const int32_t fx = clamp_coord((int32_t)lroundf((float)rx - ox), max_x);
    const int32_t fy = clamp_coord((int32_t)lroundf((float)ry - oy), max_y);
    filter->last_out_x = fx;
    filter->last_out_y = fy;

    if (out_x != NULL) {
        *out_x = fx;
    }
    if (out_y != NULL) {
        *out_y = fy;
    }
}
