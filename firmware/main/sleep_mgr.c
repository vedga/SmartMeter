/*
 * Sleepy end device power manager (stage 2).
 *
 * With VEDGA_SLEEPY the device polls its parent every VEDGA_POLL_INTERVAL_MS
 * and the system enters light sleep whenever idle (PM + tickless idle). A
 * pulse on either reed input wakes the chip through the GPIO wakeup source.
 *
 * While an OTA session is active, sleep is suppressed (esp_pm_lock) so the
 * image download is not interrupted; see sleep_mgr_ota_lock().
 */
#include "sleep_mgr.h"

#include "app_config.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"

#if VEDGA_SLEEPY

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_ieee802154.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "ezbee/nwk.h"

static const char *TAG = "sleep_mgr";

static esp_pm_lock_handle_t s_ota_lock;
static bool                 s_ota_locked;

/* While a USB host is attached we must NOT light-sleep: the USB-Serial/JTAG
 * peripheral loses its clock in light sleep, the host sees a disconnect and
 * ttyACM/openocd/esptool flap. Battery operation (no USB) is unaffected. */
static esp_pm_lock_handle_t s_usb_lock;
static bool                 s_usb_locked;
static esp_timer_handle_t   s_usb_settle_timer;

static void usb_host_awake_update(void)
{
#if VEDGA_CONSOLE_USB
    if (!s_usb_lock) {
        return;
    }
    bool connected = usb_serial_jtag_is_connected();
    if (connected && !s_usb_locked) {
        esp_pm_lock_acquire(s_usb_lock);
        s_usb_locked = true;
        ESP_LOGI(TAG, "USB host attached: staying awake (no light sleep)");
    } else if (!connected && s_usb_locked) {
        esp_pm_lock_release(s_usb_lock);
        s_usb_locked = false;
        ESP_LOGI(TAG, "USB host detached: light sleep resumed");
    }
#endif
}

/* The host needs a moment to enumerate us: hold the lock unconditionally for
 * a few seconds after boot, then decide by the real connection state. */
#define USB_SETTLE_MS 10000

static void usb_settle_cb(void *arg)
{
    (void)arg;
    usb_host_awake_update();
}

/* Sleep-quality probe: once a minute check whether the radio is actually
 * sleeping between polls. See sleep_mgr_radio_active_permille(). */
static esp_timer_handle_t s_probe_timer;
static volatile uint32_t  s_probe_samples;
static volatile uint32_t  s_probe_active;

static void sleep_probe_cb(void *arg)
{
    (void)arg;
    usb_host_awake_update();
    esp_ieee802154_state_t st = esp_ieee802154_get_state();
    s_probe_samples++;
    if (st == ESP_IEEE802154_RADIO_RECEIVE || st == ESP_IEEE802154_RADIO_TRANSMIT) {
        s_probe_active++;
    }
}

uint16_t sleep_mgr_radio_active_permille(void)
{
    uint32_t samples = s_probe_samples;
    if (samples == 0) {
        return 0;
    }
    uint32_t active = s_probe_active;
    uint32_t permille = active * 1000u / samples;
    return (uint16_t)(permille > 1000u ? 1000u : permille);
}

void sleep_mgr_init(void)
{
    const gpio_num_t wake_pins[] = {
        (gpio_num_t)VEDGA_GPIO_METER1,
        (gpio_num_t)VEDGA_GPIO_METER2,
    };

#if CONFIG_VEDGA_METER_SOURCE_HP_FSM
    /* Reed inputs must keep their pull-up and stay inputs while the
     * peripherals are powered down in light sleep. The per-pin wakeup LEVEL is
     * owned by the meter pulse state machine (it flips to the next transition),
     * so only the sleep pin configuration is done here. */
    for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); i++) {
        ESP_ERROR_CHECK(gpio_sleep_set_direction(wake_pins[i], GPIO_MODE_INPUT));
        ESP_ERROR_CHECK(gpio_sleep_set_pull_mode(wake_pins[i], GPIO_PULLUP_ONLY));
    }
