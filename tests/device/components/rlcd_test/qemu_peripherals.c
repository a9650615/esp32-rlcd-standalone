// Stand-ins for what QEMU's ESP32-S3 does not have. Per Espressif's feature
// table that is Wi-Fi, I2C, general-purpose SPI and the GPIO matrix; light
// sleep is not listed at all, so it is left out rather than trusted.
//
// Wi-Fi is the one with behaviour: the station netif runs over the emulated
// Ethernet MAC, and esp_wifi_stop() takes that netif down the way the Wi-Fi
// driver's own handler does, so lwIP aborts its connections and whatever is
// still queued in them is lost, as on the board. The MAC itself keeps running:
// its driver loses its place in the receive ring if stopped and restarted.
#include <string.h>
#include <sys/param.h>

#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_eth.h>
#include <esp_eth_mac_openeth.h>
#include <esp_event.h>
#include <esp_lcd_panel_io.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_pm.h>
#include <esp_wifi.h>
#include <mbedtls/base64.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "rlcd_test.h"

static const char kTag[] = "qemu";
static int s_dummy;  // something for the handles to point at

// --- panel: keep the last frame sent ---------------------------------------
#define FRAME_BYTES (400 * 300 / 8)
static uint8_t s_frame[FRAME_BYTES];

esp_err_t __wrap_spi_bus_initialize(spi_host_device_t host, const spi_bus_config_t* config,
                                    spi_dma_chan_t dma) { return ESP_OK; }
esp_err_t __wrap_spi_bus_free(spi_host_device_t host) { return ESP_OK; }
esp_err_t __wrap_esp_lcd_new_panel_io_spi(esp_lcd_spi_bus_handle_t bus,
                                          const esp_lcd_panel_io_spi_config_t* config,
                                          esp_lcd_panel_io_handle_t* out) {
  *out = (esp_lcd_panel_io_handle_t)&s_dummy;
  return ESP_OK;
}
esp_err_t __wrap_esp_lcd_panel_io_del(esp_lcd_panel_io_handle_t io) { return ESP_OK; }
esp_err_t __wrap_esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int command,
                                           const void* data, size_t size) { return ESP_OK; }
esp_err_t __wrap_esp_lcd_panel_io_tx_color(esp_lcd_panel_io_handle_t io, int command,
                                           const void* data, size_t size) {
  if (size != FRAME_BYTES) return ESP_ERR_INVALID_SIZE;
  memcpy(s_frame, data, size);
  return ESP_OK;
}
void rlcd_test_dump_frame(void) {
  static uint8_t copy[FRAME_BYTES];
  memcpy(copy, s_frame, sizeof(copy));
  unsigned char text[81];
  size_t written;
  for (size_t at = 0; at < sizeof(copy); at += 60) {
    mbedtls_base64_encode(text, sizeof(text), &written, copy + at,
                          MIN(60, sizeof(copy) - at));
    printf("FRAME %05u %s\n", (unsigned)at, text);
  }
  printf("FRAME end\n");
}

// --- sensors: a bus nothing answers on, and a half-full cell ----------------
esp_err_t __wrap_i2c_new_master_bus(const i2c_master_bus_config_t* config,
                                    i2c_master_bus_handle_t* out) {
  *out = (i2c_master_bus_handle_t)&s_dummy;
  return ESP_OK;
}
esp_err_t __wrap_i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                           const i2c_device_config_t* config,
                                           i2c_master_dev_handle_t* out) {
  *out = (i2c_master_dev_handle_t)&s_dummy;
  return ESP_OK;
}
esp_err_t __wrap_i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t address, int ms) {
  return ESP_ERR_NOT_FOUND;
}
esp_err_t __wrap_i2c_master_transmit(i2c_master_dev_handle_t d, const uint8_t* w, size_t n,
                                     int ms) { return ESP_ERR_INVALID_STATE; }
esp_err_t __wrap_i2c_master_receive(i2c_master_dev_handle_t d, uint8_t* r, size_t n, int ms) {
  return ESP_ERR_INVALID_STATE;
}
esp_err_t __wrap_i2c_master_transmit_receive(i2c_master_dev_handle_t d, const uint8_t* w,
                                             size_t wn, uint8_t* r, size_t rn, int ms) {
  return ESP_ERR_INVALID_STATE;
}
esp_err_t __wrap_adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t* config,
                                      adc_oneshot_unit_handle_t* out) {
  *out = (adc_oneshot_unit_handle_t)&s_dummy;
  return ESP_OK;
}
esp_err_t __wrap_adc_oneshot_config_channel(adc_oneshot_unit_handle_t unit, adc_channel_t channel,
                                            const adc_oneshot_chan_cfg_t* config) { return ESP_OK; }
