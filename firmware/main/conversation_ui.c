#include "conversation_ui.h"

#include <stdio.h>
#include <string.h>
#include "ext_ram.h"
#include "ui_layout.h"
#include "session_ui.h"
#include "esp_timer.h"
#include "voice_stream_client.h"

LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_badge)
LV_FONT_DECLARE(box_font_label)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_control)

/* WSS pushes conversation.changed, so a healthy connection needs no periodic full page.
 * REFRESH_MS is the retry period without a page, for a lost reply or an outstanding action.
 * RECONCILE_MS is the slow check for a missed push. */
enum { WIDTH = 320, HEIGHT = 240, PAD = 12, INNER = WIDTH - 2 * PAD, REFRESH_MS = 4000, RECONCILE_MS = 30000 };
typedef enum { LISTS, CHAT, QUESTION } screen_t;

/* Just the current page. All addresses are copied, never pointers into a previous page.
 * LVGL tasks only, never an ISR or flash write, so the state lives in PSRAM. */
static EXT_RAM_BSS_ATTR struct {
    lv_obj_t *sessions, *questions;
    nearic_session_chat_t chat;
    nearic_session_audio_t audio;
    bool audio_open, reset_sessions;
    nearic_request_ui_t *request;
    box_voice_bar_t voice_bar;
    lv_obj_t *first_option, *jump;
    unsigned option_count;
    bool at_options;
    nearic_conversation_summary_t home;
    nearic_answer_target_t target;
    cJSON *page;
    /* The page the visible rows and bubbles were built from: their event data points into it, so it
     * stays alive until the next rebuild even when a newer page has already replaced view.page. */
    cJSON *shown;
    /* A touch, drag or scroll is in progress: keep the widget under the finger, rebuild afterwards. */
    bool hold;
    uint32_t epoch, choices;
    uint64_t next_poll, get_deadline, action_deadline;
    screen_t screen;
    bool enabled, supported, dirty, reset_scroll, from_chat, loaded, stale;
    bool muted, recording, transcribing, pending_answer, reading, oversized;
    int session_offset, question_offset;
    char before[NEARIC_CONVERSATION_KEY], read_through[NEARIC_CONVERSATION_KEY];
    char get_id[37], action_id[37];
    const char *notice;
} view;

static const char *text(const cJSON *item, const char *name)
{
    return nearic_conversation_text(item, name);
}

static const cJSON *field(const cJSON *item, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(item, name);
}

static bool yes(const cJSON *item, const char *name)
{
    return cJSON_IsTrue(field(item, name));
}

static const char *session_status(const cJSON *item)
{
    const char *state = text(item, "state");
    if (!strcmp(state, "offline")) return "Нет связи с агентом";
    if (!strcmp(state, "error")) return "Ошибка агента";
    if (!strcmp(state, "waiting")) return "Ждёт ответа";
    if (!strcmp(state, "working")) return *text(item, "status") ? text(item, "status") : "В работе";
    return "Готово";
}

static const char *question_result(const cJSON *q)
{
    const char *state = text(q, "state");
    if (!strcmp(state, "accepted")) return "Ответ принят";
    if (!strcmp(state, "cancelled")) return "Вопрос отменён";
    if (!strcmp(state, "expired")) return "Время ответа истекло";
    if (!strcmp(state, "closed")) return "Вопрос закрыт";
    if (!strcmp(state, "unknown")) return "Доставка неизвестна";
    if (!strcmp(state, "sending")) return "Отправляю…";
    if (!strcmp(state, "delivered")) return "Ответ доставлен";
    if (!strcmp(state, "rejected")) return "Ответ отклонён";
    return NULL;
}

static bool closed(const cJSON *q)
{
    const char *state = text(q, "state");
    return !strcmp(state, "accepted") || !strcmp(state, "delivered") || !strcmp(state, "closed") ||
           !strcmp(state, "cancelled") || !strcmp(state, "expired");
}

/* Replace the current page without freeing the one the visible widgets still point into. */
static void replace_page(cJSON *next)
{
    if (view.page != NULL && view.page != view.shown) cJSON_Delete(view.page);
    view.page = next;
}

static void refresh(void)
{
    view.get_id[0] = 0;
    view.next_poll = 0;
    view.dirty = true;
}

static void navigate(screen_t next)
{
    if (view.screen == QUESTION) {
        view.first_option = view.jump = NULL;
        view.voice_bar = (box_voice_bar_t){0};
        set_visible(view.request->overlay, false);
        lv_obj_clean(view.request->scroll);
        lv_obj_clean(view.request->actions);
        lv_label_set_text(view.request->header, "");
    }
    view.audio_open = false;
    view.screen = next;
    view.action_id[0] = 0;
    view.pending_answer = view.reading = view.oversized = false;
    view.choices = 0;
    view.notice = NULL;
    view.before[0] = view.read_through[0] = 0;
    view.reset_scroll = true;
    view.loaded = false;
    refresh();
}

void nearic_conversation_ui_close(void)
{
    if (view.recording || view.transcribing) nearic_voice_conversation_finish(true);
    view.recording = view.transcribing = false;
    view.target = (nearic_answer_target_t){0};
    view.from_chat = false;
    navigate(LISTS);
    nearic_session_chat_stop_wave(&view.chat);
    if (view.chat.overlay) set_visible(view.chat.overlay, false);
    if (view.audio.overlay) set_visible(view.audio.overlay, false);
}

