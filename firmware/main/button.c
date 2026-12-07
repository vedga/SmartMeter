#include "button.h"

#include "app_config.h"
#include "status_led.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "button";

#define PRESS_SHORT_MS     1000
#define PRESS_NET_RESET_MS 5000
#define PRESS_FACTORY_MS   10000
#define POLL_MS            20

static button_handler_t s_handler;

bool button_is_down(void)
{
    return gpio_get_level(VEDGA_GPIO_BUTTON) == 0;
}

static void button_task(void *arg)
{
    (void)arg;

    bool    pressed     = false;
    int64_t press_start = 0;
    int     armed_stage = 0;

    /* If held at boot, wait for release first (avoid an accidental reset from
     * holding BOOT while powering up). A deep-sleep wake is not a power-up:
     * there the user holds BOOT on purpose to trigger a gesture while the
     * device is briefly awake (AGENTS.md task 19), so the hold counts. */
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
        while (gpio_get_level(VEDGA_GPIO_BUTTON) == 0) {
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        }
    }

    for (;;) {
        int level = gpio_get_level(VEDGA_GPIO_BUTTON);

        if (!pressed && level == 0) {
            pressed     = true;
            press_start = esp_timer_get_time() / 1000;
            armed_stage = 0;
        } else if (pressed && level == 1) {
            int64_t dur = esp_timer_get_time() / 1000 - press_start;
            pressed     = false;
            armed_stage = 0;
            ESP_LOGI(TAG, "press %lld ms", (long long)dur);

            button_event_t event;
            if (dur < PRESS_SHORT_MS) {
                event = BUTTON_EVENT_SHORT_PRESS;
            } else if (dur >= PRESS_FACTORY_MS) {
                event = BUTTON_EVENT_FACTORY_RESET;
            } else if (dur >= PRESS_NET_RESET_MS) {
                event = BUTTON_EVENT_NETWORK_RESET;
            } else {
                event = BUTTON_EVENT_NONE;
            }

            if (s_handler) {
                s_handler(event);
            }
        } else if (pressed) {
            int64_t dur = esp_timer_get_time() / 1000 - press_start;
            if (armed_stage < 1 && dur >= PRESS_SHORT_MS) {
                armed_stage = 1;
                status_led_pulse(32, 32, 32, 100); /* white ack */
            } else if (armed_stage < 2 && dur >= PRESS_NET_RESET_MS) {
                armed_stage = 2;
                status_led_set_mode(LED_MODE_NET_RESET_ARMED);
            } else if (armed_stage < 3 && dur >= PRESS_FACTORY_MS) {
                armed_stage = 3;
                status_led_set_mode(LED_MODE_FACTORY_RESET_ARMED);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t button_init(button_handler_t handler)
{
    s_handler = handler;

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << VEDGA_GPIO_BUTTON,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreate(button_task, "button", 3072, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
