/* Host LVGL, BOX components and fonts, no display driver or device needed. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "conversation_ui.h"
#include "request_ui.h"
#include "session_ui.h"
#include "voice_stream_client.h"
#include "box_ui/box_ui.h"

#define THROUGH "bd552bab-8b4c-445f-b16b-33a8b3bf92c9"
static nearic_conversation_update_t incoming = {.epoch = 1, .supported = true};
static unsigned requests, reads, selections, answers, dictations, finish_cancels;
static uint8_t mock_mic_levels[BOX_VOICE_BARS] = {6, 10, 14, 18, 22, 18, 14, 10, 6};
static const char *expected_ids[2];
static char current[37];
static int64_t time_us;
int64_t esp_timer_get_time(void) { return time_us; }

void nearic_voice_conversation_poll(nearic_conversation_update_t *out)
{
    *out = incoming;
    incoming.snapshot = incoming.result = NULL;
}

bool nearic_voice_conversation_send(uint32_t epoch, const nearic_conversation_request_t *req, char id[37])
{
    assert(epoch == 1);
    snprintf(id, 37, "request-%u", ++requests);
    switch (req->action) {
    case NEARIC_CONVERSATION_GET:
        strcpy(current, id);
        break;
    case NEARIC_CONVERSATION_SELECT:
        assert(req->target->recipient.revision == 7);
        ++selections;
        break;
    case NEARIC_CONVERSATION_READ:
        assert(!strcmp(req->through, THROUGH));
        ++reads;
        break;
    case NEARIC_CONVERSATION_ANSWER:
        assert(!strcmp(req->target->question, "q"));
        assert(req->target->recipient.generation == 2);
        assert(req->option_count == (expected_ids[1] ? 2U : 1U));
        for (unsigned i = 0; i < req->option_count; ++i)
            assert(expected_ids[i] && !strcmp(req->option_ids[i], expected_ids[i]));
        ++answers;
        break;
    }
    if (req->target) assert(!strcmp(req->target->recipient.session, "B"));
    return true;
}

bool nearic_voice_conversation_dictate(uint32_t epoch, const nearic_answer_target_t *target)
{
    assert(epoch == 1 && !strcmp(target->recipient.session, "B") && !strcmp(target->question, "q"));
    ++dictations;
    incoming.recording = true;
    return true;
}

bool nearic_voice_conversation_finish(bool cancel)
{
    assert(cancel);
    ++finish_cancels;
    incoming.recording = false;
    incoming.transcribing = false;
    return true;
}

bool nearic_voice_stream_client_get_ui_state(nearic_presence_state_t *out_state,
                                             nearic_demo_mode_t *out_hero_mode,
                                             bool *out_wss_connected,
                                             uint8_t out_mic_levels[BOX_VOICE_BARS])
{
    if (out_state) {
        *out_state = incoming.recording ? NEARIC_PRESENCE_LISTEN
                   : incoming.transcribing ? NEARIC_PRESENCE_WORK
                   : NEARIC_PRESENCE_SLEEP;
    }
    if (out_hero_mode) *out_hero_mode = NEARIC_DEMO_MODE_IDLE;
    if (out_wss_connected) *out_wss_connected = true;
    if (out_mic_levels) memcpy(out_mic_levels, mock_mic_levels, sizeof(mock_mic_levels));
    return true;
}

static lv_obj_t *assert_voice_bar(lv_obj_t *actions, const uint8_t expected_levels[BOX_VOICE_BARS])
{
    assert(lv_obj_get_child_count(actions) == 1);
    lv_obj_t *row = lv_obj_get_child(actions, 0);
    assert(lv_obj_get_child_count(row) == 2);
    lv_obj_t *open = lv_obj_get_child(row, 0);
    lv_obj_t *stop = lv_obj_get_child(row, 1);
    assert(!lv_obj_has_flag(open, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_get_child_count(open) == BOX_VOICE_BARS);
    for (int i = 0; i < BOX_VOICE_BARS; ++i) {
        int32_t expected = expected_levels[i];
        if (expected < 4) expected = 4;
        if (expected > 24) expected = 24;
        assert(lv_obj_get_height(lv_obj_get_child(open, i)) == expected);
    }
    lv_obj_t *face = lv_obj_get_child(stop, 0);
    lv_obj_t *glyph = lv_obj_get_child(face, 0);
    assert(glyph && lv_obj_check_type(glyph, &lv_image_class));
    lv_obj_t *reference = box_icon(lv_screen_active(), "stop", BOX_SMALL, BOX_COLORS_ON_ACTION);
    assert(reference && lv_image_get_src(glyph) == lv_image_get_src(reference));
    lv_obj_delete(reference);
    return stop;
}

static lv_obj_t *label(lv_obj_t *obj, const char *text)
{
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(obj, &lv_label_class) && !strcmp(text, lv_label_get_text(obj))) return obj;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        lv_obj_t *child = label(lv_obj_get_child(obj, i), text);
        if (child) return child;
    }
    return NULL;
}

static void click(lv_obj_t *parent, const char *text)
{
    lv_obj_t *obj = label(parent, text);
    if (!obj) fprintf(stderr, "Missing UI action: %s\n", text);
    assert(obj);
    while (!lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) obj = lv_obj_get_parent(obj);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
}

/* Exercise LVGL hit testing and drag recognition, including presses on plain message text. */
static lv_indev_data_t finger;

