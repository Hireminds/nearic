#include "demo_ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "audio_player.h"
#include "audio_volume.h"
#include "box_ui/box_tokens.h"
#include "box_ui/box_ui.h"
#include "demo_runtime.h"
#include "conversation_ui.h"
#include "esp_timer.h"
#include "hero_player.h"
#include "network.h"
#include "voice_stream_client.h"

LV_FONT_DECLARE(box_font_badge)
LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_control)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_label)
LV_FONT_DECLARE(box_font_title)

enum {
    SCREEN_W = 320,
    SCREEN_H = 240,
    WATCH_ORANGE = 0xff9230,
    WATCH_CYAN = 0x3cd3fe,
    SESSION_COUNT = 3,
    SETTINGS_ANIM_MS = 330,
    SETTINGS_ANIM_MIN_MS = 110,
    SETTINGS_TOP_EDGE_PX = 40,
    SETTINGS_HOME_OPEN_ZONE_Y = 185,
    SETTINGS_DRAG_LOCK_PX = 7,
    SETTINGS_HOR_CANCEL_PX = 12,
    SETTINGS_TAP_SLOP_PX = 16,
    SETTINGS_COMMIT_PX = 40,
    SETTINGS_INDEV_SCROLL_LIMIT = 16,
};

typedef enum {
    OVERLAY_NONE = 0,
    OVERLAY_CHAT,
    OVERLAY_AUDIO,
    OVERLAY_INBOX,
    OVERLAY_REQUEST,
    OVERLAY_RECEIPT,
} active_overlay_t;

typedef enum {
    SETTINGS_TILE_NONE = 0,
    SETTINGS_TILE_VOLUME,
    SETTINGS_TILE_WIFI,
} settings_tile_t;

typedef enum {
    SHEET_DRAG_NONE = 0,
    SHEET_DRAG_ARMED_OPEN,
    SHEET_DRAG_ARMED_CLOSE,
    SHEET_DRAG_ACTIVE,
    SHEET_DRAG_IGNORED,
} sheet_drag_state_t;

typedef struct {
    const char *agent;
    const char *name;
    const char *title;
} demo_session_meta_t;

static const demo_session_meta_t SESSION_META[SESSION_COUNT] = {
    { "Codex", "Прошивка", "Codex · Прошивка" },
    { "Claude", "Кабинет", "Claude · Кабинет" },
    { "Codex", "Документы", "Codex · Документы" },
};

static const nearic_demo_question_t default_q_fw = {
    .id = "q-fw",
    .title = "Запустить тесты?",
    .detail = "Проверю последние изменения. Разрешение действует только на этот запуск.",
    .yes = "Запустить",
    .no = "Отказать",
    .positive = "Тесты запущены",
    .negative = "Запуск отменён",
};

static const nearic_demo_question_t default_q_web = {
    .id = "q-web",
    .title = "Какой отчёт подготовить?",
    .detail = "Есть результаты проверки кабинета. Можно собрать краткую сводку или полный отчёт с журналом ошибок.",
    .yes = "Краткий",
    .no = "Полный",
    .positive = "Готовлю сводку",
    .negative = "Готовлю отчёт",
};

static const nearic_demo_question_t default_q_docs = {
    .id = "q-docs",
    .title = "Обновить инструкцию?",
    .detail = "Добавлю в инструкцию новый способ входа в кабинет.",
    .yes = "Обновить",
    .no = "Пропустить",
    .positive = "Инструкция обновлена",
    .negative = "Инструкция без изменений",
};

static nearic_demo_state_t scratch_state;

static struct {
    lv_obj_t *root;

    // Fixed main layer (Home/Sessions/Questions pager + overlays) + top-down Settings overlay sheet
    lv_obj_t *main_layer;
    lv_obj_t *settings_sheet;
    lv_obj_t *pager;
    lv_obj_t *tile_home;
    lv_obj_t *tile_sessions;
    lv_obj_t *tile_questions;
    lv_obj_t *page_dots_wrap;

    // Home page
    lv_obj_t *home_session_label;
    lv_obj_t *home_clock_label;
    lv_obj_t *home_status_wrap;
    lv_obj_t *hero_img;
    lv_obj_t *orb_wrap;
    lv_obj_t *slot_wrap;
    box_voice_bar_t home_voice_bar;
    bool home_voice_created;

    // Sessions & Questions pages
    lv_obj_t *sessions_clock_label;
    lv_obj_t *sessions_status_wrap;
    lv_obj_t *sessions_list;
    lv_obj_t *questions_clock_label;
    lv_obj_t *questions_status_wrap;
    lv_obj_t *questions_list;

    // Settings sheet (slides down over main_layer)
    settings_tile_t expanded_tile;
    sheet_drag_state_t sheet_drag;
    int32_t drag_start_x;
    int32_t drag_start_y;
    int32_t drag_base_y;
    int32_t press_max_move;
    bool drag_opened_from_closed;
    lv_indev_t *bound_indev;
    lv_timer_t *gesture_timer;
    lv_obj_t *vol_tile;
    lv_obj_t *vol_val_label;
    lv_obj_t *vol_controls;
    lv_obj_t *vol_down;
    lv_obj_t *vol_bar;
    lv_obj_t *vol_up;
    lv_obj_t *wifi_tile;
    lv_obj_t *wifi_val_label;
    lv_obj_t *wifi_actions;

    // Chat overlay
    lv_obj_t *chat_overlay;
    lv_obj_t *chat_title_label;
    lv_obj_t *chat_wave_btn;
    lv_obj_t *chat_list;
    lv_obj_t *chat_corner_wrap;
    lv_obj_t *chat_footer;
    box_voice_bar_t chat_voice_bar;
    bool chat_voice_created;

    // Audio info overlay
    lv_obj_t *audio_overlay;
    lv_obj_t *audio_title_label;
    lv_obj_t *audio_body;
    lv_obj_t *audio_activate_btn;

    // Session inbox overlay (multiple questions in one session)
    lv_obj_t *inbox_overlay;
    lv_obj_t *inbox_title_label;
    lv_obj_t *inbox_list;

    // Request / Receipt overlay
    lv_obj_t *request_overlay;
    lv_obj_t *request_title_bar_label;
    lv_obj_t *request_later_btn;
    lv_obj_t *request_body;
    lv_obj_t *request_prompt_title;
    lv_obj_t *request_prompt_detail;
    lv_obj_t *request_actions_wrap;
    lv_obj_t *request_receipt;
    lv_obj_t *receipt_heading;

    // Runtime state
    nearic_demo_wifi_cb_t on_wifi_change;
    char firmware_version[32];
    nearic_registration_phase_t reg_phase;
    bool service_reachable;
    bool last_rendered_online;
    bool settings_open;
    int active_page;
    int active_session_idx;
    int current_session_idx;
    int current_question_slot; // 0 = active/fw question, 1 = web question, 2 = docs question
    active_overlay_t overlay;
    active_overlay_t overlay_return;

    // Demo state tracking
    nearic_demo_state_t state;
    uint32_t rendered_revision;
    nearic_demo_mode_t effective_mode;
    bool local_cycle_active;
    nearic_demo_mode_t local_cycle_mode;
    bool stopped_speak_active;
    uint32_t stopped_speak_revision;
    bool pending_voice_stop_ui;
    uint8_t clock_tap_count;
    int64_t clock_tap_window_us;
    char answered_question_id[65];
    char answered_choice_label[65];
    bool last_audio_playing;
    nearic_presence_state_t last_voice_presence;
    bool last_voice_wss;
    int last_minute;
    int last_volume_shown;
} ui;

static void rebuild_home_dynamic(void);
static void rebuild_page_dots(void);
static void rebuild_sessions(void);
static void rebuild_questions(void);
static void rebuild_chat(void);
static void rebuild_audio(void);
static void rebuild_inbox(void);
static void rebuild_request(bool show_receipt, const char *receipt_text);
static void refresh_settings_values(void);
static void set_settings_expanded(settings_tile_t next);
static void show_overlay(active_overlay_t next);
static void go_to_tile(int col, bool animate);
static void open_settings_sheet(bool animate);
static void close_settings_sheet(bool animate);

