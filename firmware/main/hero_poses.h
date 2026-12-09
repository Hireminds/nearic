#pragma once

#include "lvgl.h"

typedef enum {
    NEARIC_HERO_SLEEP = 0,
    NEARIC_HERO_LISTEN,
    NEARIC_HERO_WORK,
    NEARIC_HERO_SPEAK,
    NEARIC_HERO_ASK,
    NEARIC_HERO_ALERT,
    NEARIC_HERO_OFFLINE,
    NEARIC_HERO_COUNT,
} nearic_hero_pose_t;

const lv_image_dsc_t *nearic_hero_pose_image(nearic_hero_pose_t pose);
