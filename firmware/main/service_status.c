#include "service_status.h"

#include <string.h>

#include "json_object.h"

static const char *read_id(const cJSON *object, const char *field)
{
    return nearic_json_ascii_token(cJSON_GetObjectItemCaseSensitive(object, field), 64);
}

void nearic_service_status_receive(nearic_service_status_t *status, const cJSON *snapshot,
                                   uint64_t uptime_ms)
{
    const char *acknowledged = read_id(snapshot, "acknowledgedOperationId");
    if (status->pending && acknowledged != NULL && strcmp(acknowledged, status->operation_id) == 0) {
        status->pending = false;
    }
    if (status->pending) {
        return;
    }

    const cJSON *command = cJSON_GetObjectItemCaseSensitive(snapshot, "command");
    if (!nearic_json_unique_keys(command)) {
        return;
    }
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(command, "type"));
    const char *operation = read_id(command, "operationId");
    if (type == NULL || strcmp(type, "get_status") != 0 || operation == NULL ||
        strcmp(operation, status->operation_id) == 0) {
        return;
    }
    const cJSON *binding_field = cJSON_GetObjectItemCaseSensitive(command, "bindingId");
    const char *binding = nearic_json_ascii_token(binding_field, sizeof(status->binding_id) - 1);
    if (binding_field != NULL) {
        const char *active_binding = read_id(snapshot, "bindingId");
        if (binding == NULL || active_binding == NULL || strcmp(binding, active_binding) != 0) {
            return;
        }
    } else {
        const char *registration = read_id(snapshot, "registrationStatus");
        if (registration == NULL || strcmp(registration, "registered") != 0 || cJSON_GetArraySize(command) != 2) {
            return;
        }
    }

    strcpy(status->operation_id, operation);
    strcpy(status->binding_id, binding != NULL ? binding : "");
    status->uptime_ms = uptime_ms;
    status->pending = true;
}

cJSON *nearic_service_status_result(const nearic_service_status_t *status, const char *firmware_version)
{
    if (!status->pending) {
        return NULL;
    }
    cJSON *result = cJSON_CreateObject();
    if (!cJSON_AddStringToObject(result, "operationId", status->operation_id) ||
        (status->binding_id[0] != '\0' && !cJSON_AddStringToObject(result, "bindingId", status->binding_id)) ||
        !cJSON_AddStringToObject(result, "firmwareVersion", firmware_version) ||
        !cJSON_AddNumberToObject(result, "uptimeMs", status->uptime_ms)) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}
