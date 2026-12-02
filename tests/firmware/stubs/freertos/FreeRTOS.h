#pragma once

#include <stdint.h>

typedef int portMUX_TYPE;
typedef uint32_t TickType_t;

#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdMS_TO_TICKS(ms) (ms)
#define pdPASS 1
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
