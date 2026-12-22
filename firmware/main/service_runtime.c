#include "service_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_volume.h"
#include "demo_runtime.h"
#include "device_access.h"
#include "device_bootstrap.h"
#include "esp_app_desc.h"
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define SERVICE_EXT_BSS_ATTR EXT_RAM_BSS_ATTR
#else
#define SERVICE_EXT_BSS_ATTR
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hero_store.h"
#include "service_status.h"
#include "service_sync.h"
#include "voice_stream_client.h"

#ifdef NEARIC_HAS_PILOT_PROFILE
#include "nearic_pilot_profile.h"
#endif

enum {
    SERVICE_POLL_MS = 2000,
    SERVICE_DEMO_POLL_MS = 350,
    SERVICE_DEMO_FAST_POLL_MS = 50,
    SERVICE_DEMO_LONG_POLL_MS = 3500,
    SERVICE_RETRY_LIMIT_MS = 30000,
    SERVICE_STACK_BYTES = 16384,
    HERO_DOWNLOAD_RETRY_MIN_MS = 2000,
    HERO_DOWNLOAD_RETRY_MAX_MS = 60000,
};

typedef struct {
    bool online;
    bool activating;
    nearic_join_status_t join;
    uint32_t generation;
    char renewal[sizeof(((nearic_registration_t *)0)->revision)];
} service_link_t;

typedef struct {
    uint32_t generation;
    const nearic_service_ota_t *ota;
    bool reserved_activation;
} update_context_t;

static portMUX_TYPE service_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t worker;
static service_link_t service_link;
static nearic_registration_t latest_registration;
static int64_t sampled_at;
static bool service_reachable;

const nearic_pilot_profile_t *nearic_service_pilot_profile(void)
{
#ifdef NEARIC_HAS_PILOT_PROFILE
    return &nearic_pilot_profile;
#else
    return NULL;
#endif
}

static bool valid_registration_url(const char *url)
{
    if (url == NULL || strncmp(url, "https://", 8) != 0 ||
        url[8] == '\0' || url[8] == '/' || strlen(url) > 96) {
        return false;
    }
    // It is the public page address, with no user info, code, or fragment.
    for (const unsigned char *ch = (const unsigned char *)url + 8; *ch; ++ch) {
        if (*ch <= 0x20 || *ch >= 0x7f || strchr("@?#\\", *ch) != NULL) {
            return false;
        }
    }
    return true;
}

static service_link_t read_link(void)
{
    portENTER_CRITICAL(&service_lock);
    service_link_t current = service_link;
    portEXIT_CRITICAL(&service_lock);
    return current;
}

typedef struct {
    uint32_t generation;
    nearic_join_step_t step;
    bool trace;
} join_attempt_t;

static const char *const step_names[] = {
    [NEARIC_JOIN_IDLE] = "idle", [NEARIC_JOIN_WORKER] = "worker",
    [NEARIC_JOIN_CLOCK_INIT] = "clock_init", [NEARIC_JOIN_CLOCK_DNS] = "clock_dns",
    [NEARIC_JOIN_CLOCK_SOCKET] = "clock_socket", [NEARIC_JOIN_CLOCK_SEND] = "clock_send",
    [NEARIC_JOIN_CLOCK_REPLY] = "clock_receive", [NEARIC_JOIN_CLOCK_LATE] = "clock_late",
    [NEARIC_JOIN_CLOCK_VERIFY] = "clock_verify",
    [NEARIC_JOIN_CLOCK_ACCURACY] = "clock_accuracy", [NEARIC_JOIN_CLOCK_INSTALL] = "clock_install",
    [NEARIC_JOIN_IDENTITY] = "device_identity", [NEARIC_JOIN_CHALLENGE] = "https_challenge",
    [NEARIC_JOIN_PROOF] = "sign_challenge", [NEARIC_JOIN_ACCESS] = "https_access",
    [NEARIC_JOIN_CODE] = "https_sync", [NEARIC_JOIN_UPDATE] = "ota_download",
    [NEARIC_JOIN_PENDING] = "code_pending",
    [NEARIC_JOIN_READY] = "ready", [NEARIC_JOIN_DENIED] = "access_revoked",
};

