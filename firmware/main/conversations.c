#include "conversations.h"

#include <string.h>
#include "json_object.h"

static const cJSON *field(const cJSON *object, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(object, name);
}

const char *nearic_conversation_text(const cJSON *object, const char *name)
{
    const char *text = cJSON_GetStringValue(field(object, name));
    return text ? text : "";
}

uint32_t nearic_conversation_number(const cJSON *object, const char *name)
{
    const double n = cJSON_GetNumberValue(field(object, name));
    return n >= 0 && n <= UINT32_MAX && n == (uint32_t)n ? (uint32_t)n : 0;
}

static bool valid_number(const cJSON *item, const char *name)
{
    return nearic_conversation_number(item, name) == cJSON_GetNumberValue(field(item, name));
}

static bool read_key(const cJSON *item, const char *name, char dst[NEARIC_CONVERSATION_KEY])
{
    const char *s = nearic_json_ascii_token(field(item, name), NEARIC_CONVERSATION_KEY - 1);
    if (!s) return false;
    strcpy(dst, s);
    return true;
}

bool nearic_conversation_snapshot(const cJSON *page, nearic_recipient_t *active)
{
    if (!nearic_json_unique_keys(page) ||
        strcmp(nearic_conversation_text(page, "type"), "conversation.snapshot") ||
        !cJSON_IsArray(field(page, "sessions")) || !cJSON_IsArray(field(page, "questions")) ||
        !cJSON_IsArray(field(page, "messages")) || !valid_number(page, "revision")) return false;

    nearic_recipient_t current = {.revision = nearic_conversation_number(page, "revision")};
    if (!cJSON_IsNull(field(page, "activeSessionId"))) {
        if (!read_key(page, "activeSessionId", current.session)) return false;
        current.generation = nearic_conversation_number(page, "activeGeneration");
        if (!valid_number(page, "activeGeneration")) return false;
    }
    *active = current;
    return true;
}

bool nearic_conversation_target(const cJSON *item, uint32_t revision, nearic_answer_target_t *target)
{
    nearic_answer_target_t t = {.recipient = {
        .revision = revision, .generation = nearic_conversation_number(item, "generation")
    }};
    if (!nearic_json_unique_keys(item) || !valid_number(item, "generation") ||
        !read_key(item, "sessionId", t.recipient.session) ||
        (field(item, "questionId") && !read_key(item, "questionId", t.question))) return false;
    *target = t;
    return true;
}

const cJSON *nearic_conversation_find(const cJSON *page, const nearic_answer_target_t *target)
{
    const nearic_recipient_t *r = &target->recipient;
    const cJSON *item;
    if (!target->question[0]) {
        item = field(page, "currentSession");
        if (!strcmp(r->session, nearic_conversation_text(item, "sessionId")) &&
            valid_number(item, "generation") &&
            r->generation == nearic_conversation_number(item, "generation")) return item;
    }
    cJSON_ArrayForEach(item, field(page, target->question[0] ? "questions" : "sessions")) {
        if (!strcmp(r->session, nearic_conversation_text(item, "sessionId")) &&
            valid_number(item, "generation") &&
            r->generation == nearic_conversation_number(item, "generation") &&
            !strcmp(target->question, nearic_conversation_text(item, "questionId"))) return item;
    }
    return NULL;
}

bool nearic_conversation_answerable(const cJSON *item)
{
    const char *state = nearic_conversation_text(item, "state");
    return cJSON_IsTrue(field(item, "canAnswer")) && (!strcmp(state, "open") || !strcmp(state, "rejected"));
}

bool nearic_conversation_own_message(const cJSON *message)
{
    /* Role, not origin. Keyboard, BOX and cabinet messages share one outgoing style. */
    return !strcmp(nearic_conversation_text(message, "author"), "owner");
}

char *nearic_conversation_encode(const nearic_conversation_request_t *request, const char *request_id)
{
    const nearic_answer_target_t *target = request->target;
    const bool get = request->action == NEARIC_CONVERSATION_GET;
    cJSON *root = cJSON_CreateObject();
    char *out = NULL;
    if (!root || !request_id || !*request_id ||
        !cJSON_AddStringToObject(root, "type", get ? "conversation.get" : "conversation.action") ||
        !cJSON_AddStringToObject(root, "requestId", request_id)) goto done;
    if (target && target->recipient.session[0]) {
        if (!cJSON_AddStringToObject(root, "sessionId", target->recipient.session)) goto done;
        if (!get && !cJSON_AddNumberToObject(root, "generation", target->recipient.generation)) goto done;
    } else if (!get) goto done;

    switch (request->action) {
    case NEARIC_CONVERSATION_GET:
        if (target && target->question[0] &&
            !cJSON_AddStringToObject(root, "questionId", target->question)) goto done;
        if (request->before && *request->before &&
            !cJSON_AddStringToObject(root, "before", request->before)) goto done;
        if (!cJSON_AddNumberToObject(root, "sessionOffset", request->session_offset) ||
            !cJSON_AddNumberToObject(root, "questionOffset", request->question_offset)) goto done;
        break;
    case NEARIC_CONVERSATION_SELECT:
        if (!cJSON_AddStringToObject(root, "action", "select") ||
            !cJSON_AddNumberToObject(root, "revision", target->recipient.revision)) goto done;
        break;
    case NEARIC_CONVERSATION_READ:
        if (!request->through || !*request->through ||
            !cJSON_AddStringToObject(root, "action", "read") ||
            !cJSON_AddStringToObject(root, "through", request->through)) goto done;
        break;
    case NEARIC_CONVERSATION_ANSWER: {
        if (!target->question[0] || !target->answer_id[0] ||
            request->option_count == 0 || request->option_count > NEARIC_CONVERSATION_OPTIONS ||
            !cJSON_AddStringToObject(root, "action", "answer") ||
            !cJSON_AddStringToObject(root, "questionId", target->question) ||
            !cJSON_AddStringToObject(root, "answerId", target->answer_id)) goto done;
        cJSON *options = cJSON_AddArrayToObject(root, "optionIds");
        if (!options) goto done;
        for (unsigned i = 0; i < request->option_count; ++i) {
            const char *id = request->option_ids[i];
            /* The form limits an ID to 64 characters. cJSON stores UTF-8 bytes. */
            if (!id || !*id || strlen(id) > 64U * 4U) goto done;
            cJSON *value = cJSON_CreateString(id);
            if (!value || !cJSON_AddItemToArray(options, value)) {
                cJSON_Delete(value);
                goto done;
            }
        }
        break;
    }
    default: goto done;
    }
    out = cJSON_PrintUnformatted(root);
done:
    cJSON_Delete(root);
    return out;
}
