#pragma once
#include <stdint.h>

// Adjust these if the display doesn't light up
#define OLED_SDA_PIN   5
#define OLED_SCL_PIN   6
#define OLED_ADDR      0x3C
#define OLED_WIDTH     72
#define OLED_HEIGHT    40
#define OLED_PAGES     5   // HEIGHT / 8
// Some 72x40 panels start at SSD1306 column 28; set to 0 if display is offset wrong
#define OLED_COL_OFFSET 28

void oled_init(void);
void oled_clear(void);
void oled_print(int col_char, int row, const char *str);
void oled_flush(void);