static void publish_step(join_attempt_t *attempt, nearic_join_step_t step, esp_err_t error, int http)
{
    const bool failed = error != ESP_OK;
    portENTER_CRITICAL(&service_lock);
    const bool current = service_link.online && service_link.generation == attempt->generation;
    const bool changed = service_link.join.step != step || service_link.join.failed != failed;
    if (current) {
        service_link.join = (nearic_join_status_t){.step = step, .failed = failed};
    }
    portEXIT_CRITICAL(&service_lock);
    if (current && changed) {
        ESP_LOGI("nearic_join", "stage=%s err=0x%x http=%d", step_names[step], (unsigned)error, http);
    }
}

static void observe_step(void *context, nearic_join_step_t step)
{
    join_attempt_t *attempt = context;
    attempt->step = step;
    if (attempt->trace) {
        publish_step(attempt, step, ESP_OK, 0);
    }
}

static bool can_update(void *context)
{
    if (nearic_voice_presence_ota_locked()) {
        return false;
    }
    update_context_t *update = context;
    bool update_step_changed = false;
    portENTER_CRITICAL(&service_lock);
    const bool allowed = service_link.online && service_link.generation == update->generation;
    const bool downloading = allowed && !update->ota->staged;
    if (allowed && update->ota->staged) {
        service_link.activating = true;
        update->reserved_activation = true;
    }
    if (downloading && service_link.join.step != NEARIC_JOIN_READY &&
        service_link.join.step != NEARIC_JOIN_PENDING) {
        update_step_changed = service_link.join.step != NEARIC_JOIN_UPDATE || service_link.join.failed;
        service_link.join = (nearic_join_status_t){.step = NEARIC_JOIN_UPDATE, .failed = false};
    }
    portEXIT_CRITICAL(&service_lock);
    if (update_step_changed) {
        ESP_LOGI("nearic_join", "stage=%s err=0x%x http=%d", step_names[NEARIC_JOIN_UPDATE], 0U, 0);
    }
    if (downloading) {
        // Close the voice TLS session before the image download opens its own,
        // so two TLS sessions never compete for internal RAM and no turn starts mid-update.
        nearic_voice_stream_client_disconnect();
    }
    return allowed;
}

static void publish_registration(uint32_t generation, const nearic_registration_t *registration,
                                 int64_t request_started, bool received, bool rejected)
{
    portENTER_CRITICAL(&service_lock);
    // An in-flight HTTPS response from a previous Wi-Fi connection cannot
    // replace the screen. Rejection still invalidates the same device grant.
    if (rejected || (service_link.online && service_link.generation == generation)) {
        service_reachable = received;
        if (rejected) {
            service_link.join = (nearic_join_status_t){NEARIC_JOIN_DENIED, true};
        }
        if (received || rejected || latest_registration.phase < NEARIC_REGISTRATION_REGISTERED) {
            latest_registration = *registration;
            sampled_at = request_started;
        }
        if (rejected || registration->phase >= NEARIC_REGISTRATION_REGISTERED ||
            (registration->revision[0] != '\0' &&
             strcmp(registration->revision, service_link.renewal) != 0)) {
            memset(service_link.renewal, 0, sizeof(service_link.renewal));
        }
    }
    portEXIT_CRITICAL(&service_lock);
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint32_t generation;
    uint32_t assign_seq;
} hero_download_buf_t;

static esp_err_t on_hero_chunk(const uint8_t *data, size_t len, void *context)
{
    hero_download_buf_t *dl = context;
    const service_link_t link = read_link();
    if (!link.online || link.generation != dl->generation || nearic_voice_presence_ota_locked() ||
        nearic_hero_runtime_ws_seq() != dl->assign_seq) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > dl->cap - dl->len) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(dl->buf + dl->len, data, len);
    dl->len += len;
    return ESP_OK;
}

