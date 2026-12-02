#include "json_object.h"

bool nearic_json_unique_keys(const cJSON *object)
{
    if (!cJSON_IsObject(object)) {
        return false;
    }
    for (const cJSON *field = object->child; field != NULL; field = field->next) {
        if (cJSON_GetObjectItemCaseSensitive(object, field->string) != field) {
            return false;
        }
    }
    return true;
}

const char *nearic_json_ascii_token(const cJSON *item, size_t max_length)
{
    const char *text = cJSON_GetStringValue(item);
    if (text == NULL || text[0] == '\0') {
        return NULL;
    }
    for (size_t length = 0; text[length] != '\0'; ++length) {
        const unsigned char character = (unsigned char)text[length];
        if (length == max_length || character < 0x21 || character > 0x7e) {
            return NULL;
        }
    }
    return text;
}
