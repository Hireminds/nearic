#include "station_measurement.h"

#include <stdint.h>
#include <string.h>
#include "mbedtls/sha256.h"

esp_err_t nearic_station_measure_image(const esp_partition_t *running, const char *length,
                                       char sha256_hex[65])
{
    if (!running || !length || !sha256_hex || *length < '1' || *length > '9') {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t size = 0;
    while (*length != '\0') {
        unsigned digit = (unsigned)(*length++ - '0');
        if (digit > 9 || size > (UINT32_MAX - digit) / 10) {
            return ESP_ERR_INVALID_ARG;
        }
        size = size * 10 + digit;
    }
    if (size > running->size || size % 4096 != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    // The current partition is immutable throughout a boot. Both modes call
    // this on the main task, so a repeated probe can reuse the measurement.
    static uint32_t cached_size, cached_offset;
    static char cached_hex[65];
    if (size != cached_size || running->address != cached_offset) {
        static uint8_t chunk[1024];
        uint8_t digest[32];
        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        esp_err_t error = mbedtls_sha256_starts(&ctx, 0) == 0 ? ESP_OK : ESP_FAIL;
        for (size_t offset = 0; error == ESP_OK && offset < size; offset += sizeof(chunk)) {
            error = esp_partition_read(running, offset, chunk, sizeof(chunk));
            if (error == ESP_OK && mbedtls_sha256_update(&ctx, chunk, sizeof(chunk)) != 0) {
                error = ESP_FAIL;
            }
        }
        if (error == ESP_OK && mbedtls_sha256_finish(&ctx, digest) != 0) {
            error = ESP_FAIL;
        }
        mbedtls_sha256_free(&ctx);
        if (error != ESP_OK) {
            return error;
        }
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(digest); ++i) {
            cached_hex[2 * i] = hex[digest[i] >> 4];
            cached_hex[2 * i + 1] = hex[digest[i] & 15];
        }
        cached_size = size;
        cached_offset = running->address;
    }
    memcpy(sha256_hex, cached_hex, sizeof(cached_hex));
    return ESP_OK;
}