bool nearic_conversation_ui_visible(void)
{
    return view.screen != LISTS;
}

void nearic_conversation_ui_back(lv_event_t *e)
{
    (void)e;
    if (view.audio_open) {
        view.audio_open = false;
        set_visible(view.audio.overlay, false);
        return;
    }
    if (view.screen == QUESTION && view.from_chat) {
        if (view.recording || view.transcribing) nearic_voice_conversation_finish(true);
        view.recording = view.transcribing = false;
        view.target.question[0] = 0;
        view.from_chat = false;
        navigate(CHAT);
    } else nearic_conversation_ui_close();
}

static void open_item(lv_event_t *e)
{
    const cJSON *item = lv_event_get_user_data(e);
    if (!nearic_conversation_target(item, nearic_conversation_number(view.page, "revision"), &view.target)) return;
    view.from_chat = view.screen == CHAT;
    navigate(view.target.question[0] ? QUESTION : CHAT);
}

bool nearic_conversation_ui_open_active(void)
{
    nearic_recipient_t active;
    if (!nearic_conversation_snapshot(view.page, &active) || !active.session[0]) return false;
    view.target = (nearic_answer_target_t){.recipient = active};
    navigate(CHAT);
    return true;
}

static void page_list(lv_event_t *e)
{
    const intptr_t which = (intptr_t)lv_event_get_user_data(e);
    const bool sessions = which == 1 || which == -1;
    if (sessions) view.reset_sessions = true;
    int *offset = sessions ? &view.session_offset : &view.question_offset;
    *offset = which < 0 ? 0 : (int)nearic_conversation_number(view.page,
        sessions ? "nextSessionOffset" : "nextQuestionOffset");
    view.reset_scroll = true;
    refresh();
}

static void page_history(lv_event_t *e)
{
    const char *before = lv_event_get_user_data(e) ? text(view.page, "before") : "";
    if (strlen(before) >= sizeof(view.before)) return;
    strcpy(view.before, before);
    view.loaded = false;
    view.reset_scroll = true;
    refresh();
}

static uint64_t now(void)
{
    return esp_timer_get_time() / 1000;
}

static void action(nearic_conversation_request_t request)
{
    /* An automatic read receipt must never swallow a tap on the explicit selection. */
    if ((*view.action_id && !view.reading) || view.recording || view.transcribing) return;
    request.target = &view.target;
    view.target.recipient.revision = nearic_conversation_number(view.page, "revision");
    if (nearic_voice_conversation_send(view.epoch, &request, view.action_id)) {
        view.pending_answer = request.action == NEARIC_CONVERSATION_ANSWER;
        view.reading = request.action == NEARIC_CONVERSATION_READ;
        view.action_deadline = now() + 10000;
        if (view.reading) {
            strcpy(view.read_through, request.through);
            return;
        }
        view.notice = view.pending_answer ? "Отправляю…" : "Переключаю…";
    } else view.notice = "Нет связи с сервисом";
    view.dirty = true;
}

static void open_audio(lv_event_t *e)
{
    (void)e;
    if (view.screen != CHAT || !view.loaded || view.oversized ||
        !nearic_conversation_find(view.page, &view.target)) return;
    view.audio_open = true;
    view.dirty = true;
}

static void select_session(lv_event_t *e)
{
    (void)e;
    if (!view.audio_open || !yes(nearic_conversation_find(view.page, &view.target), "canSpeak")) return;
    action((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_SELECT});
}

static void send_choices(lv_event_t *e)
{
    (void)e;
    const cJSON *q = nearic_conversation_find(view.page, &view.target);
    if (!nearic_conversation_answerable(q) || view.pending_answer || view.recording || view.transcribing) return;
    nearic_conversation_request_t req = {.action = NEARIC_CONVERSATION_ANSWER};
    unsigned index = 0;
    const cJSON *option;
    cJSON_ArrayForEach(option, field(q, "options")) {
        if (index >= NEARIC_CONVERSATION_OPTIONS) return;
        if (view.choices & (1U << index)) req.option_ids[req.option_count++] = text(option, "id");
        ++index;
    }
    if (req.option_count) action(req);
}

static void choose(lv_event_t *e)
{
    const cJSON *q = nearic_conversation_find(view.page, &view.target);
    if (view.pending_answer || view.recording || view.transcribing || !nearic_conversation_answerable(q)) return;
    const unsigned i = (uintptr_t)lv_event_get_user_data(e);
    if (i >= NEARIC_CONVERSATION_OPTIONS) return;
    const uint32_t bit = 1U << i;
    if (yes(q, "multiple")) view.choices ^= bit;
    else view.choices = view.choices == bit ? 0 : bit;
    view.dirty = true;
}

static void direct_answer(lv_event_t *e)
{
    if (view.pending_answer || view.recording || view.transcribing) return;
    view.choices = 1U << (uintptr_t)lv_event_get_user_data(e);
    send_choices(e);
}

static void dictate(lv_event_t *e)
{
    (void)e;
    const cJSON *q = nearic_conversation_find(view.page, &view.target);
    if (!nearic_conversation_answerable(q) || !yes(q, "allowText") || view.pending_answer ||
        view.muted || view.recording || view.transcribing) return;
    if (nearic_voice_conversation_dictate(view.epoch, &view.target)) {
        view.recording = true;
        view.notice = NULL;
    } else view.notice = "Микрофон недоступен";
    view.dirty = true;
}

