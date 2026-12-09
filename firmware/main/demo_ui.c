#include "demo_ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "audio_player.h"
#include "audio_volume.h"
#include "box_ui/box_tokens.h"
#include "box_ui/box_ui.h"
#include "box_ui/volume.h"
#include "demo_runtime.h"
#include "esp_timer.h"
#include "hero_poses.h"

LV_FONT_DECLARE(box_font_badge)
LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_control)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_label)
LV_FONT_DECLARE(box_font_title)

enum {
    SCREEN_W = 320,
    SCREEN_H = 240,
    HERO_BASE_Y = 26,
};

typedef enum {
    OVERLAY_NONE = 0,
    OVERLAY_CHAT,
    OVERLAY_REQUEST,
    OVERLAY_SETTINGS,
} active_overlay_t;

static struct {
    lv_obj_t *root;
    lv_obj_t *pager;
    lv_obj_t *tile_home;
    lv_obj_t *tile_sessions;
    lv_obj_t *tile_questions;
    lv_obj_t *page_dots_wrap;
    lv_obj_t *page_dots;

    // Home page
    lv_obj_t *clock_label;
    lv_obj_t *status_wrap;
    lv_obj_t *hero_img;
    lv_obj_t *orb_wrap;
    lv_obj_t *slot_wrap;
    box_voice_bar_t home_voice_bar;
    bool home_voice_created;

    // Sessions & Questions pages
    lv_obj_t *sessions_list;
    lv_obj_t *questions_list;
    lv_obj_t *questions_badge_wrap;

    // Chat overlay
    lv_obj_t *chat_overlay;
    lv_obj_t *chat_corner_wrap;
    lv_obj_t *chat_list;
    lv_obj_t *chat_footer;
    box_voice_bar_t chat_voice_bar;
    bool chat_voice_created;

    // Request / Receipt overlay
    lv_obj_t *request_overlay;
    lv_obj_t *request_body;
    lv_obj_t *request_receipt;
    lv_obj_t *request_title;
    lv_obj_t *request_detail;
    lv_obj_t *request_actions_wrap;
    lv_obj_t *receipt_label;

    // Settings overlay
    lv_obj_t *settings_overlay;
    box_volume_t settings_volume;
    lv_obj_t *settings_meta;

    // Runtime state
    nearic_demo_wifi_cb_t on_wifi_change;
    char firmware_version[32];
    nearic_registration_phase_t reg_phase;
    bool service_reachable;
    bool last_rendered_online;
    int active_page;
    active_overlay_t overlay;

    // Demo state tracking
    nearic_demo_state_t state;
    uint32_t rendered_revision;
    nearic_demo_mode_t effective_mode;
    bool local_cycle_active;
    nearic_demo_mode_t local_cycle_mode;
    uint8_t clock_tap_count;
    int64_t clock_tap_window_us;
    char answered_question_id[65];
    bool last_audio_playing;
    int last_minute;
} ui;

static void rebuild_home_dynamic(void);
static void rebuild_page_dots(void);
static void rebuild_sessions(void);
static void rebuild_questions(void);
static void rebuild_chat(void);
static void rebuild_request(bool show_receipt, const char *receipt_text);
static void show_overlay(active_overlay_t next);
static void go_to_tile(int col, bool animate);

static void set_visible(lv_obj_t *obj, bool visible)
{
    if (obj == NULL) return;
    if (visible) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *plain_box(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *make_overlay_shell(lv_obj_t *parent, const char *title, lv_event_cb_t on_back)
{
    lv_obj_t *panel = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(panel, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);

    lv_obj_t *back = box_icon_button(panel, "back", BOX_QUIET);
    lv_obj_set_pos(back, 6, 4);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);

    lv_obj_t *heading = box_text(panel, title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_pos(heading, 54, 15);

    set_visible(panel, false);
    return panel;
}

static const nearic_demo_question_t *active_question(nearic_demo_question_t *fallback)
{
    if (ui.state.active && ui.state.has_question) {
        return &ui.state.question;
    }
    memset(fallback, 0, sizeof(*fallback));
    strcpy(fallback->id, "q-local");
    strcpy(fallback->title, "Перенести созвон на пятницу 15:00?");
    strcpy(fallback->detail, "В четверг слот занят съёмкой ролика");
    strcpy(fallback->yes, "Перенести");
    strcpy(fallback->no, "Оставить");
    strcpy(fallback->positive, "Встреча перенесена на пятницу");
    strcpy(fallback->negative, "Оставили встречу в четверг");
    return fallback;
}

static nearic_demo_mode_t compute_effective_mode(void)
{
    if (ui.state.active) {
        return ui.state.mode;
    }
    if (ui.local_cycle_active) {
        return ui.local_cycle_mode;
    }
    if (!ui.service_reachable) {
        return NEARIC_DEMO_MODE_OFFLINE;
    }
    return NEARIC_DEMO_MODE_IDLE;
}

static uint8_t compute_unread_count(nearic_demo_mode_t mode)
{
    if (ui.state.active) {
        return ui.state.unread_count;
    }
    if (mode == NEARIC_DEMO_MODE_BUSY) {
        return 3;
    }
    return 0;
}

static uint8_t compute_question_count(nearic_demo_mode_t mode)
{
    if (ui.state.active) {
        if (ui.state.has_question && ui.answered_question_id[0] != '\0' &&
            strcmp(ui.answered_question_id, ui.state.question.id) == 0) {
            return ui.state.question_count > 1 ? (uint8_t)(ui.state.question_count - 1) : 0;
        }
        return ui.state.question_count;
    }
    if (mode == NEARIC_DEMO_MODE_BUSY) return 2;
    if (mode == NEARIC_DEMO_MODE_ASK) return 1;
    return 0;
}

static void hero_y_anim_cb(void *var, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)var, value);
}