static void push_hero_status_ws(void)
{
    nearic_hero_active_report_t report = {0};
    if (nearic_hero_runtime_get_report(&report)) {
        nearic_voice_stream_client_notify_hero_status(&report);
    }
}

static bool try_download_pending_hero(const nearic_update_endpoint_t *endpoint,
                                      uint32_t generation,
                                      bool ota_staged,
                                      int64_t *next_dl_us,
                                      unsigned *backoff_ms,
                                      char last_key[128])
{
    if (!nearic_hero_runtime_ready() || ota_staged || nearic_voice_presence_ota_locked() ||
        endpoint == NULL || endpoint->access_token == NULL) {
        return false;
    }
    const uint32_t seq_before = nearic_hero_runtime_ws_seq();
    const bool had_deferred = nearic_hero_runtime_has_deferred();
    nearic_hero_desired_t job = {0};
    if (!nearic_hero_runtime_process_pending(false, &job)) {
        if (had_deferred && !nearic_hero_runtime_has_pending_work()) {
            push_hero_status_ws();
        }
        return false;
    }
    char sha_hex[65];
    nearic_hero_encode_sha256_hex(job.sha256, sha_hex);
    char key[128];
    snprintf(key, sizeof(key), "%s:%s", job.hero_id, sha_hex);
    if (strcmp(key, last_key) != 0) {
        memcpy(last_key, key, sizeof(key));
        *next_dl_us = 0;
        *backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
    }
    const int64_t now_us = esp_timer_get_time();
    if (*next_dl_us > now_us) {
        return false;
    }
    if (nearic_hero_runtime_ws_seq() != seq_before) {
        *next_dl_us = 0;
        *backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
        return true;
    }

    nearic_hero_runtime_set_status(NEARIC_HERO_SYNC_DOWNLOADING, NULL);
    push_hero_status_ws();

    uint8_t *buf = heap_caps_malloc(job.size_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        if (nearic_hero_runtime_ws_seq() != seq_before) {
            *next_dl_us = 0;
            *backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
            return true;
        }
        nearic_hero_runtime_set_status(NEARIC_HERO_SYNC_FAILED, "oom");
        push_hero_status_ws();
        *next_dl_us = esp_timer_get_time() + (int64_t)(*backoff_ms) * INT64_C(1000);
        if (*backoff_ms < HERO_DOWNLOAD_RETRY_MAX_MS) {
            *backoff_ms *= 2U;
            if (*backoff_ms > HERO_DOWNLOAD_RETRY_MAX_MS) {
                *backoff_ms = HERO_DOWNLOAD_RETRY_MAX_MS;
            }
        }
        return true;
    }

    hero_download_buf_t dl = {
        .buf = buf,
        .cap = job.size_bytes,
        .len = 0,
        .generation = generation,
        .assign_seq = seq_before,
    };
    int http_status = 0;
    const esp_err_t dl_err = nearic_https_stream_binary(
        endpoint, job.download_path, job.size_bytes, on_hero_chunk, &dl, &http_status);
    bool superseded = nearic_hero_runtime_ws_seq() != seq_before;
    esp_err_t stage_err = ESP_FAIL;
    if (!superseded) {
        if (dl_err == ESP_OK && http_status == 200 && dl.len == job.size_bytes) {
            stage_err = nearic_hero_runtime_stage_downloaded_if_current(&job, buf, dl.len, seq_before, NULL);
            if (stage_err == ESP_ERR_INVALID_STATE && nearic_hero_runtime_ws_seq() != seq_before) {
                superseded = true;
            }
        } else {
            if (dl_err == ESP_ERR_INVALID_STATE) {
                nearic_hero_runtime_set_status(NEARIC_HERO_SYNC_PENDING, NULL);
                push_hero_status_ws();
            } else {
                const char *err_code = http_status >= 400 ? "http_error" : "download_failed";
                nearic_hero_runtime_set_status(NEARIC_HERO_SYNC_FAILED, err_code);
                push_hero_status_ws();
            }
            ESP_LOGW("nearic_service", "Hero pack %s download failed/interrupted (err=0x%x http=%d got=%u/%u)",
                     job.hero_id, (unsigned)dl_err, http_status, (unsigned)dl.len, (unsigned)job.size_bytes);
        }
    }
    free(buf);

    if (superseded) {
        *next_dl_us = 0;
        *backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
        return true;
    }
    if (stage_err == ESP_OK) {
        *next_dl_us = 0;
        *backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
        ESP_LOGI("nearic_service", "Staged hero pack %s@%s (%u bytes) for idle LVGL swap",
                 job.hero_id, job.version, (unsigned)job.size_bytes);
    } else {
        if (dl_err == ESP_OK && http_status == 200 && dl.len == job.size_bytes) {
            push_hero_status_ws();
        }
        *next_dl_us = esp_timer_get_time() + (int64_t)(*backoff_ms) * INT64_C(1000);
        if (*backoff_ms < HERO_DOWNLOAD_RETRY_MAX_MS) {
            *backoff_ms *= 2U;
            if (*backoff_ms > HERO_DOWNLOAD_RETRY_MAX_MS) {
                *backoff_ms = HERO_DOWNLOAD_RETRY_MAX_MS;
            }
        }
    }
    return true;
}

