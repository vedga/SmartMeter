/*
 * Device wall clock: ZCL Time server + hourly pull from the coordinator.
 * See time_sync.h and AGENTS.md section 25.
 */
#include "time_sync.h"

#include <string.h>

#include "app_config.h"

#include "time_core.h"

#include "esp_log.h"
#include "esp_rtc_time.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_zigbee.h"
#include "ezbee/af.h"
#include "ezbee/core.h"
#include "ezbee/zcl/zcl_general_cmd.h"
#include "ezbee/zcl/cluster/time_desc.h"
#include "ezbee/zdo/zdo_dev_srv_disc.h"

static const char *TAG = "time";

/** Reference values we request from the coordinator's Time server. */
#define TIME_ATTR_COUNT 8
static const uint16_t s_read_attrs[TIME_ATTR_COUNT] = {
    EZB_ZCL_ATTR_TIME_TIME_ID,
    EZB_ZCL_ATTR_TIME_TIME_STATUS_ID,
    EZB_ZCL_ATTR_TIME_TIME_ZONE_ID,
    EZB_ZCL_ATTR_TIME_DST_START_ID,
    EZB_ZCL_ATTR_TIME_DST_END_ID,
    EZB_ZCL_ATTR_TIME_DST_SHIFT_ID,
    EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID,
    EZB_ZCL_ATTR_TIME_LAST_SET_TIME_ID,
};

/** One fast poll is 200-300 ms; a slow coordinator (ZDO served by the host)
 *  can take ~1.6 s to answer (measured 12.12). The budgets cover one poll
 *  interval plus processing; the answer must still land in THIS awake window
 *  (the parent buffers sleepy-child frames for ~7.7 s, but we are awake for
 *  far less - a late answer is fetched by the next cycle's retry). */
#define TIME_MATCH_WAIT_MS 3000
#define TIME_READ_WAIT_MS  3000

/* ------------------------------------------------------------------------- */
/* RTC-persistent state                                                      */
/* ------------------------------------------------------------------------- */

/** Wall clock state. Written by the wake cycle (apply) and - on a remote
 *  Time write - by the Zigbee task, read from both contexts: guarded by a
 *  short critical section (struct copy, no locks inside). */
RTC_DATA_ATTR static time_core_state_t s_state;
RTC_DATA_ATTR static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;

/** Throttle: last sync attempt (any outcome). */
RTC_DATA_ATTR static int64_t s_last_attempt_us;
/** TimeStatus we serve; 0x02 once the clock was set. */
RTC_DATA_ATTR static uint8_t s_status;
/** Coordinator's timezone and DST rule, mirrored into our Time server. */
RTC_DATA_ATTR static int32_t  s_zone_s;
RTC_DATA_ATTR static uint32_t s_dst_start;
RTC_DATA_ATTR static uint32_t s_dst_end;
RTC_DATA_ATTR static int32_t  s_dst_shift;
RTC_DATA_ATTR static uint32_t s_last_set_s;

/** Publish a new wall-clock state (task or Zigbee context). Kept as a helper
 *  even though both writers inline it: the mux order must stay identical. */

static time_core_state_t state_snapshot(void)
{
    time_core_state_t st;
    portENTER_CRITICAL(&s_mux);
    st = s_state;
    portEXIT_CRITICAL(&s_mux);
    return st;
}

/** RTC counter in whole seconds (the UTCTime resolution is 1 s anyway). */
static int32_t rtc_s(void)
{
    return (int32_t)(esp_rtc_get_time_us() / 1000000);
}

/* ------------------------------------------------------------------------- */
/* Zigbee-context callbacks: copy values, set flags, no locks                */
/* ------------------------------------------------------------------------- */

/** Staging of the read response (single in-flight request per cycle). */
static volatile bool     s_read_done;
static volatile uint32_t s_resp_utc, s_resp_local, s_resp_dst_start, s_resp_dst_end,
    s_resp_last_set;
