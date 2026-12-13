#pragma once

#include <stdlib.h>

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define heap_caps_malloc(bytes, caps) malloc(bytes)
#define heap_caps_calloc(count, size, caps) calloc(count, size)
