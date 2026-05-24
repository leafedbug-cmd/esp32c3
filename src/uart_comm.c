#include "uart_comm.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <string.h>

#define UART_PORT   UART_NUM_1
#define TX_BUF_SIZE 1024
#define RX_BUF_SIZE 256

static const char *TAG = "uart_comm";

void uart_comm_init(void) {
    uart_config_t cfg = {
        .baud_rate  = UART_COMM_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err;
    err = uart_param_config(UART_PORT, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_param_config failed: %d", err);
        return;
    }

    err = uart_set_pin(UART_PORT,
                       UART_COMM_TX_PIN,
                       UART_COMM_RX_PIN,
                       UART_PIN_NO_CHANGE,
                       UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_pin failed: %d", err);
        return;
    }

    err = uart_driver_install(UART_PORT, RX_BUF_SIZE, TX_BUF_SIZE, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %d", err);
        return;
    }

    ESP_LOGI(TAG, "UART1 ready on TX=GPIO%d RX=GPIO%d @ %d baud",
             UART_COMM_TX_PIN, UART_COMM_RX_PIN, UART_COMM_BAUD);
}

void uart_comm_send(const char *str) {
    if (!str) return;
    size_t len = strlen(str);
    if (len == 0) return;
    // uart_write_bytes queues into TX FIFO/DMA — non-blocking up to TX_BUF_SIZE
    int written = uart_write_bytes(UART_PORT, str, len);
    if (written < 0) {
        ESP_LOGW(TAG, "uart_write_bytes error");
    }
}
