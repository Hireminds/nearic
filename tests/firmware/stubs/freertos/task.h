#pragma once

#include "FreeRTOS.h"

typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

#define tskIDLE_PRIORITY 0

int xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack_bytes, void *context,
                unsigned priority, TaskHandle_t *task);
uint32_t ulTaskNotifyTake(int clear, TickType_t delay);
void xTaskNotifyGive(TaskHandle_t task);