static void stop_dictation(lv_event_t *e)
{
    (void)e;
    if (!view.recording) return;
    if (nearic_voice_conversation_finish(true)) {
        view.recording = false;
        view.transcribing = false;
        view.notice = NULL;
        /* Defer rebuild to the next tick so bar.stop is never destroyed inside its own click callback. */
        view.dirty = true;
    }
}

static lv_obj_t *line(lv_obj_t *box, const char *label, const lv_font_t *font, uint32_t color, bool wrap)
{
    lv_obj_t *obj = box_text(box, label, font, color);
    lv_obj_set_width(obj, lv_pct(100));
    if (!wrap) lv_obj_set_height(obj, lv_font_get_line_height(font));
    lv_label_set_long_mode(obj, wrap ? LV_LABEL_LONG_MODE_WRAP : LV_LABEL_LONG_MODE_DOTS);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, const char *label, box_variant_t style,
                        lv_event_cb_t cb, void *data)
{
    lv_obj_t *control = box_button(parent, label, &box_font_control, style);
    lv_obj_set_width(control, lv_pct(100));
    /* Quiet buttons page through scrolling lists and the chat history. */
    if (style == BOX_QUIET) box_pressed_fill(control, BOX_COLORS_SURFACE);
    lv_obj_add_event_cb(control, cb, LV_EVENT_CLICKED, data);
    return control;
}

/* Compact UTC connection time distinguishes repeated titles. Never use display text as an ID. */
static void connected(const cJSON *session, char when[24])
{
    const char *iso = text(session, "connectedAt");
    if (strlen(iso) >= 16)
        snprintf(when, 24, "%.2s.%.2s %.5s", iso + 8, iso + 5, iso + 11);
    else snprintf(when, 24, "%.8s", text(session, "sessionId"));
}

static const char *title_for(const cJSON *session)
{
    if (*text(session, "title")) return text(session, "title");
    if (*text(session, "application")) return text(session, "application");
    return "Сессия";
}

static nearic_session_title_t session_title(const cJSON *item)
{
    return (nearic_session_title_t){
        .application = *text(item, "title") ? text(item, "application") : NULL,
        .title = title_for(item)
    };
}

static bool is_active(const cJSON *item)
{
    return item && !strcmp(text(view.page, "activeSessionId"), text(item, "sessionId")) &&
           nearic_conversation_number(view.page, "activeGeneration") == nearic_conversation_number(item, "generation");
}

static void session_row(lv_obj_t *list, const cJSON *item)
{
    // Another page can contain an identical title, outside this snapshot.
    const bool paged = view.session_offset || nearic_conversation_number(view.page, "nextSessionOffset");
    bool distinguish = paged || !*text(item, "title");
    bool same_minute = false;
    const cJSON *other;
    cJSON_ArrayForEach(other, field(view.page, "sessions")) {
        if (strcmp(text(item, "sessionId"), text(other, "sessionId")) &&
            !strcmp(title_for(other), title_for(item)) &&
            !strcmp(text(item, "application"), text(other, "application"))) {
            distinguish = true;
            if (!strncmp(text(item, "connectedAt"), text(other, "connectedAt"), 16))
                same_minute = true;
        }
    }
    const char *state = text(item, "state");
    const char *status = session_status(item);
    const bool available = yes(item, "canSpeak");
    if (!strcmp(state, "waiting")) status = "Есть вопрос";
    else if (!strcmp(state, "idle") || !strcmp(state, "done"))
        status = available ? "Нет задач" : "Недоступна для голоса";
    else if (!available && !*state) status = "Недоступна для голоса";
    char when[24];
    if (distinguish) {
        connected(item, when);
        if ((paged || same_minute) && strlen(text(item, "connectedAt")) >= 16) {
            size_t n = strlen(when);
            snprintf(when + n, sizeof(when) - n, " %.6s", text(item, "sessionId"));
        }
    }
    nearic_session_entry_t entry = {
        .name = session_title(item), .status = status, .connected = distinguish ? when : NULL,
        .unread = nearic_conversation_number(item, "unread"), .active = is_active(item), .online = available
    };
    nearic_session_row(list, entry, open_item, (void *)item);
}

