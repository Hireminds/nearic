#include "station_measurement.h"

#include <assert.h>
#include <stdbool.h>
#include <string.h>

static unsigned reads;
static bool fail_read;

esp_err_t esp_partition_read(const esp_partition_t *p, size_t offset, void *dst, size_t count)
{
    ++reads;
    assert(offset + count <= p->size);
    if (fail_read) {
        return ESP_FAIL;
    }
    memset(dst, offset >= 4096 ? 1 : 0, count);
    return ESP_OK;
}

int main(void)
{
    esp_partition_t p = {.address = 0x20000, .size = 8192};
    char hash[65];
    const char *bad[] = {"", "0", "00", "40960", " 4096", "+4096", "4096 ", "4097",
                         "4096x", "42949672960", "4096 4096"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        assert(nearic_station_measure_image(&p, bad[i], hash) == ESP_ERR_INVALID_ARG);
    }
    assert(reads == 0);
    assert(nearic_station_measure_image(&p, "4096", hash) == ESP_OK);
    assert(strcmp(hash, "ad7facb2586fc6e966c004d7d1d16b024f5805ff7cb47c7a85dabd8b48892ca7") == 0);
    unsigned before = reads;
    assert(nearic_station_measure_image(&p, "4096", hash) == ESP_OK && reads == before);
    fail_read = true;
    assert(nearic_station_measure_image(&p, "8192", hash) == ESP_FAIL);
    fail_read = false;
    assert(nearic_station_measure_image(&p, "8192", hash) == ESP_OK);
    assert(strcmp(hash, "e9c55fe8dc51ba8592523e8634d8bfd1b74a00a3138bb44b0947c5069b01c76b") == 0);
    p.address += p.size;
    fail_read = true;
    assert(nearic_station_measure_image(&p, "8192", hash) == ESP_FAIL);
    return 0;
}
