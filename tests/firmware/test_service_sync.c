#include <assert.h>
#include <string.h>

#include "esp_app_desc.h"
#include "service_sync.h"

#define IMAGE_SHA "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define OFFER "\"update\":{\"version\":\"0.1.1\",\"size\":4096," \
              "\"sha256\":\"" IMAGE_SHA "\",\"path\":\"/release/0.1.1.bin\"}"
#define CHANGE_ID "00112233445566778899aabbccddeeff"

static const nearic_update_endpoint_t origin = { .access_token = "fixture-token" };
static const char *response;
static const nearic_volume_change_t *expected_volume_change;
static const char *expected_wake_word_id;
static const char *expected_voice_init_state;
static const char *expected_hero_id;
static bool reject_voice_init_once;
static bool reject_active_hero_once;
static int status = 200;
static bool report_pending;
static const char *rollback_reason;
static unsigned downloads;
static unsigned activations;
static unsigned discards;

const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t description = { .version = "0.1.0" };
    return &description;
}

bool nearic_https_valid_endpoint(const nearic_update_endpoint_t *endpoint)
{
    return endpoint == &origin;
}

bool nearic_https_valid_path(const char *path)
{
    return path != NULL && strcmp(path, "/release/0.1.1.bin") == 0;
}

esp_err_t nearic_https_post_json_with_rollback_reason(const nearic_update_endpoint_t *endpoint,
                                                     const char *path, const char *body, const char *reason,
                                                     int *http_status, cJSON **reply)
{
    assert(endpoint == &origin && strcmp(path, "/device/v1/sync") == 0);
    cJSON *request = cJSON_Parse(body);
    assert(request != NULL);
    const cJSON *report = cJSON_GetObjectItemCaseSensitive(request, "otaResult");
    if (report_pending) {
        assert(cJSON_GetObjectItemCaseSensitive(report, "reason") == NULL);
        assert(cJSON_GetArraySize(report) == 2);
        assert((reason == NULL && rollback_reason == NULL) ||
               (reason != NULL && rollback_reason != NULL && strcmp(reason, rollback_reason) == 0));
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(report, "sha256")), IMAGE_SHA) == 0);
    } else {
        assert(cJSON_IsNull(report) && reason == NULL);
    }
    const cJSON *volume = cJSON_GetObjectItemCaseSensitive(request, "volumeChange");
    if (expected_volume_change != NULL) {
        assert(cJSON_IsObject(volume));
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(volume, "id")),
                      expected_volume_change->id) == 0);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(volume, "baseRevision")) ==
               (double)expected_volume_change->base_revision);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(volume, "value")) ==
               expected_volume_change->value);
    } else {
        assert(volume == NULL);
    }
    const cJSON *active_wake = cJSON_GetObjectItemCaseSensitive(request, "activeWakeWord");
    if (expected_wake_word_id != NULL) {
        assert(cJSON_IsObject(active_wake));
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_wake, "wordId")),
                      expected_wake_word_id) == 0);
        assert(strlen(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_wake, "sha256"))) == 64);
    } else {
        assert(active_wake == NULL);
    }
    const cJSON *voice_init = cJSON_GetObjectItemCaseSensitive(request, "voiceInitStatus");
    if (reject_voice_init_once && voice_init != NULL) {
        reject_voice_init_once = false;
        cJSON_Delete(request);
        *http_status = 400;
        *reply = NULL;
        return ESP_ERR_INVALID_RESPONSE;
    }
    const cJSON *active_hero = cJSON_GetObjectItemCaseSensitive(request, "activeHero");
    if (reject_active_hero_once && active_hero != NULL) {
        reject_active_hero_once = false;
        cJSON_Delete(request);
        *http_status = 400;
        *reply = NULL;
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (expected_voice_init_state != NULL) {
        assert(cJSON_IsObject(voice_init));
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(voice_init, "state")),
                      expected_voice_init_state) == 0);
    } else {
        assert(voice_init == NULL);
    }
    if (expected_hero_id != NULL) {
        assert(cJSON_IsObject(active_hero));
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_hero, "heroId")),
                      expected_hero_id) == 0);
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_hero, "status")),
                      "synced") == 0);
    } else {
        assert(active_hero == NULL);
    }
    cJSON_Delete(request);
    *http_status = status;
    *reply = response == NULL ? NULL : cJSON_Parse(response);
    return status == 200 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t nearic_update_read_rollback(uint8_t hash[NEARIC_UPDATE_SHA256_SIZE], const char **reason)
{
    if (!report_pending) {
        return ESP_ERR_NOT_FOUND;
    }
    if (reason != NULL) {
        *reason = rollback_reason;
    }
    const uint8_t pattern[] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    for (size_t i = 0; i < NEARIC_UPDATE_SHA256_SIZE; i += sizeof(pattern)) {
        memcpy(hash + i, pattern, sizeof(pattern));
    }
    return ESP_OK;
}

