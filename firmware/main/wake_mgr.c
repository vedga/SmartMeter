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
#include "ota.h"
#include "status_led.h"
#include "time_sync.h"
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

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#endif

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

/** Service-window request: set by a user-initiated boot (power-on / RESET) or
 *  a fresh join. A plain volatile flag: the wake cycle consumes the request at
 *  its own safe points (a 64-bit RTC write is not atomic on RV32, so the flag
 *  is not written directly into s_state). */
static volatile bool s_svc_requested;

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

/** Drain the LP deltas; refresh DeviceStatus on a watchdog restart (bit0 is
 *  reported by the BOARD group on the next flush). */
static void drain_lp(uint32_t delta[2])
{
    if (lpc_link_poll(delta) & LPC_LINK_EV_RESTARTED) {
        if (s_stack_started) {
            report_mgr_device_status_now();
        }
        ESP_LOGW(TAG, "LP core was restarted by the safety net");
    }
}

/** Apply drained deltas: counters and NVS. */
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
}

/** Stay awake while BOOT is held (gestures), an OTA download is running, or
 *  a network/factory reset is in flight (the restart must win the race). */
static void stay_awake_if_needed(void)
{
    const bool held = button_is_down();
    if (!held && !ota_is_holding_awake() && !net_mgr_reset_pending() &&
        !app_factory_reset_in_flight()) {
        return;
    }

    ESP_LOGI(TAG, "staying awake: %s%s%s%s", ota_is_holding_awake() ? "OTA download " : "",
             held ? "BOOT held " : "", net_mgr_reset_pending() ? "network reset " : "",
             app_factory_reset_in_flight() ? "factory reset " : "");
    while (button_is_down() || ota_is_holding_awake() || net_mgr_reset_pending() ||
           app_factory_reset_in_flight()) {
        uint32_t delta[2];
        drain_lp(delta);
        apply_delta(delta);
        vTaskDelay(pdMS_TO_TICKS(WAKE_HOLD_TICK_MS));
    }
    ESP_LOGI(TAG, "stay-awake done");
}

#if CONFIG_VEDGA_DEEP_SELFTEST
/* Integration self-test (bench builds), no network part:
 *  A. mechanics: N sleep/wake cycles verifying the RTC time continuity, the
 *     LP liveness, the wakeup causes and the boot time;
 *  B. pulse -> NVS -> reload: an injected pulse must be counted, persisted,
 *     and the counter must survive the next boot (loaded from NVS);
 *  C. unjoined classification: in the unjoined mode a timer wake is a
 *     liveness-only cycle, a pulse wake is a full cycle - verified on the
 *     decision the orchestrator takes (the branch itself needs the stack). */
#define SELFTEST_CYCLES 10
#define SELFTEST_PERIOD_MS 2000

enum {
    ST_PH_MECH = 0,
    ST_PH_PULSE_INJECT,
    ST_PH_PULSE_VERIFY,
    ST_PH_UNJOINED_LIVENESS,
    ST_PH_UNJOINED_PULSE,
    ST_PH_DONE,
};

RTC_DATA_ATTR static uint32_t s_st_phase;
RTC_DATA_ATTR static uint32_t s_st_cycle;
RTC_DATA_ATTR static uint32_t s_st_fail;
RTC_DATA_ATTR static int64_t  s_st_last_rtc;
RTC_DATA_ATTR static uint32_t s_st_last_wakes;
RTC_DATA_ATTR static uint32_t s_st_base;

static void st_fail(const char *what)
{
    ESP_LOGE(TAG, "selftest: %s", what);
    s_st_fail++;
}

#if CONFIG_LPC_TEST_HOOKS
/** One injected litre on channel 0: close, hold past the window, open. */
static void selftest_inject_pulse(void)
{
    lpc_link_test_inject(0, 0); /* reed closed */
    vTaskDelay(pdMS_TO_TICKS(80));
    lpc_link_test_inject(0, 1); /* reed open */
    vTaskDelay(pdMS_TO_TICKS(80));
    lpc_link_test_clear(0);
}
#endif

/** @return true when the caller must sleep without the final drain (the
 *          injected pulse has to stay pending for the next wake). */
