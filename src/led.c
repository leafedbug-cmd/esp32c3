#include "led.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static volatile uint32_t s_flash_until_tick = 0;

static inline void set_led(bool on) {
  int level = LED_ACTIVE_LOW ? !on : on;
  gpio_set_level(LED_PIN, level);
}

static void led_task(void *arg) {
  bool lit = false;
  while (1) {
    bool should_light = (xTaskGetTickCount() * portTICK_PERIOD_MS) < s_flash_until_tick;
    if (should_light != lit) {
      set_led(should_light);
      lit = should_light;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void led_flash(uint32_t ms) {
  s_flash_until_tick = (xTaskGetTickCount() * portTICK_PERIOD_MS) + ms;
}

void led_init(void) {
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << LED_PIN,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&cfg);
  set_led(false);
  xTaskCreate(led_task, "led", 1024, NULL, 2, NULL);
}
