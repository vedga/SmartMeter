/*
 * HPC side of the LP-core pulse counter.
 *
 * The LP program (components/lpc_core + components/lpc_hal/lp) counts pulses
 * and runs the software timer table on its own; this module prepares the reed
 * pads, starts the program, publishes HPC timer requests, drains the pulse
 * deltas for the meter task and implements the safety net that restarts the LP
 * core when it stops responding.
 *
 * The only channel of communication is the shared block in LP RAM
 * (lpc_shared_t): the LP core writes the counters and timer cells, the HPC
 * writes the request block and reads everything else.
 */
#include <stdbool.h>
#include <stdint.h>

#include "lpc_link.h"

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/rtc_io.h"

#include "ulp_lp_core.h"
#include "ulp_lp_core_memory_shared.h"

static const char *TAG = "lpc_link";

/*
 * The shared block of the LP program. The map generator prefixes every global
 * of the LP binary with "ulp_", so the symbol `lpc_shared` of lpc_core.c
 * becomes `ulp_lpc_shared` here (an LP RAM address, not a copy). The binary
 * bounds are supplied by main, which embeds the LP program.
 */
extern uint32_t ulp_lpc_shared[];

#define SHARED ((lpc_shared_t *)ulp_lpc_shared)

/** Bounds of the embedded LP binary (set by lpc_link_init()). */
static const uint8_t *s_bin_start;
static const uint8_t *s_bin_end;

/*
 * Pulses already drained by the HPC (the delta baseline of the LP counters).
 * RTC memory: after a wakeup from deep sleep the HPC RAM is lost, but the LP
 * counters go on - the baseline must survive or the first poll would report
 * every litre counted before the sleep a second time. Initialised on power-on
 * and reset whenever the LP program itself is reloaded.
 */
RTC_DATA_ATTR static uint32_t s_seen[LPC_CHANNEL_COUNT];

/** Liveness: the LP heartbeat bumps wake_count; a stall means a dead LP core.
 *  RTC memory: the check spans deep sleep. */
RTC_DATA_ATTR static uint32_t s_last_wake_count;
RTC_DATA_ATTR static int64_t  s_last_progress_us;

/**
 * Automatic restarts since power-on. RTC data memory is initialised from flash
 * on power-on and kept across deep sleep; it needs no flash writes.
 */
RTC_DATA_ATTR static uint32_t s_restarts;

static bool hp_timer_id_ok(uint32_t id)
{
    return id >= LPC_HP_TIMER_FIRST && id < LPC_HP_TIMER_FIRST + LPC_HP_TIMER_COUNT;
}

