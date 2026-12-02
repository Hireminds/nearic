#include "station_usb_tx.h"

#include <string.h>
#include "driver/usb_serial_jtag.h"

bool nearic_station_send_reply(const char *line)
{
    // ESP-IDF queues each write as a single item in the 256-byte TX ring.
    // A signed proof is larger; the receiver assembles it up to the newline.
    const size_t chunk_limit = 128;
    const TickType_t timeout = pdMS_TO_TICKS(500);
    size_t remaining = strlen(line);
    while (remaining > 0) {
        size_t count = remaining < chunk_limit ? remaining : chunk_limit;
        if (usb_serial_jtag_write_bytes(line, count, timeout) != (int)count) {
            return false;
        }
        line += count;
        remaining -= count;
    }
    return usb_serial_jtag_wait_tx_done(timeout) == ESP_OK;
}
