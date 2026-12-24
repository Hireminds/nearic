#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "touch_filter.h"

enum {
    SCREEN_W = 320,
    SCREEN_H = 240,
};

static void test_fast_swipe_passes_through_without_lag(void)
{
    nearic_touch_filter_t f;
    nearic_touch_filter_reset(&f);

    int32_t x = -1;
    int32_t y = -1;

    /* Initial touch-down and immediate 12 px / frame swipe without a 3-frame hold. */
    nearic_touch_filter_step(&f, true, 160, 120, 0, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);

    nearic_touch_filter_step(&f, true, 160, 108, 16000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 108);

    nearic_touch_filter_step(&f, true, 160, 92, 32000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 92);

    nearic_touch_filter_step(&f, true, 148, 76, 48000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 148 && y == 76);

    /* Even two stationary reports (< NEARIC_TOUCH_HOLD_REPORTS) must not arm de-stepping. */
    nearic_touch_filter_step(&f, false, 0, 0, 64000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 148 && y == 76);

    nearic_touch_filter_step(&f, true, 100, 100, 80000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 100 && y == 100);
    nearic_touch_filter_step(&f, true, 100, 100, 96000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 100 && y == 100);
    nearic_touch_filter_step(&f, true, 100, 88, 112000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 100 && y == 88);

    /* Small jumps (<= 6 px) after a long hold also pass through 1:1 untouched. */
    nearic_touch_filter_step(&f, false, 0, 0, 128000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 50, 50, 140000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 50, 50, 156000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 50, 50, 172000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 50, 44, 188000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 50 && y == 44);
}

static void test_hold_release_smooths_deadzone_jump(void)
{
    nearic_touch_filter_t f;
    nearic_touch_filter_reset(&f);

    int32_t x = -1;
    int32_t y = -1;

    /* Finger rests stationary for 3+ frames at (160, 120). */
    nearic_touch_filter_step(&f, true, 160, 120, 20000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);
    nearic_touch_filter_step(&f, true, 160, 120, 36000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);
    nearic_touch_filter_step(&f, true, 160, 120, 52000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);
    nearic_touch_filter_step(&f, true, 160, 120, 68000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);

    /* Deadzone releases with a 12 px vertical jump to (160, 108) at t = 100 ms. */
    nearic_touch_filter_step(&f, true, 160, 108, 100000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 118);

    /* Over t = 116..224 ms the output decays monotonically without snapping back or overshooting. */
    int32_t prev_y = y;
    const int64_t times_us[] = {
        116000, 132000, 148000, 164000, 180000, 196000, 212000, 224000
    };
    for (size_t i = 0; i < sizeof(times_us) / sizeof(times_us[0]); ++i) {
        nearic_touch_filter_step(&f, true, 160, 108, times_us[i], SCREEN_W, SCREEN_H, &x, &y);
        assert(x == 160);
        assert(y <= prev_y);
        assert(y >= 108);
        prev_y = y;
    }
    /* Mid-decay (t = 170 ms = +70 ms) should be halfway between 118 and 108 (around 113). */
    nearic_touch_filter_t f_mid;
    nearic_touch_filter_reset(&f_mid);
    nearic_touch_filter_step(&f_mid, true, 160, 120, 20000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f_mid, true, 160, 120, 36000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f_mid, true, 160, 120, 52000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f_mid, true, 160, 108, 100000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 118);
    nearic_touch_filter_step(&f_mid, true, 160, 108, 170000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 113);

    /* By t = 240 ms (+140 ms) the filter reaches exact (160, 108). */
    nearic_touch_filter_step(&f, true, 160, 108, 240000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 108);
}

static void test_large_jump_and_tap_release_reset(void)
{
    nearic_touch_filter_t f;
    nearic_touch_filter_reset(&f);

    int32_t x = -1;
    int32_t y = -1;

    /* Never-pressed release reports (0, 0). */
    nearic_touch_filter_step(&f, false, 99, 88, 0, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 0 && y == 0);

    /* Hold for 3 frames then jump > 36 px (40 px): must pass through 1:1. */
    nearic_touch_filter_step(&f, true, 200, 150, 10000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 200, 150, 26000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 200, 150, 42000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 200, 110, 58000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 200 && y == 110);

    /* Release preserves exact last reported coordinate even if raw is (0, 0). */
    nearic_touch_filter_step(&f, false, 0, 0, 74000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 200 && y == 110);

    /* Tap-and-release during an active hold-release decay keeps the visual position
     * and resets completely before the next touch. */
    nearic_touch_filter_step(&f, true, 160, 120, 100000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 120);
    nearic_touch_filter_step(&f, true, 160, 120, 116000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 160, 120, 132000, SCREEN_W, SCREEN_H, &x, &y);
    nearic_touch_filter_step(&f, true, 160, 108, 148000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 118);

    /* Immediate finger lift must report (160, 118) rather than snapping to (160, 108) or (0, 0). */
    nearic_touch_filter_step(&f, false, 0, 0, 160000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 160 && y == 118);

    /* Next touch starts completely fresh with zero residual offset and zero prior still_count. */
    nearic_touch_filter_step(&f, true, 40, 200, 180000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 40 && y == 200);
    nearic_touch_filter_step(&f, true, 40, 185, 196000, SCREEN_W, SCREEN_H, &x, &y);
    assert(x == 40 && y == 185);
}

int main(void)
{
    test_fast_swipe_passes_through_without_lag();
    test_hold_release_smooths_deadzone_jump();
    test_large_jump_and_tap_release_reset();
    return 0;
}
