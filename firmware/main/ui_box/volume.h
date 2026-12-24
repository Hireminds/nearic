#pragma once
#include "lvgl.h"

// Keep this context alive as long as the card. The owner applies the signed
// step to its latest level and reports the resulting level with box_volume_set.
typedef struct {
    lv_obj_t *card, *caption, *value, *bar, *down, *up;
    void (*adjust)(int delta, void *user);
    void *user;
    int step;
} box_volume_t;

void box_volume_create(box_volume_t *view, lv_obj_t *parent, const lv_font_t *font,
                       void (*adjust)(int, void *), void *user);
void box_volume_set(box_volume_t *view, int level, int step, bool disabled);
