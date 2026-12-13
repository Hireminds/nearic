#pragma once

#include "FreeRTOS.h"

typedef void *SemaphoreHandle_t;

#ifndef NEARIC_CUSTOM_SEMPHR_STUB
#define xSemaphoreCreateMutex() ((SemaphoreHandle_t)1)
#define xSemaphoreGive(lock) ((void)(lock))
#define vSemaphoreDelete(lock) ((void)(lock))

static inline int xSemaphoreTake(SemaphoreHandle_t lock, TickType_t ticks)
{
    (void)lock;
    (void)ticks;
    return pdTRUE;
}
#else
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t lock, TickType_t ticks);
void xSemaphoreGive(SemaphoreHandle_t lock);
void vSemaphoreDelete(SemaphoreHandle_t lock);
#endif
