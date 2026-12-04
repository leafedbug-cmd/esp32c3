#pragma once
#include <stdint.h>

void     ble_scan_init(void);
uint32_t ble_scan_get_count(void);
uint32_t ble_scan_get_tracker_count(void);
// UINT32_MAX if no tracker has ever been seen this session.
uint32_t ble_scan_get_last_tracker_age_ms(void);
// 0 = none, 1 = airtag, 2 = dult (matches ble_scan.c's tracker_type_t).
int      ble_scan_get_last_tracker_type(void);