esp_err_t nearic_update_acknowledge_rollback(const uint8_t hash[NEARIC_UPDATE_SHA256_SIZE])
{
    uint8_t expected[NEARIC_UPDATE_SHA256_SIZE];
    assert(nearic_update_read_rollback(expected, NULL) == ESP_OK);
    assert(memcmp(hash, expected, sizeof(expected)) == 0);
    report_pending = false;
    return ESP_OK;
}

esp_err_t nearic_update_download(const nearic_update_endpoint_t *endpoint, const char *path,
                                 const nearic_update_image_t *image, esp_partition_subtype_t *slot,
                                 int *http_status)
{
    assert(endpoint == &origin && nearic_https_valid_path(path));
    assert(strcmp(image->version, "0.1.1") == 0 && image->size == 4096);
    assert(image->sha256[0] == 0x01 && image->sha256[31] == 0xef);
    ++downloads;
    *slot = 1;
    *http_status = 200;
    return ESP_OK;
}

esp_err_t nearic_update_activate(void)
{
    ++activations;
    return ESP_OK;
}

esp_err_t nearic_update_discard(void)
{
    ++discards;
    return ESP_OK;
}

static bool permitted(void *context)
{
    return *(bool *)context;
}

static nearic_service_sync_output_t sync(nearic_service_ota_t *ota, const nearic_service_sync_input_t *input,
                                         const char *snapshot, esp_err_t expected)
{
    response = snapshot;
    nearic_service_sync_output_t output;
    assert(nearic_service_sync(ota, &origin, input, &output) == expected);
    cJSON_Delete(output.snapshot);
    output.snapshot = NULL;
    return output;
}

static void test_volume_wire(void)
{
    nearic_service_ota_t ota = {0};
    const nearic_volume_change_t change = {
        .active = true, .id = CHANGE_ID, .value = 45, .base_revision = NEARIC_VOLUME_MAX_REVISION - 1,
    };
    expected_volume_change = &change;
    const nearic_service_sync_input_t input = {.volume_change = &change};
    const nearic_service_sync_output_t output = sync(&ota, &input,
        "{\"registrationStatus\":\"registered\",\"volume\":{\"value\":45,\"revision\":9007199254740991},"
        "\"volumeAck\":{\"id\":\"" CHANGE_ID "\",\"outcome\":\"applied\"}}", ESP_OK);
    assert(output.volume_available && output.volume.value == 45 && output.volume.ack == NEARIC_VOLUME_APPLIED);
    assert(output.volume.revision == NEARIC_VOLUME_MAX_REVISION && strcmp(output.volume.change_id, CHANGE_ID) == 0);
    expected_volume_change = NULL;

    const nearic_service_sync_input_t idle = {0};
    assert(!sync(&ota, &idle, "{\"registrationStatus\":\"registered\"}", ESP_OK).volume_available);
    assert(!sync(&ota, &idle,
        "{\"registrationStatus\":\"registered\",\"volume\":{\"value\":48.5,\"revision\":1},\"volumeAck\":null}",
        ESP_OK).volume_available);
    assert(!sync(&ota, &idle,
        "{\"registrationStatus\":\"registered\",\"volume\":{\"value\":50,\"value\":51,\"revision\":1},\"volumeAck\":null}",
        ESP_OK).volume_available);
}

