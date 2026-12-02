#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

typedef int esp_partition_subtype_t;

typedef struct {
    uint32_t address;
    uint32_t size;
} esp_partition_t;

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *dst, size_t count);