/** Prepare both reed pads for RTC-IO use by the LP core. */
static esp_err_t pads_prepare(int gpio0, int gpio1)
{
    const int pins[LPC_CHANNEL_COUNT] = {gpio0, gpio1};

    for (int i = 0; i < LPC_CHANNEL_COUNT; i++) {
        /* Release any latched RTC hold first: rtc_gpio_hold_en() survives CPU
         * and JTAG resets, and a stale hold silently ignores every later pad
         * configuration. */
        ESP_RETURN_ON_ERROR(rtc_gpio_hold_dis(pins[i]), TAG, "hold_dis(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_init(pins[i]), TAG, "rtc_gpio_init(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_set_direction(pins[i], RTC_GPIO_MODE_INPUT_ONLY), TAG,
                            "direction(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pulldown_dis(pins[i]), TAG, "pulldown(%d)", pins[i]);
        ESP_RETURN_ON_ERROR(rtc_gpio_pullup_en(pins[i]), TAG, "pullup(%d)", pins[i]);
    }

    return ESP_OK;
}

/** Load the LP program and start the LP core. */
static esp_err_t lp_load_and_run(void)
{
    if (!s_bin_start || !s_bin_end || s_bin_end <= s_bin_start) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(ulp_lp_core_load_binary(s_bin_start,
                                                (size_t)(s_bin_end - s_bin_start)),
                        TAG, "load LP binary");

    /* The IDF startup auto-rearms the alarm from the shared sleep duration; the
     * LP program arms its own alarm, so the duration must stay zero. */
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_us = 0;
    ulp_lp_core_memory_shared_cfg_get()->sleep_duration_ticks = 0;

    ulp_lp_core_cfg_t cfg = {
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_IO
                       | ULP_LP_CORE_WAKEUP_SOURCE_LP_TIMER,
    };
    ESP_RETURN_ON_ERROR(ulp_lp_core_run(&cfg), TAG, "run LP core");

    /* Loading zeroes LP RAM: the counters restart from zero, so the delta
     * baseline is resynchronised here. The litres counted before the restart
     * are already persisted by the meter task. */
    s_seen[0] = 0;
    s_seen[1] = 0;
    s_last_wake_count = SHARED->wake_count;
    s_last_progress_us = esp_rtc_get_time_us();

    return ESP_OK;
}

esp_err_t lpc_link_init(int gpio0, int gpio1, const uint8_t *bin_start, const uint8_t *bin_end,
                        bool fw_changed)
{
    s_bin_start = bin_start;
    s_bin_end   = bin_end;

    ESP_RETURN_ON_ERROR(pads_prepare(gpio0, gpio1), TAG, "reed pads");

    /* Keep the running LP program (and its counters) when the HPC wakes from
     * deep sleep: the LP domain stays powered and kept counting meanwhile.
     * The wakeup source may be the LP core itself (a pulse or an LP timer) or
     * the independent hardware watchdog timer - both mean the LP state is
     * valid. Any other boot (cold start, button RESET, panic, OTA) starts a
     * fresh LP program - and so does the first boot of a NEW image: on a
     * deep-sleep wake the RTC baselines below hold foreign data (the previous
     * image's layout), and reloading the LP program resynchronises them.
     * Pulses counted after the previous image's last drain were already
     * persisted by that image. */
    const esp_reset_reason_t reason = esp_reset_reason();
    if (reason != ESP_RST_DEEPSLEEP || fw_changed) {
        ESP_RETURN_ON_ERROR(lp_load_and_run(), TAG, "start LP core");
    } else {
        s_last_wake_count = SHARED->wake_count;
        s_last_progress_us = esp_rtc_get_time_us();
        ESP_LOGI(TAG, "kept the LP state (deep-sleep wake): wake_count=%lu",
                 (unsigned long)SHARED->wake_count);
    }

    ESP_RETURN_ON_ERROR(esp_sleep_enable_ulp_wakeup(), TAG, "enable ULP wakeup");

    /* Safety net, part one: an independent wakeup, so the HPC runs its
     * liveness check even when nothing else wakes it (relevant once the HPC
     * sleeps deeply). Part two is the progress check in lpc_link_poll(). */
    ESP_RETURN_ON_ERROR(esp_sleep_enable_timer_wakeup((uint64_t)LPC_WATCHDOG_S * 1000000ULL),
                        TAG, "arm watchdog wakeup");

    ESP_LOGI(TAG, "LP link up: reset_reason=%d wake_count=%lu restarts=%lu", (int)reason,
             (unsigned long)SHARED->wake_count, (unsigned long)s_restarts);
    return ESP_OK;
}

uint32_t lpc_link_poll(uint32_t delta[LPC_CHANNEL_COUNT])
{
    const int64_t now = esp_rtc_get_time_us();
    uint32_t events = 0;

    /* The heartbeat timer makes wake_count a liveness signal: while the LP
     * core runs, it advances at least every LPC_HEARTBEAT_MS. */
    if (SHARED->wake_count != s_last_wake_count) {
        s_last_wake_count = SHARED->wake_count;
        s_last_progress_us = now;
    }
    if (now - s_last_progress_us > (int64_t)LPC_WATCHDOG_S * 1000000) {
        ESP_LOGW(TAG, "LP core silent for %d s - restarting", LPC_WATCHDOG_S);
        s_restarts++;
        const esp_err_t err = lp_load_and_run();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "LP core restart failed: %s", esp_err_to_name(err));
        }
        events |= LPC_LINK_EV_RESTARTED;
    }

    const uint32_t fresh[LPC_CHANNEL_COUNT] = {SHARED->pulse[0], SHARED->pulse[1]};
    for (int i = 0; i < LPC_CHANNEL_COUNT; i++) {
        if (fresh[i] < s_seen[i]) {
            /* The LP program restarted and its counters went back to zero. The
             * litres counted before the restart are already persisted by the
             * meter task, so resynchronise instead of underflowing. */
            ESP_LOGW(TAG, "LP counter %d went backwards (%lu -> %lu), resynchronising", i + 1,
                     (unsigned long)s_seen[i], (unsigned long)fresh[i]);
            s_seen[i] = fresh[i];
        }
        delta[i] = fresh[i] - s_seen[i];
        s_seen[i] = fresh[i];

        /* Sanity cap: a real meter cannot produce more than a couple of pulses
         * per 100 ms poll; a larger value means shared-memory corruption. */
        if (delta[i] > 100) {
            ESP_LOGW(TAG, "LP counter %d delta %lu looks wrong - dropped", i + 1,
                     (unsigned long)delta[i]);
            delta[i] = 0;
        }
    }

    return events;
}