static void poll_service(void *context)
{
    const bool volume_available = nearic_audio_volume_available();
    const nearic_pilot_profile_t *profile = context;
    nearic_update_endpoint_t endpoint = profile->origin;
    nearic_device_grant_t grant = {0};
    nearic_service_ota_t ota = {0};
    nearic_service_status_t status = {0};
    bool time_verified = false;
    bool grant_rejected = false;
    bool volume_negotiated = false;
    bool registered_once = false;
    uint32_t last_demo_revision = 0;
    unsigned delay_ms = SERVICE_POLL_MS;
    int64_t next_hero_download_us = 0;
    unsigned hero_download_backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
    char last_hero_dl_key[128] = {0};

    while (true) {
        service_link_t current = read_link();
        if (!current.online || grant_rejected) {
            nearic_voice_stream_client_disconnect();
            registered_once = false;
            last_demo_revision = 0;
            next_hero_download_us = 0;
            hero_download_backoff_ms = HERO_DOWNLOAD_RETRY_MIN_MS;
            last_hero_dl_key[0] = '\0';
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        join_attempt_t attempt = {.generation = current.generation,
                                  .trace = current.join.step != NEARIC_JOIN_READY &&
                                           current.join.step != NEARIC_JOIN_PENDING};
        const nearic_join_observer_t observer = {.update = observe_step, .context = &attempt};
        int http_status = 0;
        esp_err_t error = ESP_OK;
        if (!time_verified) {
            error = nearic_clock_sync(&profile->clock, &observer);
            time_verified = error == ESP_OK;
        }
        service_link_t latest_link = read_link();
        if (!latest_link.online || latest_link.generation != current.generation) {
            continue;
        }
        if (error == ESP_OK && endpoint.access_token == NULL) {
            error = nearic_device_get_access(&endpoint, &grant, &http_status, &observer);
            if (error == ESP_OK) {
                endpoint.access_token = grant.access_token;
            }
        }

        const int64_t started = esp_timer_get_time();
        nearic_registration_t registration = {0};
        bool demo_changed = false;
        bool hero_acted = false;
        latest_link = read_link();
        if (error == ESP_OK && latest_link.online && latest_link.generation == current.generation) {
            const bool hero_ready = nearic_hero_runtime_ready();
            if (hero_ready && registered_once && !ota.staged) {
                if (try_download_pending_hero(&endpoint, current.generation, ota.staged,
                                              &next_hero_download_us, &hero_download_backoff_ms,
                                              last_hero_dl_key)) {
                    hero_acted = true;
                }
            }
            nearic_join_step(&observer, NEARIC_JOIN_CODE);
            cJSON *result = nearic_service_status_result(&status, esp_app_get_description()->version);
            nearic_volume_change_t volume_change;
            const bool sending_volume = volume_negotiated && nearic_audio_volume_prepare(&volume_change);
            nearic_demo_answer_t demo_answer = {0};
            const bool sending_demo_answer = nearic_demo_runtime_prepare_answer(&demo_answer);
            const bool hero_pending = hero_ready && nearic_hero_runtime_has_pending_work();
            // A staged image or pending hero swap/download avoids waiting in demo long-poll.
            const bool allow_long_poll = registered_once && !ota.staged && !sending_volume &&
                !sending_demo_answer && !hero_pending && result == NULL && current.renewal[0] == '\0';
            update_context_t update = { .generation = current.generation, .ota = &ota };
            const bool voice_available = nearic_voice_core_available();
            const bool spotter_available = nearic_voice_spotter_available();
            nearic_voice_init_status_t init_snapshot = {0};
            nearic_voice_get_init_status(&init_snapshot);
            nearic_voice_sync_status_t voice_sync_status = {
                .state = init_snapshot.state,
                .stage = init_snapshot.stage,
                .err_code = init_snapshot.err_code,
                .free_internal_bytes = init_snapshot.free_internal_bytes,
            };
            const bool has_voice_status = voice_sync_status.state != NULL && voice_sync_status.state[0] != '\0' &&
                voice_sync_status.stage != NULL && voice_sync_status.stage[0] != '\0';

            nearic_wake_word_model_t wake_snapshot = {0};
            nearic_active_wake_report_t wake_report = {0};
            const bool has_wake = spotter_available && nearic_voice_stream_client_get_active_wake(&wake_snapshot);
            if (has_wake) {
                wake_report.word_id = wake_snapshot.word_id;
                wake_report.version = wake_snapshot.version;
                memcpy(wake_report.sha256, wake_snapshot.sha256, sizeof(wake_report.sha256));
            }
            nearic_hero_active_report_t hero_report = {0};
            const bool has_hero = hero_ready && nearic_hero_runtime_get_report(&hero_report);

            const char *cap_list[12];
            int cap_count = 0;
            cap_list[cap_count++] = "status";
            cap_list[cap_count++] = "pairing_display";
            cap_list[cap_count++] = "ota";
            cap_list[cap_count++] = "channel_status";
            if (volume_available) {
                cap_list[cap_count++] = "volume";
            }
            if (voice_available) {
                cap_list[cap_count++] = "voice_duplex_v1";
            }
            if (spotter_available) {
                cap_list[cap_count++] = "wake_word_hotswap_tflite_v1";
            }
            if (hero_ready) {
                cap_list[cap_count++] = "hero_pack_v1";
            }
            nearic_service_sync_input_t input = {
                .capabilities = cap_list,
                .capability_count = cap_count,
                .operation_result = result,
                .renew_registration_code = current.renewal[0] != '\0' ? current.renewal : NULL,
                .volume_change = sending_volume ? &volume_change : NULL,
                .demo_answer = sending_demo_answer ? &demo_answer : NULL,
                .active_wake_word = has_wake ? &wake_report : NULL,
                .voice_init_status = has_voice_status ? &voice_sync_status : NULL,
                .active_hero = has_hero ? &hero_report : NULL,
                .demo_revision = last_demo_revision,
                .demo_wait_ms = allow_long_poll ? SERVICE_DEMO_LONG_POLL_MS : 0,
                .can_update = can_update,
                .context = &update,
            };
            static SERVICE_EXT_BSS_ATTR nearic_service_sync_output_t output;
            memset(&output, 0, sizeof(output));
            const uint32_t hero_ws_seq_before = hero_ready ? nearic_hero_runtime_ws_seq() : 0U;
            error = status.pending && result == NULL ? ESP_ERR_NO_MEM
                : nearic_service_sync(&ota, &endpoint, &input, &output);
            http_status = output.http_status;
            cJSON_Delete(result);
            latest_link = read_link();
            if (sending_volume && output.http_status == 400) {
                volume_negotiated = false;
            }
            if (error == ESP_OK) {
                registration = output.registration;
                if (latest_link.online && latest_link.generation == current.generation) {
                    volume_negotiated = volume_available && output.volume_available;
                    if (volume_negotiated) {
                        nearic_audio_volume_receive(&output.volume);
                    }
                    if (sending_demo_answer) {
                        nearic_demo_runtime_ack_answer(demo_answer.question_id);
                    }
                    const uint32_t next_demo_rev = output.demo_state.active ? output.demo_state.revision : 0;
                    demo_changed = next_demo_rev != last_demo_revision;
                    last_demo_revision = next_demo_rev;
                    nearic_demo_runtime_receive(&output.demo_state, &endpoint);
                    nearic_service_status_receive(&status, output.snapshot, (uint64_t)esp_timer_get_time() / 1000);
                    if (hero_ready && output.desired_hero.present &&
                        nearic_hero_runtime_ws_seq() == hero_ws_seq_before) {
                        nearic_hero_runtime_set_desired(&output.desired_hero, nearic_voice_presence_ota_locked());
                    }
                    // Do not reopen the voice link just before a staged image restarts the device.
                    if (!ota.staged || nearic_voice_presence_ota_locked()) {
                        nearic_voice_stream_client_configure(
                            &endpoint, registration.phase >= NEARIC_REGISTRATION_REGISTERED);
                    }
                    if (hero_ready && registration.phase >= NEARIC_REGISTRATION_REGISTERED && !ota.staged) {
                        if (try_download_pending_hero(&endpoint, current.generation, ota.staged,
                                                      &next_hero_download_us, &hero_download_backoff_ms,
                                                      last_hero_dl_key)) {
                            hero_acted = true;
                        }
                    }
                }
            }
            cJSON_Delete(output.snapshot);
            if (output.reboot_ready) {
                esp_restart();
            }
            if (update.reserved_activation) {
                portENTER_CRITICAL(&service_lock);
                service_link.activating = false;
                portEXIT_CRITICAL(&service_lock);
            }
            if (output.http_status == 401 || output.http_status == 403) {
                nearic_voice_stream_client_disconnect();
                explicit_bzero(&grant, sizeof(grant));
                status = (nearic_service_status_t){0};
                endpoint.access_token = NULL;
                grant_rejected = true;
                const esp_err_t clear_error = nearic_device_access_clear();
                if (clear_error != ESP_OK) {
                    ESP_LOGW("nearic_service", "Could not clear the rejected grant: %s", esp_err_to_name(clear_error));
                }
            }
        }
        if (error == ESP_OK) {
            publish_step(&attempt, registration.phase == NEARIC_REGISTRATION_WAITING
                         ? NEARIC_JOIN_PENDING : NEARIC_JOIN_READY, ESP_OK, http_status);
        } else {
            publish_step(&attempt, grant_rejected ? NEARIC_JOIN_DENIED : attempt.step, error, http_status);
        }
        publish_registration(current.generation, &registration, started, error == ESP_OK, grant_rejected);
        const bool is_registered = registration.phase >= NEARIC_REGISTRATION_REGISTERED;
        explicit_bzero(&registration, sizeof(registration));

        if (error == ESP_OK) {
            registered_once = is_registered;
            if (is_registered) {
                const int64_t elapsed_ms = (esp_timer_get_time() - started) / 1000;
                delay_ms = (demo_changed || hero_acted || elapsed_ms >= 250)
                    ? SERVICE_DEMO_FAST_POLL_MS : SERVICE_DEMO_POLL_MS;
            } else {
                delay_ms = SERVICE_POLL_MS;
            }
        } else if (delay_ms < SERVICE_RETRY_LIMIT_MS) {
            delay_ms *= 2;
            if (delay_ms > SERVICE_RETRY_LIMIT_MS) {
                delay_ms = SERVICE_RETRY_LIMIT_MS;
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delay_ms));
    }
}

esp_err_t nearic_service_runtime_start(const nearic_pilot_profile_t *profile)
{
    if (worker != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (profile == NULL || !nearic_https_valid_origin(&profile->origin) ||
        profile->origin.access_token != NULL || profile->origin.timeout_ms <= 0 ||
        !valid_registration_url(profile->registration_url)) {
        return ESP_ERR_INVALID_ARG;
    }
    return xTaskCreatePinnedToCore(poll_service, "nearic_service", SERVICE_STACK_BYTES, (void *)profile,
                                   tskIDLE_PRIORITY + 3, &worker, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static bool change_link(bool online)
{
    if (online == service_link.online) {
        return false;
    }
    service_link.online = online;
    ++service_link.generation;
    if (service_link.join.step != NEARIC_JOIN_DENIED) {
        service_link.join = (nearic_join_status_t){0};
    }
    service_reachable = false;
    if (latest_registration.phase < NEARIC_REGISTRATION_REGISTERED) {
        explicit_bzero(&latest_registration, sizeof(latest_registration));
    }
    memset(service_link.renewal, 0, sizeof(service_link.renewal));
    sampled_at = 0;
    return true;
}

void nearic_service_runtime_set_online(bool online)
{
    if (worker == NULL) {
        return;
    }
    portENTER_CRITICAL(&service_lock);
    const bool changed = change_link(online);
    portEXIT_CRITICAL(&service_lock);
    if (changed) {
        xTaskNotifyGive(worker);
    }
}

bool nearic_service_runtime_begin_setup(void)
{
    if (worker == NULL) {
        return true;
    }
    portENTER_CRITICAL(&service_lock);
    const bool allowed = !service_link.activating;
    const bool changed = allowed && change_link(false);
    portEXIT_CRITICAL(&service_lock);
    if (changed) {
        xTaskNotifyGive(worker);
    }
    return allowed;
}

static void read_registration(nearic_registration_t *registration, int64_t now)
{
    *registration = latest_registration;
    const int64_t elapsed = (now - sampled_at) / INT64_C(1000000);
    if (elapsed > 0) {
        nearic_registration_elapse(registration,
                                   elapsed < UINT32_MAX ? (uint32_t)elapsed : UINT32_MAX);
    }
}

bool nearic_service_runtime_get_registration(nearic_registration_t *registration, nearic_join_status_t *join)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&service_lock);
    read_registration(registration, now);
    *join = worker == NULL ? (nearic_join_status_t){NEARIC_JOIN_WORKER, true} : service_link.join;
    const bool reachable = service_reachable;
    portEXIT_CRITICAL(&service_lock);
    return reachable;
}

void nearic_service_runtime_renew_code(void)
{
    if (worker == NULL) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    nearic_registration_t current;
    portENTER_CRITICAL(&service_lock);
    read_registration(&current, now);
    const bool requested = service_link.online && service_link.renewal[0] == '\0' &&
                           current.phase == NEARIC_REGISTRATION_CODE_EXPIRED;
    if (requested) {
        memcpy(service_link.renewal, current.revision, sizeof(service_link.renewal));
    }
    portEXIT_CRITICAL(&service_lock);
    explicit_bzero(&current, sizeof(current));
    if (requested) {
        xTaskNotifyGive(worker);
    }
}

void nearic_service_runtime_wake(void)
{
    if (worker != NULL) {
        xTaskNotifyGive(worker);
    }
}
