#pragma once

#include "esp_partition.h"

// Read exactly the signed image length supplied by the station, including its
// signature sector. The OTA descriptor digest covers a different range.
esp_err_t nearic_station_measure_image(const esp_partition_t *running, const char *length,
                                       char sha256_hex[65]);