esp_err_t lpc_link_timer_set(uint32_t id, uint32_t ms)
{
    if (!hp_timer_id_ok(id)) {
        return ESP_ERR_INVALID_ARG;
    }

    SHARED->req_ms[id] = ms;
    /* Publish order matters: the interval must be visible before the
     * generation bump, which is the commit. */
    __sync_synchronize();
    const uint32_t gen = SHARED->req_gen[id] + 1;
    SHARED->req_gen[id] = gen;

    /* Kick the LP core: without it a halted LP core would only see the request
     * on its next scheduled wakeup. A kick that arrives while the LP core is
     * already running can be lost (bench finding, 2026-12-06), so the kick is
     * repeated until the LP core acknowledges the request. */
    for (int i = 0; i < 50; i++) {
        if (SHARED->applied_gen[id] == gen) {
            return ESP_OK;
        }
        ulp_lp_core_sw_intr_trigger();
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    ESP_LOGW(TAG, "timer %lu request not applied", (unsigned long)id);
    return ESP_ERR_TIMEOUT;
}

esp_err_t lpc_link_timer_cancel(uint32_t id)
{
    return lpc_link_timer_set(id, 0);
}

bool lpc_link_timer_is_active(uint32_t id)
{
    return hp_timer_id_ok(id) && SHARED->timer_ms[id] != 0;
}

bool lpc_link_timer_has_fired(uint32_t id)
{
    return hp_timer_id_ok(id) && SHARED->timer_ms[id] == 0;
}

#if CONFIG_LPC_TEST_HOOKS
void lpc_link_test_inject(uint8_t ch, uint32_t level)
{
    if (ch >= LPC_CHANNEL_COUNT) {
        return;
    }
    SHARED->test_level[ch] = level;
    SHARED->test_inject |= 1u << ch;
    lpc_link_kick();
}

void lpc_link_test_clear(uint8_t ch)
{
    if (ch >= LPC_CHANNEL_COUNT) {
        return;
    }
    SHARED->test_inject &= ~(1u << ch);
}
#endif /* CONFIG_LPC_TEST_HOOKS */

/** Longest bounce series per channel since the LP program was loaded
 *  (diagnostics: a healthy reed shows 1-3, a bad contact many more). */
uint32_t lpc_link_series_max(uint8_t ch)
{
    return ch < LPC_CHANNEL_COUNT ? SHARED->series_max[ch] : 0;
}

/** Raw reed edge count of one channel since the LP program was loaded. */
uint32_t lpc_link_edges(uint8_t ch)
{
    return ch < LPC_CHANNEL_COUNT ? SHARED->edges[ch] : 0;
}

/** Debounce windows that expired with a changed level (dropped transitions). */
uint32_t lpc_link_unstable(uint8_t ch)
{
    return ch < LPC_CHANNEL_COUNT ? SHARED->unstable[ch] : 0;
}

/** Raw confirmed pulses of one channel since the LP program was loaded. */
uint32_t lpc_link_pulse(uint8_t ch)
{
    return ch < LPC_CHANNEL_COUNT ? SHARED->pulse[ch] : 0;
}

uint32_t lpc_link_wake_count(void)
{
    return SHARED->wake_count;
}

uint16_t lpc_link_restart_count(void)
{
    return s_restarts > UINT16_MAX ? UINT16_MAX : (uint16_t)s_restarts;
}

void lpc_link_kick(void)
{
    ulp_lp_core_sw_intr_trigger();
}

void lpc_link_diag(void)
{
    ESP_LOGI(TAG,
             "lp: boot=0x%lx wakes=%lu pulses=%lu/%lu timers=%lu/%lu/%lu/%lu/%lu "
             "late_max=%lu restarts=%lu",
             (unsigned long)SHARED->boot_flag, (unsigned long)SHARED->wake_count,
             (unsigned long)SHARED->pulse[0], (unsigned long)SHARED->pulse[1],
             (unsigned long)SHARED->timer_ms[0], (unsigned long)SHARED->timer_ms[1],
             (unsigned long)SHARED->timer_ms[2], (unsigned long)SHARED->timer_ms[3],
             (unsigned long)SHARED->timer_ms[LPC_HEARTBEAT_TIMER],
             (unsigned long)SHARED->late_max_ms, (unsigned long)s_restarts);
}
