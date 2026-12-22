#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_player.h"
#include "audio_volume.h"
#include "demo_runtime.h"
#include "display.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hero_store.h"
#include "json_object.h"
#include "network.h"
#include "ota_startup.h"
#include "nvs_flash.h"
#include "service_runtime.h"
#include "update.h"
#include "usb_preparation.h"
#include "voice_stream_client.h"

static const char *TAG = "nearic";
static atomic_bool wifi_setup_requested;

static void wifi_setup_action(bool cancel)
{
    if (cancel) {
        nearic_provisioning_cancel();
    } else {
        atomic_store(&wifi_setup_requested, true);
    }
}

static nearic_startup_check_t startup_check;

static void restart_unconfirmed_image(nearic_startup_reason_t reason)
{
    nearic_update_note_startup_failure(reason);
    // The bootloader aborts PENDING_VERIFY and selects the previous image.
    esp_restart();
}

static void startup_timed_out(void *arg)
{
    (void)arg;
    if (nearic_startup_claim(&startup_check)) {
        restart_unconfirmed_image(NEARIC_STARTUP_TIMEOUT);
    }
}

static esp_err_t check_startup(bool pending_update, bool *configured, nearic_startup_reason_t *reason)
{
    *reason = NEARIC_STARTUP_DISPLAY_FAILED;
    esp_err_t error = nearic_display_init(esp_app_get_description()->version, wifi_setup_action,
                                          nearic_service_runtime_renew_code);
    if (error == ESP_OK) {
        *reason = NEARIC_STARTUP_STORAGE_FAILED;
        error = nvs_flash_init();
    }
    if (error == ESP_OK) {
        if (!pending_update) {
            nearic_usb_prepare_if_requested();
        }
        bool settings_loaded;
        error = nearic_network_init(pending_update, configured, &settings_loaded);
        *reason = settings_loaded ? NEARIC_STARTUP_NETWORK_FAILED : NEARIC_STARTUP_STORAGE_FAILED;
    }
    if (error == ESP_OK && pending_update && !*configured) {
        *reason = NEARIC_STARTUP_SETTINGS_MISSING;
        return ESP_ERR_INVALID_STATE;
    }
    return error;
}

