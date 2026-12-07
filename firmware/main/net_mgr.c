/*
 * Network outcome of the deep-sleep wake cycle. See net_mgr.h.
 */
#include "net_mgr.h"

#include "app_config.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_zigbee.h"
#include "ezbee/bdb.h"
#include "ezbee/nwk.h"

static const char *TAG = "net_mgr";

#define NET_BIT_RESOLVED (1u << 0)

/** How long the cycle keeps the device awake for a leave to complete
 *  (the value and its rationale live in wake_config.h, shared with the
 *  factory-reset policy). */
#define NET_RESET_GRACE_MS WAKE_RESET_GRACE_MS
#define NET_BIT_STARTED  (1u << 1)

static EventGroupHandle_t  s_events;
static volatile net_state_t s_state;

/* A reset gesture must be followed by the asynchronous leave; the cycle keeps
 * the device awake until it completes (or the deadline expires). */
static volatile bool   s_reset_pending;
static volatile int64_t s_reset_deadline_us;

void net_mgr_init(void)
{
    if (!s_events) {
        s_events = xEventGroupCreate();
    }
    s_state = WAKE_NET_IDLE;
}

void net_mgr_stack_started(void)
{
    if (s_state == WAKE_NET_IDLE) {
        s_state = WAKE_NET_STARTING;
    }
    if (s_events) {
        xEventGroupSetBits(s_events, NET_BIT_STARTED);
    }
}

bool net_mgr_wait_started(uint32_t timeout_ms)
{
    if (!s_events) {
        return false;
    }
    const EventBits_t bits =
        xEventGroupWaitBits(s_events, NET_BIT_STARTED, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms));
    return (bits & NET_BIT_STARTED) != 0;
}

net_state_t net_mgr_state(void)
{
    return s_state;
}

const char *net_mgr_state_str(net_state_t state)
{
    switch (state) {
    case WAKE_NET_IDLE:
        return "idle";
    case WAKE_NET_STARTING:
        return "starting";
    case WAKE_NET_JOINED:
        return "joined";
    case WAKE_NET_UNREACHABLE:
        return "unreachable";
    case WAKE_NET_FACTORY_NEW:
        return "factory-new";
    case WAKE_NET_REJECTED:
        return "rejected";
    case WAKE_NET_JOIN_FAILED:
        return "join-failed";
    default:
        return "?";
    }
}

static void resolve(net_state_t state)
{
    s_state = state;
    if (s_events) {
        xEventGroupSetBits(s_events, NET_BIT_RESOLVED);
    }
    ESP_LOGI(TAG, "network outcome: %s", net_mgr_state_str(state));
}

net_state_t net_mgr_wait(uint32_t timeout_ms)
{
    if (s_events && !wake_core_net_resolved(s_state)) {
        xEventGroupWaitBits(s_events, NET_BIT_RESOLVED, pdFALSE, pdTRUE,
                            pdMS_TO_TICKS(timeout_ms));
    }
    return s_state;
}