#endif

    esp_pm_config_t pm_cfg = {
        .max_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz       = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_cfg));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "ota_dl", &s_ota_lock));
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_host", &s_usb_lock) != ESP_OK) {
        s_usb_lock = NULL;
    }

    /* Sleep-quality probe (diagnostic, 1 sample/min: ~0 µA). */
    const esp_timer_create_args_t probe_args = {
        .callback = sleep_probe_cb,
        .arg      = NULL,
        .name     = "sleep_probe",
    };
    if (esp_timer_create(&probe_args, &s_probe_timer) == ESP_OK) {
        esp_timer_start_periodic(s_probe_timer, 60ULL * 1000 * 1000);
    }

#if VEDGA_CONSOLE_USB
    if (s_usb_lock) {
        esp_pm_lock_acquire(s_usb_lock);
        s_usb_locked = true;
        const esp_timer_create_args_t settle_args = {
            .callback = usb_settle_cb,
            .arg      = NULL,
            .name     = "usb_settle",
        };
        if (esp_timer_create(&settle_args, &s_usb_settle_timer) == ESP_OK) {
            esp_timer_start_once(s_usb_settle_timer, USB_SETTLE_MS * 1000ULL);
        }
    }
#endif

    ESP_LOGI(TAG, "sleepy mode: poll %u ms, fast poll %u ms, wake on GPIO%d/GPIO%d",
             VEDGA_POLL_INTERVAL_MS, VEDGA_FAST_POLL_INTERVAL_MS, VEDGA_GPIO_METER1, VEDGA_GPIO_METER2);
}

void sleep_mgr_on_joined(void)
{
    /* Keep-alive doubles as the poll cadence for a sleepy ZED: each keep-alive
     * is a data request to the parent that also fetches buffered messages. */
    ezb_nwk_set_keepalive_interval(VEDGA_POLL_INTERVAL_MS);
    ezb_nwk_set_fast_poll_interval(VEDGA_FAST_POLL_INTERVAL_MS);

    /* Re-apply the sleepy flag AFTER the join: the NIB restored from NVS on
     * start can still carry macRxOnWhenIdle=1 (saved by an earlier always-on
     * build), which overrides the call made before esp_zigbee_start(). While
     * it is 1 the IEEE 802.15.4 radio stays in RECEIVE, the stack keeps its
     * ESP_PM_NO_LIGHT_SLEEP lock and the chip draws ~76 mA instead of ~1 mA
     * (found 2026-12-02; see AGENTS.md "Энергопотребление"). */
    ezb_nwk_set_rx_on_when_idle(!VEDGA_SLEEPY);

    ESP_LOGI(TAG, "joined: poll %u ms, fast poll %u ms, rx_on_when_idle=%d",
             VEDGA_POLL_INTERVAL_MS, VEDGA_FAST_POLL_INTERVAL_MS, VEDGA_SLEEPY ? 0 : 1);
}

void sleep_mgr_ota_lock(bool hold)
{
    if (!s_ota_lock) {
        return;
    }
    if (hold && !s_ota_locked) {
        ESP_ERROR_CHECK(esp_pm_lock_acquire(s_ota_lock));
        s_ota_locked = true;
        ESP_LOGI(TAG, "OTA session: staying awake");
    } else if (!hold && s_ota_locked) {
        esp_pm_lock_release(s_ota_lock);
        s_ota_locked = false;
        ESP_LOGI(TAG, "OTA session ended: light sleep resumed");
    }
}

#else /* !VEDGA_SLEEPY */

void sleep_mgr_init(void)
{
    ESP_LOGI(TAG, "sleepy mode disabled (always-on receiver)");
}

void sleep_mgr_on_joined(void)
{
}

void sleep_mgr_ota_lock(bool hold)
{
    (void)hold;
}

uint16_t sleep_mgr_radio_active_permille(void)
{
    /* Always-on build: the radio really is on all the time. */
    return 1000;
}

#endif /* VEDGA_SLEEPY */
