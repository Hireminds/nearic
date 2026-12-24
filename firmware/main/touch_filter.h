#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * HoldRelease capacitive touch de-stepping filter.
 *
 * Capacitive controllers such as GT911 and CST9217 often apply an internal
 * deadzone after a finger rests stationary for several reports, then release
 * the accumulated movement as a single 7..25 px jump once motion resumes.
 *
 * When a finger stays within 1 px (Manhattan distance) for at least
 * NEARIC_TOUCH_HOLD_REPORTS consecutive reports and then jumps by
 * (NEARIC_TOUCH_HOLD_JUMP_MIN_PX, NEARIC_TOUCH_HOLD_JUMP_MAX_PX], this filter
 * applies NEARIC_TOUCH_HOLD_KEEP_PX immediately on the jump frame (zero
 * initial latency) and smoothly decays the remaining offset over
 * NEARIC_TOUCH_HOLD_RELEASE_US using a cubic smoothstep S-curve.
 *
 * Fast flicks (without a stationary hold), jumps <= 6 px, and jumps > 36 px
 * pass through 1:1 untouched. Finger release clears filter state and preserves
 * the last reported pressed coordinate so release never snaps away from the
 * visual drag position.
 */

#define NEARIC_TOUCH_HOLD_REPORTS 3U
#define NEARIC_TOUCH_HOLD_JUMP_MIN_PX 6.0f
#define NEARIC_TOUCH_HOLD_JUMP_MAX_PX 36.0f
#define NEARIC_TOUCH_HOLD_KEEP_PX 2.0f
#define NEARIC_TOUCH_HOLD_RELEASE_US INT64_C(140000)

typedef struct {
    bool have_last;
    int32_t last_raw_x;
    int32_t last_raw_y;
    int32_t last_out_x;
    int32_t last_out_y;
    uint32_t still_count;
    float offset_x;
    float offset_y;
    int64_t offset_start_us;
    bool offset_active;
} nearic_touch_filter_t;

void nearic_touch_filter_reset(nearic_touch_filter_t *filter);

void nearic_touch_filter_step(nearic_touch_filter_t *filter,
                              bool pressed,
                              int32_t raw_x,
                              int32_t raw_y,
                              int64_t now_us,
                              int32_t max_x,
                              int32_t max_y,
                              int32_t *out_x,
                              int32_t *out_y);

#ifdef __cplusplus
}
#endif
