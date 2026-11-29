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
