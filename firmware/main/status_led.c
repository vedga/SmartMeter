#include "status_led.h"

#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "led_strip.h"

#include "app_config.h"

static const char *TAG = "led";

#define LED_GPIO        VEDGA_LED_RGB_GPIO /* from the board header */
#define LED_COUNT       1
#define LED_TICK_MS     50
#define LED_QUEUE_LEN   16

/* OTA receiving: no blocks for this long -> "stalled"; yellow flash on each
 * ~2.5 s worth of data received. */
#define LED_OTA_STALL_MS        10000
#define LED_OTA_BYTES_PER_BLINK 2500
#define LED_OTA_FLASH_MS        150

/* A frame should take well under 1 ms; warn above this. */
#define LED_REFRESH_WARN_MS     20

/* Watchdog: the LED task bumps a counter every tick; if it stops advancing,
 * the strip keeps its last color forever (seen 2026-12-01: refresh wedged on
 * the RMT done wait and the task never ran again). Log, then reboot. */
#define LED_WD_PERIOD_S         10
#define LED_WD_RESTART_PERIODS  6

/* Low-brightness colors (8-bit per channel, ~20/255). */
typedef struct {
    uint8_t r, g, b;
} led_color_t;

#define C_BLACK  (led_color_t){0, 0, 0}
#define C_WHITE  (led_color_t){32, 32, 32}
#define C_BLUE   (led_color_t){0, 0, 48}
#define C_GREEN  (led_color_t){0, 48, 0}
#define C_YELLOW (led_color_t){48, 48, 0}
#define C_ORANGE (led_color_t){64, 24, 0}
#define C_CYAN   (led_color_t){0, 48, 48}
#define C_RED    (led_color_t){64, 0, 0}

typedef enum {
    LED_EVT_MODE,
    LED_EVT_PULSE,
} led_evt_type_t;

typedef struct {
    led_evt_type_t type;
    led_mode_t     mode;
    led_color_t    color;
    uint32_t       ms;
} led_evt_t;

static led_strip_handle_t s_strip;
static QueueHandle_t      s_queue;

static led_mode_t s_mode               = LED_MODE_OFF;
static led_mode_t s_prev_network_mode  = LED_MODE_STEERING;

static led_color_t s_pulse_color;
static uint32_t    s_pulse_until_ms;

#if CONFIG_PM_ENABLE
/* Blocks light sleep while an RMT frame is on the wire: entering light sleep
 * mid-frame loses the "transmit done" event and wedges led_strip_refresh(). */
static esp_pm_lock_handle_t s_refresh_lock;
static volatile bool s_refresh_in_progress; /* LED task between acquire/release */
static volatile bool s_lock_orphaned;       /* watchdog force-released it */
#endif

/* Watchdog state; s_wd_last_sentinel never matches a real tick value. */
static volatile uint32_t s_render_ticks;
static esp_timer_handle_t s_watchdog;
static uint32_t s_wd_last_seen    = UINT32_MAX;
static uint32_t s_wd_stuck_periods;

/* Volatile: written by the OTA client task, read by the LED task. */
static volatile uint32_t s_ota_last_activity_ms; /* wall-clock of last block */
static volatile uint32_t s_ota_last_offset;       /* file offset of last block */

/* LED-task only. */
static uint32_t s_ota_last_blink_offset; /* offset at the last yellow flash */
static uint32_t s_ota_flash_until_ms;

static uint32_t s_error_start_ms;
static bool     s_error_active;

/* Last rendered color; a "never" sentinel avoids a redundant first refresh. */
static led_color_t s_last_color = {255, 255, 255};

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void set_color(led_color_t c)
{
    if (c.r == s_last_color.r && c.g == s_last_color.g && c.b == s_last_color.b) {
        return;
    }
    s_last_color = c;
    led_strip_set_pixel(s_strip, 0, c.r, c.g, c.b);

#if CONFIG_PM_ENABLE
    if (s_refresh_lock && !s_lock_orphaned) {
        esp_pm_lock_acquire(s_refresh_lock);
        s_refresh_in_progress = true;
    }
#endif
    uint32_t t0  = now_ms();
    esp_err_t err = led_strip_refresh(s_strip);
    uint32_t dt   = now_ms() - t0;
#if CONFIG_PM_ENABLE
    if (s_refresh_in_progress) {
        s_refresh_in_progress = false;
        if (!s_lock_orphaned) {
            esp_pm_lock_release(s_refresh_lock);
        }
    }
#endif

    /* Rate-limited so a persistent failure does not flood the log. */
    if (err != ESP_OK || dt > LED_REFRESH_WARN_MS) {
        static uint32_t s_last_warn_ms;
        uint32_t now = now_ms();
        if (now - s_last_warn_ms >= 10000) {
            s_last_warn_ms = now;
            ESP_LOGW(TAG, "refresh: err=%s, %lums", esp_err_to_name(err), (unsigned long)dt);
        }
    }
}

