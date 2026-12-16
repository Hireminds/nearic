#pragma once

#include "box_ui/box_ui.h"

// One request/receipt screen shared by the BOX demo and live conversations.
typedef struct {
    lv_obj_t *overlay, *header, *later, *body, *scroll, *fade, *title, *detail, *actions;
    lv_obj_t *receipt, *receipt_heading, *caption;
} nearic_request_ui_t;

void nearic_request_ui_create(nearic_request_ui_t *ui, lv_obj_t *parent,
                              lv_event_cb_t on_close_overlay, lv_event_cb_t on_go_home);
void nearic_request_ui_prompt(nearic_request_ui_t *ui, const char *source,
                              const char *title, const char *detail);
void nearic_request_ui_scroll(nearic_request_ui_t *ui, int32_t y);
bool nearic_request_ui_fits(const char *left, const char *right);
box_decisions_t nearic_request_ui_pair(nearic_request_ui_t *ui, const char *left, const char *right);
void nearic_request_ui_receipt(nearic_request_ui_t *ui, const char *source,
                               const char *heading, const char *caption);
