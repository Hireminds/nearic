#include <assert.h>
#include <setjmp.h>
#include <string.h>

#include "audio_volume.h"
#include "demo_runtime.h"
#include "device_access.h"
#include "device_bootstrap.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "freertos/task.h"
#include "hero_store.h"
#include "service_runtime.h"
#include "service_status.h"
#include "service_sync.h"
#include "voice_stream_client.h"

static jmp_buf finished;
static TaskFunction_t service_task;
static void *task_context;
static int64_t now = INT64_C(1000000);
static unsigned clock_calls;
static unsigned access_calls;
static unsigned sync_calls;
static unsigned waits;
static unsigned clear_calls;
static unsigned first_uptime_ms;
static unsigned second_uptime_ms;
static unsigned volume_snapshots;
static unsigned disconnect_calls;
static unsigned configure_calls;
static unsigned configure_before_staged;
static bool mock_ota_locked;

const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t description = { .version = "0.1.0-fixture" };
    return &description;
}

void esp_restart(void)
{
    assert(false);
}

int xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack_bytes, void *context,
                            unsigned priority, TaskHandle_t *task, int core)
{
    assert(strcmp(name, "nearic_service") == 0);
    assert(stack_bytes >= 4096 && priority > 0 && core == 0);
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

esp_err_t nearic_clock_sync(const nearic_clock_source_t *source, const nearic_join_observer_t *observer)
{
    assert(strcmp(source->host, "time.fixture.invalid") == 0);
    nearic_join_step(observer, NEARIC_JOIN_CLOCK_REPLY);
    ++clock_calls;
    return clock_calls > 1 ? ESP_OK : ESP_FAIL;
}

esp_err_t nearic_device_get_access(const nearic_update_endpoint_t *origin,
                                   nearic_device_grant_t *grant, int *http_status,
                                   const nearic_join_observer_t *observer)
{
    assert(clock_calls == 2);
    assert(origin->access_token == NULL);
    assert(strcmp(origin->host, "nearic.fixture.invalid") == 0);
    strcpy(grant->access_token, "placeholder-grant");
    *http_status = 0;
    nearic_join_step(observer, NEARIC_JOIN_ACCESS);
    ++access_calls;
    return ESP_OK;
}

esp_err_t nearic_device_access_clear(void)
{
    ++clear_calls;
    return ESP_OK;
}

bool nearic_audio_volume_available(void)
{
    return true;
}

bool nearic_audio_volume_prepare(nearic_volume_change_t *change)
{
    if (sync_calls != 3 && sync_calls != 4) {
        return false;
    }
    *change = (nearic_volume_change_t){
        .active = true, .id = "00112233445566778899aabbccddeeff", .value = 45,
    };
    return true;
}

void nearic_audio_volume_receive(const nearic_volume_snapshot_t *snapshot)
{
    assert((sync_calls == 3 || sync_calls == 5) && snapshot->value == 45 && snapshot->revision == 1);
    ++volume_snapshots;
}

bool nearic_demo_runtime_prepare_answer(nearic_demo_answer_t *out)
{
    (void)out;
    return false;
}

void nearic_demo_runtime_ack_answer(const char *question_id)
{
    (void)question_id;
}

void nearic_demo_runtime_receive(const nearic_demo_state_t *state, const nearic_update_endpoint_t *endpoint)
{
    (void)state;
    (void)endpoint;
}

static bool mock_voice_core_available = false;
static bool mock_voice_spotter_available = false;
static bool mock_hero_ready = false;
static bool mock_hero_pending_dl = false;
static bool mock_hero_has_deferred = false;
static uint32_t mock_hero_ws_seq = 0;
static bool mock_supersede_mid_download = false;
static nearic_hero_desired_t mock_hero_desired;
static unsigned hero_stream_downloads;
static unsigned hero_stage_calls;
static unsigned hero_ws_notifications;
static unsigned hero_set_desired_calls;
static unsigned hero_failed_status_calls;

bool nearic_voice_core_available(void)
{
    return mock_voice_core_available;
}

bool nearic_voice_spotter_available(void)
{
    return mock_voice_spotter_available;
}

void nearic_voice_get_init_status(nearic_voice_init_status_t *out_status)
{
    if (out_status != NULL) {
        *out_status = (nearic_voice_init_status_t){
            .state = mock_voice_core_available ? (mock_voice_spotter_available ? "ready" : "spotter_degraded") : "failed",
            .stage = mock_voice_core_available ? (mock_voice_spotter_available ? "complete" : "wake_spotter") : "not_initialized",
            .err_code = mock_voice_core_available ? 0 : -1,
            .free_internal_bytes = 131072,
        };
    }
}

bool nearic_voice_presence_ota_locked(void)
{
    return mock_ota_locked;
}

bool nearic_voice_stream_client_get_active_wake(nearic_wake_word_model_t *out_model)
{
    (void)out_model;
    return false;
}

void nearic_voice_stream_client_configure(const nearic_update_endpoint_t *endpoint, bool registered_online)
{
    (void)endpoint;
    (void)registered_online;
    ++configure_calls;
}

void nearic_voice_stream_client_disconnect(void)
{
    ++disconnect_calls;
}

void nearic_voice_stream_client_notify_hero_status(const nearic_hero_active_report_t *report)
{
    assert(report != NULL);
    ++hero_ws_notifications;
}

esp_err_t nearic_https_stream_binary(const nearic_update_endpoint_t *endpoint, const char *path,
                                     size_t max_bytes, nearic_https_chunk_cb_t on_chunk, void *context,
                                     int *http_status)
{
    assert(endpoint != NULL && path != NULL);
    assert(max_bytes == 512U && on_chunk != NULL);
    uint8_t chunk[512];
    memset(chunk, 0x5A, sizeof(chunk));
    if (mock_supersede_mid_download) {
        mock_supersede_mid_download = false;
        ++mock_hero_ws_seq;
        mock_hero_pending_dl = false;
        const esp_err_t chunk_err = on_chunk(chunk, sizeof(chunk), context);
        assert(chunk_err == ESP_ERR_INVALID_STATE);
        ++hero_stream_downloads;
        if (http_status != NULL) *http_status = 200;
        return chunk_err;
    }
    assert(strcmp(path, "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp") == 0);
    assert(on_chunk(chunk, sizeof(chunk), context) == ESP_OK);
    ++hero_stream_downloads;
    if (http_status != NULL) *http_status = 200;
    return ESP_OK;
}

bool nearic_hero_runtime_ready(void) { return mock_hero_ready; }
uint32_t nearic_hero_runtime_ws_seq(void) { return mock_hero_ws_seq; }
bool nearic_hero_runtime_has_deferred(void) { return mock_hero_has_deferred; }
void nearic_hero_runtime_set_desired(const nearic_hero_desired_t *desired, bool voice_busy)
{
    assert(desired != NULL && desired->present && !voice_busy);
    mock_hero_desired = *desired;
    mock_hero_pending_dl = true;
    ++hero_set_desired_calls;
}
bool nearic_hero_runtime_has_pending_work(void) { return mock_hero_pending_dl; }
bool nearic_hero_runtime_process_pending(bool voice_busy, nearic_hero_desired_t *out_desired)
{
    if (voice_busy || !mock_hero_pending_dl) {
        return false;
    }
    if (out_desired != NULL) {
        *out_desired = mock_hero_desired;
    }
    return true;
}
void nearic_hero_runtime_set_status(nearic_hero_sync_status_t status, const char *error_code)
{
    (void)error_code;
    if (status == NEARIC_HERO_SYNC_FAILED) {
        ++hero_failed_status_calls;
    }
}
esp_err_t nearic_hero_runtime_stage_downloaded(const nearic_hero_desired_t *desired,
                                               const uint8_t *bytes,
                                               size_t len,
                                               bool voice_busy,
                                               bool *out_activated_now)
{
    assert(desired != NULL && strcmp(desired->hero_id, "gyrobot") == 0);
    assert(bytes != NULL && len == 512U && voice_busy);
    mock_hero_pending_dl = false;
    ++hero_stage_calls;
    if (out_activated_now != NULL) *out_activated_now = false;
    return ESP_OK;
}
esp_err_t nearic_hero_runtime_stage_downloaded_if_current(const nearic_hero_desired_t *desired,
                                                          const uint8_t *bytes,
                                                          size_t len,
                                                          uint32_t expected_ws_seq,
                                                          bool *out_activated_now)
{
    if (expected_ws_seq != mock_hero_ws_seq) {
        return ESP_ERR_INVALID_STATE;
    }
    return nearic_hero_runtime_stage_downloaded(desired, bytes, len, true, out_activated_now);
}
bool nearic_hero_runtime_get_report(nearic_hero_active_report_t *out_report)
{
    if (!mock_hero_ready || out_report == NULL) {
        return false;
    }
    memset(out_report, 0, sizeof(*out_report));
    strcpy(out_report->hero_id, "explorer");
    strcpy(out_report->version, "1.0.0");
    out_report->sync_status = NEARIC_HERO_SYNC_SYNCED;
    return true;
}

static void expect_result(const cJSON *result, const char *operation, const char *binding, unsigned uptime_ms)
{
    assert(cJSON_IsObject(result));
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result, "operationId")), operation) == 0);
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(result, "bindingId");
    if (binding == NULL) {
        assert(field == NULL);
    } else {
        assert(cJSON_IsString(field) && strcmp(field->valuestring, binding) == 0);
    }
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result, "firmwareVersion")), "0.1.0-fixture") == 0);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(result, "uptimeMs")) == uptime_ms);
}

