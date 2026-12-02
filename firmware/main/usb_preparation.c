#include "usb_preparation.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bootloader_random.h"
#include "bsp/esp-bsp.h"
#include "device_bootstrap.h"
#include "display.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum {
    CONFIG_WINDOW_MS = 3000,
    CONFIG_HOLD_MS = 400,
    PREPARATION_WINDOW_MS = 90000,
    USB_POLL_MS = 25,
};

static bool config_held(void)
{
    if (!usb_serial_jtag_is_connected()) {
        return false;
    }
    const gpio_config_t pin = {
        .pin_bit_mask = UINT64_C(1) << BSP_BUTTON_CONFIG_IO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    if (gpio_config(&pin) != ESP_OK) {
        return false;
    }
    const int64_t deadline = esp_timer_get_time() + CONFIG_WINDOW_MS * INT64_C(1000);
    int64_t pressed_at = 0;
    while (usb_serial_jtag_is_connected()) {
        const int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            return false;
        }
        if (gpio_get_level(BSP_BUTTON_CONFIG_IO) != 0) {
            pressed_at = 0;
        } else if (pressed_at == 0) {
            pressed_at = now;
        } else if (now - pressed_at >= CONFIG_HOLD_MS * INT64_C(1000)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(USB_POLL_MS));
    }
    return false;
}

static bool send_reply(const char *reply)
{
    const size_t size = strlen(reply);
    const TickType_t timeout = pdMS_TO_TICKS(500);
    return usb_serial_jtag_write_bytes(reply, size, timeout) == (int)size &&
           usb_serial_jtag_wait_tx_done(timeout) == ESP_OK;
}

static void send_error(const char *code)
{
    char response[64];
    snprintf(response, sizeof(response), "NEARIC_PREPARE_ERROR_V1 %s\n", code);
    send_reply(response);
}

static bool station_frame(char *fields)
{
    char *rest = NULL;
    char *parts[7];
    for (size_t i = 0; i < 7; ++i) {
        parts[i] = strtok_r(i == 0 ? fields : NULL, " ", &rest);
        if (!parts[i]) {
            send_error("invalid_request");
            return false;
        }
    }
    uint8_t mac[6];
    if (strtok_r(NULL, " ", &rest) != NULL || esp_efuse_mac_get_default(mac) != ESP_OK) {
        send_error("invalid_request");
        return false;
    }
    char actual_mac[13];
    snprintf(actual_mac, sizeof(actual_mac), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const char *version = esp_app_get_description()->version;
    if (strcmp(actual_mac, parts[0]) != 0 || strcmp(version, parts[1]) != 0) {
        send_error("board_or_version_mismatch");
        return false;
    }
    nearic_device_public_identity_t identity;
    char proof[97];
    bootloader_random_enable();
    esp_err_t error = nearic_device_station_proof(parts[2], parts[3], parts[4], parts[5],
                                                 parts[6], &identity, proof);
    bootloader_random_disable();
    if (error != ESP_OK) {
        send_error(error == ESP_ERR_INVALID_STATE ? "identity_conflict" : "station_request_failed");
        return false;
    }
    char response[384];
    snprintf(response, sizeof(response), "NEARIC_STATION_OK_V1 %s %s %s %s %s %s\n",
             actual_mac, version, parts[2], parts[3], identity.public_key, proof);
    return send_reply(response);
}

static bool prepare_from_frame(char *line)
{
    static const char station_prefix[] = "NEARIC_STATION_V1 ";
    if (strncmp(line, station_prefix, sizeof(station_prefix) - 1) == 0) {
        return station_frame(line + sizeof(station_prefix) - 1);
    }
    static const char prefix[] = "NEARIC_PREPARE_V1 ";
    if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    char *device_id = line + sizeof(prefix) - 1;
    char *operation_id = strchr(device_id, ' ');
    if (operation_id == NULL) {
        send_error("invalid_request");
        return false;
    }
    *operation_id++ = '\0';
    char *previous_key_sha256 = strchr(operation_id, ' ');
    if (previous_key_sha256 == NULL) {
        send_error("invalid_request");
        return false;
    }
    *previous_key_sha256++ = '\0';

    nearic_device_public_identity_t identity;
    bootloader_random_enable();
    const esp_err_t error = nearic_device_prepare_usb_identity(device_id, operation_id,
                                                                previous_key_sha256, &identity);
    bootloader_random_disable();
    if (error != ESP_OK) {
        const char *code = "preparation_failed";
        if (error == ESP_ERR_INVALID_ARG) {
            code = "invalid_request";
        } else if (error == ESP_ERR_INVALID_STATE) {
            code = "identity_conflict";
        }
        send_error(code);
        return false;
    }

    char response[200];
    snprintf(response, sizeof(response), "NEARIC_PREPARED_V1 %s %s %s\n",
             identity.device_id, operation_id, identity.public_key);
    send_reply(response);
    // Exit after committing one identity. A lost reply can repeat the same
    // operation during the next physical session without changing the key.
    return true;
}

void nearic_usb_prepare_if_requested(void)
{
    if (!config_held()) {
        return;
    }
    usb_serial_jtag_driver_config_t driver = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&driver) != ESP_OK) {
        return;
    }
    nearic_display_status("Подготовка Nearic по USB");
    send_reply("NEARIC_PREPARATION_READY_V1\n");

    const int64_t deadline = esp_timer_get_time() + PREPARATION_WINDOW_MS * INT64_C(1000);
    char line[256];
    size_t used = 0;
    bool invalid = false;
    bool prepared = false;
    while (!prepared && esp_timer_get_time() < deadline && usb_serial_jtag_is_connected()) {
        unsigned char byte;
        if (usb_serial_jtag_read_bytes(&byte, sizeof(byte), pdMS_TO_TICKS(USB_POLL_MS)) != 1) {
            continue;
        }
        if (byte == '\n') {
            if (!invalid) {
                if (used > 0 && line[used - 1] == '\r') {
                    --used;
                }
                line[used] = '\0';
                prepared = prepare_from_frame(line);
            }
            used = 0;
            invalid = false;
        } else if (used == sizeof(line) - 1 || (byte < 0x20 && byte != '\r') || byte > 0x7e) {
            invalid = true;
        } else if (!invalid) {
            line[used++] = (char)byte;
        }
    }
    usb_serial_jtag_driver_uninstall();
}
