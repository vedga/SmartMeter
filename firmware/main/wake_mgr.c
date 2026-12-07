/*
 * Orchestrator of the deep-sleep wake cycle. See wake_mgr.h.
 */
#include "wake_mgr.h"

#include <stdio.h>

#include "app_config.h"

#include "battery.h"
#include "button.h"
#include "lpc_link.h"
#include "meter.h"
#include "net_mgr.h"
#include "pressure.h"
#include "report_mgr.h"
#include "sleep_mgr.h"
#include "status_led.h"
#include "wake_core.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_zigbee.h"
#include "ezbee/nwk.h"

#include "lpc_config.h"

static const char *TAG = "wake";

/** Let the radio finish the report transactions before the domain dies.
 *  A full report is ~20 frames; sending them in one burst overflows the APS
 *  transmit path of the sleepy child and the tail (sensor groups, battery,
 *  board) is dropped - z2m then keeps showing N/A for them. Spread the frames
 *  (report_mgr) and give the radio time to drain the queue. */
#define WAKE_TX_FLUSH_MS 300

/** Poll period while staying awake (BOOT held or OTA running). */
#define WAKE_HOLD_TICK_MS 100

/** Every joined cycle must poll the parent at least once: a rejoin alone does
 *  not fetch the frames the parent buffered for the sleepy child, and the
 *  Trust Center key exchange after a fresh join needs the device awake. The
 *  stack is up for less than a second otherwise, while its poll cadence is
 *  seconds - z2m then sees "left the network" and its Bind/configure time out. */
#define WAKE_NET_SETTLE_MS 1500

/** After a fresh join (factory new) z2m runs its interview and configure:
 *  keep the device awake and polling fast for this long (one-time event). */
#define WAKE_COMMISSION_SETTLE_MS 15000

/** Poll cadence during the settle (the stack's sleepy-ZED keepalive). */
#define WAKE_SETTLE_POLL_MS 300

/** Persistent cycle state: RTC memory, kept across deep sleep (initialised by
 *  wake_core_reset() on a cold start). */
RTC_DATA_ATTR static wake_state_t s_state;

/** The Zigbee model exists in this boot (the stack task was started). The
 *  liveness-only cycle of the unjoined mode does not start it, so publishing
 *  attributes there would touch a non-existent ZCL table. */
static bool s_stack_started;

static int64_t now_rtc(void)
{
    return esp_rtc_get_time_us();
}

static const char *cause_str(esp_reset_reason_t reason, esp_sleep_wakeup_cause_t cause, bool pulse)
{
    if (reason == ESP_RST_POWERON) {
        return "power-on";
    }
    if (reason != ESP_RST_DEEPSLEEP) {
        return "reset";
    }
    if (pulse) {
        return "pulse";
    }
    return cause == ESP_SLEEP_WAKEUP_ULP ? "lp-timer" : "watchdog-timer";
}

/** Drain the LP deltas; republish the LP restart counter on a watchdog restart. */
static void drain_lp(uint32_t delta[2])
{
    if (lpc_link_poll(delta) & LPC_LINK_EV_RESTARTED) {
        meter_publish_lp_restarts();
    }
}

/** Apply drained deltas: counters, NVS, flow ring, demand attribute. */
static void apply_delta(const uint32_t delta[2])
{
    if (!delta[0] && !delta[1]) {
        return;
    }
    if (s_stack_started) {
        meter_apply_delta(delta);
    } else {
        /* No ZCL model in this boot: count and persist only. */
        meter_apply_delta_quiet(delta);
    }
    meter_persist_now();
    wake_core_flow_add(&s_state, delta[0], delta[1], now_rtc());
    if (s_stack_started) {
        for (uint8_t i = 0; i < 2; i++) {
            meter_set_demand(i, wake_core_flow_lph(&s_state, i, meter_flow_window_s(i)));
        }
    }
}

/** Stay awake while BOOT is held (gestures) or an OTA download is running. */
static void stay_awake_if_needed(void)
{
    const bool held = button_is_down();
    if (!held && !sleep_mgr_ota_locked() && !net_mgr_reset_pending()) {
        return;
    }

    ESP_LOGI(TAG, "staying awake: %s%s%s", sleep_mgr_ota_locked() ? "OTA download " : "",
             held ? "BOOT held " : "", net_mgr_reset_pending() ? "network reset" : "");
    while (button_is_down() || sleep_mgr_ota_locked() || net_mgr_reset_pending()) {
        uint32_t delta[2];
        drain_lp(delta);
        apply_delta(delta);
        vTaskDelay(pdMS_TO_TICKS(WAKE_HOLD_TICK_MS));
    }
    ESP_LOGI(TAG, "stay-awake done");
}

#if CONFIG_VEDGA_DEEP_SELFTEST
/* Integration self-test of the deep-sleep mechanics (bench builds): a number
 * of sleep/wake cycles that verify the RTC time continuity, the LP liveness
 * and counters and the wakeup causes, without starting the network part. */
#define SELFTEST_CYCLES 10

