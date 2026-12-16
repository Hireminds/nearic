/* Host LVGL, BOX components and fonts, no display driver or device needed. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "conversation_ui.h"
#include "voice_stream_client.h"
#include "box_ui/box_ui.h"

#define THROUGH "bd552bab-8b4c-445f-b16b-33a8b3bf92c9"
static nearic_conversation_update_t incoming = {.epoch = 1, .supported = true};
static unsigned requests, reads, selections, answers, dictations;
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
        assert(req->option_count == 1 && !strcmp(req->option_ids[0], "b"));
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
    assert(obj);
    while (!lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) obj = lv_obj_get_parent(obj);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
}

static void snapshot(bool chat)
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
    nearic_conversation_ui_create(screen, sessions, questions);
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
    nearic_conversation_ui_close();
    nearic_conversation_ui_tick(true, true);
    snapshot(false);
    nearic_conversation_ui_tick(true, true);
    click(questions, "Which?");
    nearic_conversation_ui_tick(true, true);
    snapshot(false);
    nearic_conversation_ui_tick(true, true);
    lv_obj_t *action = lv_obj_get_parent(label(overlay, "Свой ответ"));
    lv_obj_t *glyph = lv_obj_get_child(action, 0);
    assert(lv_obj_check_type(glyph, &lv_image_class));
    lv_obj_t *reference = box_icon(screen, "mic", BOX_SMALL, BOX_COLORS_ACCENT);
    if (!reference) reference = box_icon(screen, "wave", BOX_SMALL, BOX_COLORS_ACCENT);
    assert(reference && lv_image_get_src(glyph) == lv_image_get_src(reference));
    lv_obj_delete(reference);
    click(overlay, "Свой ответ");
    nearic_conversation_ui_tick(true, true);
    assert(dictations == 1 && !label(overlay, "Second"));
    click(overlay, "Отмена");
    nearic_conversation_ui_tick(true, true);
    click(overlay, "Second");
    click(overlay, "Second");
    nearic_conversation_ui_tick(true, true);
    assert(answers == 1 && selections == 1 && reads == 1);
    incoming.epoch++;
    incoming.supported = false;
    nearic_conversation_ui_tick(true, true);
    assert(!nearic_conversation_ui_visible() && !label(screen, "Which?") && !label(screen, "Keyboard"));
    lv_deinit();
}
