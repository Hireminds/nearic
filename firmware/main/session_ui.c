#include "session_ui.h"

#include <stdio.h>
#include "ui_layout.h"

LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_control)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_label)

enum { SCREEN_W = 320, SCREEN_H = 240 };

// Live 6-bar voice-session wave icon matching agent-home.css (@keyframes agent-voice-wave, 960 ms).
static const uint8_t WAVE_BASE_H[6] = {3, 10, 17, 12, 9, 3};
static const uint16_t WAVE_KF_T[6] = {0, 211, 442, 653, 806, 960};
static const uint8_t WAVE_KF_PCT[6][6] = {
    {100, 40,  90, 46, 26, 100},
    {100, 60,  45, 64, 46, 100},
    {100, 26,  72, 30, 40, 100},
    {100, 48, 100, 56, 22, 100},
    {100, 32,  48, 64, 48, 100},
    {100, 40,  90, 46, 26, 100},
};

/* Bar heights for one phase of the 960 ms cycle, or the resting heights when not animated. */
static void live_wave_heights(uint32_t phase_ms, bool animated, int32_t out[6])
{
    if (!animated) {
        for (int i = 0; i < 6; ++i) out[i] = WAVE_BASE_H[i];
        return;
    }
    const uint32_t t = phase_ms % 960U;
    int seg = 0;
    while (seg < 4 && t >= WAVE_KF_T[seg + 1]) {
        ++seg;
    }
    const uint32_t dt = (uint32_t)(WAVE_KF_T[seg + 1] - WAVE_KF_T[seg]);
    const uint32_t num = dt > 0 ? ((t - WAVE_KF_T[seg]) * 256U) / dt : 0U;
    // Smoothstep ease-in-out approximation in [0..256]: 3x^2 - 2x^3
    const uint32_t s = (num * num * (768U - 2U * num)) >> 16;

    for (int i = 0; i < 6; ++i) {
        const int32_t p0 = WAVE_KF_PCT[seg][i];
        const int32_t p1 = WAVE_KF_PCT[seg + 1][i];
        const int32_t pct = p0 + (((p1 - p0) * (int32_t)s) >> 8);
        int32_t h = (18 * pct + 50) / 100;
        if (h > WAVE_BASE_H[i]) h = WAVE_BASE_H[i];
        if (h < 2) h = 2;
        out[i] = h;
    }
}

/* The phase lives in user data; RESTING marks a static wave. */
#define WAVE_RESTING UINTPTR_MAX

/* Draw the six bars of one fixed 18x18 object: animating them never touches the layout of the
 * header or list around it, only this small area is redrawn. */
static void live_wave_draw_cb(lv_event_t *e)
{
    lv_obj_t *wrap = lv_event_get_current_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (wrap == NULL || layer == NULL) return;
    const uintptr_t phase = (uintptr_t)lv_obj_get_user_data(wrap);
    int32_t heights[6];
    live_wave_heights((uint32_t)phase, phase != WAVE_RESTING, heights);

    lv_area_t coords;
    lv_obj_get_coords(wrap, &coords);
    lv_draw_rect_dsc_t bar;
    lv_draw_rect_dsc_init(&bar);
    bar.bg_color = lv_obj_get_style_bg_color(wrap, LV_PART_MAIN);
    bar.bg_opa = LV_OPA_COVER;
    bar.radius = LV_RADIUS_CIRCLE;
    const int32_t box = lv_area_get_height(&coords);
    for (int i = 0; i < 6; ++i) {
        /* 2 px bars with 1 px gaps, as the former centred flex row. */
        const lv_area_t area = {
            .x1 = coords.x1 + i * 3,
            .x2 = coords.x1 + i * 3 + 1,
            .y1 = coords.y1 + (box - heights[i]) / 2,
            .y2 = coords.y1 + (box - heights[i]) / 2 + heights[i] - 1,
        };
        lv_draw_rect(layer, &bar, &area);
    }
}

static void live_wave_anim_cb(void *var, int32_t value)
{
    lv_obj_t *wrap = var;
    lv_obj_set_user_data(wrap, (void *)(uintptr_t)(uint32_t)value);
    lv_obj_invalidate(wrap);
}

static lv_obj_t *make_live_wave(lv_obj_t *parent, uint32_t color, bool animate)
{
    lv_obj_t *wrap = plain_box(parent, 18, 18);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
    /* Carries the bar colour for the draw callback; the box background itself stays transparent. */
    lv_obj_set_style_bg_color(wrap, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(wrap, LV_OPA_TRANSP, 0);
    lv_obj_set_user_data(wrap, (void *)(animate ? (uintptr_t)0 : WAVE_RESTING));
    lv_obj_add_event_cb(wrap, live_wave_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    if (animate) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, wrap);
        lv_anim_set_values(&a, 0, 960);
        lv_anim_set_duration(&a, 960);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_exec_cb(&a, live_wave_anim_cb);
        lv_anim_start(&a);
    }
    return wrap;
}