int main(void)
{
    test_volume_wire();
    const char registered_offer[] = "{\"registrationStatus\":\"registered\"," OFFER "}";
    bool idle = true;
    nearic_service_sync_input_t input = { .can_update = permitted, .context = &idle };
    nearic_service_ota_t ota = {0};

    sync(&ota, &input, "{\"registrationStatus\":\"pending\"," OFFER "}", ESP_OK);
    sync(&ota, &input, "{\"registrationStatus\":\"registered\",\"registrationCode\":{}," OFFER "}", ESP_ERR_INVALID_RESPONSE);
    sync(&ota, &input, "{\"registrationStatus\":\"registered\",\"command\":{}," OFFER "}", ESP_OK);
    input.operation_result = cJSON_CreateObject();
    sync(&ota, &input, registered_offer, ESP_OK);
    cJSON_Delete((cJSON *)input.operation_result);
    input.operation_result = NULL;
    assert(downloads == 0 && activations == 0);

    const nearic_service_sync_output_t staged = sync(&ota, &input, registered_offer, ESP_OK);
    assert(ota.staged && !staged.reboot_ready && staged.file_status == 200 && downloads == 1);
    idle = false;
    assert(!sync(&ota, &input, registered_offer, ESP_OK).reboot_ready);
    assert(ota.staged && activations == 0);

    status = 403;
    sync(&ota, &input, NULL, ESP_ERR_INVALID_RESPONSE);
    assert(!ota.staged && discards == 1);
    status = 200;
    idle = true;

    report_pending = true;
    sync(&ota, &input, registered_offer, ESP_OK);
    assert(report_pending && downloads == 1);
    rollback_reason = "startup_timeout";
    status = 500;
    sync(&ota, &input, NULL, ESP_ERR_INVALID_RESPONSE);
    assert(report_pending);
    status = 200;
    sync(&ota, &input, "{\"registrationStatus\":\"registered\",\"acknowledgedOtaSha256\":\""
         "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"}", ESP_OK);
    assert(report_pending && downloads == 1);
    sync(&ota, &input, "{\"registrationStatus\":\"registered\",\"acknowledgedOtaSha256\":\"" IMAGE_SHA "\"," OFFER "}", ESP_OK);
    assert(!report_pending && downloads == 1);

    assert(!sync(&ota, &input, registered_offer, ESP_OK).reboot_ready);
    assert(sync(&ota, &input, registered_offer, ESP_OK).reboot_ready);
    assert(downloads == 2 && activations == 1 && !ota.staged);

    nearic_active_wake_report_t wake = {
        .word_id = "tamagent",
        .version = "1.0.0",
        .sha256 = {0xe4, 0xb2, 0xa6, 0xc7},
    };
    nearic_voice_sync_status_t voice_st = {
        .state = "spotter_degraded",
        .stage = "wake_spotter",
        .err_code = 259,
        .free_internal_bytes = 120000,
    };
    expected_wake_word_id = "tamagent";
    expected_voice_init_state = "spotter_degraded";
    nearic_service_sync_input_t wake_input = { .active_wake_word = &wake, .voice_init_status = &voice_st };
    sync(&ota, &wake_input, "{\"registrationStatus\":\"registered\"}", ESP_OK);

    /* Verify automatic backward-compatible retry if an older server returns 400 on voiceInitStatus. */
    expected_voice_init_state = NULL;
    reject_voice_init_once = true;
    sync(&ota, &wake_input, "{\"registrationStatus\":\"registered\"}", ESP_OK);
    assert(!reject_voice_init_once);
    expected_wake_word_id = NULL;

    /* Verify activeHero serialization, desiredHero parsing, and backward-compatible HTTP 400 fallback. */
    nearic_hero_active_report_t hero = {
        .hero_id = "explorer",
        .version = "1.0.0",
        .sync_status = NEARIC_HERO_SYNC_SYNCED,
    };
    assert(nearic_hero_decode_sha256_hex(
        "0fbe942fbe5104378ff45eeb1afc0271dd5257d10ca8d4e6314434601da80959", hero.sha256));
    expected_hero_id = "explorer";
    nearic_service_sync_input_t hero_input = { .active_hero = &hero };
    const nearic_service_sync_output_t hero_out = sync(
        &ota, &hero_input,
        "{\"registrationStatus\":\"registered\",\"desiredHero\":{"
        "\"heroId\":\"gyrobot\",\"displayName\":\"Gyrobot\",\"version\":\"1.0.0\","
        "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
        "\"sizeBytes\":681454,\"isBuiltinFallback\":false,"
        "\"downloadPath\":\"/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp\"}}",
        ESP_OK);
    assert(hero_out.desired_hero.present);
    assert(strcmp(hero_out.desired_hero.hero_id, "gyrobot") == 0);
    assert(strcmp(hero_out.desired_hero.version, "1.0.0") == 0);
    assert(hero_out.desired_hero.size_bytes == 681454U);
    assert(!hero_out.desired_hero.is_builtin_fallback);
    assert(strcmp(hero_out.desired_hero.download_path, "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp") == 0);

    expected_hero_id = NULL;
    reject_active_hero_once = true;
    sync(&ota, &hero_input, "{\"registrationStatus\":\"registered\"}", ESP_OK);
    assert(!reject_active_hero_once);
    return 0;
}