static volatile int32_t  s_resp_zone, s_resp_dst_shift;
static volatile uint8_t  s_resp_status;
static volatile bool     s_got_utc, s_got_local, s_got_zone, s_got_dst, s_got_status,
    s_got_last;

static volatile bool    s_match_done;
static volatile bool    s_match_found;
static volatile uint8_t s_server_ep;

static void match_desc_cb(const ezb_zdo_match_desc_req_result_t *result, void *user_ctx)
{
    (void)user_ctx;
    if (!result || result->error != EZB_ERR_NONE || !result->rsp) {
        ESP_LOGW(TAG, "match desc: error %d", result ? (int)result->error : -1);
        s_match_done = true;
        return;
    }
    const ezb_zdp_match_desc_rsp_field_t *rsp = result->rsp;
    ESP_LOGI(TAG, "match desc: %u endpoint(s) with genTime", rsp->match_length);
    for (uint8_t i = 0; i < rsp->match_length; i++) {
        ESP_LOGI(TAG, "match desc: coordinator ep %u serves genTime", rsp->match_list[i]);
    }
    if (rsp->match_length >= 1) {
        s_server_ep   = rsp->match_list[0];
        s_match_found = true;
    }
    s_match_done = true;
}

/** Copy the response variables; the stack frees attr_value after this. */
static void read_rsp_copy(const ezb_zcl_cmd_read_attr_rsp_message_t *msg)
{
    for (const ezb_zcl_read_attr_rsp_variable_t *v = msg->in.variables; v; v = v->next) {
        if (v->status != EZB_ZCL_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "read rsp: attr 0x%04x status 0x%02x", v->attr_id, v->status);
            continue;
        }
        switch (v->attr_id) {
        case EZB_ZCL_ATTR_TIME_TIME_ID:
            s_resp_utc  = *(const uint32_t *)v->attr_value;
            s_got_utc   = true;
            break;
        case EZB_ZCL_ATTR_TIME_TIME_STATUS_ID:
            s_resp_status = *(const uint8_t *)v->attr_value;
            s_got_status  = true;
            break;
        case EZB_ZCL_ATTR_TIME_TIME_ZONE_ID:
            s_resp_zone = *(const int32_t *)v->attr_value;
            s_got_zone  = true;
            break;
        case EZB_ZCL_ATTR_TIME_DST_START_ID:
            s_resp_dst_start = *(const uint32_t *)v->attr_value;
            s_got_dst        = true;
            break;
        case EZB_ZCL_ATTR_TIME_DST_END_ID:
            s_resp_dst_end = *(const uint32_t *)v->attr_value;
            break;
        case EZB_ZCL_ATTR_TIME_DST_SHIFT_ID:
            s_resp_dst_shift = *(const int32_t *)v->attr_value;
            break;
        case EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID:
            s_resp_local = *(const uint32_t *)v->attr_value;
            s_got_local  = true;
            break;
        case EZB_ZCL_ATTR_TIME_LAST_SET_TIME_ID:
            s_resp_last_set = *(const uint32_t *)v->attr_value;
            s_got_last      = true;
            break;
        default:
            break;
        }
    }
    __sync_synchronize();
    s_read_done = true;
}

bool time_sync_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    if (callback_id == EZB_ZCL_CORE_READ_ATTR_RSP_CB_ID) {
        const ezb_zcl_cmd_read_attr_rsp_message_t *msg = message;
        if (msg && msg->info.cluster_id == EZB_ZCL_CLUSTER_ID_TIME &&
            msg->info.dst_ep == VEDGA_EP_METER1) {
            read_rsp_copy(msg);
            return true;
        }
        return false;
    }

    if (callback_id == EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID) {
        /* A client wrote one of our Time attributes (e.g. from the z2m dev
         * console). We do not rebuild anything here: the next sync (<= 1 h)
         * overwrites it from the coordinator. Time itself reaches us through
         * the interface (time_if_set_utc). */
        const ezb_zcl_set_attr_value_message_t *msg = message;
        if (msg && msg->info.cluster_id == EZB_ZCL_CLUSTER_ID_TIME &&
            msg->info.dst_ep == VEDGA_EP_METER1) {
            ESP_LOGI(TAG, "attr 0x%04x written by a client (re-sync overwrites)",
                     msg->in.attribute.id);
        }
        return false;
    }

    return false;
}