static void update_hero_pose_and_motion(nearic_demo_mode_t mode, bool audio_playing)
{
    nearic_hero_pose_t pose = NEARIC_HERO_SLEEP;
    int32_t amp = 3;
    uint32_t period = 2400;

    if (audio_playing) {
        pose = NEARIC_HERO_SPEAK;
        amp = 4;
        period = 900;
    } else {
        switch (mode) {
        case NEARIC_DEMO_MODE_LISTEN:
            pose = NEARIC_HERO_LISTEN;
            amp = 3;
            period = 1400;
            break;
        case NEARIC_DEMO_MODE_WORK:
            pose = NEARIC_HERO_WORK;
            amp = 2;
            period = 1100;
            break;
        case NEARIC_DEMO_MODE_SPEAK:
            pose = NEARIC_HERO_SPEAK;
            amp = 4;
            period = 900;
            break;
        case NEARIC_DEMO_MODE_ASK:
        case NEARIC_DEMO_MODE_BUSY:
            pose = NEARIC_HERO_ASK;
            amp = 5;
            period = 1200;
            break;
        case NEARIC_DEMO_MODE_ALERT:
            pose = NEARIC_HERO_ALERT;
            amp = 5;
            period = 650;
            break;
        case NEARIC_DEMO_MODE_OFFLINE:
            pose = NEARIC_HERO_OFFLINE;
            amp = 0;
            period = 0;
            break;
        case NEARIC_DEMO_MODE_IDLE:
        default:
            pose = NEARIC_HERO_SLEEP;
            amp = 3;
            period = 2600;
            break;
        }
    }

    lv_image_set_src(ui.hero_img, nearic_hero_pose_image(pose));
    lv_anim_delete(ui.hero_img, hero_y_anim_cb);
    if (amp > 0 && period > 0) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, ui.hero_img);
        lv_anim_set_exec_cb(&a, hero_y_anim_cb);
        lv_anim_set_values(&a, HERO_BASE_Y - amp, HERO_BASE_Y + amp);
        lv_anim_set_duration(&a, period / 2);
        lv_anim_set_reverse_duration(&a, period / 2);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    } else {
        lv_obj_set_y(ui.hero_img, HERO_BASE_Y);
    }
}

static void refresh_connection_badge(void)
{
    const bool online = ui.service_reachable && ui.effective_mode != NEARIC_DEMO_MODE_OFFLINE;
    lv_obj_clean(ui.status_wrap);
    lv_obj_t *st = box_status(ui.status_wrap, online ? "В сети" : "Вне сети",
                              &box_font_label, online ? BOX_COLORS_SUCCESS : BOX_COLORS_MUTED);
    lv_obj_align(st, LV_ALIGN_RIGHT_MID, 0, 0);
    ui.last_rendered_online = online;
}

static void on_close_overlay(lv_event_t *event)
{
    (void)event;
    show_overlay(OVERLAY_NONE);
}

static void on_open_chat(lv_event_t *event)
{
    (void)event;
    rebuild_chat();
    show_overlay(OVERLAY_CHAT);
}

static void on_open_request(lv_event_t *event)
{
    (void)event;
    rebuild_request(false, NULL);
    show_overlay(OVERLAY_REQUEST);
}

static void on_open_settings(lv_event_t *event)
{
    (void)event;
    const bool has_vol = nearic_audio_volume_available();
    box_volume_set(&ui.settings_volume, nearic_audio_volume_level(), 5, !has_vol);
    lv_label_set_text_fmt(ui.settings_meta, "%s · %s",
                          ui.reg_phase == NEARIC_REGISTRATION_BOUND ? "Привязан" : "Готов",
                          ui.firmware_version);
    show_overlay(OVERLAY_SETTINGS);
}

static void on_stop_voice(lv_event_t *event)
{
    (void)event;
    nearic_audio_player_stop();
    if (ui.local_cycle_active && ui.local_cycle_mode == NEARIC_DEMO_MODE_SPEAK) {
        ui.local_cycle_mode = NEARIC_DEMO_MODE_IDLE;
    }
    rebuild_home_dynamic();
    if (ui.overlay == OVERLAY_CHAT) {
        rebuild_chat();
    }
}