static void handle_mode(led_mode_t mode)
{
    if (mode == LED_MODE_STEERING || mode == LED_MODE_JOINED) {
        s_prev_network_mode = mode;
    }
    if (mode == LED_MODE_OTA_RECEIVING) {
        s_ota_last_activity_ms  = now_ms();
        s_ota_last_offset       = 0;
        s_ota_last_blink_offset = 0;
        s_ota_flash_until_ms    = 0;
    }
    if (mode == LED_MODE_OTA_ERROR) {
        s_error_start_ms = now_ms();
        s_error_active   = true;
    } else {
        s_error_active = false;
    }
    s_mode = mode;
    ESP_LOGI(TAG, "mode=%d", (int)mode);
}

static led_color_t render_pattern(uint32_t now)
{
    switch (s_mode) {
    case LED_MODE_BOOT:
        return C_WHITE;

    case LED_MODE_STEERING:
        return (now % 1000) < 500 ? C_BLUE : C_BLACK;

    case LED_MODE_JOINED:
        return (now % 5000) < 50 ? C_GREEN : C_BLACK;

    case LED_MODE_SERVICE:
        /* The service/commissioning window: green heartbeat once a second —
         * frequent enough to be caught by a glance, cheap enough for a
         * 5-minute window (~0.5 mA average only while the window is open). */
        return (now % 1000) < 50 ? C_GREEN : C_BLACK;

    case LED_MODE_OTA_RECEIVING: {
        bool stalled = (now - s_ota_last_activity_ms) > LED_OTA_STALL_MS;
        if (stalled) {
            /* alternating red/orange flashes (300 ms each) — no blocks coming,
             * impossible to confuse with the yellow data-arrival flash */
            uint32_t p = now % 600;
            return (p < 300) ? C_RED : C_ORANGE;
        }
        /* Blink 150 ms after every ~2.5 s worth of data actually received;
         * the blink stops on its own as soon as the data flow stops. */
        if (s_ota_last_offset - s_ota_last_blink_offset >= LED_OTA_BYTES_PER_BLINK) {
            s_ota_last_blink_offset = s_ota_last_offset;
            s_ota_flash_until_ms    = now + LED_OTA_FLASH_MS;
        }
        return (now < s_ota_flash_until_ms) ? C_YELLOW : C_BLACK;
    }

    case LED_MODE_OTA_VERIFY:
        return (now % 300) < 150 ? C_CYAN : C_BLACK;

    case LED_MODE_OTA_SUCCESS:
        return C_GREEN;

    case LED_MODE_OTA_ERROR:
        return (now % 400) < 200 ? C_RED : C_BLACK;

    case LED_MODE_NET_RESET_ARMED:
        return (now % 200) < 100 ? C_BLUE : C_BLACK;

    case LED_MODE_FACTORY_RESET_ARMED:
        return (now % 200) < 100 ? C_RED : C_BLACK;

    case LED_MODE_OFF:
    default:
        return C_BLACK;
    }
}

static void led_watchdog_cb(void *arg)
{
    (void)arg;
    uint32_t ticks = s_render_ticks;
    if (ticks != s_wd_last_seen) {
        if (s_wd_stuck_periods) {
            ESP_LOGI(TAG, "watchdog: rendering resumed");
        }
        s_wd_last_seen     = ticks;
        s_wd_stuck_periods = 0;
        return;
    }

    s_wd_stuck_periods++;
    ESP_LOGE(TAG, "led task stuck for ~%lus, no frame rendered",
             (unsigned long)(s_wd_stuck_periods * LED_WD_PERIOD_S));
    if (s_wd_stuck_periods == 1) {
#if CONFIG_PM_ENABLE
        /* The wedged task may be parked inside refresh() holding the light
         * sleep lock; release it or the chip never sleeps again. */
        if (s_refresh_in_progress && !s_lock_orphaned) {
            s_lock_orphaned = true;
            esp_pm_lock_release(s_refresh_lock);
            ESP_LOGE(TAG, "released orphaned refresh lock");
        }
#endif
    }
    if (s_wd_stuck_periods >= LED_WD_RESTART_PERIODS) {
        ESP_LOGE(TAG, "rebooting to recover the LED subsystem");
        esp_restart();
    }
}

