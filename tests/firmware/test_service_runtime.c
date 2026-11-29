#include <assert.h>
#include <setjmp.h>
#include <string.h>

#include "device_access.h"
#include "device_bootstrap.h"
#include "freertos/task.h"
#include "service_runtime.h"
#include "service_sync.h"

static jmp_buf finished;
static TaskFunction_t service_task;
static void *task_context;
static int64_t now = INT64_C(1000000);
static unsigned clock_calls;
static unsigned access_calls;
static unsigned sync_calls;
static unsigned waits;
static unsigned clear_calls;

int xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack_bytes, void *context,
                unsigned priority, TaskHandle_t *task)
{
    assert(strcmp(name, "nearic_service") == 0);
    assert(stack_bytes >= 4096 && priority > 0);
    service_task = fn;
    task_context = context;
    *task = &now;
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == &now);
}

int64_t esp_timer_get_time(void)
{
    return now;
}

bool nearic_https_valid_origin(const nearic_update_endpoint_t *origin)
{
    return origin != NULL && origin->host != NULL && origin->ca_pem != NULL;
}

esp_err_t nearic_clock_sync(const nearic_clock_source_t *source)
{
    assert(strcmp(source->host, "time.fixture.invalid") == 0);
    ++clock_calls;
    return clock_calls > 1 ? ESP_OK : ESP_FAIL;
}

esp_err_t nearic_device_get_access(const nearic_update_endpoint_t *origin,
                                   nearic_device_grant_t *grant, int *http_status)
{
    assert(clock_calls == 2);
    assert(origin->access_token == NULL);
    assert(strcmp(origin->host, "nearic.fixture.invalid") == 0);
    strcpy(grant->access_token, "placeholder-grant");
    *http_status = 0;
    ++access_calls;
    return ESP_OK;
}

esp_err_t nearic_device_access_clear(void)
{
    ++clear_calls;
    return ESP_OK;
}

esp_err_t nearic_service_sync(nearic_service_ota_t *ota, const nearic_update_endpoint_t *endpoint,
                              const nearic_service_sync_input_t *input,
                              nearic_service_sync_output_t *output)
{
    assert(clock_calls == 2 && access_calls == 1);
    assert(input->can_update == NULL && !ota->staged);
    assert(strcmp(endpoint->access_token, "placeholder-grant") == 0);
    *output = (nearic_service_sync_output_t){ .http_status = 200 };
    switch (++sync_calls) {
    case 1:
        assert(input->renew_registration_code == NULL);
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"pending\","
            "\"registrationCode\":{\"value\":\"123456\",\"remainingSeconds\":3},"
            "\"registrationCodeRevision\":\"revision-fixture\"}");
        break;
    case 2:
        assert(input->renew_registration_code != NULL &&
               strcmp(input->renew_registration_code, "revision-fixture") == 0);
        // Reconfigure the radio before this response is delivered.
        nearic_service_runtime_set_online(false);
        nearic_service_runtime_set_online(true);
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"stale\"}");
        break;
    case 3:
        assert(input->renew_registration_code == NULL);
        output->http_status = 403;
        return ESP_FAIL;
    default:
        assert(false);
    }
    assert(output->snapshot != NULL);
    return ESP_OK;
}

uint32_t ulTaskNotifyTake(int clear, TickType_t delay)
{
    assert(clear == pdTRUE);
    nearic_registration_t registration;
    nearic_service_runtime_get_registration(&registration);
    switch (++waits) {
    case 1:
        assert(delay == 4000 && clock_calls == 1 && sync_calls == 0 && access_calls == 0);
        assert(registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 2:
        assert(sync_calls == 1 && registration.phase == NEARIC_REGISTRATION_CODE_READY);
        assert(strcmp(registration.code, "123456") == 0 && registration.remaining_seconds == 3);
        now += INT64_C(3000000);
        nearic_service_runtime_get_registration(&registration);
        assert(registration.phase == NEARIC_REGISTRATION_CODE_EXPIRED && registration.code[0] == '\0');
        nearic_service_runtime_renew_code();
        break;
    case 3:
        assert(sync_calls == 2 && registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 4:
        assert(sync_calls == 3 && registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 5:
        assert(sync_calls == 3 && clear_calls == 1 && delay == portMAX_DELAY);
        longjmp(finished, 1);
    default:
        assert(false);
    }
    return 0;
}

int main(void)
{
    const nearic_pilot_profile_t profile = {
        .origin = { .host = "nearic.fixture.invalid", .port = 443, .ca_pem = "fixture", .timeout_ms = 2000 },
        .clock = { .host = "time.fixture.invalid" },
        .registration_url = "https://nearic.fixture.invalid/box",
    };
    nearic_pilot_profile_t invalid = profile;
    invalid.registration_url = "http://nearic.fixture.invalid/box";
    assert(nearic_service_runtime_start(&invalid) == ESP_ERR_INVALID_ARG);
    invalid = profile;
    invalid.origin.access_token = "embedded-token";
    assert(nearic_service_runtime_start(&invalid) == ESP_ERR_INVALID_ARG);
    assert(nearic_service_runtime_start(&profile) == ESP_OK);
    nearic_service_runtime_set_online(true);
    if (setjmp(finished) == 0) {
        service_task(task_context);
        assert(false);
    }
    return 0;
}
