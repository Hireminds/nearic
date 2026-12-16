/* Host LVGL, BOX components and fonts, no display driver or device needed. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "conversation_ui.h"
#include "request_ui.h"
#include "voice_stream_client.h"
#include "box_ui/box_ui.h"

#define THROUGH "bd552bab-8b4c-445f-b16b-33a8b3bf92c9"
static nearic_conversation_update_t incoming = {.epoch = 1, .supported = true};
static unsigned requests, reads, selections, answers, dictations;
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
    incoming.recording = false;
    return true;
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

static cJSON *snapshot(bool chat)
{
    incoming.snapshot = cJSON_Parse(
        "{\"type\":\"conversation.snapshot\",\"revision\":7,\"activeSessionId\":\"A\",\"activeGeneration\":1,"
        "\"activeTitle\":\"Other\",\"totalQuestions\":1,\"totalUnread\":5,\"totalSessions\":2,"
        "\"sessions\":[{\"sessionId\":\"B\",\"generation\":2,\"title\":\"Work\",\"application\":\"Codex\","
        "\"canSpeak\":true,\"state\":\"waiting\",\"unread\":5}],"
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

static void long_question(lv_obj_t *questions, nearic_request_ui_t *ui)
{
    const char *first = "Включить в отчёт результаты испытаний только первой группы";
    const char *second = "Включить в отчёт результаты испытаний обеих групп";
    const char *detail = "Результаты второй группы пока предварительные.";
    cJSON *q = open_question(questions);
    cJSON_AddStringToObject(q, "context", "Выберите состав отчёта. В первой группе испытания уже "
                            "завершены. Во второй группе проверка будет продолжаться ещё неделю.");
    cJSON *options = cJSON_GetObjectItem(q, "options");
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(options, 0), "label", cJSON_CreateString(first));
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(options, 1), "label", cJSON_CreateString(second));
    cJSON_AddStringToObject(cJSON_GetArrayItem(options, 1), "description", detail);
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
    click(ui->actions, "Отмена");
    tick();
    assert(lv_obj_get_scroll_y(ui->scroll) == y && label(ui->actions, "Отправить"));
    lv_obj_scroll_to_y(ui->scroll, 0, LV_ANIM_OFF);
    tick();
    submit(ui->actions, "Отправить", "b", NULL);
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

int main(void)
{
    lv_init();
    lv_display_create(320, 240);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_t *sessions = box_stack(screen);
    lv_obj_t *questions = box_stack(screen);
    lv_obj_set_size(sessions, 320, 190);
    lv_obj_set_size(questions, 320, 190);
    nearic_request_ui_t request = {0};
    nearic_request_ui_create(&request, screen, nearic_conversation_ui_back, nearic_conversation_ui_back);
    nearic_conversation_ui_create(screen, sessions, questions, &request);
    lv_obj_t *overlay = lv_obj_get_child(screen, -1);
    nearic_conversation_ui_tick(true, true);
    snapshot(false);
    nearic_conversation_ui_tick(true, true);
    const nearic_conversation_summary_t *summary = nearic_conversation_ui_summary();
    assert(summary->unread == 5 && summary->questions == 1 && summary->sessions == 2);
    assert(!reads && !selections);
    click(sessions, "Work");
    nearic_conversation_ui_tick(true, true);
    assert(nearic_conversation_ui_visible());
    snapshot(true);
    nearic_conversation_ui_tick(true, false);
    lv_obj_t *out = label(overlay, "Keyboard");
    assert(out && lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_parent(out), 0), lv_color_hex(BOX_COLORS_MESSAGE_SENT)));
    lv_obj_t *body = lv_obj_get_child(overlay, 1);
    assert(lv_obj_get_scroll_y(body) > 4096);
    assert(!reads && !selections);
    nearic_conversation_ui_tick(true, true);
    nearic_conversation_ui_tick(true, true);
    assert(reads == 1 && !selections);
    /* Explicit selection must survive an in-flight automatic read receipt. */
    click(overlay, "Сделать активной");
    assert(selections == 1);
    open_question(questions);
    tick();
    overlay = request.overlay;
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
    nearic_conversation_ui_tick(true, true);
    assert(dictations == 1 && !label(overlay, "Second"));
    click(overlay, "Отмена");
    tick();
    assert(label(request.scroll, "First") && label(request.scroll, "Second"));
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
    incoming.changed = true;
    tick();
    incoming.changed = false;
    cJSON_ReplaceItemInObject(snapshot(false), "state", cJSON_CreateString("accepted"));
    tick();
    assert(label(overlay, "Ответ принят") && !label(overlay, "Записать"));

    long_question(questions, &request);
    multiple_choice(questions, &request);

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
    assert(dictations == 2 && selections == 1 && reads == 1);
    incoming.epoch++;
    incoming.supported = false;
    nearic_conversation_ui_tick(true, true);
    assert(!nearic_conversation_ui_visible() && !label(screen, "Which?") && !label(screen, "Keyboard"));
    lv_deinit();
}