static void read_touch(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = finger.point;
    data->state = finger.state;
}

static void touch(lv_indev_t *pointer, int x, int y, lv_indev_state_t state)
{
    finger.point = (lv_point_t){x, y};
    finger.state = state;
    lv_tick_inc(16);
    lv_indev_read(pointer);
}

static void tap(lv_indev_t *pointer, int x, int y)
{
    touch(pointer, x, y, LV_INDEV_STATE_PRESSED);
    touch(pointer, x, y, LV_INDEV_STATE_RELEASED);
}

static void swipe(lv_indev_t *pointer, int x, int from, int to)
{
    for (int i = 0; i <= 5; ++i)
        touch(pointer, x, from + (to - from) * i / 5, LV_INDEV_STATE_PRESSED);
    touch(pointer, x, to, LV_INDEV_STATE_RELEASED);
    lv_anim_refr_now();
}

static cJSON *snapshot(bool chat)
{
    incoming.snapshot = cJSON_Parse(
        "{\"type\":\"conversation.snapshot\",\"revision\":7,\"activeSessionId\":\"A\",\"activeGeneration\":1,"
        "\"activeTitle\":\"Other\",\"totalQuestions\":1,\"totalUnread\":5,\"totalSessions\":5,"
        "\"sessions\":[{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Other\",\"canSpeak\":true},"
        "{\"sessionId\":\"C\",\"generation\":1,\"title\":\"Review\"},"
        "{\"sessionId\":\"D\",\"generation\":1,\"title\":\"Notes\"},"
        "{\"sessionId\":\"B\",\"generation\":2,\"title\":\"Work\",\"application\":\"Codex\","
        "\"canSpeak\":true,\"state\":\"waiting\",\"unread\":5},"
        "{\"sessionId\":\"E\",\"generation\":1,\"title\":\"Design\"}],"
        "\"questions\":[{\"questionId\":\"q\",\"sessionId\":\"B\",\"generation\":2,\"title\":\"Which?\","
        "\"sessionTitle\":\"Work\",\"state\":\"open\",\"canAnswer\":true,\"allowText\":true,"
        "\"options\":[{\"id\":\"a\",\"label\":\"First\"},{\"id\":\"b\",\"label\":\"Second\"}]}],"
        "\"messages\":[]}");
    assert(incoming.snapshot);
    cJSON_AddStringToObject(incoming.snapshot, "requestId", current);
    if (chat) {
        cJSON_AddStringToObject(incoming.snapshot, "lastFinalId", THROUGH);
        cJSON *messages = cJSON_GetObjectItem(incoming.snapshot, "messages");
        cJSON_AddItemToArray(messages, cJSON_Parse("{\"sessionId\":\"B\",\"author\":\"owner\",\"origin\":\"agent\",\"text\":\"Keyboard\"}"));
        cJSON *msg = cJSON_Parse("{\"sessionId\":\"B\",\"author\":\"agent\"}");
        char large[8193];
        memset(large, 'w', sizeof(large) - 1);
        large[sizeof(large) - 1] = 0;
        cJSON_AddStringToObject(msg, "text", large);
        cJSON_AddItemToArray(messages, msg);
    }
    return cJSON_GetArrayItem(cJSON_GetObjectItem(incoming.snapshot, "questions"), 0);
}

static void tick(void)
{
    nearic_conversation_ui_tick(true, true);
    lv_obj_update_layout(lv_screen_active());
}

static void request_refresh(void)
{
    incoming.changed = true;
    tick();
    incoming.changed = false;
}

