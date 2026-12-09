#include "demo_wire.h"

#include <string.h>

static void copy_string(char *dst, size_t dst_size, const cJSON *parent, const char *key, const char *fallback)
{
    const char *src = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parent, key));
    if (src == NULL || src[0] == '\0') {
        src = fallback != NULL ? fallback : "";
    }
    size_t len = strlen(src);
    if (len >= dst_size) {
        len = dst_size - 1;
        // Avoid splitting a multi-byte UTF-8 sequence.
        while (len > 0 && ((unsigned char)src[len] & 0xc0u) == 0x80u) {
            --len;
        }
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static uint32_t read_u32(const cJSON *parent, const char *key, uint32_t fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > (double)UINT32_MAX) {
        return fallback;
    }
    return (uint32_t)item->valuedouble;
}

static uint8_t read_u8_clamped(const cJSON *parent, const char *key, uint8_t fallback, uint8_t max_value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0) {
        return fallback;
    }
    if (item->valuedouble > max_value) {
        return max_value;
    }
    return (uint8_t)item->valuedouble;
}

static nearic_demo_mode_t parse_mode(const char *mode)
{
    if (mode == NULL) return NEARIC_DEMO_MODE_IDLE;
    if (strcmp(mode, "listen") == 0) return NEARIC_DEMO_MODE_LISTEN;
    if (strcmp(mode, "work") == 0) return NEARIC_DEMO_MODE_WORK;
    if (strcmp(mode, "speak") == 0) return NEARIC_DEMO_MODE_SPEAK;
    if (strcmp(mode, "ask") == 0) return NEARIC_DEMO_MODE_ASK;
    if (strcmp(mode, "busy") == 0) return NEARIC_DEMO_MODE_BUSY;
    if (strcmp(mode, "alert") == 0) return NEARIC_DEMO_MODE_ALERT;
    if (strcmp(mode, "offline") == 0) return NEARIC_DEMO_MODE_OFFLINE;
    return NEARIC_DEMO_MODE_IDLE;
}

static nearic_demo_screen_t parse_screen(const char *screen)
{
    if (screen == NULL) return NEARIC_DEMO_SCREEN_UNCHANGED;
    if (strcmp(screen, "home") == 0) return NEARIC_DEMO_SCREEN_HOME;
    if (strcmp(screen, "sessions") == 0) return NEARIC_DEMO_SCREEN_SESSIONS;
    if (strcmp(screen, "questions") == 0) return NEARIC_DEMO_SCREEN_QUESTIONS;
    if (strcmp(screen, "chat") == 0) return NEARIC_DEMO_SCREEN_CHAT;
    if (strcmp(screen, "request") == 0) return NEARIC_DEMO_SCREEN_REQUEST;
    if (strcmp(screen, "settings") == 0) return NEARIC_DEMO_SCREEN_SETTINGS;
    return NEARIC_DEMO_SCREEN_UNCHANGED;
}

bool nearic_demo_parse_snapshot(const cJSON *snapshot, nearic_demo_state_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (snapshot == NULL || !cJSON_IsObject(snapshot)) {
        return false;
    }
    const cJSON *demo = cJSON_GetObjectItemCaseSensitive(snapshot, "demoState");
    if (demo == NULL || !cJSON_IsObject(demo)) {
        return false;
    }

    out->active = true;
    out->revision = read_u32(demo, "revision", 0);
    out->mode = parse_mode(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(demo, "mode")));
    out->screen = parse_screen(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(demo, "screen")));
    copy_string(out->work_text, sizeof(out->work_text), demo, "workText", NULL);
    copy_string(out->speak_text, sizeof(out->speak_text), demo, "speakText", NULL);
    copy_string(out->audio_path, sizeof(out->audio_path), demo, "audioPath", NULL);
    out->audio_revision = read_u32(demo, "audioRevision", 0);
    out->unread_count = read_u8_clamped(demo, "unreadCount", 0, 99);
    out->question_count = read_u8_clamped(demo, "questionCount", 0, 99);

    const cJSON *question = cJSON_GetObjectItemCaseSensitive(demo, "question");
    if (cJSON_IsObject(question)) {
        copy_string(out->question.id, sizeof(out->question.id), question, "id", "q-demo");
        copy_string(out->question.title, sizeof(out->question.title), question, "title", NULL);
        if (out->question.title[0] != '\0') {
            out->has_question = true;
            copy_string(out->question.detail, sizeof(out->question.detail), question, "detail", NULL);
            copy_string(out->question.yes, sizeof(out->question.yes), question, "yes", "Да");
            copy_string(out->question.no, sizeof(out->question.no), question, "no", "Нет");
            copy_string(out->question.positive, sizeof(out->question.positive), question, "positive", "Принято");
            copy_string(out->question.negative, sizeof(out->question.negative), question, "negative", "Отклонено");
        }
    }

    const cJSON *chat = cJSON_GetObjectItemCaseSensitive(demo, "chat");
    if (cJSON_IsArray(chat)) {
        const cJSON *entry = NULL;
        cJSON_ArrayForEach(entry, chat) {
            if (out->chat_count >= NEARIC_DEMO_MAX_CHAT) {
                break;
            }
            if (!cJSON_IsObject(entry)) {
                continue;
            }
            nearic_demo_message_t *dst = &out->chat[out->chat_count];
            copy_string(dst->text, sizeof(dst->text), entry, "text", NULL);
            if (dst->text[0] == '\0') {
                continue;
            }
            const char *from = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "from"));
            dst->from_user = from != NULL && strcmp(from, "user") == 0;
            ++out->chat_count;
        }
    }
    return true;
}

cJSON *nearic_demo_encode_answer(const nearic_demo_answer_t *answer)
{
    if (answer == NULL || !answer->pending || answer->question_id[0] == '\0') {
        return NULL;
    }
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) {
        return NULL;
    }
    if (!cJSON_AddStringToObject(json, "questionId", answer->question_id) ||
        !cJSON_AddStringToObject(json, "choice", answer->choice_yes ? "yes" : "no") ||
        (answer->label[0] != '\0' && !cJSON_AddStringToObject(json, "label", answer->label))) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}
