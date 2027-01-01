#pragma once
#include <stdbool.h>
#include <stdint.h>

bool rlcd_test_link_blocked(void);
void rlcd_test_post_disconnected(uint8_t reason);
void rlcd_test_scan_finds_nothing(void);
void rlcd_test_dump_frame(void);