static void session_labels(lv_obj_t *sessions)
{
    tick();
    snapshot(false);
    cJSON *items = cJSON_GetObjectItem(incoming.snapshot, "sessions");
    cJSON *active = cJSON_DetachItemFromArray(items, 0);
    cJSON_AddItemToArray(items, active);
    for (int i = 0; i < 2; ++i) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON_ReplaceItemInObject(item, "title", cJSON_CreateString("Review"));
        cJSON_AddStringToObject(item, "connectedAt", "2026-12-15T09:25:00Z");
        cJSON_AddStringToObject(item, "state", "idle");
        cJSON_AddBoolToObject(item, "canSpeak", true);
    }
    tick();
    assert(label(lv_obj_get_child(sessions, 0), "Other"));
    assert(label(sessions, "15.12 09:25 C · Нет задач"));
    assert(label(sessions, "15.12 09:25 D · Нет задач"));

    request_refresh();
    snapshot(false);
    items = cJSON_GetObjectItem(incoming.snapshot, "sessions");
    cJSON_AddNumberToObject(incoming.snapshot, "nextSessionOffset", 5);
    cJSON *waiting = cJSON_GetArrayItem(items, 3);
    cJSON_ReplaceItemInObject(waiting, "canSpeak", cJSON_CreateFalse());
    cJSON_AddStringToObject(waiting, "connectedAt", "2026-12-15T09:25:00Z");
    tick();
    assert(label(sessions, "15.12 09:25 B · Есть вопрос"));
    assert(label(sessions, "Дальше"));
}

static void session_navigation(lv_obj_t *sessions)
{
    lv_obj_t *screen = lv_screen_active();
    lv_indev_t *pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, read_touch);
    lv_indev_set_scroll_limit(pointer, 7); /* Same 7 px movement threshold as the BOX pager. */
    lv_indev_set_scroll_throw(pointer, 100); /* Stop at the last sample. */
    request_refresh();
    snapshot(false);
    tick();
    const nearic_conversation_summary_t *summary = nearic_conversation_ui_summary();
    assert(summary->unread == 5 && summary->questions == 1 && summary->sessions == 5);
    const char *title = "Codex · Work";
    lv_obj_t *name = label(sessions, title);
    assert(name);
    lv_obj_t *row = name;
    while (row && lv_obj_get_parent(row) != sessions) row = lv_obj_get_parent(row);
    assert(row && lv_obj_get_height(row) >= BOX_SIZE_TOUCH && lv_obj_get_height(row) <= 56);
    lv_area_t list, text;
    lv_obj_get_coords(sessions, &list);
    lv_obj_get_coords(name, &text);
    assert(text.y2 > list.y2);
    swipe(pointer, 110, 172, 92);
    tick();
    int32_t list_y = lv_obj_get_scroll_y(sessions);
    assert(list_y > 0 && !nearic_conversation_ui_visible() && !reads && !selections);
    lv_obj_get_coords(name, &text);
    assert(text.y1 >= list.y1 && text.y2 <= list.y2);
    int x = (text.x1 + text.x2) / 2, y = (text.y1 + text.y2) / 2;
    tap(pointer, x, y);
    tick();
    assert(nearic_conversation_ui_visible());
    snapshot(true);
    nearic_conversation_ui_tick(true, false);
    lv_obj_update_layout(screen);
    lv_obj_t *out = label(screen, "Keyboard");
    assert(out && lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_parent(out), 0), lv_color_hex(BOX_COLORS_MESSAGE_SENT)));
    lv_obj_t *body = lv_obj_get_parent(out);
    while (body && !lv_obj_has_flag(body, LV_OBJ_FLAG_SCROLLABLE)) body = lv_obj_get_parent(body);
    assert(body && lv_obj_get_width(body) == 320 && lv_obj_get_height(body) == 240 - BOX_SIZE_TOUCH);
    assert(label(lv_obj_get_parent(body), title) && !label(screen, "Сделать активной"));
    int32_t bottom = lv_obj_get_scroll_y(body);
    assert(bottom > 4096 && !reads && !selections);

    /* Read earlier lines and then return to the newest text, without touching a button. */
    swipe(pointer, 100, 72, 152);
    tick();
    assert(lv_obj_get_scroll_y(body) < bottom && lv_obj_get_scroll_bottom(body) > 2);
    assert(!reads && !selections && !answers);
    int32_t reading_y = lv_obj_get_scroll_y(body);
    request_refresh();
    snapshot(true);
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalUnread", cJSON_CreateNumber(6));
    tick();
    assert(lv_obj_get_scroll_y(body) == reading_y && !reads);
    swipe(pointer, 100, 152, 72);
    assert(lv_obj_get_scroll_y(body) == bottom);

    /* The voice panel covers the chat, even while its snapshot changes. */
    tap(pointer, 294, 22); /* Wave in the chat header. */
    tick();
    assert(label(screen, "Сделать активной") && !reads && !selections);
    request_refresh();
    snapshot(true);
    cJSON_DeleteItemFromArray(cJSON_GetObjectItem(incoming.snapshot, "questions"), 0);
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalQuestions", cJSON_CreateNumber(0));
    tick();
    assert(nearic_conversation_ui_summary()->questions == 0);
    assert(label(screen, "Сделать активной") && !reads && !selections);
    tap(pointer, 22, 22);
    nearic_conversation_ui_tick(true, false);
    lv_obj_update_layout(screen);
    assert(label(screen, "Keyboard") && !label(screen, "Сделать активной") && !reads && !selections);
    tap(pointer, 22, 22);
    tick();
    snapshot(false);
    tick();
    assert(!nearic_conversation_ui_visible() && lv_obj_get_scroll_y(sessions) == list_y);
    assert(!reads && !selections);

    /* The retained scroll position must put the same session under the finger. */
    tap(pointer, x, y);
    tick();
    snapshot(true);
    tick();
    tick();
    assert(reads == 1 && !selections);
    /* Explicit selection must survive an in-flight automatic read receipt. */
    tap(pointer, 294, 22);
    tick();
    lv_obj_t *select = label(screen, "Сделать активной");
    assert(select && !selections);
    lv_obj_get_coords(select, &text);
    tap(pointer, (text.x1 + text.x2) / 2, (text.y1 + text.y2) / 2);
    assert(selections == 1);
    /* Switching to demo bypasses the next live render. Both overlays must close immediately. */
    nearic_conversation_ui_tick(false, false);
    assert(!label(screen, "Сделать активной") && !label(screen, "Keyboard"));
    lv_anim_delete(pointer, NULL);
    lv_indev_delete(pointer);
}

