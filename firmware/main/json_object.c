#include "json_object.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"

/* CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL keeps small malloc() blocks internal. cJSON nodes
 * and short strings are all small, so request PSRAM explicitly. heap_caps_free and free()
 * both release blocks from either region. */
static void *json_malloc(size_t size)
{
    void *block = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return block != NULL ? block : heap_caps_malloc(size, MALLOC_CAP_DEFAULT);
}
#endif

void nearic_json_use_external_ram(void)
{
#ifdef ESP_PLATFORM
    cJSON_Hooks hooks = {.malloc_fn = json_malloc, .free_fn = heap_caps_free};
    cJSON_InitHooks(&hooks);
#endif
}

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