static void question_row(lv_obj_t *parent, const cJSON *item)
{
    lv_obj_t *row = box_row(parent);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_bg_color(row, lv_color_hex(BOX_COLORS_SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_pad_hor(row, PAD, 0);
    lv_obj_set_style_pad_ver(row, 8, 0);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_add_event_cb(row, open_item, LV_EVENT_CLICKED, (void *)item);
    lv_obj_t *body = box_stack(row);
    lv_obj_set_style_pad_gap(body, 3, 0);
    lv_obj_set_flex_grow(body, 1);
    line(body, text(item, "title"), &box_font_heading, BOX_COLORS_TEXT, true);
    lv_obj_t *detail = line(body, "", &box_font_label, BOX_COLORS_MUTED, false);
    const char *result = question_result(item);
    lv_label_set_text_fmt(detail, "%s%s%s", result ? result : "", result ? " · " : "", text(item, "sessionTitle"));
    const uint32_t unread = nearic_conversation_number(item, "unread");
    if (unread) box_badge(row, unread, 99, BOX_BADGE_ACCENT, false, false, &box_font_badge);
    box_icon(row, "next", BOX_SMALL, BOX_COLORS_MUTED);
}

static void rebuild_list(lv_obj_t *list, bool sessions)
{
    const int y = lv_obj_get_scroll_y(list);
    lv_obj_clean(list);
    if (sessions ? view.session_offset : view.question_offset)
        button(list, "В начало", BOX_QUIET, page_list, (void *)(intptr_t)(sessions ? -1 : -2));
    const cJSON *item;
    if (sessions) {
        const cJSON *items = field(view.page, "sessions");
        // Reorder only inside this service page. Cursors stay in service order.
        cJSON_ArrayForEach(item, items) if (is_active(item)) session_row(list, item);
        cJSON_ArrayForEach(item, items) if (!is_active(item)) session_row(list, item);
    } else {
        cJSON_ArrayForEach(item, field(view.page, "questions")) {
            if (!closed(item)) question_row(list, item);
        }
    }
    if (nearic_conversation_number(view.page, sessions ? "nextSessionOffset" : "nextQuestionOffset"))
        button(list, "Дальше", BOX_QUIET, page_list, (void *)(intptr_t)(sessions ? 1 : 2));
    if (!lv_obj_get_child_count(list)) {
        const char *label = view.oversized ? "Откройте список в кабинете" : !view.supported ? "Разговоры недоступны"
            : !view.page ? "Загружаю…"
            : sessions ? "Подключите чат через Nearic" : "Нет открытых вопросов";
        lv_obj_t *hint = line(list, label, &box_font_body, BOX_COLORS_MUTED, true);
        lv_obj_set_style_pad_top(hint, 48, 0);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    }
    bool reset = sessions ? view.reset_sessions : view.reset_scroll;
    lv_obj_scroll_to_y(list, reset ? 0 : y, LV_ANIM_OFF);
}

static void message_bubble(const cJSON *msg)
{
    if (strcmp(text(msg, "sessionId"), view.target.recipient.session) || !*text(msg, "text")) return;
    nearic_session_bubble(view.chat.list, text(msg, "text"), nearic_conversation_own_message(msg),
                          false, NULL, NULL, BOX_COLORS_ACCENT);
}

static void question_bubble(const cJSON *q)
{
    if (strcmp(text(q, "sessionId"), view.target.recipient.session) ||
        nearic_conversation_number(q, "generation") != view.target.recipient.generation) return;
    const char *result = question_result(q);
    lv_obj_t *bubble = nearic_session_bubble(view.chat.list, text(q, "title"), false, true,
                                              result ? result : "Ответить", "next", BOX_COLORS_ACCENT);
    lv_obj_add_event_cb(bubble, open_item, LV_EVENT_CLICKED, (void *)q);
    if (*text(q, "answer"))
        nearic_session_bubble(view.chat.list, text(q, "answer"), true, false, NULL, NULL, BOX_COLORS_ACCENT);
}

static void render_chat(const cJSON *session)
{
    if (!view.loaded) {
        line(view.chat.list, "Загружаю…", &box_font_body, BOX_COLORS_MUTED, false);
        return;
    }
    if (!session && field(view.page, "currentSession")) {
        line(view.chat.list, "Сессия недоступна", &box_font_heading, BOX_COLORS_MUTED, true);
        return;
    }
    if (*text(view.page,"before")) button(view.chat.list, "Ранее", BOX_QUIET, page_history, (void *)1);
    /* The service returns messages in conversation order and the latest questions first. */
    const cJSON *questions = field(view.page, "questions");
    const cJSON *q = !*view.before && questions && questions->child ? questions->child->prev : NULL;
    const cJSON *msg;
    cJSON_ArrayForEach(msg, field(view.page,"messages")) {
        while (q && strcmp(text(q, "createdAt"), text(msg, "createdAt")) <= 0) {
            question_bubble(q);
            q = q == questions->child ? NULL : q->prev;
        }
        message_bubble(msg);
    }
    while (q) {
        question_bubble(q);
        q = q == questions->child ? NULL : q->prev;
    }
    if (*view.before) button(view.chat.list, "К последним", BOX_QUIET, page_history, NULL);
    if (!*view.before && !strcmp(text(session, "state"), "working"))
        nearic_session_activity(view.chat.list, session_status(session));
    if (!lv_obj_get_child_count(view.chat.list))
        line(view.chat.list, "Пока нет сообщений", &box_font_body, BOX_COLORS_MUTED, false);
    if (view.notice && !view.audio_open)
        line(view.chat.list, view.notice, &box_font_body, BOX_COLORS_WARNING, false);
}

static void update_jump(lv_event_t *event)
{
    (void)event;
    if (!view.jump) return;
    lv_obj_t *scroll = view.request->scroll;
    bool at_options = lv_obj_get_scroll_bottom(scroll) <= 1 ||
                      lv_obj_get_scroll_y(scroll) >= lv_obj_get_y(view.first_option) - 1;
    if (view.at_options == at_options) return;
    view.at_options = at_options;
    lv_obj_t *label = lv_obj_get_child(view.jump, 0);
    if (at_options) lv_label_set_text(label, "К вопросу");
    else lv_label_set_text_fmt(label, "Варианты · %u", view.option_count);
    lv_obj_set_style_bg_color(view.jump, lv_color_hex(at_options ? BOX_COLORS_ACTION : BOX_COLORS_ACCENT), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(at_options ? BOX_COLORS_ON_ACTION : BOX_COLORS_ON_ACCENT), 0);
}

static void jump_to_options(lv_event_t *event)
{
    (void)event;
    if (!view.first_option) return;
    nearic_request_ui_scroll(view.request, view.at_options ? 0 : lv_obj_get_y(view.first_option));
    update_jump(NULL);
}

static void add_option(const cJSON *opt, unsigned i)
{
    const bool selected = (view.choices & (1U << i)) != 0;
    lv_obj_t *row = box_row(view.request->scroll);
    if (i == 0) view.first_option = row;
    lv_obj_set_width(row, INNER);
    lv_obj_set_style_min_height(row, BOX_SIZE_TOUCH, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_ver(row, BOX_SPACE_COMPACT, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(selected ? BOX_COLORS_ACCENT : BOX_COLORS_LINE), 0);
    box_pressed_fill(row, BOX_COLORS_SURFACE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, choose, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    lv_obj_t *marker = plain_box(row, 21, lv_font_get_line_height(&box_font_body));
    lv_obj_remove_flag(marker, LV_OBJ_FLAG_CLICKABLE);
    if (selected) lv_obj_center(box_icon(marker, "check", BOX_SMALL, BOX_COLORS_ACCENT));
    else {
        lv_obj_t *index = box_text(marker, "", &box_font_label, BOX_COLORS_MUTED);
        lv_label_set_text_fmt(index, "%u", i + 1);
        lv_obj_center(index);
    }
    lv_obj_t *labels = box_stack(row);
    lv_obj_set_flex_grow(labels, 1);
    lv_obj_set_style_pad_gap(labels, 4, 0);
    line(labels, text(opt, "label"), &box_font_body, selected ? BOX_COLORS_ACCENT : BOX_COLORS_TEXT, true);
    if (*text(opt, "description")) line(labels, text(opt, "description"), &box_font_label, BOX_COLORS_MUTED, true);
}

static bool is_compact_pair(const cJSON *q, unsigned count)
{
    if (count != 2 || yes(q, "multiple") || yes(q, "allowText")) return false;
    const cJSON *options = field(q, "options");
    const cJSON *a = cJSON_GetArrayItem(options, 0), *b = cJSON_GetArrayItem(options, 1);
    return !*text(a, "description") && !*text(b, "description") &&
           nearic_request_ui_fits(text(a, "label"), text(b, "label"));
}

static void render_options(const cJSON *q, unsigned count)
{
    if (!count) return;
    line(view.request->scroll, yes(q, "multiple") ? "Можно выбрать несколько" : "Выберите один вариант",
         &box_font_label, BOX_COLORS_MUTED, true);
    unsigned i = 0;
    const cJSON *opt;
    cJSON_ArrayForEach(opt, field(q, "options")) add_option(opt, i++);
}

static void render_choice_actions(const cJSON *q, unsigned count)
{
    nearic_request_ui_t *ui = view.request;
    const bool allow_text = yes(q, "allowText"), multiple = yes(q, "multiple");
    if (is_compact_pair(q, count)) {
        const cJSON *options = field(q, "options");
        const cJSON *a = cJSON_GetArrayItem(options, 0), *b = cJSON_GetArrayItem(options, 1);
        box_decisions_t pair = nearic_request_ui_pair(ui, text(a, "label"), text(b, "label"));
        lv_obj_add_event_cb(pair.secondary, direct_answer, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(pair.primary, direct_answer, LV_EVENT_CLICKED, (void *)1);
        return;
    }

    lv_obj_t *actions = box_row(ui->actions);
    lv_obj_set_size(actions, INNER, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
    if (allow_text) {
        lv_obj_t *mic = button(actions, "Записать", count ? BOX_SECONDARY : BOX_TINTED, dictate, NULL);
        lv_obj_set_width(mic, count ? 138 : INNER);
        const uint32_t color = count ? BOX_COLORS_ON_ACTION : BOX_COLORS_ACCENT;
        if (!box_action_icon(mic, "mic", true, color)) box_action_icon(mic, "wave", true, color);
        if (view.muted) lv_obj_add_state(mic, LV_STATE_DISABLED);
    }
    if (!count) return;
    char caption[48];
    lv_obj_t *right;
    if (view.choices) {
        if (multiple) snprintf(caption, sizeof(caption), "Отправить (%d)", __builtin_popcount(view.choices));
        right = button(actions, multiple ? caption : "Отправить", BOX_PRIMARY, send_choices, NULL);
    } else {
        // With a single short option there may be nowhere to scroll.
        lv_obj_update_layout(ui->scroll);
        if (lv_obj_get_scroll_y(ui->scroll) + lv_obj_get_scroll_bottom(ui->scroll) <= 1) {
            right = button(actions, "Отправить", BOX_SECONDARY, send_choices, NULL);
            lv_obj_add_state(right, LV_STATE_DISABLED);
        } else {
            snprintf(caption, sizeof(caption), "Варианты · %u", count);
            view.option_count = count;
            view.at_options = false;
            right = view.jump = button(actions, caption, BOX_PRIMARY, jump_to_options, NULL);
        }
    }
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_style_pad_hor(right, BOX_SPACE_COMPACT, 0);
}

static void render_voice_bar(nearic_request_ui_t *ui)
{
    view.voice_bar = box_voice_bar(ui->actions);
    lv_obj_set_size(view.voice_bar.row, INNER, BOX_SIZE_TOUCH);
    lv_obj_center(view.voice_bar.row);
    lv_obj_remove_flag(view.voice_bar.open, LV_OBJ_FLAG_CLICKABLE);
    if (view.voice_bar.stop) {
        lv_obj_set_ext_click_area(view.voice_bar.stop, 8);
        lv_obj_add_event_cb(view.voice_bar.stop, stop_dictation, LV_EVENT_CLICKED, NULL);
    }
}

static void sync_voice_bar_levels(void)
{
    if (view.screen != QUESTION || !view.recording || !view.voice_bar.row) return;
    nearic_presence_state_t vst = NEARIC_PRESENCE_SLEEP;
    uint8_t mic_levels[BOX_VOICE_BARS] = {0};
    if (nearic_voice_stream_client_get_ui_state(&vst, NULL, NULL, mic_levels) &&
        vst == NEARIC_PRESENCE_LISTEN) {
        box_voice_bar_set_levels(&view.voice_bar, mic_levels);
    }
}

static void render_question(const cJSON *q)
{
    nearic_request_ui_t *ui = view.request;
    int32_t y = view.reset_scroll ? 0 : lv_obj_get_scroll_y(ui->scroll);
    view.jump = view.first_option = NULL;
    view.voice_bar = (box_voice_bar_t){0};
    set_visible(ui->overlay, true);
    if (!view.loaded || !q) {
        const char *info = view.oversized ? "Откройте вопрос в кабинете" :
                           !view.loaded ? "Загружаю…" : "Вопрос недоступен";
        nearic_request_ui_prompt(ui, "Вопрос", info, "");
        nearic_request_ui_scroll(ui, 0);
        return;
    }
    const char *session = text(q, "sessionTitle");
    if (!*session) session = "Вопрос";
    const char *result = question_result(q);
    const char *state = text(q, "state");
    if (!strcmp(state, "accepted") || !strcmp(state, "delivered")) {
        /* delivered is final: the service has passed the answer to the agent session. */
        nearic_request_ui_receipt(ui, session, result, !strcmp(state, "accepted") ?
                                  "Агент получил ваш ответ" : "Ответ передан агенту");
        return;
    }

    nearic_request_ui_prompt(ui, session, text(q, "title"), text(q, "context"));
    nearic_answer_target_t target = view.target;
    target.question[0] = 0;
    const char *app = text(nearic_conversation_find(view.page, &target), "application");
    if (*app && strcmp(app, session)) lv_label_set_text_fmt(ui->header, "%s · %s", app, session);

    const bool recording = view.recording && !closed(q);
    const bool sending = !closed(q) && (view.transcribing || view.pending_answer || !strcmp(state, "sending"));
    set_visible(ui->later, !recording && !sending);

    const unsigned count = cJSON_GetArraySize(field(q, "options"));
    const bool supported_form = count <= NEARIC_CONVERSATION_OPTIONS && (count || yes(q, "allowText"));
    const bool can_answer = nearic_conversation_answerable(q) && !recording && !sending && supported_form;
    const bool compact_pair = is_compact_pair(q, count);

    if (*text(q, "answer"))
        line(ui->scroll, text(q, "answer"), &box_font_body, BOX_COLORS_ACCENT, true);
    if (can_answer) {
        const char *notice = view.notice ? view.notice : result;
        if (view.muted && yes(q, "allowText")) notice = "Микрофон отключён";
        if (notice) line(ui->scroll, notice, &box_font_label, BOX_COLORS_WARNING, true);
    }
    if ((can_answer || recording || sending) && supported_form && !compact_pair)
        render_options(q, count);

    if (recording) {
        render_voice_bar(ui);
    } else if (can_answer) {
        render_choice_actions(q, count);
    } else {
        const char *info = sending
            ? (view.notice ? view.notice : "Отправляю…")
            : (result ? result : view.notice ? view.notice : "Ответьте в приложении");
        lv_obj_t *status = line(ui->actions, info, &box_font_control, BOX_COLORS_MUTED, true);
        lv_obj_align(status, LV_ALIGN_LEFT_MID, 0, 0);
    }
    nearic_request_ui_scroll(ui, y);
    update_jump(NULL);
}

static void render_overlay(void)
{
    const int y = lv_obj_get_scroll_y(view.chat.list);
    const bool at_end = lv_obj_get_scroll_bottom(view.chat.list) <= 2;
    lv_obj_clean(view.chat.list);
    set_visible(view.audio.overlay, false);
    if (view.screen != CHAT) {
        nearic_session_chat_stop_wave(&view.chat);
        lv_obj_add_flag(view.chat.overlay, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(view.chat.title, "");
        if (view.screen == QUESTION) render_question(nearic_conversation_find(view.page, &view.target));
        return;
    }
    lv_obj_remove_flag(view.chat.overlay, LV_OBJ_FLAG_HIDDEN);
    const cJSON *item = nearic_conversation_find(view.page, &view.target);
    nearic_session_title_t title = session_title(item);
    if (!item && !strcmp(view.target.recipient.session, text(view.page, "activeSessionId")) &&
        *text(view.page, "activeTitle")) title.title = text(view.page, "activeTitle");
    const bool active = is_active(item);
    const bool available = yes(item, "canSpeak");
    nearic_session_chat_header(&view.chat, title, active, available);
    if (view.oversized) line(view.chat.list, "Этот текст слишком длинный для BOX. Откройте чат в кабинете.",
                             &box_font_body, BOX_COLORS_MUTED, true);
    else render_chat(item);
    if (!item || !view.loaded || view.oversized) view.audio_open = false;
    if (view.audio_open) {
        nearic_session_audio_show(&view.audio, title, active, available, view.notice);
        if (*view.action_id && !view.reading) lv_obj_add_state(view.audio.activate, LV_STATE_DISABLED);
        else lv_obj_remove_state(view.audio.activate, LV_STATE_DISABLED);
        set_visible(view.audio.overlay, true);
    }
    lv_obj_update_layout(view.chat.list);
    bool latest = !*view.before && (view.reset_scroll || at_end);
    lv_obj_scroll_to_y(view.chat.list, latest ? LV_COORD_MAX : view.reset_scroll ? 0 : y, LV_ANIM_OFF);
}

static void summarize(void)
{
    view.home = (nearic_conversation_summary_t){
        .sessions = nearic_conversation_number(view.page, "totalSessions"),
        .questions = nearic_conversation_number(view.page, "totalQuestions"),
        .unread = nearic_conversation_number(view.page, "totalUnread"),
        .title = text(view.page, "activeTitle"), .status = ""
    };
    const cJSON *item = field(view.page, "activeSession");
    if (!cJSON_IsObject(item)) {
        item = NULL;
        cJSON_ArrayForEach(item, field(view.page, "sessions")) {
            if (*text(view.page, "activeSessionId") && is_active(item)) break;
        }
    }
    if (cJSON_IsObject(item)) {
        view.home.title = title_for(item);
        view.home.working = !strcmp(text(item, "state"), "working");
        view.home.waiting = !strcmp(text(item, "state"), "waiting");
        if (!yes(item, "canSpeak")) view.home.status = "Сессия недоступна";
        else if (view.home.working || view.home.waiting) view.home.status = session_status(item);
    }
    if (view.notice && view.screen == LISTS) view.home.status = view.notice;
    else if (!view.supported) view.home.status = "Разговоры недоступны";
    else if (!view.page) view.home.status = "Загружаю…";
    else if (!view.home.sessions) view.home.status = "Подключите чат через Nearic";
    else if (!*view.home.title) view.home.status = "Выберите сессию";
}

const nearic_conversation_summary_t *nearic_conversation_ui_summary(void)
{
    return &view.home;
}

void nearic_conversation_ui_set_gesture(bool active)
{
    if (view.hold == active) return;
    view.hold = active;
    nearic_session_pause_decor(view.chat.wave, active);
    nearic_session_pause_decor(view.chat.list, active);
}

bool nearic_conversation_ui_rebuild_pending(void)
{
    return view.dirty;
}

void nearic_conversation_ui_create(lv_obj_t *parent, lv_obj_t *sessions, lv_obj_t *questions,
                                   nearic_request_ui_t *request)
{
    view.request = request;
    lv_obj_add_event_cb(request->scroll, update_jump, LV_EVENT_SCROLL, NULL);
    view.sessions = sessions;
    view.questions = questions;
    nearic_session_chat_create(&view.chat, parent, nearic_conversation_ui_back, open_audio);
    nearic_session_audio_create(&view.audio, view.chat.overlay, nearic_conversation_ui_back, select_session);
    summarize();
}

/* Never move the read boundary while the owner is on the list, another page, or in settings. */
static void mark_visible(void)
{
    /* A page that is not rendered yet (held during a gesture) has not been seen. */
    if (view.dirty || view.screen != CHAT || view.audio_open || !view.loaded || *view.before || *view.action_id ||
        (field(view.page, "currentSession") && !nearic_conversation_find(view.page, &view.target)) ||
        lv_obj_get_scroll_bottom(view.chat.list) > 2) return;
    const char *through = text(view.page, "lastFinalId");
    if (*through && strlen(through) < sizeof(view.read_through) && strcmp(through, view.read_through))
        action((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_READ, .through = through});
}

/* Keep the short period until the first page, and while an action, an answer or a
 * transcription has no final state yet. Otherwise rely on conversation.changed. */
static bool is_settling(void)
{
    return !view.page || *view.action_id || view.pending_answer || view.transcribing || view.oversized;
}

static void handle_page(cJSON *page)
{
    if (!*view.get_id || strcmp(text(page, "requestId"), view.get_id)) {
        cJSON_Delete(page);
        return;
    }
    view.get_id[0] = 0;
    cJSON_DeleteItemFromObjectCaseSensitive(page, "requestId");
    if (view.loaded && cJSON_Compare(page, view.page, true)) {
        cJSON_Delete(page);
        view.next_poll = now() + (is_settling() ? REFRESH_MS : RECONCILE_MS);
        return;
    }
    if (view.screen == QUESTION) {
        const cJSON *q = nearic_conversation_find(page, &view.target);
        const cJSON *previous = nearic_conversation_find(view.page, &view.target);
        const cJSON *options = field(q, "options"), *prior_options = field(previous, "options");
        if (((options || prior_options) && !cJSON_Compare(options, prior_options, true)) ||
            yes(q, "multiple") != yes(previous, "multiple")) {
            view.choices = 0;
            view.reset_scroll = true;
        }
        if (q && question_result(q)) {
            view.pending_answer = false;
            view.notice = NULL;
        }
    }
    replace_page(page);
    view.loaded = view.dirty = true;
    view.oversized = false;
    view.next_poll = now() + (is_settling() ? REFRESH_MS : RECONCILE_MS);
}

static void handle_result(cJSON *result)
{
    const char *id = text(result, "requestId");
    const char *error = text(result, "error");
    if (*view.action_id && !strcmp(id, view.action_id)) {
        view.action_id[0] = 0;
        if (*error) {
            view.notice = !strcmp(error, "conflict") ? "Данные изменились" : "Не удалось. Проверьте связь";
            view.pending_answer = false;
        } else if (view.pending_answer) {
            view.notice = !strcmp(text(result, "outcome"), "unknown") ? "Доставка неизвестна" : "Отправляю…";
        } else {
            if (!view.reading) view.audio_open = false;
            view.notice = NULL;
        }
        view.reading = false;
        refresh();
    }
    if (!strcmp(error, "too_large") && *view.get_id && !strcmp(view.get_id, id)) {
        if (view.recording || view.transcribing) nearic_voice_conversation_finish(true);
        view.recording = view.transcribing = false;
        view.loaded = false;
        view.get_id[0] = 0;
        view.oversized = view.dirty = true;
        view.next_poll = now() + REFRESH_MS;
    } else if (!strcmp(error, "access_denied") || (*view.get_id && !strcmp(id, view.get_id) && *error)) {
        nearic_conversation_ui_close();
        replace_page(NULL);
        view.session_offset = view.question_offset = 0;
        view.reset_sessions = true;
        view.notice = "Разговор недоступен";
        view.next_poll = now() + REFRESH_MS;
    }
    cJSON_Delete(result);
}

bool nearic_conversation_ui_tick(bool enabled, bool foreground)
{
    nearic_conversation_update_t update;
    nearic_voice_conversation_poll(&update);
    if (update.epoch != view.epoch || update.supported != view.supported || enabled != view.enabled) {
        bool uncertain = view.pending_answer || view.transcribing;
        nearic_conversation_ui_close();
        replace_page(NULL);
        view.action_id[0] = 0;
        view.pending_answer = false;
        view.epoch = update.epoch;
        view.supported = update.supported;
        view.enabled = enabled;
        view.session_offset = view.question_offset = 0;
        view.reset_sessions = true;
        if (uncertain) view.notice = "Доставка неизвестна";
        summarize();
    }
    if (!enabled) {
        cJSON_Delete(update.snapshot);
        cJSON_Delete(update.result);
        return false;
    }
    if (update.recording != view.recording || update.transcribing != view.transcribing ||
        update.muted != view.muted) {
        if (view.recording && update.muted) view.notice = "Микрофон отключён";
        view.recording = update.recording;
        view.transcribing = update.transcribing;
        view.muted = update.muted;
        view.dirty = true;
    }
    if (update.conflict) {
        view.notice = view.screen == QUESTION ? "Вопрос недоступен" : "Сессия недоступна";
        refresh();
    } else if (update.dictation_failed) {
        /* The voice core gave up on this transcription. Nothing was sent; ask for a retry. */
        view.notice = "Не удалось распознать ответ, попробуйте ещё раз";
        view.pending_answer = false;
        refresh();
    } else if (view.screen == QUESTION && (update.answer_sent || update.empty)) {
        view.notice = update.empty ? "Не удалось расслышать" : "Отправляю…";
        view.pending_answer = update.answer_sent;
        refresh();
    }
    if (update.changed) view.stale = true;
    if (update.snapshot) handle_page(update.snapshot);
    if (update.result) handle_result(update.result);
    if (*view.action_id && now() >= view.action_deadline) {
        view.action_id[0] = 0;
        if (!view.reading) view.notice = view.pending_answer ? "Доставка неизвестна" : "Не удалось переключить";
        view.reading = false;
        refresh();
    }
    /* One page request at a time. A push during a request is served right after its reply, so
     * at most one old page and one new tree exist at once. */
    const uint64_t t = now();
    const bool waiting = *view.get_id != 0;
    if (view.supported && ((!waiting && (view.stale || t >= view.next_poll)) ||
                           (waiting && t >= view.get_deadline))) {
        nearic_conversation_request_t req = {.action = NEARIC_CONVERSATION_GET,
            .target = view.screen == LISTS ? NULL : &view.target, .before = view.before,
            .session_offset = view.session_offset, .question_offset = view.question_offset};
        if (nearic_voice_conversation_send(view.epoch, &req, view.get_id)) {
            view.stale = false;
            view.get_deadline = t + REFRESH_MS;
            view.next_poll = t + (is_settling() ? REFRESH_MS : RECONCILE_MS);
        } else {
            view.get_id[0] = 0;
            view.next_poll = t + REFRESH_MS;
        }
    }
    bool changed = false;
    if (view.dirty) {
        summarize();
        /* During a gesture only the summary follows the new page; lv_obj_clean of the lists and chat
         * would destroy the widget under the finger and restart a scroll, so it waits for release. */
        if (!view.hold) {
            rebuild_list(view.sessions, true);
            rebuild_list(view.questions, false);
            render_overlay();
            view.dirty = view.reset_scroll = view.reset_sessions = false;
            if (view.shown != view.page) cJSON_Delete(view.shown);
            view.shown = view.page;
            changed = true;
        }
    }
    sync_voice_bar_levels();
    if (foreground) mark_visible();
    return changed;
}