/* Reopen a question through the inbox with a fresh request ID for each form. */
static cJSON *open_question(lv_obj_t *questions)
{
    nearic_conversation_ui_close();
    tick();
    snapshot(false);
    tick();
    click(questions, "Which?");
    tick();
    return snapshot(false);
}

static void submit(lv_obj_t *actions, const char *button, const char *first, const char *second)
{
    unsigned before = answers;
    expected_ids[0] = first;
    expected_ids[1] = second;
    click(actions, button);
    click(actions, button);
    tick();
    assert(answers == before + 1);
    expected_ids[0] = expected_ids[1] = NULL;
}

static void fill_long_question(cJSON *q, const char *first, const char *second, const char *detail)
{
    cJSON_AddStringToObject(q, "context", "Выберите состав отчёта. В первой группе испытания уже "
                            "завершены. Во второй группе проверка будет продолжаться ещё неделю.");
    cJSON *options = cJSON_GetObjectItem(q, "options");
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(options, 0), "label", cJSON_CreateString(first));
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(options, 1), "label", cJSON_CreateString(second));
    cJSON_AddStringToObject(cJSON_GetArrayItem(options, 1), "description", detail);
}

static void long_question(lv_obj_t *questions, nearic_request_ui_t *ui)
{
    const char *first = "Включить в отчёт результаты испытаний только первой группы";
    const char *second = "Включить в отчёт результаты испытаний обеих групп";
    const char *detail = "Результаты второй группы пока предварительные.";
    fill_long_question(open_question(questions), first, second, detail);
    tick();
    assert(label(ui->scroll, "Which?") && label(ui->scroll, detail));
    lv_obj_t *option = label(ui->scroll, first);
    assert(option && lv_obj_get_height(option) > lv_font_get_line_height(lv_obj_get_style_text_font(option, 0)));
    lv_area_t footer, after;
    lv_obj_get_coords(ui->actions, &footer);
    click(ui->actions, "Варианты · 2");
    tick();
    lv_obj_get_coords(ui->actions, &after);
    assert(lv_obj_get_scroll_y(ui->scroll) > 0 && after.y1 == footer.y1);
    click(ui->actions, "К вопросу");
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == 0);
    lv_obj_scroll_to_y(ui->scroll, LV_COORD_MAX, LV_ANIM_OFF);
    int32_t y = lv_obj_get_scroll_y(ui->scroll);
    click(ui->scroll, second);
    tick();
    assert(y > 0 && lv_obj_get_scroll_y(ui->scroll) == y);
    click(ui->actions, "Записать");
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    assert(label(ui->overlay, "Codex · Work") && label(ui->scroll, "Which?") && label(ui->scroll, detail));
    assert(!label(ui->overlay, "Слушаю…") && !label(ui->overlay, "Распознаю…") && !label(ui->overlay, "Позже"));
    lv_obj_t *stop = assert_voice_bar(ui->actions, mock_mic_levels);
    /* Clicking bar.stop defers rebuilding ui->actions until the next tick. */
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(lv_obj_get_child(lv_obj_get_child(ui->actions, 0), 1) == stop);
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y && label(ui->actions, "Отправить") &&
           label(ui->actions, "Записать") && label(ui->overlay, "Позже"));

    /* Silence (empty) after EOU restores buttons and preserves scroll position. */
    click(ui->actions, "Записать");
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    incoming.recording = false;
    incoming.transcribing = true;
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y && label(ui->actions, "Отправляю…") &&
           !label(ui->overlay, "Распознаю…") && !label(ui->overlay, "Позже"));
    incoming.transcribing = false;
    incoming.empty = true;
    tick();
    incoming.empty = false;
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    assert(label(ui->scroll, "Не удалось расслышать"));
    assert(label(ui->actions, "Записать") && label(ui->actions, "Отправить") && label(ui->overlay, "Позже"));

    /* Dictation failure after EOU restores buttons and preserves scroll position. */
    click(ui->actions, "Записать");
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    incoming.recording = false;
    incoming.transcribing = true;
    tick();
    assert(label(ui->actions, "Отправляю…") && !label(ui->overlay, "Распознаю…"));
    incoming.transcribing = false;
    incoming.dictation_failed = true;
    tick();
    incoming.dictation_failed = false;
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    fill_long_question(snapshot(false), first, second, detail);
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y);
    assert(label(ui->scroll, "Не удалось распознать ответ, попробуйте ещё раз"));
    assert(label(ui->actions, "Записать") && label(ui->actions, "Отправить") && label(ui->overlay, "Позже"));

    lv_obj_scroll_to_y(ui->scroll, 0, LV_ANIM_OFF);
    tick();
    submit(ui->actions, "Отправить", "b", NULL);
}