esp_err_t nearic_service_sync(nearic_service_ota_t *ota, const nearic_update_endpoint_t *endpoint,
                              const nearic_service_sync_input_t *input,
                              nearic_service_sync_output_t *output)
{
    assert(clock_calls == 2 && access_calls == 1);
    // The seventh response stages an image; the eighth sync must activate it.
    assert(input->can_update != NULL && ota->staged == (sync_calls == 7));
    assert(input->voice_init_status != NULL && input->voice_init_status->free_internal_bytes == 131072);
    if (sync_calls == 6) {
        assert(input->capability_count == 7 &&
               strcmp(input->capabilities[5], "voice_duplex_v1") == 0 &&
               strcmp(input->capabilities[6], "hero_pack_v1") == 0);
        assert(strcmp(input->voice_init_status->state, "spotter_degraded") == 0);
        assert(input->active_hero != NULL && strcmp(input->active_hero->hero_id, "explorer") == 0);
    } else if (sync_calls == 7 || sync_calls == 8 || sync_calls == 9) {
        assert(input->capability_count == 6 && strcmp(input->capabilities[5], "hero_pack_v1") == 0);
        assert(input->active_hero != NULL && strcmp(input->active_hero->hero_id, "explorer") == 0);
    } else {
        assert(input->capability_count == 5);
        assert(input->active_hero == NULL);
    }
    assert(strcmp(input->capabilities[0], "status") == 0);
    assert(strcmp(input->capabilities[1], "pairing_display") == 0);
    assert(strcmp(input->capabilities[2], "ota") == 0);
    assert(strcmp(input->capabilities[3], "channel_status") == 0);
    assert(strcmp(input->capabilities[4], "volume") == 0);
    assert((input->volume_change != NULL) == (sync_calls == 3 || sync_calls == 4));
    assert(strcmp(endpoint->access_token, "placeholder-grant") == 0);
    *output = (nearic_service_sync_output_t){ .http_status = 200 };
    switch (++sync_calls) {
    case 1:
        assert(input->renew_registration_code == NULL && input->operation_result == NULL);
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
        unsigned disconnects = disconnect_calls;
        assert(!input->can_update(input->context));
        assert(disconnect_calls == disconnects);
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"stale\","
            "\"command\":{\"type\":\"get_status\",\"operationId\":\"op-stale\",\"bindingId\":\"stale\"}}");
        output->volume_available = true;
        output->volume = (nearic_volume_snapshot_t){.value = 65, .revision = 2};
        break;
    case 3:
        assert(input->renew_registration_code == NULL && input->operation_result == NULL);
        // An active voice turn blocks the download and keeps its connection.
        mock_ota_locked = true;
        unsigned before_download = disconnect_calls;
        {
            nearic_join_status_t dl_join;
            nearic_registration_t dl_reg;
            assert(!input->can_update(input->context));
            assert(disconnect_calls == before_download);
            nearic_service_runtime_get_registration(&dl_reg, &dl_join);
            assert(dl_join.step == NEARIC_JOIN_CODE && !dl_join.failed);
            mock_ota_locked = false;
            // An approved download before READY reports NEARIC_JOIN_UPDATE and closes the voice link.
            assert(input->can_update(input->context));
            assert(disconnect_calls == before_download + 1);
            nearic_service_runtime_get_registration(&dl_reg, &dl_join);
            assert(dl_join.step == NEARIC_JOIN_UPDATE && !dl_join.failed);
        }
        first_uptime_ms = now / 1000;
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"a\","
            "\"command\":{\"type\":\"get_status\",\"operationId\":\"op-1\",\"bindingId\":\"a\"}}");
        output->volume_available = true;
        output->volume = (nearic_volume_snapshot_t){.value = 45, .revision = 1};
        break;
    case 4:
        expect_result(input->operation_result, "op-1", "a", first_uptime_ms);
        assert(input->volume_change->active && input->volume_change->value == 45);
        output->http_status = 0;
        return ESP_FAIL;
    case 5:
        expect_result(input->operation_result, "op-1", "a", first_uptime_ms);
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"b\","
            "\"acknowledgedOperationId\":\"op-other\"}");
        output->volume_available = true;
        output->volume = (nearic_volume_snapshot_t){.value = 45, .revision = 1};
        break;
    case 6:
        expect_result(input->operation_result, "op-1", "a", first_uptime_ms);
        {
            // Once READY is reached, approving a download preserves NEARIC_JOIN_READY.
            unsigned before_ready_download = disconnect_calls;
            nearic_join_status_t ready_join;
            nearic_registration_t ready_reg;
            assert(input->can_update(input->context));
            assert(disconnect_calls == before_ready_download + 1);
            nearic_service_runtime_get_registration(&ready_reg, &ready_join);
            assert(ready_join.step == NEARIC_JOIN_READY && !ready_join.failed);
        }
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"b\","
            "\"acknowledgedOperationId\":\"op-1\","
            "\"command\":{\"type\":\"get_status\",\"operationId\":\"op-1\",\"bindingId\":\"b\"}}");
        mock_voice_core_available = true;
        mock_voice_spotter_available = false;
        mock_hero_ready = true;
        break;
    case 7:
        output->desired_hero.present = true;
        strcpy(output->desired_hero.hero_id, "gyrobot");
        strcpy(output->desired_hero.version, "1.0.0");
        output->desired_hero.size_bytes = 512U;
        strcpy(output->desired_hero.download_path, "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp");
        mock_voice_core_available = false;
        assert(input->operation_result == NULL);
        assert(input->demo_wait_ms == 3500);
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"b\","
            "\"command\":{\"type\":\"get_status\",\"operationId\":\"op-2\",\"bindingId\":\"a\"}}");
        // A completed download must not reopen the voice connection before activation.
        ota->staged = true;
        configure_before_staged = configure_calls;
        break;
    case 8:
        /* Hero download must NOT run while ota.staged is true. */
        assert(hero_stream_downloads == 0 && hero_stage_calls == 0);
        assert(input->operation_result == NULL);
        assert(input->demo_wait_ms == 0);
        assert(configure_calls == configure_before_staged);
        // A failed activation must release the reservation for future setup.
        unsigned before_activation = disconnect_calls;
        assert(input->can_update(input->context));
        assert(disconnect_calls == before_activation);
        {
            nearic_join_status_t act_join;
            nearic_registration_t act_reg;
            nearic_service_runtime_get_registration(&act_reg, &act_join);
            assert(act_join.step == NEARIC_JOIN_READY && !act_join.failed);
        }
        assert(!nearic_service_runtime_begin_setup());
        ota->staged = false;
        /* Simulate a newer WSS hero.assign arriving mid-sync: stale sync desiredHero must be ignored. */
        ++mock_hero_ws_seq;
        output->desired_hero.present = true;
        strcpy(output->desired_hero.hero_id, "explorer");
        strcpy(output->desired_hero.version, "1.0.0");
        output->desired_hero.size_bytes = 512U;
        strcpy(output->desired_hero.download_path, "/device/v1/assets/hero_pack/explorer/1.0.0.nhp");
        second_uptime_ms = now / 1000;
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"b\","
            "\"command\":{\"type\":\"get_status\",\"operationId\":\"op-2\",\"bindingId\":\"b\"}}");
        break;
    case 9:
        /* Stale sync desiredHero from case 8 was skipped; gyrobot downloaded and staged cleanly. */
        assert(hero_set_desired_calls == 1);
        assert(hero_stream_downloads == 1 && hero_stage_calls == 1 && hero_ws_notifications >= 1);
        assert(hero_failed_status_calls == 0);
        assert(second_uptime_ms > first_uptime_ms);
        // The voice connection resumes once no image waits for activation.
        assert(configure_calls == configure_before_staged + 1);
        expect_result(input->operation_result, "op-2", "b", second_uptime_ms);
        /* Queue a hero download that gets superseded mid-stream by a newer WSS hero.assign:
         * on_hero_chunk must abort cleanly without staging or marking FAILED. */
        mock_hero_desired.present = true;
        strcpy(mock_hero_desired.hero_id, "sberkot");
        strcpy(mock_hero_desired.version, "1.0.0");
        mock_hero_desired.size_bytes = 512U;
        strcpy(mock_hero_desired.download_path, "/device/v1/assets/hero_pack/sberkot/1.0.0.nhp");
        mock_hero_pending_dl = true;
        mock_supersede_mid_download = true;
        output->snapshot = cJSON_Parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"b\","
            "\"acknowledgedOperationId\":\"op-2\"}");
        break;
    case 10:
        assert(hero_stream_downloads == 2 && hero_stage_calls == 1 && hero_failed_status_calls == 0);
        mock_hero_pending_dl = false;
        mock_hero_ready = false;
        // Setup may take the link offline while the server rejects the grant.
        assert(nearic_service_runtime_begin_setup());
        nearic_join_status_t join;
        nearic_registration_t registration;
        assert(!nearic_service_runtime_get_registration(&registration, &join));
        assert(registration.phase == NEARIC_REGISTRATION_BOUND);
        output->http_status = 403;
        return ESP_FAIL;
    default:
        assert(false);
    }
    assert(output->snapshot != NULL);
    assert(nearic_registration_parse(output->snapshot, &output->registration));
    return ESP_OK;
}

