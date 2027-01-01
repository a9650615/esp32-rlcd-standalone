#pragma once
// Host-test stub for FreeRTOS event groups: a plain bit word. Waits never
// block (the fake clock only moves when a test advances it), so a wait
// returns the current bits at once.
#include "FreeRTOS.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct FakeEventGroup* EventGroupHandle_t;
typedef uint32_t EventBits_t;
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupGetBits(EventGroupHandle_t group);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits_to_wait,
                                BaseType_t clear_on_exit, BaseType_t wait_for_all,
                                TickType_t ticks_to_wait);
#ifdef __cplusplus
}
#endif
