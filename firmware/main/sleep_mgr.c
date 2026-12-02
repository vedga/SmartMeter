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

#if VEDGA_SLEEPY

#include "driver/gpio.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "ezbee/nwk.h"

static const char *TAG = "sleep_mgr";

static esp_pm_lock_handle_t s_ota_lock;
static bool                 s_ota_locked;

void sleep_mgr_init(void)
{
    const gpio_num_t wake_pins[] = {
        (gpio_num_t)VEDGA_GPIO_METER1,
        (gpio_num_t)VEDGA_GPIO_METER2,
    };

    /* Reed inputs must keep their pull-up and stay inputs while the
     * peripherals are powered down in light sleep. */
    for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); i++) {
        ESP_ERROR_CHECK(gpio_sleep_set_direction(wake_pins[i], GPIO_MODE_INPUT));
        ESP_ERROR_CHECK(gpio_sleep_set_pull_mode(wake_pins[i], GPIO_PULLUP_ONLY));
        ESP_ERROR_CHECK(gpio_wakeup_enable(wake_pins[i], GPIO_INTR_LOW_LEVEL));
    }
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());

    esp_pm_config_t pm_cfg = {
        .max_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz       = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_cfg));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "ota_dl", &s_ota_lock));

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

#endif /* VEDGA_SLEEPY */