static bool selftest_step(const uint32_t delta[2], bool pulse_wake, esp_reset_reason_t reason,
                          esp_sleep_wakeup_cause_t cause, int64_t boot_us)
{
    bool raw_sleep = false;
    switch (s_st_phase) {
    case ST_PH_MECH:
        if (s_st_cycle == 0) {
            s_st_fail = 0;
            printf("SELFTEST: start, %d cycles at %d ms\n", SELFTEST_CYCLES, SELFTEST_PERIOD_MS);
        } else {
            if (pulse_wake) {
                st_fail("phantom pulses");
            }
            if (reason != ESP_RST_DEEPSLEEP) {
                st_fail("reset reason");
            }
            if (cause != ESP_SLEEP_WAKEUP_ULP) {
                st_fail("wake cause (expected the LP timer)");
            }
            if (now_rtc() <= s_st_last_rtc) {
                st_fail("RTC time did not advance");
            }
            if (lpc_link_wake_count() <= s_st_last_wakes) {
                st_fail("the LP core did not run during the sleep");
            }
            if (boot_us > 1000000) {
                st_fail("boot time");
            }
        }
        s_st_last_rtc   = now_rtc();
        s_st_last_wakes = lpc_link_wake_count();
        ESP_LOGI(TAG, "selftest: cycle %lu/%d ok=%s", (unsigned long)s_st_cycle + 1, SELFTEST_CYCLES,
                 s_st_fail ? "no" : "yes");
        if (++s_st_cycle >= SELFTEST_CYCLES) {
            s_st_phase = ST_PH_PULSE_INJECT;
        }
        break;

    case ST_PH_PULSE_INJECT:
#if CONFIG_LPC_TEST_HOOKS
        s_st_base = meter_pulse_count(0);
        selftest_inject_pulse();
        s_st_phase = ST_PH_PULSE_VERIFY;
        ESP_LOGI(TAG, "selftest: pulse injected at %lu", (unsigned long)s_st_base);
#else
        st_fail("LPC_TEST_HOOKS not compiled in");
        s_st_phase = ST_PH_DONE;
#endif
        break;

    case ST_PH_PULSE_VERIFY:
        /* The counter was persisted at the injection cycle and reloaded from
         * NVS by meter_init() on this boot. */
        if (meter_pulse_count(0) != s_st_base + 1) {
            st_fail("pulse not persisted across the sleep");
        }
        /* Next: the unjoined classification. */
        s_state.mode = WAKE_MODE_UNJOINED;
        s_st_phase   = ST_PH_UNJOINED_LIVENESS;
        break;

    case ST_PH_UNJOINED_LIVENESS:
        /* The orchestrator must classify this wake as a liveness-only cycle:
         * unjoined and no pulses. */
        if (s_state.mode != WAKE_MODE_UNJOINED || pulse_wake) {
            st_fail("unjoined liveness classification");
        }
#if CONFIG_LPC_TEST_HOOKS
        s_st_base = meter_pulse_count(0);
        selftest_inject_pulse();
        s_st_phase = ST_PH_UNJOINED_PULSE;
        /* The pending delta must survive into the next wake: no final drain
         * this time. */
        raw_sleep = true;
#else
        s_st_phase = ST_PH_DONE;
#endif
        break;

    case ST_PH_UNJOINED_PULSE:
        /* A pulse in the unjoined state must be a full cycle (pulse wake),
         * and it must be counted. */
        if (!pulse_wake) {
            st_fail("unjoined pulse did not look like a full cycle");
        }
        if (meter_pulse_count(0) != s_st_base + 1) {
            st_fail("unjoined pulse not counted");
        }
        s_state.mode = WAKE_MODE_NORMAL;
        s_st_phase   = ST_PH_DONE;
        printf("SELF_TEST_%s (%d cycles)\n", s_st_fail ? "FAIL" : "PASS", SELFTEST_CYCLES);
        fflush(stdout);
        break;

    default:
        break;
    }
    return raw_sleep;
}

/** Sleep without the final drain (self-test only). */
static void selftest_sleep(uint32_t ms)
{
    (void)lpc_link_timer_set(LPC_HP_TIMER_FIRST, ms);
    vTaskDelay(pdMS_TO_TICKS(WAKE_TX_FLUSH_MS));
    esp_deep_sleep_start();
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

/** Switch the stack poll cadence (the lock is taken by callers' context). */
static void set_poll_fast(bool fast)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_nwk_set_keepalive_interval(fast ? WAKE_SETTLE_POLL_MS : VEDGA_POLL_INTERVAL_MS);
    ezb_nwk_set_fast_poll_interval(fast ? WAKE_SETTLE_POLL_MS : VEDGA_FAST_POLL_INTERVAL_MS);
    esp_zigbee_lock_release();
}

