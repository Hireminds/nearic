#pragma once

#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

int usb_serial_jtag_write_bytes(const void *data, size_t count, TickType_t timeout);
esp_err_t usb_serial_jtag_wait_tx_done(TickType_t timeout);