static void on_clock_clicked(lv_event_t *event)
{
    (void)event;
    const int64_t now = esp_timer_get_time();
    if (now - ui.clock_tap_window_us > 1500000) {
        ui.clock_tap_count = 0;
        ui.clock_tap_window_us = now;
    }
    ++ui.clock_tap_count;
    if (ui.clock_tap_count >= 3) {
        ui.clock_tap_count = 0;
        ui.local_cycle_active = true;
        ui.local_cycle_mode = (nearic_demo_mode_t)((ui.local_cycle_mode + 1) % 8);
        ui.effective_mode = compute_effective_mode();
        refresh_connection_badge();
        update_hero_pose_and_motion(ui.effective_mode, nearic_audio_player_is_playing());
        rebuild_home_dynamic();
        rebuild_page_dots();
    }
}

static void on_volume_adjust(int delta, void *user)
{
    (void)user;
    uint8_t next = nearic_audio_volume_adjust(delta);
    box_volume_set(&ui.settings_volume, next, 5, !nearic_audio_volume_available());
}

static void on_wifi_clicked(lv_event_t *event)
{
    (void)event;
    show_overlay(OVERLAY_NONE);
    if (ui.on_wifi_change != NULL) {
        ui.on_wifi_change();
    }
}

static void on_decision_clicked(lv_event_t *event)
{
    const bool is_yes = lv_event_get_user_data(event) != NULL;
    nearic_demo_question_t fallback;
    const nearic_demo_question_t *q = active_question(&fallback);
    const char *label = is_yes ? q->yes : q->no;
    const char *receipt = is_yes ? q->positive : q->negative;

    strncpy(ui.answered_question_id, q->id, sizeof(ui.answered_question_id) - 1);
    ui.answered_question_id[sizeof(ui.answered_question_id) - 1] = '\0';
    nearic_demo_runtime_submit_answer(q->id, is_yes, label);
    nearic_audio_player_play_chime(NEARIC_CHIME_CONFIRM);
    rebuild_request(true, receipt);
    rebuild_home_dynamic();
    rebuild_page_dots();
    rebuild_questions();
}

static void on_pager_changed(lv_event_t *event)
{
    (void)event;
    lv_obj_t *active = lv_tileview_get_tile_active(ui.pager);
    int next_page = 0;
    if (active == ui.tile_sessions) next_page = 1;
    else if (active == ui.tile_questions) next_page = 2;
    if (next_page != ui.active_page) {
        ui.active_page = next_page;
        rebuild_page_dots();
    }
}

static void go_to_tile(int col, bool animate)
{
    if (col < 0) col = 0;
    if (col > 2) col = 2;
    lv_tileview_set_tile_by_index(ui.pager, (uint32_t)col, 0, animate ? LV_ANIM_ON : LV_ANIM_OFF);
    ui.active_page = col;
    rebuild_page_dots();
}

static void show_overlay(active_overlay_t next)
{
    ui.overlay = next;
    set_visible(ui.chat_overlay, next == OVERLAY_CHAT);
    set_visible(ui.request_overlay, next == OVERLAY_REQUEST);
    set_visible(ui.settings_overlay, next == OVERLAY_SETTINGS);
}

static void rebuild_page_dots(void)
{
    lv_obj_clean(ui.page_dots_wrap);
    const int accent = compute_question_count(ui.effective_mode) > 0 ? 2 : -1;
    ui.page_dots = box_page_dots(ui.page_dots_wrap, 3, ui.active_page, accent);
    lv_obj_center(ui.page_dots);
}