static void set_visible(lv_obj_t *obj, bool visible)
{
    if (obj == NULL) return;
    if (visible) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *plain_box(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *make_icon_hit(lv_obj_t *parent, const char *icon_name, box_icon_size_t size,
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

static lv_obj_t *make_hairline(lv_obj_t *parent, int32_t w)
{
    lv_obj_t *line = plain_box(parent, w, 1);
    lv_obj_set_style_bg_color(line, lv_color_hex(BOX_COLORS_LINE), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
    return line;
}

static lv_obj_t *make_row_divider(lv_obj_t *parent)
{
    lv_obj_t *wrap = plain_box(parent, SCREEN_W, 1);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *line = make_hairline(wrap, SCREEN_W - 24);
    lv_obj_set_pos(line, 12, 0);
    return wrap;
}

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

static void live_wave_apply_phase(lv_obj_t *wrap, uint32_t phase_ms)
{
    if (wrap == NULL) return;
    const uint32_t t = phase_ms % 960U;
    int seg = 0;
    while (seg < 4 && t >= WAVE_KF_T[seg + 1]) {
        ++seg;
    }
    const uint32_t dt = (uint32_t)(WAVE_KF_T[seg + 1] - WAVE_KF_T[seg]);
    const uint32_t num = dt > 0 ? ((t - WAVE_KF_T[seg]) * 256U) / dt : 0U;
    // Smoothstep ease-in-out approximation in [0..256]: 3x^2 - 2x^3
    const uint32_t s = (num * num * (768U - 2U * num)) >> 16;

    const uint32_t count = lv_obj_get_child_count(wrap);
    for (uint32_t i = 0; i < count && i < 6; ++i) {
        lv_obj_t *bar = lv_obj_get_child(wrap, (int32_t)i);
        if (bar == NULL) continue;
        const int32_t p0 = WAVE_KF_PCT[seg][i];
        const int32_t p1 = WAVE_KF_PCT[seg + 1][i];
        const int32_t pct = p0 + (((p1 - p0) * (int32_t)s) >> 8);
        int32_t h = (18 * pct + 50) / 100;
        if (h > WAVE_BASE_H[i]) h = WAVE_BASE_H[i];
        if (h < 2) h = 2;
        lv_obj_set_height(bar, h);
    }
}

static void live_wave_anim_cb(void *var, int32_t value)
{
    live_wave_apply_phase((lv_obj_t *)var, (uint32_t)value);
}

static lv_obj_t *make_live_wave(lv_obj_t *parent, uint32_t color, bool animate)
{
    lv_obj_t *wrap = plain_box(parent, 18, 18);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(wrap, 1, 0);
    for (int i = 0; i < 6; ++i) {
        lv_obj_t *bar = plain_box(wrap, 2, WAVE_BASE_H[i]);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    }
    if (animate) {
        live_wave_apply_phase(wrap, 0);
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

static const nearic_demo_question_t *question_for_slot(int slot)
{
    if (slot == 0) {
        if (ui.state.active && ui.state.has_question) {
            return &ui.state.question;
        }
        return &default_q_fw;
    }
    if (slot == 1) {
        return &default_q_web;
    }
    return &default_q_docs;
}

static const nearic_demo_question_t *current_question(void)
{
    return question_for_slot(ui.current_question_slot);
}

/* Local fixtures are only reachable through explicit demo activation. */
static bool live_conversations(void)
{
    return !ui.state.active && !ui.local_cycle_active;
}

static nearic_demo_mode_t compute_effective_mode(void)
{
    if (ui.state.active) {
        if (ui.state.mode == NEARIC_DEMO_MODE_SPEAK) {
            if (ui.stopped_speak_active && ui.stopped_speak_revision == ui.state.revision) {
                return NEARIC_DEMO_MODE_IDLE;
            }
            if (ui.state.has_audio && !nearic_audio_player_is_playing()) {
                return NEARIC_DEMO_MODE_IDLE;
            }
        }
        return ui.state.mode;
    }
    if (ui.local_cycle_active) {
        return ui.local_cycle_mode;
    }
    if (!ui.service_reachable) {
        return NEARIC_DEMO_MODE_OFFLINE;
    }
    if (nearic_voice_core_available()) {
        nearic_demo_mode_t voice_mode = NEARIC_DEMO_MODE_IDLE;
        bool wss_ok = false;
        if (nearic_voice_stream_client_get_ui_state(NULL, &voice_mode, &wss_ok, NULL)) {
            if (wss_ok && voice_mode == NEARIC_DEMO_MODE_IDLE) {
                const nearic_conversation_summary_t *summary = nearic_conversation_ui_summary();
                if (summary->working) return NEARIC_DEMO_MODE_WORK;
                if (summary->waiting) return NEARIC_DEMO_MODE_ASK;
            }
            return wss_ok ? voice_mode : NEARIC_DEMO_MODE_OFFLINE;
        }
    }
    return NEARIC_DEMO_MODE_IDLE;
}

static bool is_online_display(void)
{
    return ui.service_reachable && ui.effective_mode != NEARIC_DEMO_MODE_OFFLINE;
}

static bool is_primary_question_answered(void)
{
    const nearic_demo_question_t *q = question_for_slot(0);
    return ui.answered_question_id[0] != '\0' && strcmp(ui.answered_question_id, q->id) == 0;
}

static uint8_t compute_unread_count(nearic_demo_mode_t mode)
{
    if (live_conversations()) {
        const unsigned count = nearic_conversation_ui_summary()->unread;
        return count > 99 ? 100 : (uint8_t)count;
    }
    if (ui.state.active) {
        return ui.state.unread_count;
    }
    if (mode == NEARIC_DEMO_MODE_BUSY) return 3;
    if (mode == NEARIC_DEMO_MODE_SPEAK) return 1;
    if (mode == NEARIC_DEMO_MODE_OFFLINE) return 2;
    return 0;
}

static uint8_t compute_question_count(nearic_demo_mode_t mode)
{
    if (live_conversations()) {
        const unsigned count = nearic_conversation_ui_summary()->questions;
        return count > 99 ? 100 : (uint8_t)count;
    }
    if (ui.state.active) {
        if (ui.state.has_question && is_primary_question_answered()) {
            return ui.state.question_count > 1 ? (uint8_t)(ui.state.question_count - 1) : 0;
        }
        return ui.state.question_count;
    }
    if (mode == NEARIC_DEMO_MODE_BUSY || mode == NEARIC_DEMO_MODE_OFFLINE) {
        return is_primary_question_answered() ? 1 : 2;
    }
    if (mode == NEARIC_DEMO_MODE_ASK || mode == NEARIC_DEMO_MODE_ALERT) {
        return is_primary_question_answered() ? 0 : 1;
    }
    return 0;
}

static void format_session_count(char *buf, size_t cap, int n)
{
    const int mod10 = n % 10;
    const bool teen = (n % 100 >= 11 && n % 100 <= 14);
    const char *word = (!teen && mod10 == 1) ? "сессия"
                     : (!teen && mod10 >= 2 && mod10 <= 4) ? "сессии"
                     : "сессий";
    snprintf(buf, cap, "%d %s", n, word);
}

static void update_hero_pose_and_motion(nearic_demo_mode_t mode, bool audio_playing)
{
    nearic_hero_player_set_state(mode, audio_playing);
}

static void fill_status_badge(lv_obj_t *wrap, bool online)
{
    if (wrap == NULL) return;
    lv_obj_clean(wrap);
    lv_obj_t *st = box_status(wrap, online ? "В сети" : "Вне сети",
                              &box_font_label, online ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED);
    lv_obj_align(st, LV_ALIGN_RIGHT_MID, 0, 1);
}

static void refresh_connection_badges(void)
{
    const bool online = is_online_display();
    fill_status_badge(ui.home_status_wrap, online);
    fill_status_badge(ui.sessions_status_wrap, online);
    fill_status_badge(ui.questions_status_wrap, online);
    ui.last_rendered_online = online;
}

static void update_page_dots_position(void)
{
    if (ui.page_dots_wrap == NULL || ui.pager == NULL) return;
    if (ui.overlay != OVERLAY_NONE) {
        set_visible(ui.page_dots_wrap, false);
        return;
    }
    const int32_t sx = lv_obj_get_scroll_x(ui.pager);
    // Match agent-home.css: --lift = clamp(0, (travel - 0.51) / 0.19, 1)
    // travel = sx / 320.0 -> 0.51 * 320 = 163, 0.70 * 320 = 224
    if (sx <= 163 && ui.active_page == 0) {
        set_visible(ui.page_dots_wrap, false);
        return;
    }
    set_visible(ui.page_dots_wrap, true);
    int32_t lift_permille = 1000;
    if (sx < 224) {
        lift_permille = sx <= 163 ? 0 : ((sx - 163) * 1000) / (224 - 163);
    }
    const int32_t offset_y = (24 * (1000 - lift_permille)) / 1000;
    lv_obj_set_pos(ui.page_dots_wrap, 0, SCREEN_H - BOX_SIZE_TOUCH + offset_y);
}

static void rebuild_page_dots(void)
{
    if (ui.page_dots_wrap == NULL) return;
    lv_obj_clean(ui.page_dots_wrap);
    const int accent = compute_question_count(ui.effective_mode) > 0 ? 2 : -1;
    lv_obj_t *dots = box_page_dots(ui.page_dots_wrap, 3, ui.active_page, accent);
    lv_obj_center(dots);
    update_page_dots_position();
}

static void show_overlay(active_overlay_t next)
{
    ui.overlay = next;
    set_visible(ui.chat_overlay, next == OVERLAY_CHAT);
    set_visible(ui.audio_overlay, next == OVERLAY_AUDIO);
    set_visible(ui.inbox_overlay, next == OVERLAY_INBOX);
    set_visible(ui.request_overlay, next == OVERLAY_REQUEST || next == OVERLAY_RECEIPT);
    update_page_dots_position();
}

static void go_to_tile(int col, bool animate)
{
    if (col < 0) col = 0;
    if (col > 2) col = 2;
    lv_tileview_set_tile_by_index(ui.pager, (uint32_t)col, 0, animate ? LV_ANIM_ON : LV_ANIM_OFF);
    ui.active_page = col;
    rebuild_page_dots();
}

static void settings_sheet_anim_cb(void *var, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)var, value);
}

static void settings_sheet_close_done_cb(lv_anim_t *anim)
{
    (void)anim;
    if (ui.settings_sheet == NULL) return;
    if (!ui.settings_open && ui.sheet_drag != SHEET_DRAG_ACTIVE) {
        lv_obj_set_y(ui.settings_sheet, -SCREEN_H);
        set_visible(ui.settings_sheet, false);
        set_settings_expanded(SETTINGS_TILE_NONE);
    }
}

static uint32_t settings_anim_duration(int32_t dist_px)
{
    if (dist_px < 0) dist_px = -dist_px;
    uint32_t ms = (uint32_t)((dist_px * SETTINGS_ANIM_MS) / SCREEN_H);
    if (ms < SETTINGS_ANIM_MIN_MS) ms = SETTINGS_ANIM_MIN_MS;
    if (ms > SETTINGS_ANIM_MS) ms = SETTINGS_ANIM_MS;
    return ms;
}

static void open_settings_sheet(bool animate)
{
    if (ui.settings_sheet == NULL) return;
    refresh_settings_values();
    ui.settings_open = true;
    const bool was_hidden = lv_obj_has_flag(ui.settings_sheet, LV_OBJ_FLAG_HIDDEN);
    set_visible(ui.settings_sheet, true);
    lv_obj_move_foreground(ui.settings_sheet);
    lv_anim_delete(ui.settings_sheet, settings_sheet_anim_cb);

    const int32_t from_y = was_hidden ? -SCREEN_H : lv_obj_get_y(ui.settings_sheet);
    if (!animate || from_y == 0) {
        lv_obj_set_y(ui.settings_sheet, 0);
        return;
    }
    lv_obj_set_y(ui.settings_sheet, from_y);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ui.settings_sheet);
    lv_anim_set_values(&a, from_y, 0);
    lv_anim_set_duration(&a, settings_anim_duration(0 - from_y));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, settings_sheet_anim_cb);
    lv_anim_start(&a);
}

static void close_settings_sheet(bool animate)
{
    if (ui.settings_sheet == NULL) return;
    ui.settings_open = false;
    lv_anim_delete(ui.settings_sheet, settings_sheet_anim_cb);

    if (!animate || lv_obj_has_flag(ui.settings_sheet, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_y(ui.settings_sheet, -SCREEN_H);
        set_visible(ui.settings_sheet, false);
        set_settings_expanded(SETTINGS_TILE_NONE);
        return;
    }
    const int32_t from_y = lv_obj_get_y(ui.settings_sheet);
    if (from_y <= -SCREEN_H) {
        lv_obj_set_y(ui.settings_sheet, -SCREEN_H);
        set_visible(ui.settings_sheet, false);
        set_settings_expanded(SETTINGS_TILE_NONE);
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ui.settings_sheet);
    lv_anim_set_values(&a, from_y, -SCREEN_H);
    lv_anim_set_duration(&a, settings_anim_duration(-SCREEN_H - from_y));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, settings_sheet_anim_cb);
    lv_anim_set_completed_cb(&a, settings_sheet_close_done_cb);
    lv_anim_start(&a);
}

static void on_go_sessions(lv_event_t *event)
{
    (void)event;
    show_overlay(OVERLAY_NONE);
    go_to_tile(1, true);
}

static void on_hero_clicked(lv_event_t *event)
{
    if (ui.press_max_move > SETTINGS_TAP_SLOP_PX) {
        return;
    }
    if (!ui.state.active && nearic_voice_core_available()) {
        // A tap that the voice link cannot take yet must not leave Home.
        if (nearic_voice_stream_client_tap_to_talk()) {
            ui.pending_voice_stop_ui = true;
        }
        return;
    }
    on_go_sessions(event);
}

static void on_go_questions(lv_event_t *event)
{
    (void)event;
    show_overlay(OVERLAY_NONE);
    go_to_tile(2, true);
}

static void on_go_home(lv_event_t *event)
{
    (void)event;
    show_overlay(OVERLAY_NONE);
    go_to_tile(0, true);
}

static void on_close_overlay(lv_event_t *event)
{
    (void)event;
    if (ui.overlay == OVERLAY_AUDIO) {
        rebuild_chat();
        show_overlay(OVERLAY_CHAT);
        return;
    }
    if (ui.overlay == OVERLAY_INBOX) {
        rebuild_chat();
        show_overlay(OVERLAY_CHAT);
        return;
    }
    if ((ui.overlay == OVERLAY_REQUEST || ui.overlay == OVERLAY_RECEIPT) &&
        ui.overlay_return != OVERLAY_NONE) {
        active_overlay_t back = ui.overlay_return;
        ui.overlay_return = OVERLAY_NONE;
        if (back == OVERLAY_CHAT) rebuild_chat();
        else if (back == OVERLAY_INBOX) rebuild_inbox();
        show_overlay(back);
        return;
    }
    ui.overlay_return = OVERLAY_NONE;
    show_overlay(OVERLAY_NONE);
}

static void open_chat_for_session(int session_idx)
{
    if (session_idx < 0 || session_idx >= SESSION_COUNT) session_idx = ui.active_session_idx;
    ui.current_session_idx = session_idx;
    ui.overlay_return = OVERLAY_NONE;
    rebuild_chat();
    show_overlay(OVERLAY_CHAT);
}

static void on_open_active_chat(lv_event_t *event)
{
    (void)event;
    if (live_conversations()) {
        if (!nearic_conversation_ui_open_active()) on_go_sessions(NULL);
        return;
    }
    open_chat_for_session(ui.active_session_idx);
}

static void on_session_row_clicked(lv_event_t *event)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(event);
    open_chat_for_session(idx);
}

static void open_question_slot(int slot, active_overlay_t return_to)
{
    if (slot < 0 || slot > 2) slot = 0;
    ui.current_question_slot = slot;
    ui.current_session_idx = slot == 1 ? 1 : (slot == 2 ? 2 : ui.active_session_idx);
    ui.overlay_return = return_to;
    rebuild_request(false, NULL);
    show_overlay(OVERLAY_REQUEST);
}

static void on_open_primary_question(lv_event_t *event)
{
    (void)event;
    open_question_slot(0, OVERLAY_NONE);
}

static void on_question_row_clicked(lv_event_t *event)
{
    const int slot = (int)(intptr_t)lv_event_get_user_data(event);
    const active_overlay_t ret = (ui.overlay == OVERLAY_INBOX) ? OVERLAY_INBOX : OVERLAY_NONE;
    open_question_slot(slot, ret);
}

static void on_home_ask_orb_clicked(lv_event_t *event)
{
    (void)event;
    const uint8_t qcount = compute_question_count(ui.effective_mode);
    if (live_conversations()) {
        on_go_questions(NULL);
    } else if (qcount <= 1) {
        open_question_slot(0, OVERLAY_NONE);
    } else {
        on_go_questions(NULL);
    }
}

static void on_chat_corner_orb_clicked(lv_event_t *event)
{
    (void)event;
    const uint8_t qcount = compute_question_count(ui.effective_mode);
    if (qcount > 1 && ui.current_session_idx == 1) {
        rebuild_inbox();
        show_overlay(OVERLAY_INBOX);
    } else {
        open_question_slot(ui.current_session_idx == 1 ? 1 : 0, OVERLAY_CHAT);
    }
}

static void on_chat_question_bubble_clicked(lv_event_t *event)
{
    (void)event;
    open_question_slot(ui.current_session_idx == 1 ? 1 : 0, OVERLAY_CHAT);
}

static void on_open_audio_info(lv_event_t *event)
{
    (void)event;
    rebuild_audio();
    show_overlay(OVERLAY_AUDIO);
}

static void on_make_session_active(lv_event_t *event)
{
    (void)event;
    ui.active_session_idx = ui.current_session_idx;
    rebuild_sessions();
    rebuild_chat();
    show_overlay(OVERLAY_CHAT);
}

static void on_stop_voice(lv_event_t *event)
{
    (void)event;
    if (!ui.state.active && nearic_voice_core_available()) {
        (void)nearic_voice_stream_client_cancel_turn();
    }
    nearic_audio_player_stop();
    if (ui.state.active) {
        ui.stopped_speak_active = true;
        ui.stopped_speak_revision = ui.state.revision;
    }
    if (ui.local_cycle_active && ui.local_cycle_mode == NEARIC_DEMO_MODE_SPEAK) {
        ui.local_cycle_mode = NEARIC_DEMO_MODE_IDLE;
    }
    // Defer container rebuild to the next ui_tick so we never destroy bar.stop inside its own click callback.
    ui.pending_voice_stop_ui = true;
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
        refresh_connection_badges();
        update_hero_pose_and_motion(ui.effective_mode, nearic_audio_player_is_playing());
        rebuild_home_dynamic();
        rebuild_page_dots();
        rebuild_sessions();
        rebuild_questions();
    }
}