static void voice_answer_flow(lv_obj_t *questions, nearic_request_ui_t *ui, const char *terminal_state,
                              const char *expected_heading, const char *expected_caption)
{
    open_question(questions);
    tick();
    lv_obj_t *overlay = ui->overlay;
    click(ui->actions, "Записать");
    tick();
    assert(label(overlay, "Codex · Work") && label(ui->scroll, "Which?") &&
           label(ui->scroll, "First") && label(ui->scroll, "Second"));
    assert(!label(overlay, "Слушаю…") && !label(overlay, "Распознаю…") &&
           !label(overlay, "Отмена") && !label(overlay, "Готово") && !label(overlay, "Позже"));
    lv_obj_t *stop = assert_voice_bar(ui->actions, mock_mic_levels);

    /* Lightweight mic level updates must not rebuild the question scroll tree or VoiceBar. */
    lv_obj_t *scroll_first = lv_obj_get_child(ui->scroll, 0);
    lv_obj_t *bar_row = lv_obj_get_child(ui->actions, 0);
    lv_obj_t *bar_open = lv_obj_get_child(bar_row, 0);
    lv_obj_t *bar0 = lv_obj_get_child(bar_open, 0);
    const uint8_t updated_levels[BOX_VOICE_BARS] = {4, 8, 12, 20, 24, 20, 12, 8, 4};
    memcpy(mock_mic_levels, updated_levels, sizeof(updated_levels));
    assert(!nearic_conversation_ui_tick(true, true));
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_child(ui->scroll, 0) == scroll_first);
    assert(lv_obj_get_child(ui->actions, 0) == bar_row);
    assert(lv_obj_get_child(bar_open, 0) == bar0);
    assert(assert_voice_bar(ui->actions, updated_levels) == stop);

    /* EOU transitions directly to standard sending state without "Распознаю…". */
    incoming.recording = false;
    incoming.transcribing = true;
    tick();
    assert(label(overlay, "Codex · Work") && label(ui->scroll, "Which?") && label(ui->scroll, "First"));
    assert(label(ui->actions, "Отправляю…"));
    assert(!label(overlay, "Слушаю…") && !label(overlay, "Распознаю…") &&
           !label(overlay, "Отмена") && !label(overlay, "Позже"));
    /* Option clicks remain blocked during transcribing. */
    click(ui->scroll, "First");
    tick();
    assert(label(ui->actions, "Отправляю…"));

    /* Server confirms answer_sent; UI stays on "Отправляю…" until terminal receipt. */
    incoming.transcribing = false;
    incoming.answer_sent = true;
    tick();
    incoming.answer_sent = false;
    assert(label(ui->actions, "Отправляю…") && !label(overlay, "Распознаю…") && !label(overlay, "Позже"));

    cJSON *done = snapshot(false);
    cJSON_ReplaceItemInObject(done, "state", cJSON_CreateString(terminal_state));
    tick();
    assert(label(overlay, expected_heading) && label(overlay, expected_caption) &&
           !label(overlay, "Записать") && !label(overlay, "Распознаю…"));
}

static void multiple_choice(lv_obj_t *questions, nearic_request_ui_t *ui)
{
    cJSON *q = open_question(questions);
    cJSON_AddBoolToObject(q, "multiple", true);
    cJSON_AddItemToArray(cJSON_GetObjectItem(q, "options"), cJSON_Parse("{\"id\":\"c\",\"label\":\"Third\"}"));
    tick();
    click(ui->scroll, "First");
    tick();
    assert(label(ui->actions, "Отправить (1)"));
    click(ui->scroll, "Third");
    tick();
    assert(label(ui->actions, "Отправить (2)"));
    click(ui->scroll, "First");
    tick();
    assert(label(ui->actions, "Отправить (1)"));
    click(ui->scroll, "First");
    tick();
    submit(ui->actions, "Отправить (2)", "a", "c");
}

