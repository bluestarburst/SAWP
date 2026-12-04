#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "blink";
static constexpr gpio_num_t LED_PIN = GPIO_NUM_21;
static constexpr int BLINK_PERIOD_MS = 500;

extern "C" void app_main(void)
{
    gpio_reset_pin(LED_PIN);
    gpio_set_direction(LED_PIN, GPIO_MODE_OUTPUT);

    bool led_on = false;
    while (true) {
        led_on = !led_on;
        gpio_set_level(LED_PIN, led_on);
        ESP_LOGI(TAG, "LED %s", led_on ? "ON" : "OFF");
        vTaskDelay(pdMS_TO_TICKS(2*BLINK_PERIOD_MS));
    }
}