static void on_decision_clicked(lv_event_t *event)
{
    const bool is_yes = lv_event_get_user_data(event) != NULL;
    const nearic_demo_question_t *q = current_question();
    const char *label = is_yes ? q->yes : q->no;
    const char *receipt = is_yes ? q->positive : q->negative;

    strncpy(ui.answered_question_id, q->id, sizeof(ui.answered_question_id) - 1);
    ui.answered_question_id[sizeof(ui.answered_question_id) - 1] = '\0';
    strncpy(ui.answered_choice_label, label, sizeof(ui.answered_choice_label) - 1);
    ui.answered_choice_label[sizeof(ui.answered_choice_label) - 1] = '\0';

    nearic_demo_runtime_submit_answer(q->id, is_yes, label);
    nearic_audio_player_play_chime(NEARIC_CHIME_CONFIRM);
    rebuild_home_dynamic();
    rebuild_page_dots();
    rebuild_sessions();
    rebuild_questions();

    if (ui.overlay_return == OVERLAY_CHAT) {
        ui.overlay_return = OVERLAY_NONE;
        rebuild_chat();
        show_overlay(OVERLAY_CHAT);
        return;
    }
    ui.overlay_return = OVERLAY_NONE;
    rebuild_request(true, receipt);
    show_overlay(OVERLAY_RECEIPT);
}

static void on_pager_changed(lv_event_t *event)
{
    (void)event;
    if (ui.root == NULL || lv_obj_has_flag(ui.root, LV_OBJ_FLAG_HIDDEN) || ui.pager == NULL) {
        return;
    }
    lv_obj_t *active = lv_tileview_get_tile_active(ui.pager);
    int next_page = 0;
    if (active == ui.tile_sessions) next_page = 1;
    else if (active == ui.tile_questions) next_page = 2;
    if (next_page != ui.active_page) {
        ui.active_page = next_page;
        rebuild_page_dots();
    } else {
        update_page_dots_position();
    }
}

static void on_pager_scroll(lv_event_t *event)
{
    (void)event;
    if (ui.root == NULL || lv_obj_has_flag(ui.root, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    update_page_dots_position();
}

static lv_indev_t *find_pointer_indev(void)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);
    while (indev != NULL) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            return indev;
        }
        indev = lv_indev_get_next(indev);
    }
    return NULL;
}

static int32_t settings_open_zone_y(void)
{
    if (nearic_conversation_ui_visible()) return BOX_SIZE_TOUCH;
    if (ui.overlay == OVERLAY_NONE && ui.active_page == 0) {
        return SETTINGS_HOME_OPEN_ZONE_Y;
    }
    return (ui.overlay != OVERLAY_NONE) ? BOX_SIZE_TOUCH : SETTINGS_TOP_EDGE_PX;
}

static void arm_settings_drag_at(const lv_point_t *pt)
{
    ui.drag_start_x = pt->x;
    ui.drag_start_y = pt->y;
    ui.press_max_move = 0;
    if (!ui.settings_open && pt->y <= settings_open_zone_y()) {
        ui.sheet_drag = SHEET_DRAG_ARMED_OPEN;
    } else if (ui.settings_open) {
        ui.sheet_drag = SHEET_DRAG_ARMED_CLOSE;
    } else {
        ui.sheet_drag = SHEET_DRAG_IGNORED;
    }
}

static void on_indev_event(lv_event_t *event)
{
    if (ui.root == NULL || ui.settings_sheet == NULL || lv_obj_has_flag(ui.root, LV_OBJ_FLAG_HIDDEN)) {
        ui.sheet_drag = SHEET_DRAG_NONE;
        return;
    }
    lv_indev_t *indev = (lv_indev_t *)lv_event_get_target(event);
    if (indev == NULL) {
        return;
    }
    lv_point_t pt = { 0, 0 };
    lv_indev_get_point(indev, &pt);

    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        if (ui.sheet_drag == SHEET_DRAG_NONE) {
            arm_settings_drag_at(&pt);
        }
        return;
    }

    if (code == LV_EVENT_RELEASED) {
        const int32_t dx = pt.x - ui.drag_start_x;
        const int32_t dy = pt.y - ui.drag_start_y;
        const int32_t adx = LV_ABS(dx);
        const int32_t ady = LV_ABS(dy);
        const int32_t move = LV_MAX(adx, ady);
        if (move > ui.press_max_move) {
            ui.press_max_move = move;
        }
        if (ui.sheet_drag == SHEET_DRAG_ARMED_OPEN &&
            dy > SETTINGS_COMMIT_PX && ady * 100 >= adx * 85) {
            ui.sheet_drag = SHEET_DRAG_NONE;
            lv_indev_reset(indev, NULL);
            if (ui.pager != NULL) {
                lv_tileview_set_tile_by_index(ui.pager, (uint32_t)ui.active_page, 0, LV_ANIM_OFF);
            }
            open_settings_sheet(true);
            return;
        }
        if (ui.sheet_drag == SHEET_DRAG_ARMED_CLOSE &&
            -dy > SETTINGS_COMMIT_PX && ady * 100 >= adx * 85) {
            ui.sheet_drag = SHEET_DRAG_NONE;
            lv_indev_reset(indev, NULL);
            close_settings_sheet(true);
            return;
        }
        if (lv_indev_get_scroll_obj(indev) == NULL && ui.press_max_move > SETTINGS_TAP_SLOP_PX) {
            ui.sheet_drag = SHEET_DRAG_NONE;
            lv_indev_reset(indev, NULL);
            return;
        }
        if (ui.sheet_drag != SHEET_DRAG_ACTIVE) {
            ui.sheet_drag = SHEET_DRAG_NONE;
        }
    }
}

static void bind_pointer_indev(lv_indev_t *indev)
{
    if (indev == NULL || ui.bound_indev == indev) {
        return;
    }
    ui.bound_indev = indev;
    lv_indev_set_scroll_limit(indev, SETTINGS_INDEV_SCROLL_LIMIT);
    lv_indev_add_event_cb(indev, on_indev_event, LV_EVENT_PRESSED, NULL);
    lv_indev_add_event_cb(indev, on_indev_event, LV_EVENT_RELEASED, NULL);
}