bool nearic_session_wave_animating(const lv_obj_t *wave)
{
    return wave != NULL && lv_anim_get((void *)wave, live_wave_anim_cb) != NULL;
}

/* Pause or resume every animation below root (decorative pulses, waves and activity dots). The root
 * itself is skipped so its own scroll animation keeps running. */
void nearic_session_pause_decor(lv_obj_t *root, bool paused)
{
    if (root == NULL) return;
    const uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t *child = lv_obj_get_child(root, (int32_t)i);
        lv_anim_t *a = lv_anim_get(child, NULL);
        if (a != NULL) {
            if (paused) lv_anim_pause(a);
            else if (lv_anim_is_paused(a)) lv_anim_resume(a);
        }
        nearic_session_pause_decor(child, paused);
    }
}

void nearic_session_chat_stop_wave(nearic_session_chat_t *chat)
{
    if (chat == NULL || chat->wave == NULL) return;
    const uint32_t count = lv_obj_get_child_count(chat->wave);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t *wave = lv_obj_get_child(chat->wave, (int32_t)i);
        if (lv_anim_delete(wave, live_wave_anim_cb)) {
            lv_obj_set_user_data(wave, (void *)WAVE_RESTING);
            lv_obj_invalidate(wave);
        }
    }
}

static void set_title(lv_obj_t *label, nearic_session_title_t title)
{
    if (title.application && *title.application)
        lv_label_set_text_fmt(label, "%s · %s", title.application, title.title);
    else lv_label_set_text(label, title.title);
    lv_obj_set_height(label, lv_font_get_line_height(&box_font_heading));
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
}