static lv_obj_t *make_capsule(lv_obj_t *parent, uint32_t bg, uint32_t border, bool clickable)
{
    lv_obj_t *cap = clickable ? lv_button_create(parent) : lv_obj_create(parent);
    lv_obj_remove_style_all(cap);
    lv_obj_set_size(cap, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_radius(cap, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cap, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cap, 1, 0);
    lv_obj_set_style_border_color(cap, lv_color_hex(border), 0);
    lv_obj_set_style_pad_hor(cap, 14, 0);
    lv_obj_set_flex_flow(cap, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(cap, 7, 0);
    lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
    return cap;
}

static void rebuild_home_dynamic(void)
{
    const nearic_demo_mode_t mode = ui.effective_mode;
    const bool audio_playing = nearic_audio_player_is_playing();
    const uint8_t unread = compute_unread_count(mode);
    const uint8_t qcount = compute_question_count(mode);

    // Rebuild right-side orbs
    lv_obj_clean(ui.orb_wrap);
    if (unread > 0) {
        lv_obj_t *orb = box_orb_ex(ui.orb_wrap, "message", BOX_REGULAR, unread, true, &box_font_badge);
        lv_obj_add_event_cb(orb, on_open_chat, LV_EVENT_CLICKED, NULL);
    }
    if (qcount > 0 || mode == NEARIC_DEMO_MODE_ASK || mode == NEARIC_DEMO_MODE_ALERT) {
        int32_t shown_q = qcount > 0 ? qcount : 1;
        lv_obj_t *orb = box_orb_ex(ui.orb_wrap, "question", BOX_LARGE, shown_q, true, &box_font_badge);
        lv_obj_add_event_cb(orb, on_open_request, LV_EVENT_CLICKED, NULL);
    }

    // Rebuild bottom status slot
    lv_obj_clean(ui.slot_wrap);
    ui.home_voice_created = false;

    if (audio_playing || mode == NEARIC_DEMO_MODE_SPEAK) {
        ui.home_voice_bar = box_voice_bar(ui.slot_wrap);
        ui.home_voice_created = true;
        lv_obj_set_width(ui.home_voice_bar.row, 280);
        lv_obj_center(ui.home_voice_bar.row);
        lv_obj_add_event_cb(ui.home_voice_bar.open, on_open_chat, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(ui.home_voice_bar.stop, on_stop_voice, LV_EVENT_CLICKED, NULL);
        if (!audio_playing) {
            box_voice_bar_set_playing(&ui.home_voice_bar, true);
        }
    } else if (mode == NEARIC_DEMO_MODE_LISTEN) {
        lv_obj_t *cap = make_capsule(ui.slot_wrap, BOX_COLORS_ACCENT_SURFACE, BOX_COLORS_ACCENT, false);
        box_activity_dots(cap, true, BOX_COLORS_ACCENT);
        box_text(cap, "Слушаю…", &box_font_control, BOX_COLORS_ACCENT);
        lv_obj_center(cap);
    } else if (mode == NEARIC_DEMO_MODE_WORK) {
        const char *caption = (ui.state.active && ui.state.work_text[0] != '\0')
            ? ui.state.work_text : "Собираю отчёт";
        lv_obj_t *act = box_activity(ui.slot_wrap, caption, &box_font_label, true);
        lv_obj_center(act);
    } else if (mode == NEARIC_DEMO_MODE_ASK) {
        lv_obj_t *pill = box_waiting_pill(ui.slot_wrap, "Есть вопрос", NULL,
                                          &box_font_control, &box_font_label);
        lv_obj_add_event_cb(pill, on_open_request, LV_EVENT_CLICKED, NULL);
        lv_obj_center(pill);
    } else if (mode == NEARIC_DEMO_MODE_BUSY) {
        lv_obj_t *pill = box_waiting_pill(ui.slot_wrap, "Новые события",
                                          ui.state.work_text[0] ? ui.state.work_text : "В работе",
                                          &box_font_control, &box_font_label);
        lv_obj_add_event_cb(pill, on_open_chat, LV_EVENT_CLICKED, NULL);
        lv_obj_center(pill);
    } else if (mode == NEARIC_DEMO_MODE_ALERT) {
        lv_obj_t *cap = make_capsule(ui.slot_wrap, BOX_COLORS_ON_DESTRUCTIVE, BOX_COLORS_DESTRUCTIVE, true);
        box_icon(cap, "warning", BOX_SMALL, BOX_COLORS_ERROR);
        box_text(cap, "Нужно внимание", &box_font_control, BOX_COLORS_ERROR);
        lv_obj_add_event_cb(cap, on_open_request, LV_EVENT_CLICKED, NULL);
        lv_obj_center(cap);
    } else if (mode == NEARIC_DEMO_MODE_OFFLINE) {
        lv_obj_t *cap = make_capsule(ui.slot_wrap, BOX_COLORS_SURFACE, BOX_COLORS_LINE, false);
        box_icon(cap, "wifi", BOX_SMALL, BOX_COLORS_MUTED);
        box_text(cap, "Нет связи с сервисом", &box_font_label, BOX_COLORS_MUTED);
        lv_obj_center(cap);
    }
}

static void add_session_card(const char *title, const char *subtitle, uint32_t dot_color, lv_event_cb_t cb)
{
    lv_obj_t *card = box_card(ui.sessions_list);
    lv_obj_set_size(card, 296, 52);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(card, 14, 0);
    lv_obj_set_style_pad_ver(card, 8, 0);
    lv_obj_add_event_cb(card, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *col = box_stack(card);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_gap(col, 2, 0);

    lv_obj_t *top = box_row(col);
    lv_obj_set_style_pad_gap(top, 7, 0);
    lv_obj_t *dot = plain_box(top, 7, 7);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(dot_color), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    box_text(top, title, &box_font_control, BOX_COLORS_TEXT);

    lv_obj_t *sub = box_text(col, subtitle, &box_font_label, BOX_COLORS_MUTED);
    lv_obj_set_width(sub, 232);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);

    box_icon(card, "next", BOX_SMALL, BOX_COLORS_MUTED);
}

static void rebuild_sessions(void)
{
    lv_obj_clean(ui.sessions_list);
    const char *primary_sub = "Готов к работе";
    if (ui.state.active && ui.state.chat_count > 0) {
        primary_sub = ui.state.chat[ui.state.chat_count - 1].text;
    } else if (ui.state.active && ui.state.work_text[0] != '\0') {
        primary_sub = ui.state.work_text;
    } else if (ui.effective_mode == NEARIC_DEMO_MODE_WORK) {
        primary_sub = "Собираю отчёт…";
    }
    add_session_card("Claude Code · Nearic", primary_sub, BOX_COLORS_ACCENT, on_open_chat);

    const bool has_q = compute_question_count(ui.effective_mode) > 0;
    add_session_card("Календарь и встречи",
                     has_q ? "Ждёт подтверждения" : "Свободно на пятницу",
                     has_q ? BOX_COLORS_WARNING : BOX_COLORS_SUCCESS,
                     has_q ? on_open_request : on_open_chat);

    add_session_card("Сводка продаж", "Отчёт обновлён сегодня", BOX_COLORS_MUTED, on_open_chat);
}

static void rebuild_questions(void)
{
    lv_obj_clean(ui.questions_list);
    lv_obj_clean(ui.questions_badge_wrap);

    const uint8_t qcount = compute_question_count(ui.effective_mode);
    if (qcount > 0) {
        lv_obj_t *b = box_badge(ui.questions_badge_wrap, qcount, 99, BOX_BADGE_ACCENT, false, false, &box_font_badge);
        lv_obj_center(b);
    }

    nearic_demo_question_t fallback;
    const nearic_demo_question_t *q = active_question(&fallback);

    lv_obj_t *card = box_card(ui.questions_list);
    lv_obj_set_width(card, 296);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(BOX_COLORS_ACCENT), 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(card, 4, 0);
    lv_obj_add_event_cb(card, on_open_request, LV_EVENT_CLICKED, NULL);

    lv_obj_t *t = box_text(card, q->title, &box_font_control, BOX_COLORS_TEXT);
    lv_obj_set_width(t, 268);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_WRAP);
    if (q->detail[0] != '\0') {
        lv_obj_t *d = box_text(card, q->detail, &box_font_label, BOX_COLORS_MUTED);
        lv_obj_set_width(d, 268);
        lv_label_set_long_mode(d, LV_LABEL_LONG_MODE_WRAP);
    }

    lv_obj_t *card2 = box_card(ui.questions_list);
    lv_obj_set_width(card2, 296);
    lv_obj_set_height(card2, LV_SIZE_CONTENT);
    lv_obj_add_flag(card2, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(card2, 12, 0);
    lv_obj_set_flex_flow(card2, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(card2, 4, 0);
    lv_obj_add_event_cb(card2, on_open_request, LV_EVENT_CLICKED, NULL);
    lv_obj_t *t2 = box_text(card2, "Отправить сводку команде?", &box_font_control, BOX_COLORS_TEXT);
    lv_obj_set_width(t2, 268);
    lv_obj_t *d2 = box_text(card2, "Канал #product-updates · 4 графика", &box_font_label, BOX_COLORS_MUTED);
    lv_obj_set_width(d2, 268);
}

static void add_chat_row(const char *text, bool outgoing)
{
    lv_obj_t *row = plain_box(ui.chat_list, 296, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    box_chat_bubble(row, text, outgoing ? BOX_BUBBLE_OUTGOING : BOX_BUBBLE_INCOMING,
                    false, NULL, NULL, BOX_COLORS_ACCENT, &box_font_body, &box_font_label);
}

static void rebuild_chat(void)
{
    lv_obj_clean(ui.chat_list);
    lv_obj_clean(ui.chat_corner_wrap);
    lv_obj_clean(ui.chat_footer);
    ui.chat_voice_created = false;

    const uint8_t qcount = compute_question_count(ui.effective_mode);
    if (qcount > 0 || ui.effective_mode == NEARIC_DEMO_MODE_ASK) {
        lv_obj_t *orb = box_orb_ex(ui.chat_corner_wrap, "question", BOX_REGULAR,
                                   qcount > 0 ? qcount : 1, true, &box_font_badge);
        lv_obj_add_event_cb(orb, on_open_request, LV_EVENT_CLICKED, NULL);
        lv_obj_center(orb);
    }

    if (ui.state.active && ui.state.chat_count > 0) {
        for (uint8_t i = 0; i < ui.state.chat_count; ++i) {
            add_chat_row(ui.state.chat[i].text, ui.state.chat[i].from_user);
        }
    } else {
        add_chat_row("Собери отчёт по продажам и проверь слоты на пятницу.", true);
        add_chat_row("Готово! Сводка собрана, в пятницу свободен слот в 15:00.", false);
    }

    const bool audio_playing = nearic_audio_player_is_playing();
    const bool show_voice = audio_playing || ui.effective_mode == NEARIC_DEMO_MODE_SPEAK;
    const bool show_work = !show_voice && ui.effective_mode == NEARIC_DEMO_MODE_WORK;
    if (show_voice) {
        lv_obj_set_height(ui.chat_list, 140);
        set_visible(ui.chat_footer, true);
        ui.chat_voice_bar = box_voice_bar(ui.chat_footer);
        ui.chat_voice_created = true;
        lv_obj_set_width(ui.chat_voice_bar.row, 288);
        lv_obj_center(ui.chat_voice_bar.row);
        lv_obj_add_event_cb(ui.chat_voice_bar.stop, on_stop_voice, LV_EVENT_CLICKED, NULL);
        if (!audio_playing) {
            box_voice_bar_set_playing(&ui.chat_voice_bar, true);
        }
    } else if (show_work) {
        lv_obj_set_height(ui.chat_list, 148);
        set_visible(ui.chat_footer, true);
        const char *caption = ui.state.work_text[0] ? ui.state.work_text : "Собираю отчёт";
        lv_obj_t *act = box_activity(ui.chat_footer, caption, &box_font_label, true);
        lv_obj_align(act, LV_ALIGN_LEFT_MID, 14, 0);
    } else {
        lv_obj_set_height(ui.chat_list, 184);
        set_visible(ui.chat_footer, false);
    }
    lv_obj_scroll_to_y(ui.chat_list, LV_COORD_MAX, LV_ANIM_OFF);
}

static void rebuild_request(bool show_receipt, const char *receipt_text)
{
    nearic_demo_question_t fallback;
    const nearic_demo_question_t *q = active_question(&fallback);

    set_visible(ui.request_body, !show_receipt);
    set_visible(ui.request_receipt, show_receipt);
    if (show_receipt) {
        lv_label_set_text(ui.receipt_label, receipt_text != NULL ? receipt_text : "Ответ отправлен");
        return;
    }

    lv_label_set_text(ui.request_title, q->title);
    lv_label_set_text(ui.request_detail, q->detail);
    set_visible(ui.request_detail, q->detail[0] != '\0');

    lv_obj_clean(ui.request_actions_wrap);
    box_decisions_t dec = box_decisions(ui.request_actions_wrap, &box_font_control,
                                        q->no, q->yes, BOX_SECONDARY, BOX_PRIMARY);
    lv_obj_set_width(dec.row, 296);
    lv_obj_center(dec.row);
    lv_obj_add_event_cb(dec.secondary, on_decision_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(dec.primary, on_decision_clicked, LV_EVENT_CLICKED, (void *)1);
}

static void update_clock(void)
{
    time_t now = time(NULL);
    struct tm local = {0};
    if (now > 1700000000 && localtime_r(&now, &local) != NULL) {
        if (local.tm_min != ui.last_minute) {
            ui.last_minute = local.tm_min;
            lv_label_set_text_fmt(ui.clock_label, "%02d:%02d", local.tm_hour, local.tm_min);
        }
    } else if (ui.last_minute != -2) {
        ui.last_minute = -2;
        lv_label_set_text(ui.clock_label, "Nearic");
    }
}

static void apply_screen_command(nearic_demo_screen_t screen)
{
    switch (screen) {
    case NEARIC_DEMO_SCREEN_HOME:
        show_overlay(OVERLAY_NONE);
        go_to_tile(0, true);
        break;
    case NEARIC_DEMO_SCREEN_SESSIONS:
        show_overlay(OVERLAY_NONE);
        go_to_tile(1, true);
        break;
    case NEARIC_DEMO_SCREEN_QUESTIONS:
        show_overlay(OVERLAY_NONE);
        go_to_tile(2, true);
        break;
    case NEARIC_DEMO_SCREEN_CHAT:
        rebuild_chat();
        show_overlay(OVERLAY_CHAT);
        break;
    case NEARIC_DEMO_SCREEN_REQUEST:
        rebuild_request(false, NULL);
        show_overlay(OVERLAY_REQUEST);
        break;
    case NEARIC_DEMO_SCREEN_SETTINGS:
        on_open_settings(NULL);
        break;
    case NEARIC_DEMO_SCREEN_UNCHANGED:
    default:
        break;
    }
}

static void ui_tick(lv_timer_t *timer)
{
    (void)timer;
    if (ui.root == NULL || lv_obj_has_flag(ui.root, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }

    update_clock();

    // Sync demo state from network runtime
    nearic_demo_state_t latest;
    nearic_demo_runtime_get_state(&latest);
    const bool active_changed = latest.active != ui.state.active;
    const bool rev_changed = latest.active && latest.revision != ui.rendered_revision;
    if (active_changed || rev_changed) {
        ui.state = latest;
        ui.rendered_revision = latest.active ? latest.revision : 0;
        if (latest.active) {
            ui.local_cycle_active = false;
            if (latest.has_question && strcmp(ui.answered_question_id, latest.question.id) != 0) {
                ui.answered_question_id[0] = '\0';
            }
        }
        ui.effective_mode = compute_effective_mode();
        refresh_connection_badge();
        update_hero_pose_and_motion(ui.effective_mode, nearic_audio_player_is_playing());
        rebuild_home_dynamic();
        rebuild_page_dots();
        rebuild_sessions();
        rebuild_questions();
        if (ui.overlay == OVERLAY_CHAT) {
            rebuild_chat();
        } else if (ui.overlay == OVERLAY_REQUEST) {
            rebuild_request(false, NULL);
        }
        if (latest.active && latest.screen != NEARIC_DEMO_SCREEN_UNCHANGED) {
            apply_screen_command(latest.screen);
        }
    }

    // Track real-time audio playback state & amplitude bars
    const bool playing = nearic_audio_player_is_playing();
    if (playing != ui.last_audio_playing) {
        ui.last_audio_playing = playing;
        update_hero_pose_and_motion(ui.effective_mode, playing);
        rebuild_home_dynamic();
        if (ui.overlay == OVERLAY_CHAT) {
            rebuild_chat();
        }
    }
    if (playing) {
        uint8_t levels[BOX_VOICE_BARS];
        nearic_audio_player_get_levels(levels);
        if (ui.home_voice_created) {
            box_voice_bar_set_levels(&ui.home_voice_bar, levels);
        }
        if (ui.chat_voice_created && ui.overlay == OVERLAY_CHAT) {
            box_voice_bar_set_levels(&ui.chat_voice_bar, levels);
        }
    }

    // Keep Settings volume bar synced if changed remotely from cabinet
    if (ui.overlay == OVERLAY_SETTINGS && nearic_audio_volume_available()) {
        const int vol = nearic_audio_volume_level();
        if (lv_bar_get_value(ui.settings_volume.bar) != vol) {
            box_volume_set(&ui.settings_volume, vol, 5, false);
        }
    }
}

void nearic_demo_ui_create(lv_obj_t *home_panel, const char *version, nearic_demo_wifi_cb_t on_wifi_change)
{
    memset(&ui, 0, sizeof(ui));
    ui.root = home_panel;
    ui.on_wifi_change = on_wifi_change;
    ui.last_minute = -1;
    if (version != NULL) {
        strncpy(ui.firmware_version, version, sizeof(ui.firmware_version) - 1);
    }

    // Horizontal 3-page swipe pager: Home <-> Sessions <-> Questions
    ui.pager = lv_tileview_create(home_panel);
    lv_obj_set_size(ui.pager, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_opa(ui.pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ui.pager, 0, 0);
    lv_obj_set_scrollbar_mode(ui.pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(ui.pager, on_pager_changed, LV_EVENT_VALUE_CHANGED, NULL);

    ui.tile_home = lv_tileview_add_tile(ui.pager, 0, 0, LV_DIR_RIGHT);
    ui.tile_sessions = lv_tileview_add_tile(ui.pager, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    ui.tile_questions = lv_tileview_add_tile(ui.pager, 2, 0, LV_DIR_LEFT);
    lv_obj_remove_flag(ui.tile_home, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.tile_sessions, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.tile_questions, LV_OBJ_FLAG_SCROLLABLE);

    // --- Tile 0: Home ---
    lv_obj_t *clock_btn = plain_box(ui.tile_home, 74, 34);
    lv_obj_set_pos(clock_btn, 10, 2);
    lv_obj_add_flag(clock_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(clock_btn, on_clock_clicked, LV_EVENT_CLICKED, NULL);
    ui.clock_label = box_text(clock_btn, "Nearic", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_align(ui.clock_label, LV_ALIGN_LEFT_MID, 2, 0);

    lv_obj_t *gear_btn = box_icon_button_sized(ui.tile_home, "settings", BOX_SMALL, BOX_QUIET);
    lv_obj_set_pos(gear_btn, 6, 38);
    lv_obj_add_event_cb(gear_btn, on_open_settings, LV_EVENT_CLICKED, NULL);

    ui.status_wrap = plain_box(ui.tile_home, 110, 26);
    lv_obj_align(ui.status_wrap, LV_ALIGN_TOP_RIGHT, -12, 6);

    ui.hero_img = lv_image_create(ui.tile_home);
    lv_image_set_src(ui.hero_img, nearic_hero_pose_image(NEARIC_HERO_SLEEP));
    lv_obj_align(ui.hero_img, LV_ALIGN_TOP_MID, 0, HERO_BASE_Y);

    ui.orb_wrap = plain_box(ui.tile_home, 48, 104);
    lv_obj_set_pos(ui.orb_wrap, 264, 52);
    lv_obj_set_flex_flow(ui.orb_wrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui.orb_wrap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(ui.orb_wrap, 8, 0);

    ui.slot_wrap = plain_box(ui.tile_home, 296, 46);
    lv_obj_set_pos(ui.slot_wrap, 12, 174);

    // --- Tile 1: Sessions ---
    lv_obj_t *s_title = box_text(ui.tile_sessions, "Сессии", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_pos(s_title, 14, 12);
    ui.sessions_list = plain_box(ui.tile_sessions, 296, 174);
    lv_obj_set_pos(ui.sessions_list, 12, 42);
    lv_obj_add_flag(ui.sessions_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.sessions_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.sessions_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(ui.sessions_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.sessions_list, 8, 0);

    // --- Tile 2: Questions ---
    lv_obj_t *q_title = box_text(ui.tile_questions, "Вопросы", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_pos(q_title, 14, 12);
    ui.questions_badge_wrap = plain_box(ui.tile_questions, 36, 24);
    lv_obj_set_pos(ui.questions_badge_wrap, 96, 10);
    ui.questions_list = plain_box(ui.tile_questions, 296, 174);
    lv_obj_set_pos(ui.questions_list, 12, 42);
    lv_obj_add_flag(ui.questions_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.questions_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.questions_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(ui.questions_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.questions_list, 8, 0);

    // Persistent bottom page dots
    ui.page_dots_wrap = plain_box(home_panel, 90, 22);
    lv_obj_align(ui.page_dots_wrap, LV_ALIGN_BOTTOM_MID, 0, -1);

    // --- Overlay: Chat ---
    ui.chat_overlay = make_overlay_shell(home_panel, "Переписка", on_close_overlay);
    ui.chat_corner_wrap = plain_box(ui.chat_overlay, 48, 48);
    lv_obj_align(ui.chat_corner_wrap, LV_ALIGN_TOP_RIGHT, -6, 2);
    ui.chat_list = plain_box(ui.chat_overlay, 296, 184);
    lv_obj_set_pos(ui.chat_list, 12, 50);
    lv_obj_add_flag(ui.chat_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.chat_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.chat_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(ui.chat_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.chat_list, 8, 0);
    ui.chat_footer = plain_box(ui.chat_overlay, 320, 46);
    lv_obj_set_pos(ui.chat_footer, 0, 192);
    set_visible(ui.chat_footer, false);

    // --- Overlay: Request & Receipt ---
    ui.request_overlay = make_overlay_shell(home_panel, "Вопрос", on_close_overlay);
    ui.request_body = plain_box(ui.request_overlay, SCREEN_W, 190);
    lv_obj_set_pos(ui.request_body, 0, 48);

    lv_obj_t *qcard = box_card(ui.request_body);
    lv_obj_set_pos(qcard, 12, 4);
    lv_obj_set_size(qcard, 296, 118);
    lv_obj_set_style_pad_all(qcard, 14, 0);
    lv_obj_set_flex_flow(qcard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(qcard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_gap(qcard, 6, 0);
    ui.request_title = box_text(qcard, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(ui.request_title, 268);
    lv_label_set_long_mode(ui.request_title, LV_LABEL_LONG_MODE_WRAP);
    ui.request_detail = box_text(qcard, "", &box_font_body, BOX_COLORS_MUTED);
    lv_obj_set_width(ui.request_detail, 268);
    lv_label_set_long_mode(ui.request_detail, LV_LABEL_LONG_MODE_WRAP);

    ui.request_actions_wrap = plain_box(ui.request_body, 296, 52);
    lv_obj_set_pos(ui.request_actions_wrap, 12, 132);

    ui.request_receipt = plain_box(ui.request_overlay, SCREEN_W, 190);
    lv_obj_set_pos(ui.request_receipt, 0, 48);
    lv_obj_set_flex_flow(ui.request_receipt, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui.request_receipt, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(ui.request_receipt, 12, 0);
    box_icon(ui.request_receipt, "check", BOX_LARGE, BOX_COLORS_ACCENT);
    ui.receipt_label = box_text(ui.request_receipt, "Готово", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(ui.receipt_label, 280);
    lv_obj_set_style_text_align(ui.receipt_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ui.receipt_label, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *done_btn = box_button(ui.request_receipt, "Готово", &box_font_control, BOX_TINTED);
    lv_obj_set_width(done_btn, 148);
    lv_obj_add_event_cb(done_btn, on_close_overlay, LV_EVENT_CLICKED, NULL);
    set_visible(ui.request_receipt, false);

    // --- Overlay: Settings ---
    ui.settings_overlay = make_overlay_shell(home_panel, "Настройки", on_close_overlay);
    box_volume_create(&ui.settings_volume, ui.settings_overlay, &box_font_control, on_volume_adjust, NULL);
    lv_obj_set_pos(ui.settings_volume.card, 12, 54);
    lv_obj_set_width(ui.settings_volume.card, 296);

    if (on_wifi_change != NULL) {
        lv_obj_t *wifi_btn = box_button(ui.settings_overlay, "Сменить сеть Wi-Fi", &box_font_control, BOX_SECONDARY);
        lv_obj_set_pos(wifi_btn, 12, 162);
        lv_obj_set_width(wifi_btn, 296);
        lv_obj_add_event_cb(wifi_btn, on_wifi_clicked, LV_EVENT_CLICKED, NULL);
    }
    ui.settings_meta = box_text(ui.settings_overlay, "", &box_font_label, BOX_COLORS_MUTED);
    lv_obj_align(ui.settings_meta, LV_ALIGN_BOTTOM_MID, 0, -6);

    ui.effective_mode = NEARIC_DEMO_MODE_IDLE;
    refresh_connection_badge();
    update_hero_pose_and_motion(ui.effective_mode, false);
    rebuild_home_dynamic();
    rebuild_page_dots();
    rebuild_sessions();
    rebuild_questions();
    rebuild_request(false, NULL);

    lv_timer_create(ui_tick, 80, NULL);
}

void nearic_demo_ui_set_connection(nearic_registration_phase_t phase, bool service_reachable)
{
    ui.reg_phase = phase;
    ui.service_reachable = service_reachable;
    const nearic_demo_mode_t next = compute_effective_mode();
    const bool mode_changed = next != ui.effective_mode;
    const bool online = service_reachable && next != NEARIC_DEMO_MODE_OFFLINE;
    if (mode_changed || online != ui.last_rendered_online) {
        ui.effective_mode = next;
        refresh_connection_badge();
        if (mode_changed) {
            update_hero_pose_and_motion(ui.effective_mode, nearic_audio_player_is_playing());
            rebuild_home_dynamic();
            rebuild_page_dots();
            rebuild_sessions();
        }
    }
}

void nearic_demo_ui_hide_overlays(void)
{
    show_overlay(OVERLAY_NONE);
}