net_state_t net_mgr_join_window(uint32_t window_ms, void (*tick)(void))
{
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(window_ms);

    for (;;) {
        if (s_state == WAKE_NET_JOINED) {
            return WAKE_NET_JOINED;
        }
        if (s_state == WAKE_NET_REJECTED) {
            net_mgr_reset_network();
            s_state = WAKE_NET_STARTING;
        }
        if (xTaskGetTickCount() >= deadline) {
            s_state = WAKE_NET_JOIN_FAILED;
            return WAKE_NET_JOIN_FAILED;
        }

        ESP_LOGI(TAG, "steering (%s)", net_mgr_state_str(s_state));
        esp_zigbee_lock_acquire(portMAX_DELAY);
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
        esp_zigbee_lock_release();

        /* Wait for a signal or retry in a second; while waiting, let the
         * caller service the pulse counter (water keeps flowing). */
        if (s_events) {
            xEventGroupClearBits(s_events, NET_BIT_RESOLVED);
            xEventGroupWaitBits(s_events, NET_BIT_RESOLVED, pdFALSE, pdTRUE, pdMS_TO_TICKS(1000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (tick) {
            tick();
        }
    }
}

bool net_mgr_joined(void)
{
    return s_state == WAKE_NET_JOINED;
}

void net_mgr_expect_reset(void)
{
    s_reset_deadline_us = esp_timer_get_time() + (int64_t)NET_RESET_GRACE_MS * 1000;
    s_reset_pending     = true;
    ESP_LOGI(TAG, "network reset requested: waiting for the leave");
}

bool net_mgr_reset_pending(void)
{
    if (s_reset_pending && esp_timer_get_time() > s_reset_deadline_us) {
        ESP_LOGW(TAG, "network reset grace expired without a leave signal");
        s_reset_pending = false;
    }
    return s_reset_pending;
}

void net_mgr_reset_network(void)
{
    ESP_LOGW(TAG, "network reset (removed from the network while asleep)");
    esp_zigbee_lock_acquire(portMAX_DELAY);
    if (ezb_bdb_dev_joined()) {
        ezb_bdb_reset_via_local_action();
    }
    esp_zigbee_lock_release();
}

/** Map the ezbee status onto the pure status. */
static wake_net_status_t map_status(ezb_bdb_comm_status_t status)
{
    switch (status) {
    case EZB_BDB_STATUS_SUCCESS:
        return WAKE_NET_STATUS_SUCCESS;
    case EZB_BDB_STATUS_NO_NETWORK:
        return WAKE_NET_STATUS_NO_NETWORK;
    case EZB_BDB_STATUS_TCLK_EX_FAILURE:
        return WAKE_NET_STATUS_TCLK_FAILURE;
    default:
        return WAKE_NET_STATUS_OTHER;
    }
}

void net_mgr_on_signal(ezb_app_signal_type_t type, ezb_bdb_comm_status_t status, bool factory_new)
{
    wake_net_sig_t sig;

    switch (type) {
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
        sig = WAKE_NET_SIG_FIRST_START;
        break;
    case EZB_BDB_SIGNAL_DEVICE_REBOOT:
        sig = WAKE_NET_SIG_REBOOT;
        break;
    case EZB_BDB_SIGNAL_STEERING:
        sig = WAKE_NET_SIG_STEERING;
        break;
    case EZB_ZDO_SIGNAL_LEAVE:
        net_mgr_on_leave();
        return;
    default:
        return;
    }

    const wake_net_state_t next = wake_core_net_on_signal(s_state, sig, map_status(status), factory_new);
    if (next != s_state) {
        resolve(next);
    }
}

void net_mgr_on_joined(void)
{
    /* Keep-alive doubles as the poll cadence for a sleepy ZED: each one is a
     * data request to the parent that also fetches buffered messages. */
    ezb_nwk_set_keepalive_interval(VEDGA_POLL_INTERVAL_MS);
    ezb_nwk_set_fast_poll_interval(VEDGA_FAST_POLL_INTERVAL_MS);

    /* Re-apply the sleepy flag AFTER the join: the NIB restored from NVS can
     * still carry macRxOnWhenIdle=1 (saved by an always-on build), which makes
     * the parent skip buffering frames for this end device. */
    ezb_nwk_set_rx_on_when_idle(!VEDGA_SLEEPY);

    ESP_LOGI(TAG, "joined: poll %u ms, fast poll %u ms, rx_on_when_idle=%d",
             VEDGA_POLL_INTERVAL_MS, VEDGA_FAST_POLL_INTERVAL_MS, VEDGA_SLEEPY ? 0 : 1);
}

void net_mgr_on_leave(void)
{
    /* Left (or was removed from) the network: the stack is factory new now. */
    s_reset_pending = false;
    resolve(WAKE_NET_REJECTED);
}
