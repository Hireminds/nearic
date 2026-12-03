#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "audio_volume.h"
#include "display.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network.h"
#include "nvs_flash.h"
#include "service_runtime.h"
#include "update.h"
#include "usb_preparation.h"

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

static void restart_unconfirmed_image(void *arg)
{
    (void)arg;
    esp_restart();
}

static esp_err_t check_startup(bool pending_update, bool *configured)
{
    esp_err_t error = nearic_display_init(esp_app_get_description()->version, wifi_setup_action,
                                          nearic_service_runtime_renew_code);
    if (error == ESP_OK) {
        error = nvs_flash_init();
    }
    if (error == ESP_OK) {
        if (!pending_update) {
            nearic_usb_prepare_if_requested();
        }
        error = nearic_network_init(configured);
    }
    return error;
}

void app_main(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    bool pending = esp_ota_get_state_partition(running, &state) == ESP_OK &&
                   state == ESP_OTA_IMG_PENDING_VERIFY;

    esp_timer_handle_t startup_deadline = NULL;
    esp_err_t error = ESP_OK;
    if (pending) {
        const esp_timer_create_args_t timer = {
            .callback = restart_unconfirmed_image,
            .name = "ota_startup",
        };
        error = esp_timer_create(&timer, &startup_deadline);
        if (error == ESP_OK) {
            error = esp_timer_start_once(startup_deadline, 15 * 1000 * 1000);
        }
    }

    bool configured = false;
    if (error == ESP_OK) {
        error = check_startup(pending, &configured);
    }
    if (error == ESP_OK && pending) {
        error = configured ? esp_ota_mark_app_valid_cancel_rollback() : ESP_ERR_INVALID_STATE;
    }
    if (startup_deadline != NULL) {
        esp_timer_stop(startup_deadline);
        esp_timer_delete(startup_deadline);
    }
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "Startup check failed: %s", esp_err_to_name(error));
        nearic_display_status("Startup failed\nUSB recovery");
        if (pending && esp_ota_check_rollback_is_possible()) {
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
        return;
    }

    error = nearic_audio_volume_init();
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "Speaker volume unavailable: %s", esp_err_to_name(error));
    }

    error = nearic_update_read_rollback(NULL);
    if (error != ESP_OK && error != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "OTA journal unavailable: %s", esp_err_to_name(error));
    }

    const nearic_pilot_profile_t *profile = nearic_service_pilot_profile();
    if (profile != NULL) {
        error = nearic_service_runtime_start(profile);
        if (error != ESP_OK) {
            ESP_LOGW(TAG, "Service worker unavailable: %s", esp_err_to_name(error));
        }
    }

    atomic_store(&wifi_setup_requested, !configured);
    int shown_phase = -1;
    bool shown_profile = false;
    bool shown_awaiting_ip = false;
    bool shown_phone_joined = false;
    bool shown_phone_page_active = false;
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
                    shown_phone_joined != setup.phone_joined || shown_phone_page_active != setup.phone_page_active) &&
                   nearic_display_wifi(&setup, online, configured, awaiting_ip) == ESP_OK) {
            showing_registration = false;
            explicit_bzero(&shown_registration, sizeof(shown_registration));
            shown_phase = setup.phase;
            shown_profile = configured;
            shown_awaiting_ip = awaiting_ip;
            shown_phone_joined = setup.phone_joined;
            shown_phone_page_active = setup.phone_page_active;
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
