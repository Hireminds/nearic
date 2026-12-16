#pragma once
#include "lvgl.h"

/* Created once inside the BOX pager. All calls run on the LVGL thread. */
typedef struct {
    unsigned sessions, unread, questions;
    bool working, waiting;
    const char *title, *status;
} nearic_conversation_summary_t;

void nearic_conversation_ui_create(lv_obj_t *parent, lv_obj_t *sessions, lv_obj_t *questions);
bool nearic_conversation_ui_tick(bool enabled, bool foreground);
const nearic_conversation_summary_t *nearic_conversation_ui_summary(void);
void nearic_conversation_ui_close(void);
bool nearic_conversation_ui_open_active(void);
bool nearic_conversation_ui_visible(void);
