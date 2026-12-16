#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "conversations.h"
#include "voice_stream_wire.h"

static cJSON *encoded(nearic_conversation_request_t request)
{
    char *wire = nearic_conversation_encode(&request, "req");
    assert(wire);
    cJSON *obj = cJSON_Parse(wire);
    cJSON_free(wire);
    assert(obj && !strcmp(nearic_conversation_text(obj, "requestId"), "req"));
    return obj;
}

int main(void)
{
    cJSON *page = cJSON_Parse(
        "{\"type\":\"conversation.snapshot\",\"revision\":4,\"activeSessionId\":\"A\",\"activeGeneration\":5,"
        "\"sessions\":[{\"sessionId\":\"B\",\"generation\":9,\"unread\":2}],"
        "\"questions\":[{\"questionId\":\"q\",\"generation\":9,\"sessionId\":\"B\",\"canAnswer\":true,\"state\":\"open\"}],"
        "\"messages\":[{\"messageId\":\"m\",\"author\":\"owner\",\"origin\":\"agent\"},{\"author\":\"agent\"}]}");
    nearic_recipient_t active;
    assert(nearic_conversation_snapshot(page, &active) && active.revision == 4 && active.generation == 5);
    assert(!strcmp(active.session, "A"));
    cJSON *msg = cJSON_GetObjectItem(page, "messages")->child;
    assert(nearic_conversation_own_message(msg) && !nearic_conversation_own_message(msg->next));
    nearic_answer_target_t session, target;
    assert(nearic_conversation_target(cJSON_GetObjectItem(page, "sessions")->child, 4, &session));
    assert(nearic_conversation_number(nearic_conversation_find(page, &session), "unread") == 2);
    assert(nearic_conversation_target(cJSON_GetObjectItem(page, "questions")->child, 4, &target));
    assert(nearic_conversation_answerable(nearic_conversation_find(page, &target)));
    ++target.recipient.generation;
    assert(!nearic_conversation_find(page, &target));
    --target.recipient.generation;
    cJSON *request = encoded((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_GET,
        .session_offset = 10, .question_offset = 4, .target = &session, .before = "history"});
    assert(!strcmp(nearic_conversation_text(request, "sessionId"), "B"));
    assert(!strcmp(nearic_conversation_text(request, "before"), "history"));
    assert(nearic_conversation_number(request, "sessionOffset") == 10);
    assert(nearic_conversation_number(request, "questionOffset") == 4);
    cJSON_Delete(request);
    request = encoded((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_SELECT, .target = &session});
    assert(!strcmp(nearic_conversation_text(request, "action"), "select"));
    assert(nearic_conversation_number(request, "revision") == 4);
    assert(!strcmp(active.session, "A"));
    cJSON_Delete(request);
    request = encoded((nearic_conversation_request_t){.action = NEARIC_CONVERSATION_READ, .target = &session, .through = "m"});
    assert(!strcmp(nearic_conversation_text(request, "through"), "m"));
    cJSON_Delete(request);

    nearic_conversation_request_t answer = {.action = NEARIC_CONVERSATION_ANSWER, .target = &target,
                                            .option_ids = {"second", "first"}, .option_count = 2};
    assert(!nearic_conversation_encode(&answer, "request"));
    strcpy(target.answer_id, "0a0a0a0a-0000-4000-8000-000000000000");
    request = encoded(answer);
    assert(!strcmp(nearic_conversation_text(request, "sessionId"), "B"));
    assert(!strcmp(nearic_conversation_text(request, "questionId"), "q"));
    assert(nearic_conversation_number(request, "generation") == 9);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(request, "optionIds")->child), "second"));
    cJSON_Delete(request);

    assert(!nearic_voice_wire_encode_addressed_turn("turn", 1, NEARIC_VOICE_TRIGGER_WAKE_WORD, 0, NULL, 0, 0, &active, &target));
    char *wire = nearic_voice_wire_encode_addressed_turn("turn", 1, NEARIC_VOICE_TRIGGER_TAP_TO_TALK, 0, NULL, 0, 0, &active, &target);
    request = cJSON_Parse(wire);
    assert(!strcmp(nearic_conversation_text(request, "sessionId"), "B"));
    assert(!strcmp(nearic_conversation_text(request, "answerId"), target.answer_id));
    cJSON_Delete(request);
    cJSON_free(wire);
    cJSON_AddNumberToObject(page, "revision", 3);
    assert(!nearic_conversation_snapshot(page, &active));
    cJSON_Delete(page);
    return 0;
}
