#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>

#include "oled.h"
#include "ble_scan.h"
#include "wifi_scan.h"
#include "uart_comm.h"
#include "led.h"

static void display_task(void *pvParam) {
    char row2[16], row3[16], row4[16];
    bool blinkOn = true;

    while (1) {
        uint32_t ble_count = ble_scan_get_count();
        uint32_t ap_count  = wifi_scan_get_ap_count();
        uint32_t pr_count  = wifi_scan_get_probe_count();
        uint8_t  cur_ch   = wifi_scan_get_cur_channel();

        snprintf(row2, sizeof(row2), "BLE :%-7lu", (unsigned long)ble_count);
        snprintf(row3, sizeof(row3), "WiFi:%-7lu", (unsigned long)(ap_count + pr_count));

        uint32_t trackerAge = ble_scan_get_last_tracker_age_ms();
        if (trackerAge != UINT32_MAX && trackerAge < 5000) {
            blinkOn = !blinkOn;
            int type = ble_scan_get_last_tracker_type();
            const char *label = (type == 1) ? "AIRTAG! " : "DULT!   ";
            snprintf(row4, sizeof(row4), "%s", blinkOn ? label : "        ");
        } else {
            snprintf(row4, sizeof(row4), "AP:%lu Ch:%d", (unsigned long)ap_count, (int)cur_ch);
        }

        oled_clear();
        oled_print(0, 0, "WIFI+BLE");
        oled_print(0, 1, "--------");
        oled_print(0, 2, row2);
        oled_print(0, 3, row3);
        oled_print(0, 4, row4);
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
    led_init();
    wifi_scan_init();
    ble_scan_init();
    xTaskCreate(display_task, "display", 2048, NULL, 3, NULL);
}