/* ------------------------------------------------------------------------- */
/* Time server interface (the lib maps the Time attribute onto it)           */
/* ------------------------------------------------------------------------- */

static uint32_t time_if_get_utc(void)
{
    return time_sync_utc_now();
}

/** A client wrote the Time attribute directly. Treat it as a sync from the
 *  coordinator: keep the current local offset. Zigbee context. */
static void time_if_set_utc(uint32_t utc_time)
{
    if (utc_time == TIME_CORE_UNKNOWN) {
        return;
    }
    time_core_state_t st = state_snapshot();
    time_core_state_t next = st;
    const int32_t step =
        time_core_apply_sync(&next, rtc_s(), utc_time, st.valid ? st.local_offset_s : 0);

    portENTER_CRITICAL(&s_mux);
    s_state      = next;
    s_status     = EZB_ZCL_TIME_TIME_STATUS_SYNCHRONIZED;
    s_last_set_s = utc_time;
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "set by a client to %lu (step %+d s)", (unsigned long)utc_time, step);
}

void time_sync_interface_register(void)
{
    const ezb_zcl_time_interface_t iface = {
        .get_utc_time = time_if_get_utc,
        .set_utc_time = time_if_set_utc,
    };
    const ezb_err_t rc = ezb_zcl_time_server_interface_register(VEDGA_EP_METER1, iface);
    if (rc != EZB_ERR_NONE) {
        ESP_LOGE(TAG, "interface register failed: 0x%x", rc);
    }
}

/* ------------------------------------------------------------------------- */
/* Public getters (report snapshot, cluster seed)                            */
/* ------------------------------------------------------------------------- */

bool time_sync_valid(void)
{
    const time_core_state_t st = state_snapshot();
    return time_core_valid(&st);
}

uint32_t time_sync_utc_now(void)
{
    const time_core_state_t st = state_snapshot();
    return time_core_utc_s(&st, rtc_s());
}

uint32_t time_sync_local_now(void)
{
    const time_core_state_t st = state_snapshot();
    return time_core_local_s(&st, rtc_s());
}

uint8_t time_sync_status(void)
{
    return s_status;
}

void time_sync_values(time_sync_values_t *out)
{
    memset(out, 0, sizeof(*out));
    const time_core_state_t st = state_snapshot();
    out->utc_s      = time_core_utc_s(&st, rtc_s());
    out->local_s    = time_core_local_s(&st, rtc_s());
    out->status     = s_status;
    out->zone_s     = s_zone_s;
    out->dst_start  = s_dst_start;
    out->dst_end    = s_dst_end;
    out->dst_shift  = s_dst_shift;
    out->last_set_s = s_last_set_s;
}

void time_sync_reset(bool cold)
{
    if (!cold) {
        return; /* deep-sleep wake: the clock keeps running */
    }

    /* Cold start (power-on, RESET): re-initialise everything RTC-resident.
     * The spinlock too: on a single-core build it is a no-op (the mux is
     * eliminated by the linker), but re-initialising it keeps the code
     * correct should the target ever become dual-core. The RTC spinlock does
     * NOT hang on foreign data - the 0.22.0 rollback theory was wrong
     * (0.22.2, AGENTS.md 26); the real hazard is the whole RTC state block,
     * handled by the cold branch in wake_mgr. */
    spinlock_initialize(&s_mux);

    portENTER_CRITICAL(&s_mux);
    time_core_reset(&s_state);
    portEXIT_CRITICAL(&s_mux);
    s_last_attempt_us = 0;
    s_status          = 0;
    s_zone_s          = 0;
    s_dst_start       = EZB_ZCL_TIME_DST_START_DEFAULT_VALUE;
    s_dst_end         = EZB_ZCL_TIME_DST_END_DEFAULT_VALUE;
    s_dst_shift       = 0;
    s_last_set_s      = TIME_CORE_UNKNOWN;
}