void app_main(void)
{
    nearic_json_use_external_ram();
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    bool pending = esp_ota_get_state_partition(running, &state) == ESP_OK &&
                   state == ESP_OTA_IMG_PENDING_VERIFY;

    esp_timer_handle_t startup_deadline = NULL;
    esp_err_t error = ESP_OK;
    nearic_startup_reason_t reason = NEARIC_STARTUP_VALIDATION_FAILED;
    if (pending) {
        nearic_update_begin_startup(running->subtype);
        const esp_timer_create_args_t timer = {
            .callback = startup_timed_out,
            .name = "ota_startup",
        };
        error = esp_timer_create(&timer, &startup_deadline);
        if (error == ESP_OK) {
            nearic_startup_begin(&startup_check, esp_timer_get_time());
            error = esp_timer_start_once(startup_deadline, NEARIC_STARTUP_WINDOW_US);
        }
    }

    bool configured = false;
    if (error == ESP_OK) {
        error = check_startup(pending, &configured, &reason);
    }
    if (pending && error != ESP_OK) {
        if (nearic_startup_claim(&startup_check)) {
            restart_unconfirmed_image(reason);
        }
        return;
    }
    if (error != ESP_OK) {
        if (startup_deadline != NULL) {
            esp_timer_stop(startup_deadline);
            esp_timer_delete(startup_deadline);
        }
        ESP_LOGE(TAG, "Startup check failed: %s", esp_err_to_name(error));
        nearic_display_status("Startup failed\nUSB recovery");
        return;
    }

    esp_err_t sub_error = nearic_audio_volume_init();
    if (sub_error != ESP_OK) {
        ESP_LOGW(TAG, "Speaker volume unavailable: %s", esp_err_to_name(sub_error));
    }
    setenv("TZ", "MSK-3", 1);
    tzset();
    nearic_demo_runtime_init();
    nearic_hero_runtime_load_persisted();
    sub_error = nearic_audio_player_init();
    if (sub_error != ESP_OK) {
        ESP_LOGW(TAG, "Audio player unavailable: %s", esp_err_to_name(sub_error));
    }
    sub_error = nearic_voice_stream_client_init();
    if (sub_error != ESP_OK) {
        ESP_LOGW(TAG, "Voice duplex core unavailable: %s", esp_err_to_name(sub_error));
    }

    const nearic_pilot_profile_t *profile = nearic_service_pilot_profile();
    esp_err_t service_error = ESP_OK;
    if (profile != NULL) {
        service_error = nearic_service_runtime_start(profile);
        if (service_error != ESP_OK) {
            ESP_LOGW(TAG, "Service worker unavailable: %s", esp_err_to_name(service_error));
        }
    }

    if (pending) {
        if (profile != NULL && service_error != ESP_OK) {
            if (nearic_startup_claim(&startup_check)) {
                restart_unconfirmed_image(NEARIC_STARTUP_VALIDATION_FAILED);
            }
            return;
        }
        /* Let Core 1 I2S DMA + ESP-AFE and the Core 0 TFLM spotter run initial blocks before confirming OTA
         * so any driver/DSP panic triggers automatic bootloader rollback. */
        vTaskDelay(pdMS_TO_TICKS(120));
        if (!nearic_startup_claim(&startup_check)) {
            return;
        }
        if (nearic_startup_expired(&startup_check, esp_timer_get_time())) {
            restart_unconfirmed_image(NEARIC_STARTUP_TIMEOUT);
            return;
        }
        reason = NEARIC_STARTUP_VALIDATION_FAILED;
        error = esp_ota_mark_app_valid_cancel_rollback();
        if (error != ESP_OK) {
            restart_unconfirmed_image(reason);
            return;
        }
    }
    if (startup_deadline != NULL) {
        esp_timer_stop(startup_deadline);
        esp_timer_delete(startup_deadline);
    }

    error = nearic_update_read_rollback(NULL, NULL);
    if (error != ESP_OK && error != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "OTA journal unavailable: %s", esp_err_to_name(error));
    }

    atomic_store(&wifi_setup_requested, !configured);
    int shown_phase = -1;
    bool shown_profile = false;
    bool shown_awaiting_ip = false;
    int64_t shown_phone_joined_at = 0;
    nearic_phone_state_t shown_phone = PHONE_DISCONNECTED;
    bool showing_registration = false;
    nearic_join_status_t shown_join = {0};
    bool shown_service_reachable = false;
    nearic_registration_t shown_registration = {0};
    while (true) {
        nearic_usb_station_poll(nearic_network_radio_running());
        if (atomic_exchange(&wifi_setup_requested, false)) {
            if (nearic_service_runtime_begin_setup()) {
                error = nearic_provisioning_start();
                if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) {
                    ESP_LOGW(TAG, "Could not open Wi-Fi setup: %s", esp_err_to_name(error));
                }
            } else {
                atomic_store(&wifi_setup_requested, true);
            }
        }

        nearic_setup_status_t setup;
        nearic_provisioning_get_status(&setup);
        if (setup.phase == NEARIC_SETUP_CONNECTED) {
            configured = true;
        }
        bool setting_up = setup.phase >= NEARIC_SETUP_OPENING && setup.phase <= NEARIC_SETUP_CLOSING;
        bool online = !setting_up && nearic_network_poll_address();
        const bool awaiting_ip = !setting_up && !online && nearic_network_associated();
        nearic_service_runtime_set_online(online);
        nearic_registration_t registration;
        nearic_join_status_t join;
        const bool service_reachable = nearic_service_runtime_get_registration(&registration, &join);
        const bool known_home = registration.phase >= NEARIC_REGISTRATION_REGISTERED &&
            (setup.phase == NEARIC_SETUP_IDLE || setup.phase == NEARIC_SETUP_CONNECTED ||
             setup.phase == NEARIC_SETUP_CANCELLED);
        if (online || known_home) {
            if ((!showing_registration || shown_registration.phase != registration.phase ||
                 shown_registration.remaining_seconds != registration.remaining_seconds ||
                 (registration.phase == NEARIC_REGISTRATION_WAITING &&
                  (shown_join.step != join.step || shown_join.failed != join.failed)) ||
                 shown_service_reachable != service_reachable ||
                 strcmp(shown_registration.code, registration.code) != 0) &&
                nearic_display_registration(&registration, profile == NULL ? NULL : profile->registration_url,
                                             service_reachable, join) == ESP_OK) {
                showing_registration = true;
                shown_registration = registration;
                shown_join = join;
                shown_service_reachable = service_reachable;
            }
        } else if ((showing_registration || shown_phase != (int)setup.phase || shown_profile != configured ||
                    shown_awaiting_ip != awaiting_ip ||
                    shown_phone_joined_at != setup.phone_joined_at || shown_phone != setup.phone) &&
                   nearic_display_wifi(&setup, online, configured, awaiting_ip) == ESP_OK) {
            showing_registration = false;
            explicit_bzero(&shown_registration, sizeof(shown_registration));
            shown_phase = setup.phase;
            shown_profile = configured;
            shown_awaiting_ip = awaiting_ip;
            shown_phone_joined_at = setup.phone_joined_at;
            shown_phone = setup.phone;
        }
        explicit_bzero(&registration, sizeof(registration));
        explicit_bzero(&setup, sizeof(setup));

        // The radio and session controller have one owner, including during a
        // blocking trial. The LVGL task can still cancel that trial.
        error = nearic_provisioning_poll();
        if (error != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi setup cleanup pending: %s", esp_err_to_name(error));
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(80));
        }
    }
}