RTC_DATA_ATTR static uint32_t s_st_cycle;
RTC_DATA_ATTR static uint32_t s_st_fail;
RTC_DATA_ATTR static uint32_t s_st_done;
RTC_DATA_ATTR static int64_t  s_st_last_rtc;
RTC_DATA_ATTR static uint32_t s_st_last_wakes;

static void selftest_step(const uint32_t delta[2], esp_reset_reason_t reason,
                          esp_sleep_wakeup_cause_t cause, int64_t boot_us)
{
    if (s_st_cycle == 0) {
        s_st_fail = 0;
        printf("SELFTEST: start, %d cycles at %d ms\n", SELFTEST_CYCLES, WAKE_PERIOD_S * 1000);
    } else {
        if (delta[0] || delta[1]) {
            ESP_LOGE(TAG, "selftest: phantom pulses %lu/%lu", (unsigned long)delta[0],
                     (unsigned long)delta[1]);
            s_st_fail++;
        }
        if (reason != ESP_RST_DEEPSLEEP) {
            ESP_LOGE(TAG, "selftest: reset reason %d", (int)reason);
            s_st_fail++;
        }
        if (cause != ESP_SLEEP_WAKEUP_ULP) {
            ESP_LOGE(TAG, "selftest: wake cause %d (expected the LP timer)", (int)cause);
            s_st_fail++;
        }
        if (now_rtc() <= s_st_last_rtc) {
            ESP_LOGE(TAG, "selftest: RTC time did not advance");
            s_st_fail++;
        }
        if (lpc_link_wake_count() <= s_st_last_wakes) {
            ESP_LOGE(TAG, "selftest: the LP core did not run during the sleep");
            s_st_fail++;
        }
        if (boot_us > 1000000) {
            ESP_LOGE(TAG, "selftest: boot took %lld us", (long long)boot_us);
            s_st_fail++;
        }
    }

    s_st_last_rtc   = now_rtc();
    s_st_last_wakes = lpc_link_wake_count();
    ESP_LOGI(TAG, "selftest: cycle %lu/%d ok=%s", (unsigned long)s_st_cycle + 1, SELFTEST_CYCLES,
             s_st_fail ? "no" : "yes");
}
#endif /* CONFIG_VEDGA_DEEP_SELFTEST */

/**
 * Keep the device awake with a fast poll for a while: lets the stack exchange
 * the network key after a join and pick up the frames the parent buffered for
 * this sleepy child (commands, OTA, z2m configure).
 */
static void settle_with_polls(uint32_t ms)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_nwk_set_keepalive_interval(WAKE_SETTLE_POLL_MS);
    ezb_nwk_set_fast_poll_interval(WAKE_SETTLE_POLL_MS);
    esp_zigbee_lock_release();

    for (uint32_t waited = 0; waited < ms; waited += WAKE_HOLD_TICK_MS) {
        uint32_t delta[2];
        drain_lp(delta);
        apply_delta(delta);
        vTaskDelay(pdMS_TO_TICKS(WAKE_HOLD_TICK_MS));
    }

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_nwk_set_keepalive_interval(VEDGA_POLL_INTERVAL_MS);
    ezb_nwk_set_fast_poll_interval(VEDGA_FAST_POLL_INTERVAL_MS);
    esp_zigbee_lock_release();
}

/** Services the pulse counter once a second inside the join window. */
static void join_window_tick(void)
{
    uint32_t delta[2];
    drain_lp(delta);
    apply_delta(delta);
}

/** Enter deep sleep; never returns. */
static void sleep_now(uint32_t sleep_ms)
{
    /* Final drain: pulses that arrived while reporting are applied and
     * persisted; the next cycle reports them. */
    uint32_t delta[2];
    drain_lp(delta);
    apply_delta(delta);

    /* A network reset in flight must finish before the domain dies. */
    while (net_mgr_reset_pending()) {
        vTaskDelay(pdMS_TO_TICKS(WAKE_HOLD_TICK_MS));
    }

    status_led_set_mode(LED_MODE_OFF);

    if (sleep_ms) {
        const esp_err_t err = lpc_link_timer_set(LPC_HP_TIMER_FIRST, sleep_ms);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "LP timer arm failed: %s", esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "deep sleep: period=%lu ms, mode=%s, awake=%lu ms", (unsigned long)sleep_ms,
             s_state.mode == WAKE_MODE_UNJOINED ? "unjoined" : "normal",
             (unsigned long)(esp_timer_get_time() / 1000));
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(WAKE_TX_FLUSH_MS));
    esp_deep_sleep_start();
}

