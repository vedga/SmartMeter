#include "meter_lp.h"

#include "app_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"

#include "ulp_lp_core.h"
#include "ulp_lp_core_memory_shared.h"
#include "ulp_meter.h"

/* Embedded LP-core binary, produced by ulp_embed_binary() in CMakeLists.txt. */
extern const uint8_t ulp_meter_bin_start[] asm("_binary_ulp_meter_bin_start");
extern const uint8_t ulp_meter_bin_end[] asm("_binary_ulp_meter_bin_end");

static const char *TAG = "meter_lp";

/* Last LP counter values read by the HP core. */
static uint32_t s_seen[2];

esp_err_t meter_lp_init(uint16_t debounce_ms)
{
    const gpio_num_t pins[2] = {VEDGA_GPIO_METER1, VEDGA_GPIO_METER2};

    /* LP IOs must be initialised for RTC function before the LP binary loads;
     * pull-ups are internal (no external resistors on the reed contacts). */
    for (int i = 0; i < 2; i++) {
        ESP_RETURN_ON_ERROR(rtc_gpio_init(pins[i]), TAG, "rtc_gpio_init(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_set_direction(pins[i], RTC_GPIO_MODE_INPUT_ONLY), TAG, "direction(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pulldown_dis(pins[i]), TAG, "pulldown(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pullup_en(pins[i]), TAG, "pullup(%d)", pins[i]);
    }

    ESP_RETURN_ON_ERROR(ulp_lp_core_load_binary(ulp_meter_bin_start,
                                                ulp_meter_bin_end - ulp_meter_bin_start),
                        TAG, "load LP binary");

    /* Shared state must be clean before the LP core starts counting. */
    ulp_pulse0       = 0;
    ulp_pulse1       = 0;
    ulp_events       = 0;
    ulp_debounce_us  = (uint32_t)debounce_ms * 1000;
    ulp_wake_threshold = 0; /* 0 = wake the HP on every confirmed pulse */
    s_seen[0]        = 0;
    s_seen[1]        = 0;

    /* No periodic LP timer: the LP FSM arms it itself around a transition. */
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_us = 0;
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_ticks = 0;

    ulp_lp_core_cfg_t cfg = {
        /* HP_CPU starts the program once; LP_IO wakes it on a reed edge and
         * LP_TIMER wakes it for the debounce verification window. */
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_IO
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_TIMER,
    };
    ESP_RETURN_ON_ERROR(ulp_lp_core_run(&cfg), TAG, "run LP core");

    /* A confirmed pulse wakes the HP out of light sleep, so water updates
     * promptly instead of waiting for the next poll. */
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ulp_wakeup(), TAG, "enable ULP wakeup");

    ESP_LOGI(TAG, "LP core pulse counter started (debounce %u ms)", (unsigned)debounce_ms);
    return ESP_OK;
}

void meter_lp_poll(uint32_t delta[2])
{
    uint32_t pulse0 = ulp_pulse0;
    uint32_t pulse1 = ulp_pulse1;

    delta[0] = pulse0 - s_seen[0];
    delta[1] = pulse1 - s_seen[1];
    s_seen[0] = pulse0;
    s_seen[1] = pulse1;
}
