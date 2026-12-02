#include "volume_wire.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "json_object.h"

cJSON *nearic_volume_encode_change(const nearic_volume_change_t *change)
{
    // Emit the integer directly so cJSON's double formatting cannot round it.
    char revision[sizeof("18446744073709551615")];
    snprintf(revision, sizeof(revision), "%" PRIu64, change->base_revision);
    cJSON *json = cJSON_CreateObject();
    if (!cJSON_AddStringToObject(json, "id", change->id) ||
        !cJSON_AddRawToObject(json, "baseRevision", revision) ||
        !cJSON_AddNumberToObject(json, "value", change->value)) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

static bool read_uint(const cJSON *object, const char *key, uint64_t maximum, uint64_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= 0) || item->valuedouble > maximum) {
        return false;
    }
    const uint64_t value = (uint64_t)item->valuedouble;
    if ((double)value != item->valuedouble) {
        return false;
    }
    *out = value;
    return true;
}

static bool read_ack(const cJSON *ack, nearic_volume_snapshot_t *snapshot)
{
    if (cJSON_IsNull(ack)) {
        return true;
    }
    if (!nearic_json_unique_keys(ack)) {
        return false;
    }
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ack, "id"));
    const char *outcome = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ack, "outcome"));
    if (!nearic_volume_valid_change_id(id) || outcome == NULL) {
        return false;
    }
    if (strcmp(outcome, "applied") == 0) {
        snapshot->ack = NEARIC_VOLUME_APPLIED;
    } else if (strcmp(outcome, "superseded") == 0) {
        snapshot->ack = NEARIC_VOLUME_SUPERSEDED;
    } else {
        return false;
    }
    memcpy(snapshot->change_id, id, sizeof(snapshot->change_id));
    return true;
}

bool nearic_volume_parse_snapshot(const cJSON *response, nearic_volume_snapshot_t *snapshot)
{
    nearic_volume_snapshot_t result = {0};
    uint64_t value;
    const cJSON *volume = cJSON_GetObjectItemCaseSensitive(response, "volume");
    const cJSON *ack = cJSON_GetObjectItemCaseSensitive(response, "volumeAck");
    if (!nearic_json_unique_keys(volume) ||
        !read_uint(volume, "value", NEARIC_VOLUME_MAX, &value) ||
        !read_uint(volume, "revision", NEARIC_VOLUME_MAX_REVISION, &result.revision) ||
        !read_ack(ack, &result)) {
        return false;
    }
    result.value = (uint8_t)value;
    *snapshot = result;
    return true;
}
