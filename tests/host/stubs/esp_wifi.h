#pragma once
// Host-test stub for the esp_wifi surface wifi_manager.cpp uses. Mode/start
// outcomes are scriptable through fake_esp.hpp; events are emitted by tests
// through the registered handlers, never spontaneously.
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { WIFI_MODE_NULL = 0, WIFI_MODE_STA = 1, WIFI_MODE_AP = 2,
               WIFI_MODE_APSTA = 3 } wifi_mode_t;
typedef enum { WIFI_IF_STA = 0, WIFI_IF_AP = 1 } wifi_interface_t;
typedef enum { WIFI_PS_NONE = 0, WIFI_PS_MIN_MODEM = 1, WIFI_PS_MAX_MODEM = 2 } wifi_ps_type_t;
typedef struct { uint8_t ssid[32]; uint8_t ssid_len; uint8_t channel;
                 int authmode; uint8_t max_connection; } wifi_ap_config_t;
typedef struct { uint8_t ssid[32]; uint8_t password[64]; } wifi_sta_config_t;
// wifi_manager.cpp indexes ap_cfg.ap / sta_cfg.sta directly.
typedef struct {
  wifi_ap_config_t ap;
  wifi_sta_config_t sta;
} wifi_config_t;
typedef struct { int dummy; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() {0}
#define WIFI_AUTH_OPEN 0
#define WIFI_REASON_AUTH_FAIL 202
#define WIFI_REASON_ASSOC_FAIL 210
#define WIFI_REASON_MIC_FAILURE 15
#define WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT 205
#define WIFI_REASON_NO_AP_FOUND 201
#define WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY 211
#define WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD 212
#define WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD 213
typedef struct { uint8_t reason; } wifi_event_sta_disconnected_t;
esp_err_t esp_wifi_init(const wifi_init_config_t* cfg);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_get_mode(wifi_mode_t* mode);
esp_err_t esp_wifi_set_config(wifi_interface_t iface, const void* cfg);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t type);
esp_err_t esp_wifi_get_mac(wifi_interface_t iface, uint8_t* mac);
#ifdef __cplusplus
}
#endif