void wake_mgr_run(void)
{
    const esp_reset_reason_t       reason = esp_reset_reason();
    const esp_sleep_wakeup_cause_t cause  = esp_sleep_get_wakeup_cause();
    const int64_t                  boot_us = esp_timer_get_time();

    /* Step 0: restore the persistent state. Only a deep-sleep wake keeps it;
     * a RESET/power-on/panic starts a fresh cycle state (and a fresh LP). */
    const bool cold = (reason != ESP_RST_DEEPSLEEP) || !wake_core_state_ok(&s_state);
    if (cold) {
        wake_core_reset(&s_state);
    }
    wake_core_flow_configure(&s_state, WAKE_PERIOD_S);
    net_mgr_init();

    /* Step 2: counters. */
    uint32_t delta[2];
    drain_lp(delta);
    const bool pulse_wake = (delta[0] || delta[1]) != 0;

#if CONFIG_VEDGA_DEEP_SELFTEST
    if (!s_st_done) {
        selftest_step(delta, reason, cause, boot_us);
        s_st_cycle++;
        if (s_st_cycle >= SELFTEST_CYCLES) {
            printf("SELF_TEST_%s (%d cycles)\n", s_st_fail ? "FAIL" : "PASS", SELFTEST_CYCLES);
            fflush(stdout);
            s_st_done = 1;
        }
        sleep_now((uint32_t)WAKE_PERIOD_S * 1000u);
    }
#endif

    apply_delta(delta);

    ESP_LOGI(TAG, "cycle: %s (reason=%d cause=%d) boot=%lu ms mode=%s",
             cause_str(reason, cause, pulse_wake), (int)reason, (int)cause,
             (unsigned long)(boot_us / 1000),
             s_state.mode == WAKE_MODE_UNJOINED ? "unjoined" : "normal");

    /* Unjoined mode, woken by the watchdog with no water flowing: liveness
     * only (the LP was checked above), no steering, no periodic timer. */
    if (s_state.mode == WAKE_MODE_UNJOINED && !pulse_wake && reason == ESP_RST_DEEPSLEEP) {
        sleep_now(0);
    }

    /* Step 3: the stack starts in its own task; the sensors are read while it
     * initialises and rejoins. */
    app_zigbee_start_deep();
    s_stack_started = true;
    if (!net_mgr_wait_started(WAKE_NET_WAIT_MS)) {
        ESP_LOGW(TAG, "the Zigbee stack did not start within %d ms", WAKE_NET_WAIT_MS);
    }
    pressure_collect_now();
    battery_measure_now();

    /* Step 4: network outcome. */
    net_state_t net = net_mgr_wait(WAKE_NET_WAIT_MS);
    bool       fresh_join = false;
    if (net == NET_STATE_FACTORY_NEW || net == NET_STATE_REJECTED) {
        if (net == NET_STATE_REJECTED) {
            net_mgr_reset_network();
        }
        status_led_set_mode(LED_MODE_STEERING);
        net = net_mgr_join_window((uint32_t)WAKE_JOIN_WINDOW_S * 1000u, join_window_tick);
        status_led_set_mode(LED_MODE_OFF);
        if (net == NET_STATE_JOINED) {
            /* New network membership: the coordinator has no values for this
             * device - forget the shadow so this cycle reports everything. */
            wake_core_invalidate(&s_state);
            fresh_join = true;
        }
    } else {
        status_led_set_mode(LED_MODE_OFF);
    }
    ESP_LOGI(TAG, "network: %s%s", net_mgr_state_str(net), fresh_join ? " (fresh)" : "");

    if (net == NET_STATE_JOINED) {
        /* Let the stack exchange the key and poll the parent; after a fresh
         * join stay awake long enough for z2m's interview and configure. */
        settle_with_polls(fresh_join ? WAKE_COMMISSION_SETTLE_MS : WAKE_NET_SETTLE_MS);
    }

    if (net == NET_STATE_JOINED) {
        bool     full = false;
        uint32_t sent = report_mgr_flush(&s_state, now_rtc(), &full);
        ESP_LOGI(TAG, "report: mask=0x%02lx%s", (unsigned long)sent, full ? " (full)" : "");

        /* Step 5: water kept flowing while the device was awake. */
        for (uint32_t iter = 0; iter < WAKE_CYCLE_MAX_LOOP; iter++) {
            uint32_t again[2];
            drain_lp(again);
            const uint32_t fresh = again[0] + again[1];
            if (fresh) {
                apply_delta(again);
            }
            if (!wake_core_loop_again(iter, fresh, true)) {
                break;
            }
            pressure_collect_now();
            battery_measure_now();
            full = false;
            sent = report_mgr_flush(&s_state, now_rtc(), &full);
            ESP_LOGI(TAG, "report(loop %lu): mask=0x%02lx", (unsigned long)iter,
                     (unsigned long)sent);
        }
    }

    /* Step 6: plan the sleep and go. */
    wake_net_t wnet = WAKE_NET_UNREACHABLE;
    if (net == NET_STATE_JOINED) {
        wnet = WAKE_NET_JOINED;
    } else if (net != NET_STATE_UNREACHABLE && net != NET_STATE_STARTING) {
        wnet = WAKE_NET_JOIN_FAILED;
    }

    uint32_t sleep_ms = 0;
    wake_core_plan_sleep(&s_state, wnet, &sleep_ms);

    stay_awake_if_needed();
    sleep_now(sleep_ms);
}