/** Consume a pending BOOT request and tell whether the window is open now. */
static bool service_window_due(void)
{
    if (s_svc_requested) {
        s_svc_requested = false;
        wake_core_service_open(&s_state, now_rtc(), WAKE_SERVICE_WINDOW_S);
        ESP_LOGI(TAG, "service window opened/extended (%d s)", WAKE_SERVICE_WINDOW_S);
    }
    return wake_core_service_active(&s_state, now_rtc());
}

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
/** Debug keep-alive: any byte on the USB console extends the service window,
 *  so the operator can keep it open while analysing logs. Debug builds only —
 *  the release build has no USB console. */
static void service_keepalive_poll(void)
{
    uint8_t b;
    if (usb_serial_jtag_read_bytes(&b, 1, 0) > 0) {
        wake_core_service_open(&s_state, now_rtc(), WAKE_SERVICE_WINDOW_S);
    }
}
#endif

/**
 * Service window (task 20): stay awake with a fast poll while the window is
 * open; re-read the sensors about once a second and report every change, so
 * the operator sees the live pressure while calibrating and the z2m commands
 * (current volume, set points) are guaranteed to arrive.
 */
static void service_window_run(void)
{
    if (!service_window_due()) {
        return;
    }

    ESP_LOGI(TAG, "service window: %lld s left",
             (long long)((s_state.svc_until_us - now_rtc()) / 1000000));
    if (wake_core_window_led(true, false) == WAKE_LED_HEARTBEAT) {
        status_led_set_mode(LED_MODE_SERVICE);
    }
    set_poll_fast(true);
    battery_measure_now();

    while (service_window_due()) {
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
        service_keepalive_poll();
#endif
        /* Drain the counter at the hold cadence so no litre is lost. */
        for (int i = 0; i < 10 && wake_core_service_active(&s_state, now_rtc()); i++) {
            uint32_t delta[2];
            drain_lp(delta);
            apply_delta(delta);
            vTaskDelay(pdMS_TO_TICKS(WAKE_HOLD_TICK_MS));
        }
        if (!wake_core_service_active(&s_state, now_rtc())) {
            break;
        }
        pressure_collect_now();

        bool full = false;
        const uint32_t sent = report_mgr_flush(&s_state, now_rtc(), &full);
        (void)sent;
    }

    ESP_LOGI(TAG, "service window closed");
    /* Guarded: an OTA download opened during the window owns the LED now. */
    if (status_led_mode() == LED_MODE_SERVICE) {
        status_led_set_mode(LED_MODE_OFF);
    }
    set_poll_fast(false);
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

void wake_mgr_run(bool image_first_boot)
{
    const esp_reset_reason_t       reason = esp_reset_reason();
    const esp_sleep_wakeup_cause_t cause  = esp_sleep_get_wakeup_cause();
    const int64_t                  boot_us = esp_timer_get_time();

    /* Step 0: restore the persistent state. Only a deep-sleep wake of the SAME
     * image keeps it: any reset reloaded/cleared the RTC memory, and the first
     * boot of a NEW image may arrive as a deep-sleep wake while inheriting the
     * previous image's RTC layout (0.22.2, AGENTS.md 26). */
    const bool cold = wake_core_boot_is_cold(reason == ESP_RST_DEEPSLEEP, image_first_boot);
    if (cold) {
        wake_core_reset(&s_state);
        /* The wall clock too: after a RESET/power-on the RTC reference is
         * gone, so the clock is invalid until the next sync from the
         * coordinator (a deep-sleep wake keeps it). */
        time_sync_reset(cold);
        /* The same RTC-inheritance class for the parts that cannot self-heal:
         * the PipeEmpty hysteresis and the OTA query throttle (a garbage
         * "last query" timestamp in the future would block OTA queries for
         * months). */
        meter_reset_pipe_empty();
        ota_reset();
    }

    /* Self-heal the image confirmation every cycle: the bootloader aborts an
     * unconfirmed image at ANY reset (including every deep-sleep wake, which
     * runs the full bootloader on this platform), so a lost otadata write
     * must be repaired, not just detected (0.22.2). No-op once confirmed. */
    ota_confirm_image();

    /* A user-initiated boot — power-on or the EN/RESET button (both report
     * ESP_RST_POWERON on the ESP32-C6) — opens the service window once the
     * device is (re)joined, so the operator can configure it right away.
     * Deep-sleep wakes (LPC pulse/timer/watchdog) and software resets (OTA)
     * do not. */
    const bool user_boot = (reason == ESP_RST_POWERON);
    net_mgr_init();

    /* Step 2: counters. */
    uint32_t delta[2];
    drain_lp(delta);
    const bool pulse_wake = (delta[0] || delta[1]) != 0;

#if CONFIG_VEDGA_DEEP_SELFTEST
    if (s_st_phase != ST_PH_DONE) {
        apply_delta(delta); /* quiet until the stack exists */
        const bool raw = selftest_step(delta, pulse_wake, reason, cause, boot_us);
        if (raw) {
            selftest_sleep(SELFTEST_PERIOD_MS);
        } else {
            sleep_now(SELFTEST_PERIOD_MS);
        }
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
    if (net == WAKE_NET_FACTORY_NEW || net == WAKE_NET_REJECTED) {
        if (net == WAKE_NET_REJECTED) {
            net_mgr_reset_network();
        }
        status_led_set_mode(LED_MODE_STEERING);
        net = net_mgr_join_window((uint32_t)WAKE_JOIN_WINDOW_S * 1000u, join_window_tick);
        status_led_set_mode(LED_MODE_OFF);
        if (net == WAKE_NET_JOINED) {
            /* New network membership: the coordinator has no values for this
             * device - forget the shadow so this cycle reports everything. */
            wake_core_invalidate(&s_state);
            fresh_join = true;
            /* First join (factory-new or rejected->rejoin) opens the service
             * window so the operator can configure/calibrate right away. */
            s_svc_requested = true;
        }
    } else {
        status_led_set_mode(LED_MODE_OFF);
    }

    /* A rejoin after a user-initiated boot (power-on / RESET button) opens the
     * service window too. Deep-sleep wakes (LPC pulse/timer/watchdog) and
     * software resets (OTA) do not. */
    if (net == WAKE_NET_JOINED && user_boot) {
        s_svc_requested = true;
    }
    ESP_LOGI(TAG, "network: %s%s", net_mgr_state_str(net), fresh_join ? " (fresh)" : "");

    if (net == WAKE_NET_JOINED) {
        /* Let the stack exchange the key and poll the parent; after a fresh
         * join stay awake long enough for z2m's interview and configure. The
         * green heartbeat marks the windows in which commands are received. */
        if (fresh_join) {
            status_led_set_mode(LED_MODE_SERVICE);
        }
        settle_with_polls(fresh_join ? WAKE_COMMISSION_SETTLE_MS : WAKE_NET_SETTLE_MS);
        if (fresh_join && status_led_mode() == LED_MODE_SERVICE) {
            status_led_set_mode(LED_MODE_OFF);
        }

        /* Pull the coordinator's clock (task 25): the first networked cycle
         * after a boot, then hourly. Both the request and the answer live in
         * this awake window. The sync needs a fast poll: after the settle the
         * cadence is the 3-s keepalive and the answer would miss the window
         * (measured 12.12: the match desc response took ~1.6 s). Runs before
         * the OTA query so the extra awake time is shared with it. */
        set_poll_fast(true);
        time_sync_poll(now_rtc());
        set_poll_fast(false);

        /* Ask the coordinator for a newer image (throttled inside ota.c): the
         * server cannot push an Image Notify to a sleeping device, so the
         * client polls. A brief wait lets the response arrive; if an upgrade
         * is offered the OTA lock engages and the cycle then stays awake
         * until the download finishes. */
        if (ota_poll_upgrade()) {
            for (int i = 0; i < 20 && !ota_is_holding_awake(); i++) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        }
    }

    if (net == WAKE_NET_JOINED) {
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

    /* Service window (task 20): a short BOOT press opened a 5-minute awake
     * period for calibration/configuration; commands only arrive while the
     * device polls fast, so the window runs its own loop here. */
    if (net == WAKE_NET_JOINED) {
        service_window_run();
    }

    /* Step 6: plan the sleep and go. A wait that timed out is "unreachable". */
    const wake_net_state_t net_state = wake_core_net_on_timeout(net);

    uint32_t sleep_ms = 0;
    wake_core_plan_sleep(&s_state, net_state, &sleep_ms);

    stay_awake_if_needed();
    sleep_now(sleep_ms);
}
