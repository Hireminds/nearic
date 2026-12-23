#pragma once
#include "request_ui.h"

/* Created once inside the BOX pager. All calls run on the LVGL thread. */
typedef struct {
    unsigned sessions, unread, questions;
    bool working, waiting;
    const char *title, *status;
} nearic_conversation_summary_t;

void nearic_conversation_ui_create(lv_obj_t *parent, lv_obj_t *sessions, lv_obj_t *questions,
                                   nearic_request_ui_t *request);
void nearic_conversation_ui_back(lv_event_t *event);
bool nearic_conversation_ui_tick(bool enabled, bool foreground);
const nearic_conversation_summary_t *nearic_conversation_ui_summary(void);
void nearic_conversation_ui_close(void);
bool nearic_conversation_ui_open_active(void);
bool nearic_conversation_ui_visible(void);
/* While a touch, drag or scroll is active, new pages update only the summary; the lists and the chat
 * are rebuilt on the first tick after the gesture ends. */
void nearic_conversation_ui_set_gesture(bool active);
bool nearic_conversation_ui_rebuild_pending(void);
