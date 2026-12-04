/*
 * HP-side counterpart of the LP-core pulse counter (ulp/main.c).
 *
 * Responsibilities here are deliberately minimal - the LP core counts pulses
 * on its own, so this file only:
 *   1. prepares the reed pads for the LP core,
 *   2. loads and starts the LP binary,
 *   3. translates the LP counters into per-channel deltas for the meter task.
 *
 * The NVS persistence, flow/leak calculation and Zigbee reporting all stay on
 * the HP core (meter.c): the LP core is a pure counter and must never touch
 * flash or the Zigbee stack.
 */
#include "meter_lp.h"

#include "app_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"

#include "ulp_lp_core.h"
#include "ulp_lp_core_memory_shared.h"
#include "ulp_meter.h"

/*
 * The LP binary is embedded into the application image by ulp_embed_binary()
 * in main/CMakeLists.txt; these symbols mark its extents.
 */
extern const uint8_t ulp_meter_bin_start[] asm("_binary_ulp_meter_bin_start");
extern const uint8_t ulp_meter_bin_end[] asm("_binary_ulp_meter_bin_end");

static const char *TAG = "meter_lp";

/*
 * LP counter values seen by the HP core during the previous meter_lp_poll().
 * The delta "LP counter - seen" is the number of new pulses; the LP counters
 * are reset to 0 by meter_lp_init() before the LP core starts, so the deltas
 * start from a known point.
 */
static uint32_t s_seen[2];

esp_err_t meter_lp_init(uint16_t debounce_ms)
{
    const gpio_num_t pins[2] = {VEDGA_GPIO_METER1, VEDGA_GPIO_METER2};

    /*
     * The reed pads must be in RTC-IO function BEFORE the LP binary is loaded
     * (the LP core samples them through the RTC IO block, see the note in
     * ulp_lp_core_gpio.h). The reed contacts are dry contacts without external
     * resistors, so the internal pull-up biases the open line high; the LP
     * core re-enables it for its own context at startup.
     */
    for (int i = 0; i < 2; i++) {
        ESP_RETURN_ON_ERROR(rtc_gpio_init(pins[i]), TAG, "rtc_gpio_init(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_set_direction(pins[i], RTC_GPIO_MODE_INPUT_ONLY), TAG, "direction(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pulldown_dis(pins[i]), TAG, "pulldown(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pullup_en(pins[i]), TAG, "pullup(%d)", pins[i]);

        /*
         * CRITICAL: keep the reed pads biased during HP light sleep.
         * esp_sleep_config_gpio_isolate() (armed by CONFIG_PM_SLP_DISABLE_GPIO
         * / CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND) isolates ALL pads from
         * GPIO_NUM_0 up, including these LP pins: in the sleep state the pads
         * have no pull-up, so the reed lines floated while the HP core slept
         * and the LP core counted hundreds of phantom litres from noise (each
         * noise edge woke it, and a floating line stays "low" across the whole
         * debounce window). Overriding the sleep configuration for exactly
         * these two pins restores the bias - then the HP core sleeps and the
         * counting stays exact.
         */
        ESP_RETURN_ON_ERROR(gpio_sleep_set_direction(pins[i], GPIO_MODE_INPUT), TAG,
                            "sleep direction(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(gpio_sleep_set_pull_mode(pins[i], GPIO_PULLUP_ONLY), TAG,
                            "sleep pullup(%d)", pins[i]);
    }

    ESP_RETURN_ON_ERROR(ulp_lp_core_load_binary(ulp_meter_bin_start,
                                                ulp_meter_bin_end - ulp_meter_bin_start),
                        TAG, "load LP binary");

    /*
     * Reset the shared LP state before the LP core starts counting, so the
     * deltas in meter_lp_poll() start from a known point (the NVS-backed
     * counters in meter.c continue from their persisted values).
     * debounce_us and wake_threshold configure the LP state machine:
     * wake_threshold = 0 means "wake the HP on every confirmed litre".
     */
    ulp_pulse0       = 0;
    ulp_pulse1       = 0;
    ulp_events       = 0;
    ulp_debounce_us  = (uint32_t)debounce_ms * 1000;
    ulp_wake_threshold = 0;
    s_seen[0]        = 0;
    s_seen[1]        = 0;

    /*
     * The LP state machine arms the LP timer itself only while a transition
     * is being debounced; there is no periodic LP-timer wakeup, so the shared
     * auto-sleep duration is cleared (a non-zero value would make the LP
     * startup schedule a timer alarm after every run).
     */
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_us = 0;
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_ticks = 0;

    ulp_lp_core_cfg_t cfg = {
        /*
         * HP_CPU starts the program once; LP_IO wakes the halted LP core when
         * a reed edge fires; LP_TIMER wakes it again for the debounce
         * verification window (the program arms that alarm itself).
         */
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_IO
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_TIMER,
    };
    ESP_RETURN_ON_ERROR(ulp_lp_core_run(&cfg), TAG, "run LP core");

    /*
     * A confirmed pulse wakes the HP core out of light sleep, so water updates
     * reach z2m within one poll instead of waiting for the keep-alive. Without
     * this the LP core would still count correctly - the meter task picks the
     * deltas up at the next 3 s poll - only with up to 3 s of extra latency.
     */
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ulp_wakeup(), TAG, "enable ULP wakeup");

    ESP_LOGI(TAG, "LP core pulse counter started (debounce %u ms)", (unsigned)debounce_ms);
    return ESP_OK;
}

void meter_lp_poll(uint32_t delta[2])
{
    /*
     * Single aligned 32-bit reads: the LP core may increment the counters
     * between the two reads, which is harmless (the missed pulse is picked up
     * on the next poll). The counters only grow while the LP core runs.
     *
     * A DECREASING counter means the LP core was reset mid-run (LP panic or a
     * wake storm wiped its RAM). Plain unsigned subtraction would then
     * underflow into a delta of ~4 billion and the drain loop in the meter
     * task would spin for hours, starve the idle task and reboot the board
     * (seen on the bench as "water consumed by cubic metres"). Resynchronise
     * to the fresh counter and skip: litres counted before the LP reset are
     * already persisted in NVS by the HP core, nothing else is lost.
     */
    const uint32_t now[2] = { ulp_pulse0, ulp_pulse1 };

    for (int i = 0; i < 2; i++) {
        if (now[i] < s_seen[i]) {
            ESP_LOGW(TAG, "LP counter %d went backwards (%lu -> %lu): the LP core restarted, resynchronising",
                     i + 1, (unsigned long)s_seen[i], (unsigned long)now[i]);
            s_seen[i] = now[i];
        }
        delta[i] = now[i] - s_seen[i];
        s_seen[i] = now[i];

        /* Sanity cap: a real meter cannot produce more than a couple of
         * pulses per 100 ms poll. A larger value means shared-memory
         * corruption - drop it instead of spinning the drain loop. */
        if (delta[i] > 100) {
            ESP_LOGW(TAG, "LP counter %d delta %lu looks wrong - dropped", i + 1, (unsigned long)delta[i]);
            delta[i] = 0;
        }
    }
}
