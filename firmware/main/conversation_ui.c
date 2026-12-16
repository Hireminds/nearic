#include "conversation_ui.h"

#include <stdio.h>
#include <string.h>
#include "box_ui/box_ui.h"
#include "esp_timer.h"
#include "voice_stream_client.h"

LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_badge)
LV_FONT_DECLARE(box_font_label)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_control)

enum { WIDTH = 320, HEIGHT = 240, PAD = 12, INNER = WIDTH - 2 * PAD, REFRESH_MS = 4000 };
typedef enum { LISTS, CHAT, QUESTION } screen_t;

/* Just the current page. All addresses are copied, never pointers into a previous page. */
static struct {
    lv_obj_t *sessions, *questions, *overlay, *body, *title, *footer;
    nearic_conversation_summary_t home;
    nearic_answer_target_t target;
    cJSON *page;
    uint32_t epoch, choices;
    uint64_t next_poll, action_deadline;
    screen_t screen;
    bool enabled, supported, dirty, reset_scroll, from_chat, loaded;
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

static void refresh(void)
{
    view.get_id[0] = 0;
    view.next_poll = 0;
    view.dirty = true;
}

static void navigate(screen_t next)
{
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
    if (view.overlay) lv_obj_add_flag(view.overlay, LV_OBJ_FLAG_HIDDEN);
}

bool nearic_conversation_ui_visible(void)
{
    return view.screen != LISTS;
}

static void back(lv_event_t *e)
{
    (void)e;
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

static void select_session(lv_event_t *e)
{
    (void)e;
    action((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_SELECT});
}

static void send_choices(lv_event_t *e)
{
    (void)e;
    const cJSON *q = nearic_conversation_find(view.page, &view.target);
    if (!nearic_conversation_answerable(q) || view.pending_answer) return;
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
    if (view.pending_answer || view.recording || view.transcribing) return;
    const unsigned i = (uintptr_t)lv_event_get_user_data(e);
    if (i >= NEARIC_CONVERSATION_OPTIONS) return;
    if (yes(nearic_conversation_find(view.page, &view.target), "multiple")) {
        view.choices ^= 1U << i;
        view.dirty = true;
    } else {
        view.choices = 1U << i;
        send_choices(e);
    }
}

static void dictate(lv_event_t *e)
{
    (void)e;
    const cJSON *q = nearic_conversation_find(view.page, &view.target);
    if (!nearic_conversation_answerable(q) || !yes(q, "allowText") || view.pending_answer) return;
    if (nearic_voice_conversation_dictate(view.epoch, &view.target)) {
        view.recording = true;
        view.reset_scroll = true;
        view.notice = NULL;
    } else view.notice = "Микрофон недоступен";
    view.dirty = true;
}

static void finish(lv_event_t *e)
{
    const bool cancel = lv_event_get_user_data(e) != NULL;
    if (nearic_voice_conversation_finish(cancel)) {
        view.transcribing = !cancel;
        view.recording = false;
        view.notice = cancel ? "Запись отменена" : NULL;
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

static void list_row(lv_obj_t *parent, const cJSON *item, bool question)
{
    bool active = !question && !strcmp(text(view.page, "activeSessionId"), text(item, "sessionId"));
    lv_obj_t *row = box_row(parent);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_bg_color(row, lv_color_hex(BOX_COLORS_SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_pad_hor(row, PAD, 0);
    lv_obj_set_style_pad_ver(row, 8, 0);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_add_event_cb(row, open_item, LV_EVENT_CLICKED, (void *)item);
    if (active) box_icon(row, "wave", BOX_REGULAR, BOX_COLORS_ACCENT);
    lv_obj_t *body = box_stack(row);
    lv_obj_set_style_pad_gap(body, 3, 0);
    lv_obj_set_flex_grow(body, 1);
    line(body, question ? text(item, "title") : title_for(item), &box_font_heading, BOX_COLORS_TEXT, true);
    lv_obj_t *detail = line(body, "", &box_font_label, BOX_COLORS_MUTED, false);
    if (question) {
        const char *result = question_result(item);
        lv_label_set_text_fmt(detail, "%s%s%s", result ? result : "", result ? " · " : "", text(item, "sessionTitle"));
    } else {
        char when[24];
        connected(item, when);
        const char *app = *text(item, "title") ? text(item, "application") : "";
        const cJSON *other;
        cJSON_ArrayForEach(other, field(view.page, "sessions")) {
            if (other != item && !strcmp(title_for(other), title_for(item)) &&
                !strcmp(text(item, "application"), text(other, "application")) &&
                !strncmp(text(item, "connectedAt"), text(other, "connectedAt"), 16)) {
                size_t n = strlen(when);
                snprintf(when + n, sizeof(when) - n, " %.6s", text(item, "sessionId"));
                break;
            }
        }
        lv_label_set_text_fmt(detail, "%s%s%s", app, *app ? " · " : "", when);
        line(body, session_status(item), &box_font_label, active ? BOX_COLORS_ACCENT : BOX_COLORS_MUTED, false);
    }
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
    cJSON_ArrayForEach(item, field(view.page, sessions ? "sessions" : "questions")) {
        if (sessions || !closed(item)) list_row(list, item, !sessions);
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
    lv_obj_scroll_to_y(list, view.reset_scroll ? 0 : y, LV_ANIM_OFF);
}

static void message_bubble(const cJSON *msg)
{
    if (strcmp(text(msg, "sessionId"), view.target.recipient.session) || !*text(msg, "text")) return;
    bool owner = nearic_conversation_own_message(msg);
    lv_obj_t *row = box_row(view.body);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_flex_align(row, owner ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    box_chat_bubble(row, text(msg, "text"), owner ? BOX_BUBBLE_OUTGOING : BOX_BUBBLE_INCOMING,
                    false, NULL, NULL, BOX_COLORS_ACCENT, &box_font_body, &box_font_label);
}

static void question_bubble(const cJSON *q)
{
    if (strcmp(text(q, "sessionId"), view.target.recipient.session) ||
        nearic_conversation_number(q, "generation") != view.target.recipient.generation) return;
    const char *result = question_result(q);
    lv_obj_t *bubble = box_chat_bubble(view.body, text(q, "title"), BOX_BUBBLE_INCOMING, true,
        result ? result : "Ответить", "next", BOX_COLORS_ACCENT, &box_font_body, &box_font_label);
    lv_obj_add_event_cb(bubble, open_item, LV_EVENT_CLICKED, (void *)q);
    if (*text(q,"answer")) box_chat_bubble(view.body, text(q,"answer"), BOX_BUBBLE_OUTGOING,
        false, NULL, NULL, BOX_COLORS_ACCENT, &box_font_body, &box_font_label);
}

static void render_chat(const cJSON *session)
{
    if (!view.loaded) {
        line(view.body, "Загружаю…", &box_font_body, BOX_COLORS_MUTED, false);
        return;
    }
    if (!session && field(view.page, "currentSession")) {
        line(view.body, "Сессия недоступна", &box_font_heading, BOX_COLORS_MUTED, true);
        return;
    }
    if (*text(view.page,"before")) button(view.body, "Ранее", BOX_QUIET, page_history, (void *)1);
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
    if (*view.before) button(view.body, "К последним", BOX_QUIET, page_history, NULL);
    if (!lv_obj_get_child_count(view.body))
        line(view.body, "Пока нет сообщений", &box_font_body, BOX_COLORS_MUTED, false);
    if (view.notice) line(view.body, view.notice, &box_font_body, BOX_COLORS_WARNING, false);
    if (!strcmp(text(view.page,"activeSessionId"), view.target.recipient.session)) {
        line(view.footer, session && !yes(session,"canSpeak") ? "Активная · Недоступна" : "Активная сессия",
             &box_font_control, BOX_COLORS_ACCENT, false);
    } else if (yes(session,"canSpeak")) {
        lv_obj_t *select = button(view.footer, "Сделать активной", BOX_TINTED, select_session, NULL);
        if (*view.action_id && !view.reading) lv_obj_add_state(select, LV_STATE_DISABLED);
    }
    else line(view.footer, "Недоступна для голоса", &box_font_body, BOX_COLORS_MUTED, false);
}

static void render_question(const cJSON *q)
{
    if (!view.loaded) {
        line(view.body, "Загружаю…", &box_font_body, BOX_COLORS_MUTED, false);
        return;
    }
    if (!q) {
        line(view.body, "Вопрос недоступен", &box_font_heading, BOX_COLORS_MUTED, true);
        return;
    }
    if (view.recording || view.transcribing)
        line(view.body, view.recording ? "Слушаю…" : "Распознаю…", &box_font_body, BOX_COLORS_ACCENT, false);
    line(view.body, text(q, "title"), &box_font_heading, BOX_COLORS_TEXT, true);
    if (view.recording || view.transcribing) {
        lv_obj_t *cancel = button(view.footer, "Отмена", BOX_SECONDARY, finish, (void *)1);
        if (view.recording) {
            lv_obj_set_width(cancel, 140);
            lv_obj_set_width(button(view.footer, "Готово", BOX_PRIMARY, finish, NULL), 148);
        }
        return;
    }
    if (*text(q, "context")) line(view.body, text(q, "context"), &box_font_body, BOX_COLORS_MUTED, true);
    if (*text(q, "answer")) line(view.body, text(q, "answer"), &box_font_body, BOX_COLORS_ACCENT, true);
    const char *result = question_result(q);
    if (result || view.notice) line(view.body, result ? result : view.notice, &box_font_control,
                                    closed(q) ? BOX_COLORS_ACCENT : BOX_COLORS_WARNING, true);
    const int count = cJSON_GetArraySize(field(q, "options"));
    if (!nearic_conversation_answerable(q) || view.pending_answer ||
        count > NEARIC_CONVERSATION_OPTIONS || (!count && !yes(q, "allowText"))) {
        if (!result && !view.notice) line(view.body, "Ответьте в приложении", &box_font_body, BOX_COLORS_MUTED, true);
        return;
    }
    const cJSON *opt;
    unsigned i = 0;
    cJSON_ArrayForEach(opt, field(q, "options")) {
        lv_obj_t *card = box_card(view.body);
        lv_obj_set_style_min_height(card, BOX_SIZE_TOUCH, 0);
        lv_obj_set_style_pad_gap(card, 4, 0);
        lv_obj_set_style_opa(card, LV_OPA_70, LV_STATE_PRESSED);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, choose, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        if (view.choices & (1U << i)) {
            lv_obj_set_style_bg_color(card, lv_color_hex(BOX_COLORS_ACCENT_SURFACE), 0);
            box_icon(card, "check", BOX_SMALL, BOX_COLORS_ACCENT);
        }
        line(card, text(opt, "label"), &box_font_control, BOX_COLORS_TEXT, true);
        if (*text(opt, "description")) line(card, text(opt, "description"), &box_font_label, BOX_COLORS_MUTED, true);
        ++i;
    }
    if (yes(q, "multiple") && view.choices)
        button(view.footer, "Отправить выбор", BOX_PRIMARY, send_choices, NULL);
    else if (yes(q, "allowText")) {
        lv_obj_t *mic = button(view.footer, view.muted ? "Микрофон отключён" : "Свой ответ",
                               BOX_TINTED, dictate, NULL);
        // The first BOX UI profile only ships the waveform.
        if (!box_action_icon(mic, "mic", true, BOX_COLORS_ACCENT)) {
            box_action_icon(mic, "wave", true, BOX_COLORS_ACCENT);
        }
        if (view.muted) lv_obj_add_state(mic, LV_STATE_DISABLED);
    }
}

static void render_overlay(void)
{
    const int y = lv_obj_get_scroll_y(view.body);
    const bool at_end = lv_obj_get_scroll_bottom(view.body) <= 2;
    lv_obj_clean(view.body);
    lv_obj_clean(view.footer);
    if (view.screen == LISTS) {
        lv_obj_add_flag(view.overlay, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(view.title, "");
        return;
    }
    lv_obj_remove_flag(view.overlay, LV_OBJ_FLAG_HIDDEN);
    const cJSON *item = nearic_conversation_find(view.page, &view.target);
    const char *title = item && view.screen == CHAT ? title_for(item) : text(item, "sessionTitle");
    if (!*title && !strcmp(view.target.recipient.session, text(view.page, "activeSessionId")))
        title = text(view.page, "activeTitle");
    lv_label_set_text(view.title, *title ? title : "Сессия");
    if (view.oversized) line(view.body, "Этот текст слишком длинный для BOX. Откройте чат в кабинете.",
                             &box_font_body, BOX_COLORS_MUTED, true);
    else if (view.screen == CHAT) render_chat(item);
    else render_question(item);
    bool footer = lv_obj_get_child_count(view.footer) != 0;
    lv_obj_set_height(view.body, HEIGHT - BOX_SIZE_TOUCH - (footer ? 52 : 0));
    lv_obj_update_layout(view.body);
    bool latest = view.screen == CHAT && !*view.before && (view.reset_scroll || at_end);
    lv_obj_scroll_to_y(view.body, latest ? LV_COORD_MAX : view.reset_scroll ? 0 : y, LV_ANIM_OFF);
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
    if (!item) {
        cJSON_ArrayForEach(item, field(view.page, "sessions")) {
            if (!strcmp(text(item, "sessionId"), text(view.page, "activeSessionId"))) break;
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

void nearic_conversation_ui_create(lv_obj_t *parent, lv_obj_t *sessions, lv_obj_t *questions)
{
    view.sessions = sessions;
    view.questions = questions;
    view.overlay = lv_obj_create(parent);
    lv_obj_remove_style_all(view.overlay);
    lv_obj_set_size(view.overlay, WIDTH, HEIGHT);
    lv_obj_set_style_bg_color(view.overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(view.overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(view.overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(view.overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *header = box_row(view.overlay);
    lv_obj_set_size(header, WIDTH - PAD, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_t *btn = box_icon_button(header, "back", BOX_QUIET);
    lv_obj_add_event_cb(btn, back, LV_EVENT_CLICKED, NULL);
    view.title = box_text(header, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(view.title, 1);
    lv_obj_set_height(view.title, lv_font_get_line_height(&box_font_heading));
    lv_label_set_long_mode(view.title, LV_LABEL_LONG_MODE_DOTS);
    view.body = box_stack(view.overlay);
    lv_obj_set_size(view.body, INNER, HEIGHT - BOX_SIZE_TOUCH);
    lv_obj_set_pos(view.body, PAD, BOX_SIZE_TOUCH);
    lv_obj_set_style_pad_bottom(view.body, 8, 0);
    lv_obj_add_flag(view.body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(view.body, LV_DIR_VER);
    view.footer = box_row(view.overlay);
    lv_obj_set_size(view.footer, INNER, BOX_SIZE_TOUCH);
    lv_obj_set_pos(view.footer, PAD, HEIGHT - BOX_SIZE_TOUCH - 6);
    summarize();
}

/* Never move the read boundary while the owner is on the list, another page, or in settings. */
static void mark_visible(void)
{
    if (view.screen != CHAT || !view.loaded || *view.before || *view.action_id ||
        (field(view.page, "currentSession") && !nearic_conversation_find(view.page, &view.target)) ||
        lv_obj_get_scroll_bottom(view.body) > 2) return;
    const char *through = text(view.page, "lastFinalId");
    if (*through && strlen(through) < sizeof(view.read_through) && strcmp(through, view.read_through))
        action((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_READ, .through = through});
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
        return;
    }
    if (view.screen == QUESTION) {
        const cJSON *q = nearic_conversation_find(page, &view.target);
        const cJSON *previous = nearic_conversation_find(view.page, &view.target);
        if (!cJSON_Compare(field(q,"options"), field(previous,"options"), true)) view.choices = 0;
        if (q && question_result(q)) {
            view.pending_answer = false;
            view.notice = NULL;
        }
    }
    cJSON_Delete(view.page);
    view.page = page;
    view.loaded = view.dirty = true;
    view.oversized = false;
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
        } else view.notice = NULL;
        view.reading = false;
        refresh();
    }
    if (!strcmp(error, "too_large") && *view.get_id && !strcmp(view.get_id, id)) {
        if (view.recording || view.transcribing) nearic_voice_conversation_finish(true);
        view.loaded = false;
        view.get_id[0] = 0;
        view.oversized = view.dirty = true;
        view.next_poll = now() + REFRESH_MS;
    } else if (!strcmp(error, "access_denied") || (*view.get_id && !strcmp(id, view.get_id) && *error)) {
        nearic_conversation_ui_close();
        cJSON_Delete(view.page);
        view.page = NULL;
        view.session_offset = view.question_offset = 0;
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
        cJSON_Delete(view.page);
        view.page = NULL;
        view.action_id[0] = 0;
        view.pending_answer = false;
        view.epoch = update.epoch;
        view.supported = update.supported;
        view.enabled = enabled;
        view.session_offset = view.question_offset = 0;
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
    } else if (view.screen == QUESTION && (update.answer_sent || update.empty)) {
        view.notice = update.empty ? "Не удалось расслышать" : "Отправляю…";
        view.pending_answer = update.answer_sent;
        refresh();
    }
    if (update.snapshot) handle_page(update.snapshot);
    if (update.result) handle_result(update.result);
    if (*view.action_id && now() >= view.action_deadline) {
        view.action_id[0] = 0;
        if (!view.reading) view.notice = view.pending_answer ? "Доставка неизвестна" : "Не удалось переключить";
        view.reading = false;
        refresh();
    }
    if (view.supported && (now() >= view.next_poll || (update.changed && !*view.get_id))) {
        nearic_conversation_request_t req = {.action = NEARIC_CONVERSATION_GET,
            .target = view.screen == LISTS ? NULL : &view.target, .before = view.before,
            .session_offset = view.session_offset, .question_offset = view.question_offset};
        nearic_voice_conversation_send(view.epoch, &req, view.get_id);
        view.next_poll = now() + REFRESH_MS;
    }
    bool changed = view.dirty;
    if (changed) {
        summarize();
        rebuild_list(view.sessions, true);
        rebuild_list(view.questions, false);
        render_overlay();
        view.dirty = view.reset_scroll = false;
    }
    if (foreground) mark_visible();
    return changed;
}
