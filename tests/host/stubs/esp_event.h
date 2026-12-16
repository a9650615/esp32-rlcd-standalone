#pragma once
// Host-test stub for esp_event registration. Handlers are stored and invoked
// only when a test emits an event through fake_esp.hpp.
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef const char* esp_event_base_t;
typedef void (*esp_event_handler_t)(void* arg, esp_event_base_t base,
                                    int32_t id, void* data);
#define ESP_EVENT_ANY_ID (-1)
#define WIFI_EVENT ((esp_event_base_t)"WIFI_EVENT")
#define IP_EVENT ((esp_event_base_t)"IP_EVENT")
#define WIFI_EVENT_STA_CONNECTED 0
#define WIFI_EVENT_STA_DISCONNECTED 1
#define IP_EVENT_STA_GOT_IP 0
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                     esp_event_handler_t handler, void* arg);
#ifdef __cplusplus
}
#endif
