#pragma once
#include <stddef.h>

// UART1 for inter-chip communication with ESP32-WROOM slave
// GPIO 4 = TX  (connect to WROOM GPIO 16 / RX2)
// GPIO 3 = RX  (connect to WROOM GPIO 17 / TX2)
// Avoids strapping pins (0,1,2,8,9) and OLED I2C pins (5,6)
#define UART_COMM_TX_PIN  4
#define UART_COMM_RX_PIN  3
#define UART_COMM_BAUD    115200

void uart_comm_init(void);

// Send a null-terminated string over UART1 (non-blocking, queued)
void uart_comm_send(const char *str);
