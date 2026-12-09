#include <assert.h>
#include <string.h>

#include "demo_wire.h"

int main(void)
{
    nearic_demo_state_t state;
    cJSON *empty = cJSON_Parse("{\"registrationStatus\":\"registered\"}");
    assert(empty != NULL);
    assert(!nearic_demo_parse_snapshot(empty, &state));
    assert(!state.active);
    cJSON_Delete(empty);

    cJSON *payload = cJSON_Parse(
        "{\"registrationStatus\":\"registered\",\"demoState\":{"
        "\"revision\":7,\"mode\":\"ask\",\"screen\":\"request\","
        "\"workText\":\"Собираю отчёт\",\"speakText\":\"Перенести встречу?\","
        "\"audioPath\":\"/device/v1/demo-audio/0123456789abcdef01234567\",\"audioRevision\":3,"
        "\"unreadCount\":2,\"questionCount\":1,"
        "\"question\":{\"id\":\"q-42\",\"title\":\"Перенести созвон?\",\"detail\":\"Пятница 15:00\","
        "\"yes\":\"Перенести\",\"no\":\"Оставить\",\"positive\":\"Перенесено\",\"negative\":\"Оставлено\"},"
        "\"chat\":[{\"from\":\"user\",\"text\":\"Собери сводку\"},{\"from\":\"agent\",\"text\":\"Готово\"}]"
        "}}");
    assert(payload != NULL);
    assert(nearic_demo_parse_snapshot(payload, &state));
    assert(state.active);
    assert(state.revision == 7);
    assert(state.mode == NEARIC_DEMO_MODE_ASK);
    assert(state.screen == NEARIC_DEMO_SCREEN_REQUEST);
    assert(strcmp(state.work_text, "Собираю отчёт") == 0);
    assert(strcmp(state.audio_path, "/device/v1/demo-audio/0123456789abcdef01234567") == 0);
    assert(state.audio_revision == 3);
    assert(state.unread_count == 2 && state.question_count == 1);
    assert(state.has_question);
    assert(strcmp(state.question.id, "q-42") == 0);
    assert(strcmp(state.question.yes, "Перенести") == 0);
    assert(state.chat_count == 2);
    assert(state.chat[0].from_user && strcmp(state.chat[0].text, "Собери сводку") == 0);
    assert(!state.chat[1].from_user && strcmp(state.chat[1].text, "Готово") == 0);
    cJSON_Delete(payload);

    nearic_demo_answer_t answer = {
        .pending = true,
        .question_id = "q-42",
        .choice_yes = true,
        .label = "Перенести",
    };
    cJSON *encoded = nearic_demo_encode_answer(&answer);
    assert(encoded != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(encoded, "questionId")), "q-42") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(encoded, "choice")), "yes") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(encoded, "label")), "Перенести") == 0);
    cJSON_Delete(encoded);
    return 0;
}
