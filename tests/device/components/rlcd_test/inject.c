// Buttons and access point under software control, over the console.
//
//   boot 1 | boot 0 | key 1 | key 0    hold / let go of a button
//   tap boot | tap key                 a 0.3 s press
//   wait MS                            answers after MS
//   link 0 | link 1                    access point gone / back
//   host 192.0.2.7                     every HTTPS host is this one, port 8443
//   slot                               whether ota_0 still starts with 4 KB of 0x5a
//   frame                              last panel frame, base64 (QEMU only)
//
// A press enters below the product code, at gpio_get_level() and the GPIO
// interrupt: debouncing, long presses, timestamps, the queue and every rule
// about which press counts are the real ones. "tap" and "wait" are timed here
// rather than by the caller, whose clock runs differently from an emulated
// board's when the host is busy: a short press could turn into a long one.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <sdkconfig.h>

#include "rlcd_test.h"

// scripts/verify-formal-config.sh refuses a release image containing this.
const char rlcd_test_inject[] = "RLCD-TEST-HOOKS-DO-NOT-RELEASE";

#define KEY GPIO_NUM_18
#define BOOT GPIO_NUM_0

static volatile bool s_held[GPIO_NUM_MAX];
static volatile bool s_armed[GPIO_NUM_MAX];
static gpio_isr_t s_handler[GPIO_NUM_MAX];
static void* s_argument[GPIO_NUM_MAX];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#if CONFIG_RLCD_TEST_LINK_BLOCKED
static volatile bool s_blocked = true;
#else
static volatile bool s_blocked;
#endif
#if CONFIG_RLCD_TEST_QEMU
static char s_host[16] = "10.0.2.100";  // see guestfwd in emulator.py
#else
static char s_host[16];
#endif

int __real_gpio_get_level(gpio_num_t pin);
esp_err_t __real_gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t handler, void* argument);
esp_err_t __real_gpio_intr_enable(gpio_num_t pin);
esp_err_t __real_gpio_intr_disable(gpio_num_t pin);

bool rlcd_test_link_blocked(void) { return s_blocked; }

// The product arms a low-level interrupt, so it fires while the level is low
// and the interrupt enabled, whichever of the two happened last.
static void raise_if_low(gpio_num_t pin) {
  taskENTER_CRITICAL(&s_lock);
  if (s_held[pin] && s_armed[pin] && s_handler[pin]) s_handler[pin](s_argument[pin]);
  taskEXIT_CRITICAL(&s_lock);
}

static void hold(gpio_num_t pin, bool held) {
  s_held[pin] = held;
  raise_if_low(pin);
}

static void report_slot(void) {
  const esp_partition_t* slot = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  uint8_t bytes[64];
  bool kept = slot != NULL;
  for (size_t at = 0; kept && at < 4096; at += sizeof(bytes)) {
    kept = esp_partition_read(slot, at, bytes, sizeof(bytes)) == ESP_OK;
    for (size_t i = 0; i < sizeof(bytes); ++i) kept = kept && bytes[i] == 0x5a;
  }
  printf("ota_0 %s\n", kept ? "untouched" : "written");
}

