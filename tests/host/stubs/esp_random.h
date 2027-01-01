#pragma once
// Host-test stub: deterministic byte stream (see stub_esp.cpp).
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void esp_fill_random(void* buf, size_t len);
#ifdef __cplusplus
}
#endif
