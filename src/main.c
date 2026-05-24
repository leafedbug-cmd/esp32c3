#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>

#include "oled.h"
#include "ble_scan.h"
#include "uart_comm.h"

static void display_task(void *pvParam) {
    char row2[16], row3[16];
    uint32_t prev_count = 0;
    uint32_t prev_tick  = xTaskGetTickCount();

    while (1) {
        uint32_t now_count = ble_scan_get_count();
        uint32_t now_tick  = xTaskGetTickCount();

        uint32_t elapsed_ms = (now_tick - prev_tick) * portTICK_PERIOD_MS;
        uint32_t delta      = now_count - prev_count;
        uint32_t rate       = (elapsed_ms > 0) ? (delta * 1000 / elapsed_ms) : 0;

        prev_count = now_count;
        prev_tick  = now_tick;

        snprintf(row2, sizeof(row2), "Seen:%-6lu", (unsigned long)now_count);
        snprintf(row3, sizeof(row3), "Rate:%lu/s  ", (unsigned long)rate);

        oled_clear();
        oled_print(0, 0, "BLE SCAN");
        oled_print(0, 1, "--------");
        oled_print(0, 2, row2);
        oled_print(0, 3, row3);
        oled_print(0, 4, "->serial");
        oled_flush();

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    uart_comm_init();
    oled_init();
    ble_scan_init();
    xTaskCreate(display_task, "display", 2048, NULL, 3, NULL);
}
