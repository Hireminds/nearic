#include "registration.h"

#include <stddef.h>
#include <string.h>

#include "json_object.h"

static bool read_ascii_token(const cJSON *item, char *out, size_t capacity)
{
    const char *text = cJSON_GetStringValue(item);
    if (text == NULL) {
        return false;
    }
    size_t length = 0;
    while (length < capacity && text[length] != '\0') {
        unsigned char character = (unsigned char)text[length];
        if (character < 0x21 || character > 0x7e) {
            return false;
        }
        ++length;
    }
    if (length == 0 || length == capacity) {
        return false;
    }
    memcpy(out, text, length + 1);
    return true;
}

static bool has_value(const cJSON *item)
{
    return item != NULL && !cJSON_IsNull(item);
}

bool nearic_registration_parse(const cJSON *snapshot, nearic_registration_t *registration)
{
    if (registration == NULL) {
        return false;
    }
    *registration = (nearic_registration_t){0};
    if (!nearic_json_unique_keys(snapshot)) {
        return false;
    }
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(snapshot, "registrationStatus"));
    if (status == NULL) {
        return false;
    }

    nearic_registration_t parsed = {0};
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(snapshot, "registrationCode");
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(snapshot, "registrationCodeRevision");
    const cJSON *binding = cJSON_GetObjectItemCaseSensitive(snapshot, "bindingId");
    if (strcmp(status, "registered") == 0) {
        char binding_id[65];
        if (has_value(code) || has_value(revision) ||
            (has_value(binding) && !read_ascii_token(binding, binding_id, sizeof(binding_id)))) {
            return false;
        }
        parsed.phase = has_value(binding) ? NEARIC_REGISTRATION_BOUND : NEARIC_REGISTRATION_REGISTERED;
    } else if (strcmp(status, "pending") == 0) {
        if (has_value(binding) ||
            (has_value(revision) && !read_ascii_token(revision, parsed.revision, sizeof(parsed.revision)))) {
            return false;
        }
        parsed.phase = has_value(revision) ? NEARIC_REGISTRATION_CODE_EXPIRED : NEARIC_REGISTRATION_WAITING;
        if (has_value(code)) {
            const cJSON *duration = cJSON_GetObjectItemCaseSensitive(code, "remainingSeconds");
            // Validate the double before converting; reject fractional, NaN
            // and out-of-range values from the transport.
            if (!nearic_json_unique_keys(code) || !cJSON_IsNumber(duration) ||
                !(duration->valuedouble >= 1 && duration->valuedouble <= UINT32_MAX) ||
                (uint32_t)duration->valuedouble != duration->valuedouble ||
                !read_ascii_token(cJSON_GetObjectItemCaseSensitive(code, "value"), parsed.code, sizeof(parsed.code))) {
                return false;
            }
            parsed.phase = NEARIC_REGISTRATION_CODE_READY;
            parsed.remaining_seconds = (uint32_t)duration->valuedouble;
        }
    } else {
        return false;
    }

    *registration = parsed;
    return true;
}

void nearic_registration_elapse(nearic_registration_t *registration, uint32_t seconds)
{
    if (registration->phase != NEARIC_REGISTRATION_CODE_READY) {
        return;
    }
    if (seconds < registration->remaining_seconds) {
        registration->remaining_seconds -= seconds;
        return;
    }
    memset(registration->code, 0, sizeof(registration->code));
    registration->remaining_seconds = 0;
    registration->phase = registration->revision[0] == '\0'
        ? NEARIC_REGISTRATION_WAITING : NEARIC_REGISTRATION_CODE_EXPIRED;
}
