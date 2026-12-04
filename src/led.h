#pragma once
#include <stdint.h>

// This SuperMini board has no addressable RGB — just a hardwired red power LED
// and a single user-controllable blue LED next to the USB-C port.
// GPIO8 / active-low is the common convention for that blue LED on this board
// family; verify with a blink test if it doesn't light up.
#define LED_PIN         8
#define LED_ACTIVE_LOW  1

void led_init(void);          // configures the pin and starts its own polling task
void led_flash(uint32_t ms);  // non-blocking: light the LED for this long
