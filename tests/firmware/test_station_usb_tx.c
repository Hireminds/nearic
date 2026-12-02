#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "station_usb_tx.h"

static char wire[400];
static size_t wire_size;
static bool reject_next_chunk, reject_flush;
static unsigned flushes;

int usb_serial_jtag_write_bytes(const void *data, size_t count, TickType_t timeout)
{
    assert(timeout > 0 && count > 0);
    // ESP-IDF's byte ring refuses a single write larger than its capacity.
    if (count > 256 || (reject_next_chunk && wire_size > 0)) {
        return 0;
    }
    assert(wire_size + count <= sizeof(wire));
    memcpy(wire + wire_size, data, count);
    wire_size += count;
    return (int)count;
}

esp_err_t usb_serial_jtag_wait_tx_done(TickType_t timeout)
{
    assert(timeout > 0);
    ++flushes;
    return reject_flush ? ESP_FAIL : ESP_OK;
}

int main(void)
{
    char key[123], signature[97], line[384];
    memset(key, 'A', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    memset(signature, 'B', sizeof(signature) - 1);
    signature[sizeof(signature) - 1] = '\0';
    int length = snprintf(line, sizeof(line), "NEARIC_STATION_OK_V1 001122334455 0.1.2-rc.5 "
                          "MDEyMzQ1Njc4OWFiY2RlZg ZmVkY2JhOTg3NjU0MzIxMA %s %s\n",
                          key, signature);
    assert(length > 256 && (size_t)length < sizeof(line));
    assert(nearic_station_send_reply(line));
    assert(flushes == 1 && wire_size == (size_t)length && memcmp(line, wire, wire_size) == 0);

    wire_size = 0;
    reject_next_chunk = true;
    assert(!nearic_station_send_reply(line));
    assert(flushes == 1 && wire_size > 0 && wire_size < (size_t)length);

    wire_size = 0;
    reject_next_chunk = false;
    reject_flush = true;
    assert(!nearic_station_send_reply("NEARIC_PREPARATION_READY_V1\n"));
    assert(flushes == 2);
    return 0;
}