static void led_task(void *arg)
{
    (void)arg;

    led_evt_t evt;
    for (;;) {
        while (xQueueReceive(s_queue, &evt, 0) == pdTRUE) {
            if (evt.type == LED_EVT_MODE) {
                handle_mode(evt.mode);
            } else {
                s_pulse_color    = evt.color;
                s_pulse_until_ms = now_ms() + evt.ms;
            }
        }

        uint32_t now = now_ms();

        /* OTA error: revert to the previous network mode after ~10 s. */
        if (s_error_active && (now - s_error_start_ms) > 10000) {
            s_error_active = false;
            s_mode         = s_prev_network_mode;
            ESP_LOGI(TAG, "error revert -> mode=%d", (int)s_mode);
        }

        led_color_t color = render_pattern(now);

        /* A data pulse overrides the base pattern, but never during OTA. */
        if (now < s_pulse_until_ms &&
            s_mode != LED_MODE_OTA_RECEIVING && s_mode != LED_MODE_OTA_VERIFY &&
            s_mode != LED_MODE_OTA_SUCCESS && s_mode != LED_MODE_OTA_ERROR) {
            color = s_pulse_color;
        }

        set_color(color);
        s_render_ticks++;
        vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
    }
}

esp_err_t status_led_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num           = LED_GPIO,
        .max_leds                 = LED_COUNT,
        .led_model                = LED_MODEL_WS2812,
#if VEDGA_LED_FMT_RGB
        .color_component_format   = LED_STRIP_COLOR_COMPONENT_FMT_RGB,
#else
        .color_component_format   = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
#endif
        .flags.invert_out         = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .resolution_hz     = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags.with_dma    = false,
    };

    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        return err;
    }
    led_strip_clear(s_strip);

#if VEDGA_HAS_AUX_LED
    /* Secondary plain LED (board-dependent): configured, stays off. */
    gpio_config_t aux_cfg = {
        .pin_bit_mask = 1ULL << VEDGA_AUX_LED_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&aux_cfg);
    gpio_set_level(VEDGA_AUX_LED_GPIO, 0);
#endif

    s_queue = xQueueCreate(LED_QUEUE_LEN, sizeof(led_evt_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }

    /* Priority above the zigbee task (5) so patterns keep rendering even if
     * the Zigbee task gets stuck. */
    if (xTaskCreate(led_task, "status_led", 3072, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_PM_ENABLE
    /* Soft failure is fine: without the lock the old (racy) behaviour returns. */
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "led_tx", &s_refresh_lock) != ESP_OK) {
        s_refresh_lock = NULL;
        ESP_LOGW(TAG, "no PM lock, refresh runs unlocked");
    }
#endif

    const esp_timer_create_args_t wd_args = {
        .callback = led_watchdog_cb,
        .arg      = NULL,
        .name     = "led_wd",
    };
    esp_err_t wd_err = esp_timer_create(&wd_args, &s_watchdog);
    if (wd_err != ESP_OK) {
        return wd_err;
    }
    esp_timer_start_periodic(s_watchdog, (uint64_t)LED_WD_PERIOD_S * 1000000ULL);

    return ESP_OK;
}

void status_led_set_mode(led_mode_t mode)
{
    if (!s_queue) {
        return;
    }
    led_evt_t evt = {.type = LED_EVT_MODE, .mode = mode};
    xQueueSend(s_queue, &evt, 0);
}

led_mode_t status_led_mode(void)
{
    return s_mode;
}

void status_led_pulse(uint8_t r, uint8_t g, uint8_t b, uint32_t ms)
{
    if (!s_queue) {
        return;
    }
    led_evt_t evt = {.type = LED_EVT_PULSE, .color = {r, g, b}, .ms = ms};
    xQueueSend(s_queue, &evt, 0);
}

void status_led_ota_activity(uint32_t file_offset)
{
    s_ota_last_activity_ms = now_ms();
    s_ota_last_offset      = file_offset;
}

void status_led_aux_set(bool on)
{
#if VEDGA_HAS_AUX_LED
    gpio_set_level(VEDGA_AUX_LED_GPIO, on ? 1 : 0);
#else
    (void)on;
#endif
}