/* ------------------------------------------------------------------------- */
/* The hourly pull                                                           */
/* ------------------------------------------------------------------------- */

/** Wait for a Zigbee-context flag inside this awake window. */
static bool wait_flag(const volatile bool *flag, uint32_t timeout_ms)
{
    const int64_t deadline = esp_rtc_get_time_us() + (int64_t)timeout_ms * 1000;
    while (!*flag) {
        if (esp_rtc_get_time_us() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

/** Mirror the synced reference values into our Time server attributes, so a
 *  read returns them even if the lib does not derive them itself. Task
 *  context: under the Zigbee lock. The result codes are the E1 evidence. */
static void publish_server_attrs(uint32_t utc_s, uint32_t local_s)
{
    const struct {
        uint16_t    id;
        const char *name;
        const void *value;
    } attrs[] = {
        {EZB_ZCL_ATTR_TIME_TIME_ID,        "Time",        &utc_s},
        {EZB_ZCL_ATTR_TIME_TIME_STATUS_ID, "TimeStatus",  &s_status},
        {EZB_ZCL_ATTR_TIME_TIME_ZONE_ID,   "TimeZone",    &s_zone_s},
        {EZB_ZCL_ATTR_TIME_DST_START_ID,   "DstStart",    &s_dst_start},
        {EZB_ZCL_ATTR_TIME_DST_END_ID,     "DstEnd",      &s_dst_end},
        {EZB_ZCL_ATTR_TIME_DST_SHIFT_ID,   "DstShift",    &s_dst_shift},
        {EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID,  "LocalTime",   &local_s},
        {EZB_ZCL_ATTR_TIME_LAST_SET_TIME_ID, "LastSetTime", &s_last_set_s},
    };

    char results[sizeof(attrs) / sizeof(attrs[0]) * 22 + 1];
    size_t pos = 0;

    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        const ezb_err_t rc = ezb_zcl_set_attr_value(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_TIME,
                                                    EZB_ZCL_CLUSTER_SERVER, attrs[i].id,
                                                    EZB_ZCL_STD_MANUF_CODE, attrs[i].value,
                                                    false);
        /* pos is clamped: wide error codes could overflow the buffer on the
         * next iteration (sizeof - pos underflows). */
        if (pos < sizeof(results) - 1) {
            pos += snprintf(results + pos, sizeof(results) - pos, " %s=0x%x", attrs[i].name, rc);
        }
    }
    esp_zigbee_lock_release();
    ESP_LOGI(TAG, "server attrs set:%s", results);
}

void time_sync_poll(int64_t now_us)
{
    const time_core_state_t st = state_snapshot();
    const bool valid = time_core_valid(&st);
    if (valid) {
        if (now_us - s_last_attempt_us < (int64_t)VEDGA_TIME_SYNC_PERIOD_S * 1000000) {
            return;
        }
    } else if (s_last_attempt_us != 0 &&
               now_us - s_last_attempt_us < (int64_t)VEDGA_TIME_SYNC_RETRY_S * 1000000) {
        return;
    }
    s_last_attempt_us = now_us;

    /* Step 1: find the coordinator's Time server. The endpoint differs per
     * adapter type (EP 1 on Ember/deCONZ/ZBOSS/ZOH, EP 11 on TI) and cannot
     * be cached reliably, so the discovery runs on every sync. */
    s_match_done   = false;
    s_match_found  = false;
    s_server_ep    = 0;
    __sync_synchronize();

    static const uint16_t interest_cluster = EZB_ZCL_CLUSTER_ID_TIME;
    const ezb_zdo_match_desc_req_t req = {
        .dst_nwk_addr = 0x0000, /* the coordinator itself */
        .field        = {
            .nwk_addr_of_interest = 0x0000,
            .profile_id           = EZB_AF_HA_PROFILE_ID,
            .num_in_clusters      = 1,
            .num_out_clusters     = 0,
            .cluster_list         = &interest_cluster,
        },
        .cb      = match_desc_cb,
    };

    esp_zigbee_lock_acquire(portMAX_DELAY);
    const ezb_err_t mrc = ezb_zdo_match_desc_req(&req);
    esp_zigbee_lock_release();
    if (mrc != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "match desc request failed: 0x%x", mrc);
        return;
    }
    if (!wait_flag(&s_match_done, TIME_MATCH_WAIT_MS)) {
        ESP_LOGW(TAG, "no match desc response (the answer must land in this window)");
        return;
    }
    if (!s_match_found) {
        ESP_LOGW(TAG, "no Time server on the coordinator");
        return;
    }

    /* Step 2: read the reference values. */
    s_read_done = false;
    s_got_utc = s_got_local = s_got_zone = s_got_dst = s_got_status = s_got_last = false;
    __sync_synchronize();

    const ezb_zcl_read_attr_cmd_t rreq = {
        .cmd_ctrl = {
            .dst_addr        = EZB_ADDRESS_SHORT(0x0000),
            .dst_ep          = s_server_ep,
            .src_ep          = VEDGA_EP_METER1,
            .cluster_id      = EZB_ZCL_CLUSTER_ID_TIME,
            .manuf_code      = EZB_ZCL_STD_MANUF_CODE,
            .fc              = {.direction = 0, .dis_default_rsp = 1},
        },
        .payload = {
            .attr_number = TIME_ATTR_COUNT,
            .attr_field  = (uint16_t *)s_read_attrs,
        },
    };

    /* The reference instant: the coordinator built the answer at about this
     * moment (one fast poll of latency, far below the seconds accuracy). */
    const int64_t read_sent_us = esp_rtc_get_time_us();

    esp_zigbee_lock_acquire(portMAX_DELAY);
    const ezb_err_t rrc = ezb_zcl_read_attr_cmd_req(&rreq);
    esp_zigbee_lock_release();
    if (rrc != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "read request failed: 0x%x", rrc);
        return;
    }
    if (!wait_flag(&s_read_done, TIME_READ_WAIT_MS)) {
        ESP_LOGW(TAG, "no read response");
        return;
    }
    if (!s_got_utc) {
        ESP_LOGW(TAG, "response has no Time attribute");
        return;
    }

    /* Step 3: apply. Local offset: prefer the coordinator's own LocalTime -
     * Time; fall back to TimeZone + DstShift per the spec formula. */
    int32_t offset;
    if (s_got_local) {
        offset = (int32_t)((int64_t)s_resp_local - (int64_t)s_resp_utc);
    } else {
        const uint32_t utc = s_resp_utc;
        const bool in_dst =
            s_resp_dst_start != EZB_ZCL_TIME_DST_START_DEFAULT_VALUE &&
            utc >= s_resp_dst_start && utc <= s_resp_dst_end;
        offset = s_resp_zone + (in_dst ? s_resp_dst_shift : 0);
    }

    time_core_state_t next = st;
    const int32_t step = time_core_apply_sync(&next, (int32_t)(read_sent_us / 1000000),
                                              s_resp_utc, offset);

    portENTER_CRITICAL(&s_mux);
    s_state      = next;
    s_zone_s     = s_got_zone ? s_resp_zone : s_zone_s;
    s_dst_start  = s_got_dst ? s_resp_dst_start : s_dst_start;
    s_dst_end    = s_got_dst ? s_resp_dst_end : s_dst_end;
    s_dst_shift  = s_got_dst ? s_resp_dst_shift : s_dst_shift;
    s_status     = EZB_ZCL_TIME_TIME_STATUS_SYNCHRONIZED;
    s_last_set_s = s_resp_utc;
    portEXIT_CRITICAL(&s_mux);

    publish_server_attrs(s_resp_utc, time_core_local_s(&next, rtc_s()));

    ESP_LOGI(TAG, "synced via ep%u: utc=%lu local=%lu zone=%+d s, step=%+d s (drift since "
                  "the previous sync)",
             s_server_ep, (unsigned long)s_resp_utc,
             (unsigned long)time_core_local_s(&next, rtc_s()), s_zone_s, step);
}
