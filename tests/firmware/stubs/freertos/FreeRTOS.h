#pragma once

#include <stdint.h>

typedef int portMUX_TYPE;
typedef int BaseType_t;
typedef uint32_t TickType_t;

#define CONFIG_FREERTOS_HZ 1000
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdMS_TO_TICKS(ms) (ms)
#define pdPASS 1
#define pdFAIL 0
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
