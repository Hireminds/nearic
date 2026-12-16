#pragma once

#include "box_ui/box_ui.h"

static inline void set_visible(lv_obj_t *obj, bool visible)
{
    if (obj == NULL) return;
    if (visible) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static inline lv_obj_t *plain_box(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static inline lv_obj_t *make_icon_hit(lv_obj_t *parent, const char *icon_name, box_icon_size_t size,
                               uint32_t color, lv_event_cb_t on_click)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, BOX_SIZE_TOUCH, BOX_SIZE_TOUCH);
    lv_obj_set_style_opa(btn, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *ic = box_icon(btn, icon_name, size, color);
    if (ic != NULL) {
        lv_obj_center(ic);
    }
    if (on_click != NULL) {
        lv_obj_add_event_cb(btn, on_click, LV_EVENT_CLICKED, NULL);
    }
    return btn;
}
