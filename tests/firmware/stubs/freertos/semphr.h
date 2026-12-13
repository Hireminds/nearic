#pragma once

#include "FreeRTOS.h"

typedef void *SemaphoreHandle_t;
#define xSemaphoreCreateMutex() ((SemaphoreHandle_t)1)
#define xSemaphoreGive(lock) ((void)(lock))
#define vSemaphoreDelete(lock) ((void)(lock))

static inline int xSemaphoreTake(SemaphoreHandle_t lock, TickType_t ticks)
{
    (void)lock;
    (void)ticks;
    return pdTRUE;
}
