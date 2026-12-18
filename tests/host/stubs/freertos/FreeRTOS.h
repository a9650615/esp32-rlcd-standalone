#pragma once
#include <stdint.h>
typedef uint32_t TickType_t;
typedef long BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY ((TickType_t)0xffffffffUL)
#define tskIDLE_PRIORITY 0
static inline TickType_t pdMS_TO_TICKS(uint32_t ms) { return (TickType_t)ms; }
// Host ticks are milliseconds (see pdMS_TO_TICKS above), so the inverse
// conversion is the identity here.
#define pdTICKS_TO_MS(ticks) ((uint32_t)(ticks))