static void command_task(void* unused) {
  char line[32];
  size_t length = 0;
  printf("%s ready\n", rlcd_test_inject);
  for (;;) {
    const int c = fgetc(stdin);
    if (c == EOF) {
      clearerr(stdin);
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    if (c != '\n' && c != '\r') {
      if (length < sizeof(line) - 1) line[length++] = (char)c;
      continue;
    }
    line[length] = 0;
    length = 0;
    if (!line[0]) continue;
    const bool on = line[strlen(line) - 1] == '1';
    if (!strncmp(line, "tap ", 4)) {
      const gpio_num_t pin = !strcmp(line + 4, "boot") ? BOOT : KEY;
      hold(pin, true);
      vTaskDelay(pdMS_TO_TICKS(300));
      hold(pin, false);
    }
    else if (!strncmp(line, "wait ", 5)) vTaskDelay(pdMS_TO_TICKS(atoi(line + 5)));
    else if (!strncmp(line, "boot ", 5)) hold(BOOT, on);
    else if (!strncmp(line, "key ", 4)) hold(KEY, on);
    else if (!strncmp(line, "link ", 5)) {
      s_blocked = !on;
      if (!on) esp_wifi_disconnect();
    }
    else if (!strncmp(line, "host ", 5)) strlcpy(s_host, line + 5, sizeof(s_host));
    else if (!strcmp(line, "slot")) report_slot();
#if CONFIG_RLCD_TEST_QEMU
    else if (!strcmp(line, "frame")) rlcd_test_dump_frame();
#endif
    else {
      printf("test: unknown command '%s'\n", line);
      continue;
    }
    printf("test: %s\n", line);
  }
}

int __wrap_gpio_get_level(gpio_num_t pin) {
#if CONFIG_RLCD_TEST_QEMU
  return s_held[pin] ? 0 : 1;
#else
  return s_held[pin] ? 0 : __real_gpio_get_level(pin);
#endif
}

esp_err_t __wrap_gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t handler, void* argument) {
  s_handler[pin] = handler;
  s_argument[pin] = argument;
  static bool started;
  if (!started) {
    started = true;
    xTaskCreate(command_task, "test_inject", 4096, NULL, 4, NULL);
  }
#if CONFIG_RLCD_TEST_QEMU
  return ESP_OK;
#else
  return __real_gpio_isr_handler_add(pin, handler, argument);
#endif
}

esp_err_t __wrap_gpio_intr_enable(gpio_num_t pin) {
  s_armed[pin] = true;
#if !CONFIG_RLCD_TEST_QEMU
  __real_gpio_intr_enable(pin);
#endif
  raise_if_low(pin);
  return ESP_OK;
}

esp_err_t IRAM_ATTR __wrap_gpio_intr_disable(gpio_num_t pin) {
  s_armed[pin] = false;
#if CONFIG_RLCD_TEST_QEMU
  return ESP_OK;
#else
  return __real_gpio_intr_disable(pin);
#endif
}

void rlcd_test_post_disconnected(uint8_t reason) {
  wifi_event_sta_disconnected_t event = {.reason = reason};
  esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &event, sizeof(event),
                 portMAX_DELAY);
}

static void scan_finished(void* unused) {
  rlcd_test_post_disconnected(WIFI_REASON_NO_AP_FOUND);
}

// A scan that finds nothing takes a few seconds, and that is what paces the
// product's retries.
void rlcd_test_scan_finds_nothing(void) {
  static esp_timer_handle_t timer;
  if (!timer) {
    const esp_timer_create_args_t args = {.callback = scan_finished, .name = "test_scan"};
    esp_timer_create(&args, &timer);
  }
  esp_timer_stop(timer);
  esp_timer_start_once(timer, 2500000);
}

// Stands in for GitHub. The product still checks the certificate; this build
// additionally trusts the throwaway CA of whoever built it.
int __real_lwip_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                            struct addrinfo** result);
int __wrap_lwip_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                            struct addrinfo** result) {
  return __real_lwip_getaddrinfo(node && s_host[0] ? s_host : node, service, hints, result);
}

#if !CONFIG_RLCD_TEST_QEMU
int __real_lwip_connect(int socket, const struct sockaddr* name, socklen_t length);
int __wrap_lwip_connect(int socket, const struct sockaddr* name, socklen_t length) {
  struct sockaddr_in to;
  if (s_host[0] && name->sa_family == AF_INET && length >= sizeof(to)) {
    memcpy(&to, name, sizeof(to));
    if (to.sin_port == htons(443)) to.sin_port = htons(8443);
    return __real_lwip_connect(socket, (struct sockaddr*)&to, sizeof(to));
  }
  return __real_lwip_connect(socket, name, length);
}

esp_err_t __real_esp_wifi_connect(void);
esp_err_t __wrap_esp_wifi_connect(void) {
  if (!s_blocked) return __real_esp_wifi_connect();
  rlcd_test_scan_finds_nothing();
  return ESP_OK;
}
#endif