esp_err_t __wrap_adc_oneshot_read(adc_oneshot_unit_handle_t unit, adc_channel_t channel, int* raw) {
  *raw = 1600;
  return ESP_OK;
}
esp_err_t __wrap_adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t* config,
                                                      adc_cali_handle_t* out) {
  *out = (adc_cali_handle_t)&s_dummy;
  return ESP_OK;
}
esp_err_t __wrap_adc_cali_raw_to_voltage(adc_cali_handle_t handle, int raw, int* mv) {
  *mv = 1280;
  return ESP_OK;
}

// --- power: neither frequency scaling nor light sleep is modelled -----------
esp_err_t __wrap_esp_pm_configure(const void* config) {
  ESP_LOGW(kTag, "no light sleep or DFS in this emulator");
  return ESP_OK;
}

// --- Wi-Fi station over the emulated Ethernet MAC ----------------------------
static esp_eth_handle_t s_eth;
static esp_netif_t* s_netif;
static bool s_started, s_carrier;
static wifi_mode_t s_mode = WIFI_MODE_STA;

esp_netif_t* __wrap_esp_netif_create_default_wifi_sta(void) {
  esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
  const esp_netif_config_t config = {.base = &base, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH};
  esp_netif_t* netif = esp_netif_new(&config);
  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
  phy_config.autonego_timeout_ms = 100;
  phy_config.reset_gpio_num = -1;
  const esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(
      esp_eth_mac_new_openeth(&mac_config), esp_eth_phy_new_dp83848(&phy_config));
  ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &s_eth));
  ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(s_eth)));
  s_netif = netif;
  return netif;
}
esp_netif_t* __wrap_esp_netif_create_default_wifi_ap(void) { return (esp_netif_t*)&s_dummy; }
esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) { return ESP_OK; }

static void carrier(bool up) {
  if (up == s_carrier) return;
  s_carrier = up;
  ESP_LOGI(kTag, "radio carrier %s", up ? "up" : "down");
  static bool running;
  if (!running) {
    running = true;
    esp_eth_start(s_eth);  // its events bring the netif up the first time
  } else if (up) {
    esp_netif_action_start(s_netif, NULL, 0, NULL);
    esp_netif_action_connected(s_netif, NULL, 0, NULL);
  } else {
    esp_netif_action_disconnected(s_netif, NULL, 0, NULL);
    esp_netif_action_stop(s_netif, NULL, 0, NULL);
  }
}

esp_err_t __wrap_esp_wifi_start(void) {
  s_started = true;
  ESP_LOGI(kTag, "radio on");
  return ESP_OK;
}
esp_err_t __wrap_esp_wifi_stop(void) {
  s_started = false;
  carrier(false);
  ESP_LOGI(kTag, "radio off");
  return ESP_OK;
}
esp_err_t __wrap_esp_wifi_connect(void) {
  if (!s_started) return ESP_ERR_WIFI_NOT_STARTED;
  if (rlcd_test_link_blocked()) {
    rlcd_test_scan_finds_nothing();
    return ESP_OK;
  }
  wifi_event_sta_connected_t event = {.channel = 1};
  esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &event, sizeof(event), portMAX_DELAY);
  carrier(true);
  return ESP_OK;
}
esp_err_t __wrap_esp_wifi_disconnect(void) {
  carrier(false);
  rlcd_test_post_disconnected(rlcd_test_link_blocked() ? WIFI_REASON_BEACON_TIMEOUT
                                                       : WIFI_REASON_ASSOC_LEAVE);
  return ESP_OK;
}
esp_err_t __wrap_esp_wifi_set_mode(wifi_mode_t mode) { s_mode = mode; return ESP_OK; }
esp_err_t __wrap_esp_wifi_get_mode(wifi_mode_t* mode) { *mode = s_mode; return ESP_OK; }
esp_err_t __wrap_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config) {
  return ESP_OK;
}
esp_err_t __wrap_esp_wifi_set_ps(wifi_ps_type_t type) { return ESP_OK; }
esp_err_t __wrap_esp_wifi_get_mac(wifi_interface_t interface, uint8_t mac[6]) {
  memcpy(mac, (uint8_t[]){2, 0, 0, 0, 0, 1}, 6);
  return ESP_OK;
}