static void home_summary_updates(void)
{
    assert(!nearic_conversation_ui_visible());
    const unsigned base_reqs = requests;

    /* 1. conversation.changed on Home immediately requests a fresh snapshot and surfaces working step
     * even when activeSession is explicitly null and only sessions[] holds the active item. */
    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 1U);
    snapshot(false);
    cJSON_AddNullToObject(incoming.snapshot, "activeSession");
    cJSON *active = cJSON_GetArrayItem(cJSON_GetObjectItem(incoming.snapshot, "sessions"), 0);
    cJSON_AddStringToObject(active, "state", "working");
    cJSON_AddStringToObject(active, "status", "Читаю файлы");
    assert(nearic_conversation_ui_tick(true, true));
    const nearic_conversation_summary_t *s = nearic_conversation_ui_summary();
    assert(s->working && !s->waiting && !strcmp(s->status, "Читаю файлы") && !strcmp(s->title, "Other"));

    /* 2. Step text change via activeSession triggers immediate conversations_changed == true. */
    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 2U);
    snapshot(false);
    cJSON_DeleteItemFromArray(cJSON_GetObjectItem(incoming.snapshot, "sessions"), 0);
    cJSON_AddItemToObject(incoming.snapshot, "activeSession", cJSON_Parse(
        "{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Other\",\"canSpeak\":true,"
        "\"state\":\"working\",\"status\":\"Запускаю тесты\"}"));
    assert(nearic_conversation_ui_tick(true, true));
    s = nearic_conversation_ui_summary();
    assert(s->working && !s->waiting && !strcmp(s->status, "Запускаю тесты"));

    /* 3. Working activeSession with empty status falls back to "В работе". */
    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 3U);
    snapshot(false);
    cJSON_AddItemToObject(incoming.snapshot, "activeSession", cJSON_Parse(
        "{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Other\",\"canSpeak\":true,"
        "\"state\":\"working\",\"status\":\"\"}"));
    assert(nearic_conversation_ui_tick(true, true));
    s = nearic_conversation_ui_summary();
    assert(s->working && !s->waiting && !strcmp(s->status, "В работе"));

    /* 4. Transition to waiting + counts/title change returns true and updates all summary fields. */
    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 4U);
    snapshot(false);
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalSessions", cJSON_CreateNumber(6));
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalUnread", cJSON_CreateNumber(3));
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalQuestions", cJSON_CreateNumber(2));
    cJSON_AddItemToObject(incoming.snapshot, "activeSession", cJSON_Parse(
        "{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Renamed\",\"canSpeak\":true,\"state\":\"waiting\"}"));
    assert(nearic_conversation_ui_tick(true, true));
    s = nearic_conversation_ui_summary();
    assert(!s->working && s->waiting && !strcmp(s->status, "Ждёт ответа") && !strcmp(s->title, "Renamed"));
    assert(s->sessions == 6 && s->unread == 3 && s->questions == 2);

    /* 5. Identical snapshot does not trigger a redundant Home rebuild; idle transition does. */
    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 5U);
    snapshot(false);
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalSessions", cJSON_CreateNumber(6));
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalUnread", cJSON_CreateNumber(3));
    cJSON_ReplaceItemInObject(incoming.snapshot, "totalQuestions", cJSON_CreateNumber(2));
    cJSON_AddItemToObject(incoming.snapshot, "activeSession", cJSON_Parse(
        "{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Renamed\",\"canSpeak\":true,\"state\":\"waiting\"}"));
    assert(!nearic_conversation_ui_tick(true, true));

    incoming.changed = true;
    assert(!nearic_conversation_ui_tick(true, true));
    incoming.changed = false;
    assert(requests == base_reqs + 6U);
    snapshot(false);
    cJSON_AddItemToObject(incoming.snapshot, "activeSession", cJSON_Parse(
        "{\"sessionId\":\"A\",\"generation\":1,\"title\":\"Renamed\",\"canSpeak\":true,\"state\":\"idle\"}"));
    assert(nearic_conversation_ui_tick(true, true));
    s = nearic_conversation_ui_summary();
    assert(!s->working && !s->waiting && !*s->status && !strcmp(s->title, "Renamed"));
}

/* A push that arrives during a touch, drag or scroll momentum updates the Home summary in place but
 * keeps every list row alive until the gesture ends; then the lists are rebuilt at once. */