static void settings_gesture_tick(lv_timer_t *timer)
{
    (void)timer;
    if (ui.root == NULL || ui.settings_sheet == NULL || lv_obj_has_flag(ui.root, LV_OBJ_FLAG_HIDDEN)) {
        ui.sheet_drag = SHEET_DRAG_NONE;
        return;
    }

    lv_indev_t *indev = find_pointer_indev();
    if (indev == NULL) {
        return;
    }
    bind_pointer_indev(indev);

    const lv_indev_state_t state = lv_indev_get_state(indev);
    lv_point_t pt = { 0, 0 };
    lv_indev_get_point(indev, &pt);

    if (state == LV_INDEV_STATE_PRESSED) {
        if (ui.sheet_drag == SHEET_DRAG_NONE) {
            arm_settings_drag_at(&pt);
            return;
        }

        const int32_t dx = pt.x - ui.drag_start_x;
        const int32_t dy = pt.y - ui.drag_start_y;
        const int32_t adx = LV_ABS(dx);
        const int32_t ady = LV_ABS(dy);
        const int32_t move = LV_MAX(adx, ady);
        if (move > ui.press_max_move) {
            ui.press_max_move = move;
        }

        if (ui.sheet_drag == SHEET_DRAG_IGNORED) {
            return;
        }

        if (ui.sheet_drag == SHEET_DRAG_ARMED_OPEN || ui.sheet_drag == SHEET_DRAG_ARMED_CLOSE) {
            if (move < SETTINGS_DRAG_LOCK_PX) {
                return;
            }
            const bool opening = (ui.sheet_drag == SHEET_DRAG_ARMED_OPEN);
            const bool right_dir = opening ? (dy > 0) : (dy < 0);
            if (right_dir && ady >= SETTINGS_DRAG_LOCK_PX && ady * 100 >= adx * 85) {
                ui.sheet_drag = SHEET_DRAG_ACTIVE;
                ui.drag_opened_from_closed = opening;
                lv_anim_delete(ui.settings_sheet, settings_sheet_anim_cb);
                const bool was_hidden = lv_obj_has_flag(ui.settings_sheet, LV_OBJ_FLAG_HIDDEN);
                if (opening) {
                    refresh_settings_values();
                    set_visible(ui.settings_sheet, true);
                    lv_obj_move_foreground(ui.settings_sheet);
                }
                ui.drag_base_y = was_hidden ? -SCREEN_H : lv_obj_get_y(ui.settings_sheet);
                lv_indev_reset(indev, NULL);
                lv_indev_wait_release(indev);
                if (ui.pager != NULL) {
                    lv_tileview_set_tile_by_index(ui.pager, (uint32_t)ui.active_page, 0, LV_ANIM_OFF);
                }
            } else if ((adx >= SETTINGS_HOR_CANCEL_PX && adx * 100 > ady * 130) ||
                       (!right_dir && ady >= SETTINGS_HOR_CANCEL_PX)) {
                ui.sheet_drag = SHEET_DRAG_IGNORED;
                return;
            } else {
                return;
            }
        }

        if (ui.sheet_drag == SHEET_DRAG_ACTIVE) {
            const int32_t y = LV_CLAMP(-SCREEN_H, ui.drag_base_y + dy, 0);
            lv_obj_set_y(ui.settings_sheet, y);
        }
        return;
    }

    if (ui.sheet_drag == SHEET_DRAG_ACTIVE) {
        const int32_t dy = pt.y - ui.drag_start_y;
        const bool should_open = ui.drag_opened_from_closed
            ? (dy > SETTINGS_COMMIT_PX)
            : !(-dy > SETTINGS_COMMIT_PX);
        ui.sheet_drag = SHEET_DRAG_NONE;
        if (should_open) {
            open_settings_sheet(true);
        } else {
            close_settings_sheet(true);
        }
        return;
    }

    ui.sheet_drag = SHEET_DRAG_NONE;
}

static void on_dismiss_settings(lv_event_t *event)
{
    (void)event;
    close_settings_sheet(true);
}

static void set_settings_expanded(settings_tile_t next)
{
    ui.expanded_tile = next;
    const bool vol_open = (next == SETTINGS_TILE_VOLUME);
    const bool wifi_open = (next == SETTINGS_TILE_WIFI);
    lv_obj_set_height(ui.vol_tile, vol_open ? 98 : 48);
    set_visible(ui.vol_controls, vol_open);
    lv_obj_set_height(ui.wifi_tile, wifi_open ? 98 : 48);
    set_visible(ui.wifi_actions, wifi_open);
}

static void on_vol_tile_toggle(lv_event_t *event)
{
    (void)event;
    refresh_settings_values();
    set_settings_expanded(ui.expanded_tile == SETTINGS_TILE_VOLUME ? SETTINGS_TILE_NONE : SETTINGS_TILE_VOLUME);
}

static void on_wifi_tile_toggle(lv_event_t *event)
{
    (void)event;
    refresh_settings_values();
    set_settings_expanded(ui.expanded_tile == SETTINGS_TILE_WIFI ? SETTINGS_TILE_NONE : SETTINGS_TILE_WIFI);
}

static void apply_volume_display(int level, bool available)
{
    level = LV_CLAMP(0, level, 100);
    ui.last_volume_shown = level;
    lv_label_set_text_fmt(ui.vol_val_label, "%d%%", level);
    lv_bar_set_value(ui.vol_bar, level, LV_ANIM_OFF);
    lv_obj_set_state(ui.vol_down, LV_STATE_DISABLED, !available || level == 0);
    lv_obj_set_state(ui.vol_up, LV_STATE_DISABLED, !available || level == 100);
}

static void on_vol_step_clicked(lv_event_t *event)
{
    const int delta = (lv_event_get_user_data(event) != NULL) ? 5 : -5;
    uint8_t next = nearic_audio_volume_adjust(delta);
    apply_volume_display(next, nearic_audio_volume_available());
}

static void on_wifi_change_clicked(lv_event_t *event)
{
    (void)event;
    close_settings_sheet(false);
    show_overlay(OVERLAY_NONE);
    if (ui.on_wifi_change != NULL) {
        ui.on_wifi_change();
    }
}

static void refresh_settings_values(void)
{
    apply_volume_display(nearic_audio_volume_level(), nearic_audio_volume_available());
    char ssid[36];
    if (nearic_network_current_ssid(ssid, sizeof(ssid))) {
        lv_label_set_text(ui.wifi_val_label, ssid);
    } else {
        lv_label_set_text(ui.wifi_val_label, is_online_display() ? "Подключён" : "Вне сети");
    }
}

static void rebuild_home_dynamic(void)
{
    const nearic_demo_mode_t mode = ui.effective_mode;
    const bool online = is_online_display();
    const bool audio_playing = nearic_audio_player_is_playing();
    const uint8_t unread = compute_unread_count(mode);
    const uint8_t qcount = compute_question_count(mode);

    char sess_buf[24];
    const nearic_conversation_summary_t *summary = nearic_conversation_ui_summary();
    format_session_count(sess_buf, sizeof(sess_buf), live_conversations() ? (int)summary->sessions : SESSION_COUNT);
    lv_label_set_text(ui.home_session_label, sess_buf);

    // Rebuild right-side notification orbs at exact mockup coords: right: 8px -> x=268, top: 40px & 86px
    lv_obj_clean(ui.orb_wrap);
    int32_t next_orb_y = 40;
    if (unread > 0) {
        lv_obj_t *orb = box_orb_ex(ui.orb_wrap, "message", BOX_REGULAR, unread, true, &box_font_badge);
        lv_obj_set_pos(orb, 268, next_orb_y);
        lv_obj_add_event_cb(orb, on_go_sessions, LV_EVENT_CLICKED, NULL);
        next_orb_y = 86;
    }
    if (qcount > 0 || (!live_conversations() && (mode == NEARIC_DEMO_MODE_ASK || mode == NEARIC_DEMO_MODE_ALERT))) {
        const int32_t shown_q = qcount > 0 ? qcount : 1;
        lv_obj_t *orb = box_orb_ex(ui.orb_wrap, "question", BOX_LARGE, shown_q, true, &box_font_badge);
        lv_obj_set_pos(orb, 268, next_orb_y);
        lv_obj_add_event_cb(orb, on_home_ask_orb_clicked, LV_EVENT_CLICKED, NULL);
    }

    // Rebuild bottom status slot (bottom: 5px -> y=189, h=46) matching AgentHomeFlow + HeroAnimationsFlow
    lv_obj_clean(ui.slot_wrap);
    ui.home_voice_created = false;

    if (!online) {
        lv_obj_t *hit = plain_box(ui.slot_wrap, 296, 46);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, on_open_active_chat, LV_EVENT_CLICKED, NULL);
        lv_obj_t *lbl = box_text(hit, "Нет связи с сервисом", &box_font_body, BOX_COLORS_MUTED);
        lv_obj_center(lbl);
    } else if (audio_playing || mode == NEARIC_DEMO_MODE_SPEAK) {
        ui.home_voice_bar = box_voice_bar(ui.slot_wrap);
        ui.home_voice_created = true;
        lv_obj_set_width(ui.home_voice_bar.row, 296);
        lv_obj_center(ui.home_voice_bar.row);
        lv_obj_set_ext_click_area(ui.home_voice_bar.stop, 8);
        lv_obj_add_event_cb(ui.home_voice_bar.open, on_open_active_chat, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(ui.home_voice_bar.stop, on_stop_voice, LV_EVENT_CLICKED, NULL);
        if (audio_playing) {
            uint8_t levels[BOX_VOICE_BARS];
            nearic_audio_player_get_levels(levels);
            box_voice_bar_set_levels(&ui.home_voice_bar, levels);
        } else {
            box_voice_bar_set_playing(&ui.home_voice_bar, true);
        }
    } else if (live_conversations() && mode != NEARIC_DEMO_MODE_LISTEN) {
        lv_obj_t *hit = plain_box(ui.slot_wrap, 296, 46);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, on_open_active_chat, LV_EVENT_CLICKED, NULL);
        const char *caption = summary->status && *summary->status ? summary->status : summary->title;
        if (summary->working) {
            lv_obj_t *act = box_activity(hit, caption, &box_font_body, true);
            lv_obj_set_style_max_width(act, 296, 0);
            lv_obj_t *status = lv_obj_get_child(act, -1);
            lv_obj_set_style_max_width(status, 252, 0);
            lv_obj_set_height(status, lv_font_get_line_height(&box_font_body));
            lv_label_set_long_mode(status, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_center(act);
        } else {
            lv_obj_t *lbl = box_text(hit, caption, &box_font_body,
                                      summary->waiting ? BOX_COLORS_WARNING : BOX_COLORS_MUTED);
            lv_obj_set_size(lbl, 296, lv_font_get_line_height(&box_font_body));
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(lbl);
        }
    } else if (mode == NEARIC_DEMO_MODE_BUSY) {
        const char *work_lbl = (ui.state.active && ui.state.work_text[0] != '\0')
            ? ui.state.work_text : "В работе";
        lv_obj_t *pill = box_waiting_pill(ui.slot_wrap, "Ждёт ответа", work_lbl,
                                          &box_font_control, &box_font_label);
        lv_obj_add_event_cb(pill, on_open_primary_question, LV_EVENT_CLICKED, NULL);
        lv_obj_center(pill);
    } else if (mode == NEARIC_DEMO_MODE_ASK || mode == NEARIC_DEMO_MODE_ALERT ||
               (ui.state.active && qcount > 0 && ui.state.has_question && !is_primary_question_answered())) {
        lv_obj_t *pill = box_waiting_pill(ui.slot_wrap, "Ждёт ответа", NULL,
                                          &box_font_control, &box_font_label);
        lv_obj_add_event_cb(pill, on_open_primary_question, LV_EVENT_CLICKED, NULL);
        lv_obj_center(pill);
    } else if (mode == NEARIC_DEMO_MODE_LISTEN) {
        nearic_presence_state_t vst = NEARIC_PRESENCE_SLEEP;
        uint8_t mic_levels[BOX_VOICE_BARS] = {0};
        const bool has_live_voice = !ui.state.active && nearic_voice_core_available() &&
            nearic_voice_stream_client_get_ui_state(&vst, NULL, NULL, mic_levels);
        if (has_live_voice && vst == NEARIC_PRESENCE_LISTEN) {
            ui.home_voice_bar = box_voice_bar(ui.slot_wrap);
            ui.home_voice_created = true;
            lv_obj_set_width(ui.home_voice_bar.row, 296);
            lv_obj_center(ui.home_voice_bar.row);
            lv_obj_set_ext_click_area(ui.home_voice_bar.stop, 8);
            lv_obj_add_event_cb(ui.home_voice_bar.open, on_open_active_chat, LV_EVENT_CLICKED, NULL);
            lv_obj_add_event_cb(ui.home_voice_bar.stop, on_stop_voice, LV_EVENT_CLICKED, NULL);
            box_voice_bar_set_levels(&ui.home_voice_bar, mic_levels);
        } else {
            const char *listen_lbl = (has_live_voice && vst == NEARIC_PRESENCE_FOLLOW_UP)
                ? "Жду продолжения…" : "Слушаю…";
            lv_obj_t *act = box_activity(ui.slot_wrap, listen_lbl, &box_font_body, true);
            lv_obj_center(act);
        }
    } else if (mode == NEARIC_DEMO_MODE_WORK) {
        const char *caption = (ui.state.active && ui.state.work_text[0] != '\0')
            ? ui.state.work_text : "Проверяю сборку";
        lv_obj_t *hit = plain_box(ui.slot_wrap, 296, 46);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, on_open_active_chat, LV_EVENT_CLICKED, NULL);
        lv_obj_t *act = box_activity(hit, caption, &box_font_body, true);
        lv_obj_center(act);
    } else {
        lv_obj_t *hit = plain_box(ui.slot_wrap, 296, 46);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, on_go_sessions, LV_EVENT_CLICKED, NULL);
        lv_obj_t *lbl = box_text(hit, "Нет активных задач", &box_font_body, BOX_COLORS_MUTED);
        lv_obj_center(lbl);
    }
}

