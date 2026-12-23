#pragma once

#include "box_ui/box_ui.h"

/* Shared 320×240 views. Demo and connected mode own their respective data and callbacks. */
typedef struct {
    lv_obj_t *overlay, *title, *wave, *list;
} nearic_session_chat_t;

typedef struct {
    lv_obj_t *overlay, *title, *body, *activate;
} nearic_session_audio_t;

typedef struct {
    const char *application, *title;
} nearic_session_title_t;

typedef struct {
    nearic_session_title_t name;
    const char *status, *connected;
    unsigned unread;
    bool active, online;
} nearic_session_entry_t;

lv_obj_t *nearic_session_list_create(lv_obj_t *parent);
void nearic_session_row(lv_obj_t *parent, nearic_session_entry_t entry, lv_event_cb_t open, void *data);
void nearic_session_chat_create(nearic_session_chat_t *chat, lv_obj_t *parent,
                                lv_event_cb_t back, lv_event_cb_t audio);
void nearic_session_chat_header(nearic_session_chat_t *chat, nearic_session_title_t title,
                                bool active, bool online);
lv_obj_t *nearic_session_bubble(lv_obj_t *list, const char *text, bool outgoing, bool clickable,
                                const char *action_label, const char *action_icon, uint32_t action_color);
void nearic_session_activity(lv_obj_t *list, const char *caption);
void nearic_session_audio_create(nearic_session_audio_t *audio, lv_obj_t *parent,
                                 lv_event_cb_t back, lv_event_cb_t activate);
void nearic_session_audio_show(nearic_session_audio_t *audio, nearic_session_title_t title,
                               bool active, bool available, const char *notice);
/* Stop the animated wave in the chat header, e.g. when the chat overlay is hidden. */
void nearic_session_chat_stop_wave(nearic_session_chat_t *chat);
bool nearic_session_wave_animating(const lv_obj_t *wave);
/* Pause or resume decorative animations below root during a touch gesture. */
void nearic_session_pause_decor(lv_obj_t *root, bool paused);