lv_obj_t *nearic_session_list_create(lv_obj_t *parent)
{
    lv_obj_t *list = plain_box(parent, SCREEN_W, SCREEN_H - 36 - BOX_SIZE_TOUCH);
    lv_obj_set_pos(list, 0, 36);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_top(list, 4, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(list, 0, 0);
    return list;
}

void nearic_session_row(lv_obj_t *parent, nearic_session_entry_t entry, lv_event_cb_t open, void *data)
{
    if (lv_obj_get_child_count(parent)) {
        lv_obj_t *divider = plain_box(parent, SCREEN_W - 24, 1);
        lv_obj_set_style_margin_left(divider, 12, 0);
        lv_obj_set_style_bg_color(divider, lv_color_hex(BOX_COLORS_LINE), 0);
        lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
        lv_obj_remove_flag(divider, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t *row = lv_button_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, SCREEN_W, 50);
    lv_obj_set_style_bg_color(row, lv_color_hex(BOX_COLORS_SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_pad_left(row, 12, 0);
    lv_obj_set_style_pad_right(row, 8, 0);
    lv_obj_set_style_pad_ver(row, 5, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(row, 7, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(row, open, LV_EVENT_CLICKED, data);

    lv_obj_t *lines = box_stack(row);
    lv_obj_set_flex_grow(lines, 1);
    lv_obj_set_style_pad_gap(lines, 3, 0);

    lv_obj_t *title_row = plain_box(lines, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(title_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(title_row, 6, 0);
    lv_obj_remove_flag(title_row, LV_OBJ_FLAG_CLICKABLE);
    if (entry.active) {
        make_live_wave(title_row, entry.online ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED, entry.online);
    }
    lv_obj_t *title_lbl = box_text(title_row, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(title_lbl, 1);
    set_title(title_lbl, entry.name);

    lv_obj_t *sub = box_text(lines, entry.status, &box_font_label, BOX_COLORS_MUTED);
    if (entry.connected)
        lv_label_set_text_fmt(sub, "%s · %s", entry.connected, entry.status);
    lv_obj_set_width(sub, lv_pct(100));
    lv_obj_set_height(sub, lv_font_get_line_height(&box_font_label));
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);

    if (entry.unread > 0) {
        lv_obj_t *cnt = plain_box(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(cnt, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(cnt, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_gap(cnt, 4, 0);
        lv_obj_remove_flag(cnt, LV_OBJ_FLAG_CLICKABLE);
        box_icon(cnt, "message", BOX_SMALL, BOX_COLORS_ACCENT);
        char nbuf[8];
        if (entry.unread > 99) snprintf(nbuf, sizeof(nbuf), "99+");
        else snprintf(nbuf, sizeof(nbuf), "%u", entry.unread);
        box_text(cnt, nbuf, &box_font_body, BOX_COLORS_ACCENT);
    }

    box_icon(row, "next", BOX_SMALL, BOX_COLORS_TEXT);
}

void nearic_session_chat_create(nearic_session_chat_t *chat, lv_obj_t *parent,
                                lv_event_cb_t back, lv_event_cb_t audio)
{
    chat->overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(chat->overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(chat->overlay, LV_OPA_COVER, 0);

    lv_obj_t *chat_bar = plain_box(chat->overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(chat_bar, 0, 0);
    lv_obj_set_style_pad_hor(chat_bar, 4, 0);
    lv_obj_set_flex_flow(chat_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chat_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(chat_bar, 3, 0);
    make_icon_hit(chat_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, back);
    chat->title = box_text(chat_bar, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(chat->title, 1);
    lv_obj_set_style_text_align(chat->title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(chat->title, LV_LABEL_LONG_MODE_DOTS);
    chat->wave = make_icon_hit(chat_bar, "wave", BOX_REGULAR, BOX_COLORS_ACCENT, audio);

    chat->list = plain_box(chat->overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(chat->list, 0, BOX_SIZE_TOUCH);
    // Ordinary message bubbles are passive. Their viewport must receive the initial press.
    lv_obj_add_flag(chat->list, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(chat->list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(chat->list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_hor(chat->list, 12, 0);
    lv_obj_set_style_pad_top(chat->list, 4, 0);
    lv_obj_set_style_pad_bottom(chat->list, 6, 0);
    lv_obj_set_flex_flow(chat->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(chat->list, 7, 0);
    set_visible(chat->overlay, false);
}

void nearic_session_chat_header(nearic_session_chat_t *chat, nearic_session_title_t title,
                                bool active, bool online)
{
    set_title(chat->title, title);
    /* Stop the old wave explicitly before its objects go away, then start the new one. */
    nearic_session_chat_stop_wave(chat);
    lv_obj_clean(chat->wave);
    lv_obj_t *wave = make_live_wave(chat->wave, active && online ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED,
                                    active && online);
    lv_obj_center(wave);
}

lv_obj_t *nearic_session_bubble(lv_obj_t *list, const char *text, bool outgoing, bool clickable,
                                const char *action_label, const char *action_icon, uint32_t action_color)
{
    lv_obj_t *row = plain_box(list, SCREEN_W - 24, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return box_chat_bubble(row, text, outgoing ? BOX_BUBBLE_OUTGOING : BOX_BUBBLE_INCOMING,
                                  clickable, action_label, action_icon, action_color,
                                  &box_font_body, &box_font_label);
}

void nearic_session_activity(lv_obj_t *list, const char *caption)
{
    lv_obj_t *cw = plain_box(list, SCREEN_W - 24, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(cw, 2, 0);
    lv_obj_set_style_pad_hor(cw, 10, 0);
    lv_obj_set_flex_flow(cw, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cw, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(cw, 8, 0);
    lv_obj_remove_flag(cw, LV_OBJ_FLAG_CLICKABLE);
    box_activity_dots(cw, true, BOX_COLORS_ACCENT);
    lv_obj_t *label = box_text(cw, caption, &box_font_label, BOX_COLORS_MUTED);
    lv_obj_set_flex_grow(label, 1);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
}

void nearic_session_audio_create(nearic_session_audio_t *audio, lv_obj_t *parent,
                                 lv_event_cb_t back, lv_event_cb_t activate)
{
    audio->overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(audio->overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(audio->overlay, LV_OPA_COVER, 0);

    lv_obj_t *audio_bar = plain_box(audio->overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(audio_bar, 0, 0);
    lv_obj_set_style_pad_left(audio_bar, 3, 0);
    lv_obj_set_style_pad_right(audio_bar, 12, 0);
    lv_obj_set_flex_flow(audio_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(audio_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(audio_bar, 5, 0);
    make_icon_hit(audio_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, back);
    audio->title = box_text(audio_bar, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(audio->title, 1);
    lv_label_set_long_mode(audio->title, LV_LABEL_LONG_MODE_DOTS);

    audio->body = plain_box(audio->overlay, SCREEN_W - 24, 188);
    lv_obj_set_pos(audio->body, 12, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(audio->body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(audio->body, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(audio->body, 8, 0);

    audio->activate = box_button(audio->overlay, "Сделать активной", &box_font_control, BOX_PRIMARY);
    lv_obj_set_size(audio->activate, SCREEN_W - 24, BOX_SIZE_TOUCH);
    lv_obj_set_pos(audio->activate, 12, SCREEN_H - 8 - BOX_SIZE_TOUCH);
    lv_obj_add_event_cb(audio->activate, activate, LV_EVENT_CLICKED, NULL);
    set_visible(audio->activate, false);
    set_visible(audio->overlay, false);
}

void nearic_session_audio_show(nearic_session_audio_t *audio, nearic_session_title_t title,
                               bool active, bool available, const char *notice)
{
    set_title(audio->title, title);
    lv_obj_clean(audio->body);
    box_icon(audio->body, "wave", BOX_REGULAR, available ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED);
    if (active) box_text(audio->body, "Активная сессия", &box_font_heading, BOX_COLORS_TEXT);
    const char *description = !available ? "Недоступна для голоса"
        : active ? "Агент озвучивает новые сообщения из этой сессии."
                 : "Агент будет озвучивать новые сообщения из этой сессии.";
    lv_obj_t *desc = box_text(audio->body, notice ? notice : description, &box_font_body,
                              notice ? BOX_COLORS_WARNING : BOX_COLORS_MUTED);
    lv_obj_set_width(desc, SCREEN_W - 24);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_MODE_WRAP);
    set_visible(audio->activate, !active && available);
    lv_obj_set_height(audio->body, active || !available ? 188 : 138);
}