uint32_t ulTaskNotifyTake(int clear, TickType_t delay)
{
    assert(clear == pdTRUE);
    nearic_join_status_t join;
    nearic_registration_t registration;
    const bool reachable = nearic_service_runtime_get_registration(&registration, &join);
    switch (++waits) {
    case 1:
        assert(join.step == NEARIC_JOIN_CLOCK_REPLY && join.failed);
        assert(delay == 4000 && clock_calls == 1 && sync_calls == 0 && access_calls == 0);
        assert(registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 2:
        assert(join.step == NEARIC_JOIN_READY && !join.failed);
        assert(sync_calls == 1 && registration.phase == NEARIC_REGISTRATION_CODE_READY);
        assert(strcmp(registration.code, "123456") == 0 && registration.remaining_seconds == 3);
        now += INT64_C(3000000);
        nearic_service_runtime_get_registration(&registration, &join);
        assert(registration.phase == NEARIC_REGISTRATION_CODE_EXPIRED && registration.code[0] == '\0');
        nearic_service_runtime_renew_code();
        break;
    case 3:
        assert(join.step == NEARIC_JOIN_IDLE && !join.failed);
        assert(sync_calls == 2 && registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 4:
        assert(sync_calls == 3 && reachable && registration.phase == NEARIC_REGISTRATION_BOUND);
        break;
    case 5:
        assert(sync_calls == 4 && !reachable && registration.phase == NEARIC_REGISTRATION_BOUND);
        nearic_service_runtime_set_online(false);
        assert(!nearic_service_runtime_get_registration(&registration, &join));
        assert(registration.phase == NEARIC_REGISTRATION_BOUND);
        nearic_service_runtime_set_online(true);
        assert(!nearic_service_runtime_get_registration(&registration, &join));
        assert(registration.phase == NEARIC_REGISTRATION_BOUND);
        break;
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
        assert(sync_calls == waits - 1 && reachable && registration.phase == NEARIC_REGISTRATION_BOUND);
        break;
    case 11:
        assert(sync_calls == 10 && !reachable && registration.phase == NEARIC_REGISTRATION_WAITING);
        nearic_service_runtime_set_online(true);
        assert(!nearic_service_runtime_get_registration(&registration, &join));
        assert(registration.phase == NEARIC_REGISTRATION_WAITING);
        break;
    case 12:
        assert(join.step == NEARIC_JOIN_DENIED && join.failed);
        assert(sync_calls == 10 && clear_calls == 1 && delay == portMAX_DELAY);
        assert(volume_snapshots == 2);
        assert(nearic_service_runtime_begin_setup());
        longjmp(finished, 1);
    default:
        assert(false);
    }
    now += INT64_C(2000000);
    return 0;
}

static void receive_status(nearic_service_status_t *status, const char *json, uint64_t uptime)
{
    cJSON *snapshot = cJSON_Parse(json);
    assert(snapshot != NULL);
    nearic_service_status_receive(status, snapshot, uptime);
    cJSON_Delete(snapshot);
}

static void test_channel_status(void)
{
    nearic_service_status_t status = {0};
    receive_status(&status, "{\"registrationStatus\":\"pending\","
                   "\"command\":{\"type\":\"get_status\",\"operationId\":\"A\"}}", 10);
    receive_status(&status, "{\"registrationStatus\":\"registered\","
                   "\"command\":{\"type\":\"get_status\",\"operationId\":\"A\",\"bindingId\":null}}", 20);
    assert(!status.pending);
    receive_status(&status, "{\"registrationStatus\":\"registered\",\"bindingId\":null,"
                   "\"command\":{\"type\":\"get_status\",\"operationId\":\"A\"}}", 30);
    receive_status(&status, "{\"registrationStatus\":\"registered\","
                   "\"acknowledgedOperationId\":\"unrelated\","
                   "\"command\":{\"type\":\"get_status\",\"operationId\":\"B\"}}", 40);
    cJSON *result = nearic_service_status_result(&status, "0.1.0-fixture");
    expect_result(result, "A", NULL, 30);
    cJSON_Delete(result);
    receive_status(&status, "{\"registrationStatus\":\"registered\",\"bindingId\":\"voice\","
                   "\"acknowledgedOperationId\":\"A\","
                   "\"command\":{\"type\":\"get_status\",\"operationId\":\"B\"}}", 50);
    result = nearic_service_status_result(&status, "0.1.0-fixture");
    expect_result(result, "B", NULL, 50);
    cJSON_Delete(result);
    receive_status(&status, "{\"registrationStatus\":\"registered\","
                   "\"acknowledgedOperationId\":\"B\"}", 60);
    assert(!status.pending);
}

int main(void)
{
    test_channel_status();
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