static void deferred_rebuild(lv_obj_t *sessions)
{
    request_refresh();
    snapshot(false);
    tick();
    assert(!nearic_conversation_ui_rebuild_pending() && label(sessions, "Other"));
    lv_obj_t *first = lv_obj_get_child(sessions, 0);

    nearic_conversation_ui_set_gesture(true);
    request_refresh();
    snapshot(false);
    cJSON *active = cJSON_GetArrayItem(cJSON_GetObjectItem(incoming.snapshot, "sessions"), 0);
    cJSON_AddStringToObject(active, "state", "working");
    cJSON_AddStringToObject(active, "status", "Читаю файлы");
    assert(!nearic_conversation_ui_tick(true, true));
    lv_obj_update_layout(lv_screen_active());
    assert(nearic_conversation_ui_rebuild_pending());
    assert(lv_obj_get_child(sessions, 0) == first && !label(sessions, "Читаю файлы"));
    const nearic_conversation_summary_t *s = nearic_conversation_ui_summary();
    assert(s->working && !strcmp(s->status, "Читаю файлы"));
    /* The held row still opens its session: the page it was built from outlives the replacement. */
    click(sessions, "Codex · Work");
    assert(nearic_conversation_ui_visible());
    assert(!nearic_conversation_ui_tick(true, true));
    nearic_conversation_ui_close();

    nearic_conversation_ui_set_gesture(false);
    assert(nearic_conversation_ui_tick(true, true));
    lv_obj_update_layout(lv_screen_active());
    assert(!nearic_conversation_ui_rebuild_pending() && label(sessions, "Читаю файлы"));
}

