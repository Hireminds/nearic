#include "usb_preparation.h"

#include <stdbool.h>
#include <inttypes.h>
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
#include "esp_ota_ops.h"
#include "mbedtls/sha256.h"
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

static const char auto_probe[] = "NEARIC_STATION_AUTO_V1";

static bool board_address(char mac[13])
{
    uint8_t base[6];
    if (esp_efuse_mac_get_default(base) != ESP_OK) {
        return false;
    }
    snprintf(mac, 13, "%02x%02x%02x%02x%02x%02x",
             base[0], base[1], base[2], base[3], base[4], base[5]);
    return true;
}

// Measure exactly the signed bytes in the station bundle, including the
// signature sector. The ELF/app descriptor digest covers a different range.
static bool measure_running_image(const esp_partition_t *partition, size_t size, char hex[65])
{
    static size_t cached_size;
    static char cached_hex[65];
    if (size != cached_size) {
        uint8_t buffer[1024], digest[32];
        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        bool ok = mbedtls_sha256_starts(&ctx, 0) == 0;
        for (size_t offset = 0; ok && offset < size; offset += sizeof(buffer)) {
            size_t count = size - offset < sizeof(buffer) ? size - offset : sizeof(buffer);
            ok = esp_partition_read(partition, offset, buffer, count) == ESP_OK &&
                 mbedtls_sha256_update(&ctx, buffer, count) == 0;
        }
        ok = ok && mbedtls_sha256_finish(&ctx, digest) == 0;
        mbedtls_sha256_free(&ctx);
        if (!ok) {
            return false;
        }
        for (size_t i = 0; i < sizeof(digest); ++i) {
            snprintf(cached_hex + 2 * i, 3, "%02x", digest[i]);
        }
        cached_size = size;
    }
    memcpy(hex, cached_hex, sizeof(cached_hex));
    return true;
}

static void answer_probe(const char *suffix)
{
    char mac[13], response[160];
    if (!board_address(mac)) {
        send_error("board_unavailable");
        return;
    }
    const char *version = esp_app_get_description()->version;
    if (*suffix == '\0') {
        snprintf(response, sizeof(response), "%s %s %s\n", auto_probe, mac, version);
    } else {
        const esp_partition_t *p = esp_ota_get_running_partition();
        if (p == NULL || *suffix++ != ' ' || *suffix < '1' || *suffix > '9') {
            send_error("invalid_request");
            return;
        }
        uint32_t size = 0;
        while (*suffix != '\0') {
            unsigned digit = (unsigned)(*suffix++ - '0');
            if (digit > 9 || size > (UINT32_MAX - digit) / 10) {
                send_error("invalid_request");
                return;
            }
            size = size * 10 + digit;
        }
        char hash[65];
        if (size > p->size || size % 4096 != 0) {
            send_error("invalid_request");
            return;
        }
        if (!measure_running_image(p, size, hash)) {
            send_error("unreadable_image");
            return;
        }
        snprintf(response, sizeof(response), "%s %s %s 0x%" PRIx32 " %s\n",
                 auto_probe, mac, version, p->address, hash);
    }
    send_reply(response);
}

static bool station_frame(char *fields, bool before_wifi)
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
    char actual_mac[13];
    if (strtok_r(NULL, " ", &rest) != NULL || !board_address(actual_mac)) {
        send_error("invalid_request");
        return false;
    }
    const char *version = esp_app_get_description()->version;
    if (strcmp(actual_mac, parts[0]) != 0 || strcmp(version, parts[1]) != 0) {
        send_error("board_or_version_mismatch");
        return false;
    }
    nearic_device_public_identity_t identity;
    char proof[97];
    // Once Wi-Fi is running the radio supplies hardware entropy; enabling
    // the early-boot entropy source then would take the ADC away from it.
    if (before_wifi) {
        bootloader_random_enable();
    }
    esp_err_t error = nearic_device_station_proof(parts[2], parts[3], parts[4], parts[5],
                                                 parts[6], &identity, proof);
    if (before_wifi) {
        bootloader_random_disable();
    }
    if (error != ESP_OK) {
        send_error(error == ESP_ERR_INVALID_STATE ? "identity_conflict" : "station_request_failed");
        return false;
    }
    char response[384];
    snprintf(response, sizeof(response), "NEARIC_STATION_OK_V1 %s %s %s %s %s %s\n",
             actual_mac, version, parts[2], parts[3], identity.public_key, proof);
    return send_reply(response);
}

static bool prepare_from_frame(char *line, bool physical_recovery)
{
    if (strncmp(line, auto_probe, sizeof(auto_probe) - 1) == 0) {
        answer_probe(line + sizeof(auto_probe) - 1);
        return false;
    }
    static const char station_prefix[] = "NEARIC_STATION_V1 ";
    if (strncmp(line, station_prefix, sizeof(station_prefix) - 1) == 0) {
        return station_frame(line + sizeof(station_prefix) - 1, physical_recovery);
    }
    static const char prefix[] = "NEARIC_PREPARE_V1 ";
    if (!physical_recovery || strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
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

typedef struct {
    char line[256];
    size_t used;
    bool invalid;
} usb_line_t;

static bool accept_byte(usb_line_t *rx, unsigned char byte, bool physical_recovery)
{
    if (byte == '\n') {
        if (rx->used > 0 && rx->line[rx->used - 1] == '\r') {
            --rx->used;
        }
        rx->line[rx->used] = '\0';
        const bool prepared = !rx->invalid && prepare_from_frame(rx->line, physical_recovery);
        rx->used = 0;
        rx->invalid = false;
        return prepared;
    }
    if (rx->used == sizeof(rx->line) - 1 || (byte < 0x20 && byte != '\r') || byte > 0x7e) {
        rx->invalid = true;
    } else if (!rx->invalid) {
        rx->line[rx->used++] = (char)byte;
    }
    return false;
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
    usb_line_t rx = {0};
    bool prepared = false;
    while (!prepared && esp_timer_get_time() < deadline && usb_serial_jtag_is_connected()) {
        unsigned char byte;
        if (usb_serial_jtag_read_bytes(&byte, sizeof(byte), pdMS_TO_TICKS(USB_POLL_MS)) != 1) {
            continue;
        }
        prepared = accept_byte(&rx, byte, true);
    }
    usb_serial_jtag_driver_uninstall();
}

void nearic_usb_station_poll(bool radio_running)
{
    static bool installed;
    static usb_line_t rx;
    if (!usb_serial_jtag_is_connected()) {
        if (installed) {
            usb_serial_jtag_driver_uninstall();
            installed = false;
            memset(&rx, 0, sizeof(rx));
        }
        return;
    }
    if (!radio_running) {
        return;
    }
    if (!installed) {
        usb_serial_jtag_driver_config_t driver = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        if (usb_serial_jtag_driver_install(&driver) != ESP_OK) {
            return;
        }
        installed = true;
    }
    unsigned char buffer[256];
    const int count = usb_serial_jtag_read_bytes(buffer, sizeof(buffer), 0);
    for (int i = 0; i < count; ++i) {
        accept_byte(&rx, buffer[i], false);
    }
}