static void add_session_row(int session_idx, const char *status_text, uint8_t unread, bool add_divider)
{
    const bool is_active = (session_idx == ui.active_session_idx);
    const bool online = is_online_display();

    lv_obj_t *row = lv_button_create(ui.sessions_list);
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
    lv_obj_add_event_cb(row, on_session_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)session_idx);

    lv_obj_t *lines = box_stack(row);
    lv_obj_set_flex_grow(lines, 1);
    lv_obj_set_style_pad_gap(lines, 3, 0);

    lv_obj_t *title_row = plain_box(lines, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(title_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(title_row, 6, 0);
    lv_obj_remove_flag(title_row, LV_OBJ_FLAG_CLICKABLE);
    if (is_active) {
        make_live_wave(title_row, online ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED, online);
    }
    lv_obj_t *title_lbl = box_text(title_row, SESSION_META[session_idx].title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(title_lbl, 1);
    lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t *sub = box_text(lines, status_text, &box_font_label, BOX_COLORS_MUTED);
    lv_obj_set_width(sub, lv_pct(100));
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);

    if (unread > 0) {
        lv_obj_t *cnt = plain_box(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(cnt, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(cnt, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_gap(cnt, 4, 0);
        lv_obj_remove_flag(cnt, LV_OBJ_FLAG_CLICKABLE);
        box_icon(cnt, "message", BOX_SMALL, BOX_COLORS_ACCENT);
        char nbuf[8];
        if (unread > 99) snprintf(nbuf, sizeof(nbuf), "99+");
        else snprintf(nbuf, sizeof(nbuf), "%u", (unsigned)unread);
        box_text(cnt, nbuf, &box_font_body, BOX_COLORS_ACCENT);
    }

    box_icon(row, "next", BOX_SMALL, BOX_COLORS_TEXT);

    if (add_divider) {
        make_row_divider(ui.sessions_list);
    }
}

static void rebuild_sessions(void)
{
    if (live_conversations()) return;
    lv_obj_clean(ui.sessions_list);
    const nearic_demo_mode_t mode = ui.effective_mode;
    const uint8_t total_unread = compute_unread_count(mode);
    const uint8_t qcount = compute_question_count(mode);
    const bool many = (mode == NEARIC_DEMO_MODE_BUSY || mode == NEARIC_DEMO_MODE_OFFLINE);

    // Order: active session first, then remaining sessions (matches AgentHomeFlow.tsx)
    int order[SESSION_COUNT];
    order[0] = ui.active_session_idx;
    int pos = 1;
    for (int i = 0; i < SESSION_COUNT; ++i) {
        if (i != ui.active_session_idx) order[pos++] = i;
    }

    for (int k = 0; k < SESSION_COUNT; ++k) {
        const int idx = order[k];
        const char *st = "Нет задач";
        uint8_t u = 0;
        if (idx == 0) {
            if (qcount > 0 && !is_primary_question_answered()) {
                st = "Есть вопрос";
            } else if (ui.state.active && ui.state.work_text[0] != '\0') {
                st = ui.state.work_text;
            } else if (mode == NEARIC_DEMO_MODE_WORK) {
                st = "Проверяю сборку";
            }
            if (total_unread > 0) {
                u = many ? 1 : total_unread;
            }
        } else if (idx == 1) {
            if (many) {
                st = "Есть вопрос";
                u = total_unread > 1 ? 1 : 0;
            }
        } else if (idx == 2) {
            if (many) {
                st = "Собираю отчёт";
                u = total_unread > 2 ? (uint8_t)(total_unread - 2) : 0;
            }
        }
        add_session_row(idx, st, u, k + 1 < SESSION_COUNT);
    }
}

static void add_question_row(lv_obj_t *list, int slot, bool show_session, bool add_divider)
{
    const nearic_demo_question_t *q = question_for_slot(slot);
    const int sess_idx = slot == 1 ? 1 : (slot == 2 ? 2 : ui.active_session_idx);

    lv_obj_t *row = lv_button_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, SCREEN_W, show_session ? LV_SIZE_CONTENT : 57);
    if (show_session) {
        lv_obj_set_style_min_height(row, 50, 0);
    }
    lv_obj_set_style_bg_color(row, lv_color_hex(BOX_COLORS_SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_pad_left(row, 12, 0);
    lv_obj_set_style_pad_right(row, 8, 0);
    lv_obj_set_style_pad_ver(row, show_session ? 6 : 5, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(row, 7, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(row, on_question_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)slot);

    lv_obj_t *lines = box_stack(row);
    lv_obj_set_flex_grow(lines, 1);
    lv_obj_set_style_pad_gap(lines, 3, 0);

    lv_obj_t *t = box_text(lines, q->title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(t, lv_pct(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_WRAP);

    if (show_session) {
        lv_obj_t *s = box_text(lines, SESSION_META[sess_idx].title, &box_font_label, BOX_COLORS_MUTED);
        lv_obj_set_width(s, lv_pct(100));
        lv_label_set_long_mode(s, LV_LABEL_LONG_MODE_DOTS);
    }

    box_icon(row, "next", BOX_SMALL, BOX_COLORS_TEXT);

    if (add_divider) {
        make_row_divider(list);
    }
}

static void rebuild_questions(void)
{
    if (live_conversations()) return;
    lv_obj_clean(ui.questions_list);
    const uint8_t qcount = compute_question_count(ui.effective_mode);
    const bool primary_open = !is_primary_question_answered();
    const bool show_primary = (qcount > 0 && primary_open);
    const bool show_second = (qcount > 1) || (qcount == 1 && !primary_open);

    if (!show_primary && !show_second) {
        lv_obj_t *empty = plain_box(ui.questions_list, SCREEN_W, 120);
        lv_obj_remove_flag(empty, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *lbl = box_text(empty, "Нет открытых вопросов", &box_font_body, BOX_COLORS_MUTED);
        lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 56);
        return;
    }

    if (show_primary) {
        add_question_row(ui.questions_list, 0, true, show_second);
    }
    if (show_second) {
        add_question_row(ui.questions_list, 1, true, false);
    }
}

static void add_chat_bubble_row(const char *text, bool outgoing, bool clickable,
                                const char *action_label, const char *action_icon,
                                uint32_t action_color, lv_event_cb_t on_click)
{
    lv_obj_t *row = plain_box(ui.chat_list, SCREEN_W - 24, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *b = box_chat_bubble(row, text, outgoing ? BOX_BUBBLE_OUTGOING : BOX_BUBBLE_INCOMING,
                                  clickable, action_label, action_icon, action_color,
                                  &box_font_body, &box_font_label);
    if (clickable && on_click != NULL && b != NULL) {
        lv_obj_add_event_cb(b, on_click, LV_EVENT_CLICKED, NULL);
    }
}

static void rebuild_chat(void)
{
    lv_obj_clean(ui.chat_list);
    lv_obj_clean(ui.chat_corner_wrap);
    lv_obj_clean(ui.chat_footer);
    ui.chat_voice_created = false;

    const int sess = ui.current_session_idx;
    const bool is_active = (sess == ui.active_session_idx);
    const bool online = is_online_display();

    lv_label_set_text(ui.chat_title_label, SESSION_META[sess].title);
    lv_obj_clean(ui.chat_wave_btn);
    lv_obj_t *wave_ic = make_live_wave(ui.chat_wave_btn,
                                       (is_active && online) ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED,
                                       is_active && online);
    if (wave_ic != NULL) lv_obj_center(wave_ic);

    const uint8_t qcount = compute_question_count(ui.effective_mode);
    const bool show_q_bubble = (sess == 0 && (qcount > 0 || ui.effective_mode == NEARIC_DEMO_MODE_ASK)) ||
                               (sess == 1 && (ui.effective_mode == NEARIC_DEMO_MODE_BUSY || ui.effective_mode == NEARIC_DEMO_MODE_OFFLINE));

    if (ui.state.active && ui.state.chat_count > 0 && sess == ui.active_session_idx) {
        for (uint8_t i = 0; i < ui.state.chat_count; ++i) {
            add_chat_bubble_row(ui.state.chat[i].text, ui.state.chat[i].from_user,
                                false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        }
    } else if (sess == 0) {
        add_chat_bubble_row("Исправил ошибку в настройках.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Проверь сборку перед тестами.", true, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Сборка готова.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
    } else if (sess == 1) {
        add_chat_bubble_row("Нашёл ошибку в проверке почты.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Исправь вход и пришли отчёт.", true, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Исправил вход в кабинет.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
    } else {
        add_chat_bubble_row("Проверил раздел про Wi-Fi.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Обнови инструкцию.", true, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
        add_chat_bubble_row("Добавил описание подключения BOX.", false, false, NULL, NULL, BOX_COLORS_ACCENT, NULL);
    }

    if (show_q_bubble) {
        const nearic_demo_question_t *q = question_for_slot(sess == 1 ? 1 : 0);
        if (sess == 0 && is_primary_question_answered()) {
            add_chat_bubble_row(q->title, false, false,
                                ui.answered_choice_label[0] ? ui.answered_choice_label : "Принято",
                                "check", BOX_COLORS_MUTED, NULL);
        } else {
            add_chat_bubble_row(q->title, false, true, "Ответить", "next",
                                BOX_COLORS_ACCENT, on_chat_question_bubble_clicked);
        }
    }

    const bool audio_playing = nearic_audio_player_is_playing();
    const bool show_voice = is_active && (audio_playing || ui.effective_mode == NEARIC_DEMO_MODE_SPEAK);
    const char *work_caption = NULL;
    if (sess == 2 && (ui.effective_mode == NEARIC_DEMO_MODE_BUSY || ui.effective_mode == NEARIC_DEMO_MODE_OFFLINE)) {
        work_caption = "Собираю отчёт";
    } else if (is_active && !show_voice && ui.effective_mode == NEARIC_DEMO_MODE_WORK) {
        work_caption = (ui.state.active && ui.state.work_text[0] != '\0') ? ui.state.work_text : "Проверяю сборку";
    }

    if (work_caption != NULL) {
        lv_obj_t *cw = plain_box(ui.chat_list, SCREEN_W - 24, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(cw, 2, 0);
        lv_obj_set_style_pad_hor(cw, 10, 0);
        lv_obj_set_flex_flow(cw, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(cw, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_gap(cw, 8, 0);
        lv_obj_remove_flag(cw, LV_OBJ_FLAG_CLICKABLE);
        box_activity_dots(cw, true, BOX_COLORS_ACCENT);
        box_text(cw, work_caption, &box_font_label, BOX_COLORS_MUTED);
    }

    if (show_voice) {
        lv_obj_set_height(ui.chat_list, 142);
        set_visible(ui.chat_footer, true);
        ui.chat_voice_bar = box_voice_bar(ui.chat_footer);
        ui.chat_voice_created = true;
        lv_obj_set_width(ui.chat_voice_bar.row, 296);
        lv_obj_center(ui.chat_voice_bar.row);
        lv_obj_set_ext_click_area(ui.chat_voice_bar.stop, 8);
        lv_obj_add_event_cb(ui.chat_voice_bar.stop, on_stop_voice, LV_EVENT_CLICKED, NULL);
        if (audio_playing) {
            uint8_t levels[BOX_VOICE_BARS];
            nearic_audio_player_get_levels(levels);
            box_voice_bar_set_levels(&ui.chat_voice_bar, levels);
        } else {
            box_voice_bar_set_playing(&ui.chat_voice_bar, true);
        }
    } else {
        lv_obj_set_height(ui.chat_list, SCREEN_H - 44);
        set_visible(ui.chat_footer, false);
    }

    // Floating corner question orb at bottom-right (right: 8px, bottom: 9px -> x=268, y=187)
    const bool has_open_q = show_q_bubble && !(sess == 0 && is_primary_question_answered());
    if (has_open_q && !show_voice) {
        const int32_t badge_n = (sess == 0 && qcount > 0) ? 1 : 1;
        lv_obj_t *orb = box_orb_ex(ui.chat_corner_wrap, "question", BOX_LARGE, badge_n, true, &box_font_badge);
        lv_obj_set_pos(orb, 268, 187);
        lv_obj_add_event_cb(orb, on_chat_corner_orb_clicked, LV_EVENT_CLICKED, NULL);
    }

    lv_obj_update_layout(ui.chat_list);
    lv_obj_scroll_to_y(ui.chat_list, LV_COORD_MAX, LV_ANIM_OFF);
}

static void rebuild_audio(void)
{
    const int sess = ui.current_session_idx;
    const bool is_active = (sess == ui.active_session_idx);
    lv_label_set_text(ui.audio_title_label, SESSION_META[sess].title);
    lv_obj_clean(ui.audio_body);

    box_icon(ui.audio_body, "wave", BOX_REGULAR, BOX_COLORS_ACCENT);
    if (is_active) {
        box_text(ui.audio_body, "Активная сессия", &box_font_heading, BOX_COLORS_TEXT);
    }
    lv_obj_t *desc = box_text(ui.audio_body,
                              is_active ? "Агент озвучивает новые сообщения из этой сессии."
                                        : "Агент будет озвучивать новые сообщения из этой сессии.",
                              &box_font_body, BOX_COLORS_MUTED);
    lv_obj_set_width(desc, 296);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_MODE_WRAP);

    set_visible(ui.audio_activate_btn, !is_active);
    lv_obj_set_height(ui.audio_body, is_active ? 188 : 138);
}

static void rebuild_inbox(void)
{
    const int sess = ui.current_session_idx;
    lv_label_set_text(ui.inbox_title_label, SESSION_META[sess].title);
    lv_obj_clean(ui.inbox_list);
    add_question_row(ui.inbox_list, 2, false, true);
    add_question_row(ui.inbox_list, 1, false, true);
}

static void rebuild_request(bool show_receipt, const char *receipt_text)
{
    const nearic_demo_question_t *q = current_question();
    const int sess = ui.current_session_idx;

    set_visible(ui.request_body, !show_receipt);
    set_visible(ui.request_receipt, show_receipt);
    set_visible(ui.request_later_btn, !show_receipt);

    if (show_receipt) {
        lv_label_set_text(ui.request_title_bar_label, SESSION_META[sess].title);
        lv_label_set_text(ui.receipt_heading, receipt_text != NULL ? receipt_text : "Ответ отправлен");
        return;
    }

    lv_label_set_text(ui.request_title_bar_label, SESSION_META[sess].agent);
    lv_label_set_text(ui.request_prompt_title, q->title);
    lv_label_set_text(ui.request_prompt_detail, q->detail);
    set_visible(ui.request_prompt_detail, q->detail[0] != '\0');
    lv_obj_scroll_to_y(lv_obj_get_parent(ui.request_prompt_title), 0, LV_ANIM_OFF);

    lv_obj_clean(ui.request_actions_wrap);
    box_decisions_t dec = box_decisions(ui.request_actions_wrap, &box_font_control,
                                        q->no, q->yes, BOX_SECONDARY, BOX_PRIMARY);
    lv_obj_set_width(dec.row, 296);
    lv_obj_center(dec.row);
    lv_obj_add_event_cb(dec.secondary, on_decision_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(dec.primary, on_decision_clicked, LV_EVENT_CLICKED, (void *)1);
}

static void set_all_clock_labels(const char *text)
{
    if (ui.home_clock_label != NULL) lv_label_set_text(ui.home_clock_label, text);
    if (ui.sessions_clock_label != NULL) lv_label_set_text(ui.sessions_clock_label, text);
    if (ui.questions_clock_label != NULL) lv_label_set_text(ui.questions_clock_label, text);
}

static void update_clock(void)
{
    time_t now = time(NULL);
    struct tm local = { 0 };
    if (now > 1700000000 && localtime_r(&now, &local) != NULL) {
        if (local.tm_min != ui.last_minute) {
            ui.last_minute = local.tm_min;
            char buf[8];
            snprintf(buf, sizeof(buf), "%02d:%02d", local.tm_hour, local.tm_min);
            set_all_clock_labels(buf);
        }
    } else if (ui.last_minute != -2) {
        ui.last_minute = -2;
        set_all_clock_labels("--:--");
    }
}

static void apply_screen_command(nearic_demo_screen_t screen)
{
    switch (screen) {
    case NEARIC_DEMO_SCREEN_HOME:
        close_settings_sheet(true);
        show_overlay(OVERLAY_NONE);
        go_to_tile(0, true);
        break;
    case NEARIC_DEMO_SCREEN_SESSIONS:
        close_settings_sheet(true);
        show_overlay(OVERLAY_NONE);
        go_to_tile(1, true);
        break;
    case NEARIC_DEMO_SCREEN_QUESTIONS:
        close_settings_sheet(true);
        show_overlay(OVERLAY_NONE);
        go_to_tile(2, true);
        break;
    case NEARIC_DEMO_SCREEN_CHAT:
        close_settings_sheet(true);
        open_chat_for_session(ui.active_session_idx);
        break;
    case NEARIC_DEMO_SCREEN_REQUEST:
        close_settings_sheet(true);
        open_question_slot(0, OVERLAY_NONE);
        break;
    case NEARIC_DEMO_SCREEN_SETTINGS:
        open_settings_sheet(true);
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

    const bool settings_fully_covering = ui.settings_open && ui.sheet_drag != SHEET_DRAG_ACTIVE &&
                                         ui.settings_sheet != NULL && lv_obj_get_y(ui.settings_sheet) == 0;
    if (!settings_fully_covering && !nearic_conversation_ui_visible() &&
        ui.overlay == OVERLAY_NONE && ui.active_page == 0) {
        nearic_hero_player_tick();
    }
    update_clock();

    nearic_demo_runtime_get_state(&scratch_state);
    const bool active_changed = scratch_state.active != ui.state.active;
    const bool rev_changed = scratch_state.active && scratch_state.revision != ui.rendered_revision;
    if (active_changed || rev_changed) {
        ui.state = scratch_state;
        ui.rendered_revision = scratch_state.active ? scratch_state.revision : 0;
        ui.stopped_speak_active = false;
        ui.pending_voice_stop_ui = false;
        if (scratch_state.active) {
            ui.local_cycle_active = false;
            if (scratch_state.has_question && strcmp(ui.answered_question_id, scratch_state.question.id) != 0) {
                ui.answered_question_id[0] = '\0';
                ui.answered_choice_label[0] = '\0';
            }
        }
        ui.effective_mode = compute_effective_mode();
        refresh_connection_badges();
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
        if (scratch_state.active && scratch_state.screen != NEARIC_DEMO_SCREEN_UNCHANGED) {
            apply_screen_command(scratch_state.screen);
        }
    }

    nearic_presence_state_t live_vst = ui.last_voice_presence;
    bool live_wss = ui.last_voice_wss;
    uint8_t live_mic_levels[BOX_VOICE_BARS] = {0};
    const bool has_voice = !ui.state.active && nearic_voice_core_available() &&
        nearic_voice_stream_client_get_ui_state(&live_vst, NULL, &live_wss, live_mic_levels);
    const bool voice_changed = has_voice &&
        (live_vst != ui.last_voice_presence || live_wss != ui.last_voice_wss);
    if (has_voice) {
        if (live_vst != NEARIC_PRESENCE_SLEEP && live_vst != NEARIC_PRESENCE_OFFLINE) {
            ui.local_cycle_active = false;
        }
        ui.last_voice_presence = live_vst;
        ui.last_voice_wss = live_wss;
    }

    const bool conversations_changed = nearic_conversation_ui_tick(live_conversations(),
        !ui.settings_open && ui.sheet_drag != SHEET_DRAG_ACTIVE && ui.overlay == OVERLAY_NONE);
    if (conversations_changed) {
        if (ui.overlay != OVERLAY_NONE) show_overlay(OVERLAY_NONE);
        rebuild_page_dots();
    }
    const bool playing = nearic_audio_player_is_playing();
    if (playing != ui.last_audio_playing || ui.pending_voice_stop_ui || voice_changed || conversations_changed) {
        ui.pending_voice_stop_ui = false;
        ui.last_audio_playing = playing;
        ui.effective_mode = compute_effective_mode();
        refresh_connection_badges();
        update_hero_pose_and_motion(ui.effective_mode, playing);
        rebuild_home_dynamic();
        rebuild_sessions();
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
    } else if (has_voice && live_vst == NEARIC_PRESENCE_LISTEN && ui.home_voice_created) {
        box_voice_bar_set_levels(&ui.home_voice_bar, live_mic_levels);
    }

    if (ui.settings_open && nearic_audio_volume_available()) {
        const int vol = nearic_audio_volume_level();
        if (vol != ui.last_volume_shown) {
            apply_volume_display(vol, true);
        }
    }
}

static void build_page_headline(lv_obj_t *tile, const char *title,
                                lv_obj_t **out_clock, lv_obj_t **out_status)
{
    lv_obj_t *hl = plain_box(tile, SCREEN_W, 36);
    lv_obj_set_pos(hl, 0, 0);

    lv_obj_t *t = box_text(hl, title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_pos(t, 12, 7);

    lv_obj_t *clk = box_text(hl, "--:--", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(clk, 72);
    lv_obj_set_style_text_align(clk, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(clk, 124, 7);
    *out_clock = clk;

    lv_obj_t *st = plain_box(hl, 108, 32);
    lv_obj_set_pos(st, SCREEN_W - 12 - 108, 0);
    *out_status = st;

    lv_obj_t *div = make_hairline(hl, SCREEN_W - 24);
    lv_obj_set_pos(div, 12, 35);
}

static void build_settings_sheet(void)
{
    lv_obj_set_style_bg_color(ui.settings_sheet, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui.settings_sheet, LV_OPA_COVER, 0);
    lv_obj_set_pos(ui.settings_sheet, 0, -SCREEN_H);
    set_visible(ui.settings_sheet, false);

    // Centered title (h=35)
    lv_obj_t *title_box = plain_box(ui.settings_sheet, SCREEN_W, 35);
    lv_obj_set_pos(title_box, 0, 0);
    lv_obj_t *title = box_text(title_box, "Настройки", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_center(title);

    // Expandable tiles container (x=12, y=40, w=296, gap=8)
    lv_obj_t *tiles = plain_box(ui.settings_sheet, SCREEN_W - 24, LV_SIZE_CONTENT);
    lv_obj_set_pos(tiles, 12, 40);
    lv_obj_set_flex_flow(tiles, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(tiles, 8, 0);

    // Tile 1: Volume (collapsed h=48, expanded h=98, radius=19, bg=#202224)
    ui.vol_tile = plain_box(tiles, SCREEN_W - 24, 48);
    lv_obj_set_style_radius(ui.vol_tile, BOX_RADIUS_PANEL, 0);
    lv_obj_set_style_bg_color(ui.vol_tile, lv_color_hex(BOX_COLORS_SURFACE), 0);
    lv_obj_set_style_bg_opa(ui.vol_tile, LV_OPA_COVER, 0);

    lv_obj_t *vol_toggle = lv_button_create(ui.vol_tile);
    lv_obj_remove_style_all(vol_toggle);
    lv_obj_set_size(vol_toggle, SCREEN_W - 24, 48);
    lv_obj_set_pos(vol_toggle, 0, 0);
    lv_obj_set_style_pad_hor(vol_toggle, 15, 0);
    lv_obj_set_flex_flow(vol_toggle, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vol_toggle, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(vol_toggle, 9, 0);
    lv_obj_set_style_opa(vol_toggle, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_remove_flag(vol_toggle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_toggle, on_vol_tile_toggle, LV_EVENT_CLICKED, NULL);
    box_icon(vol_toggle, "volume", BOX_REGULAR, WATCH_ORANGE);
    box_text(vol_toggle, "Громкость", &box_font_heading, BOX_COLORS_TEXT);
    ui.vol_val_label = box_text(vol_toggle, "60%", &box_font_heading, BOX_COLORS_ACCENT);
    lv_obj_set_flex_grow(ui.vol_val_label, 1);
    lv_obj_set_style_text_align(ui.vol_val_label, LV_TEXT_ALIGN_RIGHT, 0);

    ui.vol_controls = plain_box(ui.vol_tile, SCREEN_W - 24, 50);
    lv_obj_set_pos(ui.vol_controls, 0, 46);
    lv_obj_set_style_pad_hor(ui.vol_controls, 14, 0);
    lv_obj_set_flex_flow(ui.vol_controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui.vol_controls, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(ui.vol_controls, 8, 0);
    ui.vol_down = box_icon_button(ui.vol_controls, "minus", BOX_SECONDARY);
    ui.vol_bar = box_progress(ui.vol_controls, 100, 60);
    lv_obj_set_flex_grow(ui.vol_bar, 1);
    ui.vol_up = box_icon_button(ui.vol_controls, "plus", BOX_SECONDARY);
    lv_obj_add_event_cb(ui.vol_down, on_vol_step_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(ui.vol_up, on_vol_step_clicked, LV_EVENT_CLICKED, (void *)1);
    set_visible(ui.vol_controls, false);

    // Tile 2: Wi-Fi (collapsed h=48, expanded h=98, radius=19, bg=#202224)
    ui.wifi_tile = plain_box(tiles, SCREEN_W - 24, 48);
    lv_obj_set_style_radius(ui.wifi_tile, BOX_RADIUS_PANEL, 0);
    lv_obj_set_style_bg_color(ui.wifi_tile, lv_color_hex(BOX_COLORS_SURFACE), 0);
    lv_obj_set_style_bg_opa(ui.wifi_tile, LV_OPA_COVER, 0);

    lv_obj_t *wifi_toggle = lv_button_create(ui.wifi_tile);
    lv_obj_remove_style_all(wifi_toggle);
    lv_obj_set_size(wifi_toggle, SCREEN_W - 24, 48);
    lv_obj_set_pos(wifi_toggle, 0, 0);
    lv_obj_set_style_pad_hor(wifi_toggle, 15, 0);
    lv_obj_set_flex_flow(wifi_toggle, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wifi_toggle, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(wifi_toggle, 9, 0);
    lv_obj_set_style_opa(wifi_toggle, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_remove_flag(wifi_toggle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(wifi_toggle, on_wifi_tile_toggle, LV_EVENT_CLICKED, NULL);
    box_icon(wifi_toggle, "wifi", BOX_REGULAR, WATCH_CYAN);
    box_text(wifi_toggle, "Wi-Fi", &box_font_heading, BOX_COLORS_TEXT);
    ui.wifi_val_label = box_text(wifi_toggle, "Подключён", &box_font_heading, WATCH_CYAN);
    lv_obj_set_flex_grow(ui.wifi_val_label, 1);
    lv_obj_set_style_text_align(ui.wifi_val_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(ui.wifi_val_label, LV_LABEL_LONG_MODE_DOTS);

    ui.wifi_actions = plain_box(ui.wifi_tile, SCREEN_W - 24, 52);
    lv_obj_set_pos(ui.wifi_actions, 0, 46);
    lv_obj_t *change_btn = lv_button_create(ui.wifi_actions);
    lv_obj_remove_style_all(change_btn);
    lv_obj_set_size(change_btn, SCREEN_W - 24 - 18, 44);
    lv_obj_set_pos(change_btn, 9, 1);
    lv_obj_set_style_radius(change_btn, 23, 0);
    lv_obj_set_style_bg_color(change_btn, lv_color_hex(BOX_COLORS_ACTION), 0);
    lv_obj_set_style_bg_opa(change_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(change_btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_flex_flow(change_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(change_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(change_btn, 7, 0);
    lv_obj_remove_flag(change_btn, LV_OBJ_FLAG_SCROLLABLE);
    box_text(change_btn, "Сменить сеть", &box_font_heading, BOX_COLORS_TEXT);
    box_icon(change_btn, "next", BOX_SMALL, BOX_COLORS_TEXT);
    lv_obj_add_event_cb(change_btn, on_wifi_change_clicked, LV_EVENT_CLICKED, NULL);
    set_visible(ui.wifi_actions, false);

    // Bottom dismiss handle (h=44, centered 44x4 #b4b6ba pill at y_ofs=+11)
    lv_obj_t *dismiss = lv_button_create(ui.settings_sheet);
    lv_obj_remove_style_all(dismiss);
    lv_obj_set_size(dismiss, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(dismiss, 0, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_remove_flag(dismiss, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(dismiss, on_dismiss_settings, LV_EVENT_CLICKED, NULL);
    lv_obj_t *handle = plain_box(dismiss, 44, 4);
    lv_obj_set_style_radius(handle, 2, 0);
    lv_obj_set_style_bg_color(handle, lv_color_hex(BOX_COLORS_MUTED), 0);
    lv_obj_set_style_bg_opa(handle, LV_OPA_COVER, 0);
    lv_obj_align(handle, LV_ALIGN_CENTER, 0, 11);
    lv_obj_remove_flag(handle, LV_OBJ_FLAG_CLICKABLE);
}

static void build_overlays(lv_obj_t *parent)
{
    // --- Chat overlay ---
    ui.chat_overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(ui.chat_overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui.chat_overlay, LV_OPA_COVER, 0);

    lv_obj_t *chat_bar = plain_box(ui.chat_overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(chat_bar, 0, 0);
    lv_obj_set_style_pad_hor(chat_bar, 4, 0);
    lv_obj_set_flex_flow(chat_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chat_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(chat_bar, 3, 0);
    make_icon_hit(chat_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, on_close_overlay);
    ui.chat_title_label = box_text(chat_bar, SESSION_META[0].title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(ui.chat_title_label, 1);
    lv_obj_set_style_text_align(ui.chat_title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ui.chat_title_label, LV_LABEL_LONG_MODE_DOTS);
    ui.chat_wave_btn = make_icon_hit(chat_bar, "wave", BOX_REGULAR, BOX_COLORS_ACCENT, on_open_audio_info);

    ui.chat_list = plain_box(ui.chat_overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.chat_list, 0, BOX_SIZE_TOUCH);
    lv_obj_add_flag(ui.chat_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.chat_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.chat_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_hor(ui.chat_list, 12, 0);
    lv_obj_set_style_pad_top(ui.chat_list, 4, 0);
    lv_obj_set_style_pad_bottom(ui.chat_list, 6, 0);
    lv_obj_set_flex_flow(ui.chat_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.chat_list, 7, 0);

    ui.chat_footer = plain_box(ui.chat_overlay, SCREEN_W - 24, 46);
    lv_obj_set_pos(ui.chat_footer, 12, SCREEN_H - 5 - 46);
    set_visible(ui.chat_footer, false);

    ui.chat_corner_wrap = plain_box(ui.chat_overlay, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(ui.chat_corner_wrap, 0, 0);
    lv_obj_remove_flag(ui.chat_corner_wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui.chat_corner_wrap, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    set_visible(ui.chat_overlay, false);

    // --- Audio info overlay ---
    ui.audio_overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(ui.audio_overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui.audio_overlay, LV_OPA_COVER, 0);

    lv_obj_t *audio_bar = plain_box(ui.audio_overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(audio_bar, 0, 0);
    lv_obj_set_style_pad_left(audio_bar, 3, 0);
    lv_obj_set_style_pad_right(audio_bar, 12, 0);
    lv_obj_set_flex_flow(audio_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(audio_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(audio_bar, 5, 0);
    make_icon_hit(audio_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, on_close_overlay);
    ui.audio_title_label = box_text(audio_bar, SESSION_META[0].title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(ui.audio_title_label, 1);
    lv_label_set_long_mode(ui.audio_title_label, LV_LABEL_LONG_MODE_DOTS);

    ui.audio_body = plain_box(ui.audio_overlay, SCREEN_W - 24, 188);
    lv_obj_set_pos(ui.audio_body, 12, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(ui.audio_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui.audio_body, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(ui.audio_body, 8, 0);

    ui.audio_activate_btn = box_button(ui.audio_overlay, "Сделать активной", &box_font_control, BOX_PRIMARY);
    lv_obj_set_size(ui.audio_activate_btn, SCREEN_W - 24, BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.audio_activate_btn, 12, SCREEN_H - 8 - BOX_SIZE_TOUCH);
    lv_obj_add_event_cb(ui.audio_activate_btn, on_make_session_active, LV_EVENT_CLICKED, NULL);
    set_visible(ui.audio_activate_btn, false);
    set_visible(ui.audio_overlay, false);

    // --- Inbox overlay (multiple questions in one session) ---
    ui.inbox_overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(ui.inbox_overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui.inbox_overlay, LV_OPA_COVER, 0);

    lv_obj_t *inbox_bar = plain_box(ui.inbox_overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(inbox_bar, 0, 0);
    lv_obj_set_style_pad_left(inbox_bar, 3, 0);
    lv_obj_set_style_pad_right(inbox_bar, 12, 0);
    lv_obj_set_flex_flow(inbox_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(inbox_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(inbox_bar, 5, 0);
    make_icon_hit(inbox_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, on_close_overlay);
    ui.inbox_title_label = box_text(inbox_bar, SESSION_META[1].title, &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(ui.inbox_title_label, 1);
    lv_label_set_long_mode(ui.inbox_title_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t *inbox_div = make_hairline(ui.inbox_overlay, SCREEN_W - 24);
    lv_obj_set_pos(inbox_div, 12, BOX_SIZE_TOUCH);

    ui.inbox_list = plain_box(ui.inbox_overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH - 1);
    lv_obj_set_pos(ui.inbox_list, 0, BOX_SIZE_TOUCH + 1);
    lv_obj_add_flag(ui.inbox_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.inbox_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.inbox_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(ui.inbox_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.inbox_list, 0, 0);
    set_visible(ui.inbox_overlay, false);

    // --- Request & Receipt overlay ---
    ui.request_overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(ui.request_overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui.request_overlay, LV_OPA_COVER, 0);

    lv_obj_t *req_bar = plain_box(ui.request_overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(req_bar, 0, 0);
    lv_obj_set_style_pad_left(req_bar, 3, 0);
    lv_obj_set_style_pad_right(req_bar, 12, 0);
    lv_obj_set_flex_flow(req_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(req_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(req_bar, 5, 0);
    make_icon_hit(req_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, on_close_overlay);
    ui.request_title_bar_label = box_text(req_bar, "Codex", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(ui.request_title_bar_label, 1);
    lv_label_set_long_mode(ui.request_title_bar_label, LV_LABEL_LONG_MODE_DOTS);

    ui.request_later_btn = lv_button_create(req_bar);
    lv_obj_remove_style_all(ui.request_later_btn);
    lv_obj_set_size(ui.request_later_btn, 62, BOX_SIZE_TOUCH);
    lv_obj_set_style_opa(ui.request_later_btn, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_remove_flag(ui.request_later_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ui.request_later_btn, on_close_overlay, LV_EVENT_CLICKED, NULL);
    lv_obj_t *later_lbl = box_text(ui.request_later_btn, "Позже", &box_font_label, BOX_COLORS_ACCENT);
    lv_obj_center(later_lbl);

    // Request body: clean prompt directly on canvas (NO grey card) + bottom decisions
    ui.request_body = plain_box(ui.request_overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.request_body, 0, BOX_SIZE_TOUCH);

    lv_obj_t *prompt_scroll = plain_box(ui.request_body, SCREEN_W - 24, 134);
    lv_obj_set_pos(prompt_scroll, 12, 2);
    lv_obj_add_flag(prompt_scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(prompt_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(prompt_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_top(prompt_scroll, 2, 0);
    lv_obj_set_style_pad_bottom(prompt_scroll, 8, 0);
    lv_obj_set_flex_flow(prompt_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(prompt_scroll, 9, 0);

    ui.request_prompt_title = box_title(prompt_scroll, "", &box_font_title, BOX_COLORS_TEXT);
    lv_obj_set_width(ui.request_prompt_title, SCREEN_W - 24);
    lv_obj_set_style_text_line_space(ui.request_prompt_title, -2, 0);
    lv_label_set_long_mode(ui.request_prompt_title, LV_LABEL_LONG_MODE_WRAP);

    ui.request_prompt_detail = box_text(prompt_scroll, "", &box_font_body, BOX_COLORS_MUTED);
    lv_obj_set_width(ui.request_prompt_detail, SCREEN_W - 24);
    lv_label_set_long_mode(ui.request_prompt_detail, LV_LABEL_LONG_MODE_WRAP);

    ui.request_actions_wrap = plain_box(ui.request_body, SCREEN_W - 24, BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.request_actions_wrap, 12, SCREEN_H - BOX_SIZE_TOUCH - 8 - BOX_SIZE_TOUCH);

    // Receipt view: centered check + heading + muted caption + bottom full-width primary button
    ui.request_receipt = plain_box(ui.request_overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.request_receipt, 0, BOX_SIZE_TOUCH);

    lv_obj_t *rc_stack = plain_box(ui.request_receipt, SCREEN_W - 24, 136);
    lv_obj_set_pos(rc_stack, 12, 0);
    lv_obj_set_flex_flow(rc_stack, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(rc_stack, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(rc_stack, 6, 0);
    box_icon(rc_stack, "check", BOX_REGULAR, BOX_COLORS_ACCENT);
    ui.receipt_heading = box_text(rc_stack, "Готово", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(ui.receipt_heading, SCREEN_W - 24);
    lv_obj_set_style_text_align(ui.receipt_heading, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ui.receipt_heading, LV_LABEL_LONG_MODE_WRAP);
    box_text(rc_stack, "Ответ отправлен", &box_font_body, BOX_COLORS_MUTED);

    lv_obj_t *home_btn = box_button(ui.request_receipt, "На главный экран", &box_font_control, BOX_PRIMARY);
    lv_obj_set_size(home_btn, SCREEN_W - 24, BOX_SIZE_TOUCH);
    lv_obj_set_pos(home_btn, 12, SCREEN_H - BOX_SIZE_TOUCH - 8 - BOX_SIZE_TOUCH);
    lv_obj_add_event_cb(home_btn, on_go_home, LV_EVENT_CLICKED, NULL);
    set_visible(ui.request_receipt, false);
    set_visible(ui.request_overlay, false);
}

void nearic_demo_ui_create(lv_obj_t *home_panel, const char *version, nearic_demo_wifi_cb_t on_wifi_change)
{
    memset(&ui, 0, sizeof(ui));
    ui.root = home_panel;
    ui.on_wifi_change = on_wifi_change;
    ui.last_minute = -1;
    ui.last_volume_shown = -1;
    if (version != NULL) {
        strncpy(ui.firmware_version, version, sizeof(ui.firmware_version) - 1);
    }

    // Fixed main underlay container (stays stationary while Settings sheet slides down over it)
    ui.main_layer = plain_box(home_panel, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(ui.main_layer, 0, 0);

    // Horizontal 3-page swipe pager inside main_layer: Home <-> Sessions <-> Questions
    ui.pager = lv_tileview_create(ui.main_layer);
    lv_obj_set_size(ui.pager, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_opa(ui.pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ui.pager, 0, 0);
    lv_obj_set_scrollbar_mode(ui.pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(ui.pager, on_pager_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(ui.pager, on_pager_scroll, LV_EVENT_SCROLL, NULL);

    ui.tile_home = lv_tileview_add_tile(ui.pager, 0, 0, LV_DIR_RIGHT);
    ui.tile_sessions = lv_tileview_add_tile(ui.pager, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    ui.tile_questions = lv_tileview_add_tile(ui.pager, 2, 0, LV_DIR_LEFT);
    lv_obj_remove_flag(ui.tile_home, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.tile_sessions, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.tile_questions, LV_OBJ_FLAG_SCROLLABLE);

    // --- Tile 0: Home (exact AgentHomeFlow layout) ---
    lv_obj_t *sess_btn = plain_box(ui.tile_home, 105, 36);
    lv_obj_set_pos(sess_btn, 12, 0);
    lv_obj_add_flag(sess_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sess_btn, on_go_sessions, LV_EVENT_CLICKED, NULL);
    ui.home_session_label = box_text(sess_btn, "3 сессии", &box_font_label, BOX_COLORS_MUTED);
    lv_obj_set_pos(ui.home_session_label, 0, 9);

    lv_obj_t *clock_btn = plain_box(ui.tile_home, 72, 34);
    lv_obj_set_pos(clock_btn, 124, 0);
    lv_obj_add_flag(clock_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(clock_btn, on_clock_clicked, LV_EVENT_CLICKED, NULL);
    ui.home_clock_label = box_text(clock_btn, "--:--", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(ui.home_clock_label, 72);
    lv_obj_set_style_text_align(ui.home_clock_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(ui.home_clock_label, 0, 7);

    ui.home_status_wrap = plain_box(ui.tile_home, 108, 32);
    lv_obj_set_pos(ui.home_status_wrap, SCREEN_W - 12 - 108, 0);

    // Center hero slot (y=32..187, h=155): tap opens Sessions, swipe chains to pager
    lv_obj_t *hero_btn = plain_box(ui.tile_home, 184, 155);
    lv_obj_set_pos(hero_btn, (SCREEN_W - 184) / 2, 32);
    lv_obj_add_flag(hero_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hero_btn, on_hero_clicked, LV_EVENT_CLICKED, NULL);
    ui.hero_img = lv_image_create(hero_btn);
    lv_obj_remove_flag(ui.hero_img, LV_OBJ_FLAG_CLICKABLE);
    nearic_hero_player_init(ui.hero_img);

    // Right-edge orb layer (full-screen non-clickable so pulse rings & badges never clip)
    ui.orb_wrap = plain_box(ui.tile_home, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(ui.orb_wrap, 0, 0);
    lv_obj_remove_flag(ui.orb_wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui.orb_wrap, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    // Bottom status bar (bottom: 5px, height: 46px -> y=189)
    ui.slot_wrap = plain_box(ui.tile_home, SCREEN_W - 24, 46);
    lv_obj_set_pos(ui.slot_wrap, 12, SCREEN_H - 5 - 46);

    // --- Tile 1: Sessions ---
    build_page_headline(ui.tile_sessions, "Сессии", &ui.sessions_clock_label, &ui.sessions_status_wrap);
    ui.sessions_list = plain_box(ui.tile_sessions, SCREEN_W, SCREEN_H - 36 - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.sessions_list, 0, 36);
    lv_obj_add_flag(ui.sessions_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.sessions_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.sessions_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_top(ui.sessions_list, 4, 0);
    lv_obj_set_flex_flow(ui.sessions_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.sessions_list, 0, 0);

    // --- Tile 2: Questions ---
    build_page_headline(ui.tile_questions, "Вопросы", &ui.questions_clock_label, &ui.questions_status_wrap);
    ui.questions_list = plain_box(ui.tile_questions, SCREEN_W, SCREEN_H - 36 - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.questions_list, 0, 36);
    lv_obj_add_flag(ui.questions_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui.questions_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.questions_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_top(ui.questions_list, 4, 0);
    lv_obj_set_flex_flow(ui.questions_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(ui.questions_list, 0, 0);

    // Bottom page dots (hidden on Home, visible on Sessions & Questions)
    ui.page_dots_wrap = plain_box(ui.main_layer, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui.page_dots_wrap, 0, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_remove_flag(ui.page_dots_wrap, LV_OBJ_FLAG_CLICKABLE);
    set_visible(ui.page_dots_wrap, false);

    // Screen overlays live inside main_layer so Settings sheet always slides down over any screen
    build_overlays(ui.main_layer);
    nearic_conversation_ui_create(ui.main_layer, ui.sessions_list, ui.questions_list);

    // Top-down Settings overlay sheet (highest z-order sibling above main_layer)
    ui.settings_sheet = plain_box(home_panel, SCREEN_W, SCREEN_H);
    build_settings_sheet();

    ui.effective_mode = NEARIC_DEMO_MODE_IDLE;
    refresh_connection_badges();
    update_hero_pose_and_motion(ui.effective_mode, false);
    rebuild_home_dynamic();
    rebuild_page_dots();
    rebuild_sessions();
    rebuild_questions();
    rebuild_request(false, NULL);

    bind_pointer_indev(find_pointer_indev());
    ui.gesture_timer = lv_timer_create(settings_gesture_tick, 16, NULL);
    lv_timer_create(ui_tick, 35, NULL);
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
        refresh_connection_badges();
        update_hero_pose_and_motion(ui.effective_mode, nearic_audio_player_is_playing());
        rebuild_home_dynamic();
        rebuild_page_dots();
        rebuild_sessions();
        rebuild_questions();
        if (ui.overlay == OVERLAY_CHAT) {
            rebuild_chat();
        }
    }
}

void nearic_demo_ui_hide_overlays(void)
{
    nearic_conversation_ui_close();
    ui.sheet_drag = SHEET_DRAG_NONE;
    if (ui.settings_sheet != NULL &&
        (ui.settings_open || !lv_obj_has_flag(ui.settings_sheet, LV_OBJ_FLAG_HIDDEN))) {
        close_settings_sheet(false);
    }
    if (ui.overlay != OVERLAY_NONE) {
        show_overlay(OVERLAY_NONE);
    }
}
