#pragma once
#include <stdint.h>
#include <stdbool.h>

void     wifi_scan_init(void);
uint32_t wifi_scan_get_ap_count(void);
uint32_t wifi_scan_get_probe_count(void);
uint8_t  wifi_scan_get_cur_channel(void);
