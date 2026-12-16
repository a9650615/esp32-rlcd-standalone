#pragma once
#include "FreeRTOS.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*TaskFunction_t)(void*);
typedef void* TaskHandle_t;
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_INTERNAL (1 << 11)
BaseType_t xTaskCreate(TaskFunction_t fn, const char* name, uint32_t stack,
                       void* param, uint32_t priority, TaskHandle_t* handle);
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char* name,
                               uint32_t stack, void* param, uint32_t priority,
                               TaskHandle_t* handle, uint32_t caps);
void vTaskDelete(TaskHandle_t handle);
void vTaskDelay(TickType_t ticks);
#ifdef __cplusplus
}
#endif
