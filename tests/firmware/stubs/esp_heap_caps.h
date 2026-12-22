#pragma once

#include <stdlib.h>

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
size_t heap_caps_get_free_size(unsigned caps);
size_t heap_caps_get_minimum_free_size(unsigned caps);
void *heap_caps_aligned_calloc(size_t alignment, size_t n, size_t size, unsigned caps);
#define heap_caps_malloc(bytes, caps) malloc(bytes)
#define heap_caps_calloc(count, size, caps) calloc(count, size)