int main(void)
{
    lv_init();
    lv_display_create(320, 240);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_t *sessions = nearic_session_list_create(screen);
    lv_obj_t *questions = box_stack(screen);
    lv_obj_add_flag(questions, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(questions, 320, 190);
    nearic_request_ui_t request = {0};
    nearic_request_ui_create(&request, screen, nearic_conversation_ui_back, nearic_conversation_ui_back);
    nearic_conversation_ui_create(screen, sessions, questions, &request);
    session_labels(sessions);
    session_navigation(sessions);
    lv_obj_remove_flag(questions, LV_OBJ_FLAG_HIDDEN);
    open_question(questions);
    tick();
    lv_obj_t *overlay = request.overlay;
    lv_obj_t *record = label(request.actions, "Записать");
    assert(record);
    lv_obj_t *action = lv_obj_get_parent(record);
    lv_obj_t *glyph = lv_obj_get_child(action, 0);
    assert(lv_obj_check_type(glyph, &lv_image_class));
    lv_obj_t *reference = box_icon(screen, "mic", BOX_SMALL, BOX_COLORS_ACCENT);
    if (!reference) reference = box_icon(screen, "wave", BOX_SMALL, BOX_COLORS_ACCENT);
    assert(reference && lv_image_get_src(glyph) == lv_image_get_src(reference));
    lv_obj_delete(reference);
    click(overlay, "Записать");
    tick();
    assert(dictations == 1);
    assert(label(overlay, "Codex · Work") && label(request.scroll, "Which?") &&
           label(request.scroll, "First") && label(request.scroll, "Second"));
    assert(!label(overlay, "Слушаю…") && !label(overlay, "Распознаю…") &&
           !label(overlay, "Отмена") && !label(overlay, "Готово") && !label(overlay, "Позже"));
    /* Option clicks are blocked while recording; VoiceBar replaces the action buttons. */
    click(request.scroll, "First");
    tick();
    lv_obj_t *stop = assert_voice_bar(request.actions, mock_mic_levels);
    unsigned cancels_before = finish_cancels;
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    /* bar.stop stays intact inside its click callback; rebuild happens on the next tick. */
    assert(finish_cancels == cancels_before + 1);
    assert(lv_obj_get_child(lv_obj_get_child(request.actions, 0), 1) == stop);
    tick();
    assert(nearic_conversation_ui_visible());
    assert(label(request.scroll, "First") && label(request.scroll, "Second") &&
           label(request.actions, "Записать") && !label(request.actions, "Отправить") &&
           label(overlay, "Позже"));
    click(overlay, "Second");
    tick();
    assert(!answers && label(request.actions, "Отправить"));
    click(overlay, "Second");
    tick();
    assert(!answers && !label(request.actions, "Отправить"));
    click(overlay, "First");
    tick();
    click(overlay, "Second");
    tick();
    submit(request.actions, "Отправить", "b", NULL);
    assert(answers == 1 && selections == 1 && reads == 1);
    assert(!label(overlay, "Ответ принят"));
    request_refresh();
    cJSON_ReplaceItemInObject(snapshot(false), "state", cJSON_CreateString("accepted"));
    tick();
    assert(label(overlay, "Ответ принят") && label(overlay, "Агент получил ваш ответ") && !label(overlay, "Записать"));

    /* Terminal delivered state displays a final receipt instead of an indefinite wait. */
    request_refresh();
    cJSON_ReplaceItemInObject(snapshot(false), "state", cJSON_CreateString("delivered"));
    tick();
    assert(label(overlay, "Ответ доставлен") && label(overlay, "Ответ передан агенту") &&
           !label(overlay, "Жду подтверждения агента") && !label(overlay, "Записать"));

    /* A failed dictation surfaces a retry notice and re-enables answering. */
    open_question(questions);
    tick();
    incoming.dictation_failed = true;
    tick();
    incoming.dictation_failed = false;
    snapshot(false);
    tick();
    assert(label(request.scroll, "Не удалось распознать ответ, попробуйте ещё раз"));
    assert(label(request.actions, "Записать"));

    long_question(questions, &request);
    multiple_choice(questions, &request);
    voice_answer_flow(questions, &request, "accepted", "Ответ принят", "Агент получил ваш ответ");
    voice_answer_flow(questions, &request, "delivered", "Ответ доставлен", "Ответ передан агенту");

    /* Back arrow during recording cancels dictation and closes the question cleanly. */
    open_question(questions);
    tick();
    click(request.actions, "Записать");
    tick();
    assert_voice_bar(request.actions, mock_mic_levels);
    unsigned back_cancels = finish_cancels;
    nearic_conversation_ui_back(NULL);
    tick();
    assert(finish_cancels == back_cancels + 1 && !nearic_conversation_ui_visible());

    /* Free-text-only question renders VoiceBar in place and restores "Записать" on Stop. */
    cJSON *free_text = open_question(questions);
    cJSON_ReplaceItemInObject(free_text, "options", cJSON_CreateArray());
    tick();
    assert(label(request.actions, "Записать"));
    click(request.actions, "Записать");
    tick();
    assert(label(overlay, "Codex · Work") && label(request.scroll, "Which?") && !label(overlay, "Слушаю…"));
    lv_obj_t *ft_stop = assert_voice_bar(request.actions, mock_mic_levels);
    lv_obj_send_event(ft_stop, LV_EVENT_CLICKED, NULL);
    tick();
    assert(nearic_conversation_ui_visible() && label(request.actions, "Записать"));

    /* No scroll shortcut when the prompt and all choices already fit. */
    cJSON *single = open_question(questions);
    cJSON_DeleteItemFromArray(cJSON_GetObjectItem(single, "options"), 1);
    tick();
    assert(!label(request.actions, "К вопросу"));
    lv_obj_t *send = label(request.actions, "Отправить");
    assert(send && lv_obj_has_state(lv_obj_get_parent(send), LV_STATE_DISABLED));
    click(request.scroll, "First");
    tick();
    submit(request.actions, "Отправить", "a", NULL);

    /* The back arrow and Later leave the question open without sending. */
    unsigned prior_answers = answers;
    open_question(questions);
    tick();
    click(overlay, "Позже");
    tick();
    assert(!nearic_conversation_ui_visible() && answers == prior_answers);

    /* Only a compact, closed pair keeps the original one-tap actions. */
    for (int i = 0; i < 2; ++i) {
        cJSON_ReplaceItemInObject(open_question(questions), "allowText", cJSON_CreateFalse());
        tick();
        lv_obj_t *left = label(request.actions, "First");
        lv_obj_t *right = label(request.actions, "Second");
        assert(left && right && !label(overlay, "Записать"));
        assert(lv_obj_get_x(lv_obj_get_parent(left)) < lv_obj_get_x(lv_obj_get_parent(right)));
        submit(request.actions, i ? "Second" : "First", i ? "b" : "a", NULL);
    }
    assert(dictations == 8 && selections == 1 && reads == 1);

    /* Settled WSS state reconciles at 30 s, not every 4 s; pushes refresh once the in-flight GET ends. */
    nearic_conversation_ui_close();
    tick();
    snapshot(false);
    tick();
    const unsigned settled_requests = requests;
    time_us += 4000LL * 1000LL;
    tick();
    assert(requests == settled_requests);
    time_us += 25999LL * 1000LL;
    tick();
    assert(requests == settled_requests);
    time_us += 1LL * 1000LL;
    tick();
    assert(requests == settled_requests + 1U);
    /* A conversation.changed push during an in-flight GET queues one follow-up after its reply. */
    incoming.changed = true;
    tick();
    incoming.changed = false;
    assert(requests == settled_requests + 1U);
    snapshot(false);
    tick();
    assert(requests == settled_requests + 2U);
    snapshot(false);
    tick();
    assert(requests == settled_requests + 2U);

    home_summary_updates();
    deferred_rebuild(sessions);

    incoming.epoch++;
    incoming.supported = false;
    nearic_conversation_ui_tick(true, true);
    assert(!nearic_conversation_ui_visible() && !label(screen, "Which?") && !label(screen, "Keyboard"));
    lv_deinit();
}
