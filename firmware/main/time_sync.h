/*
 * Device wall clock: ZCL Time server on EP1 + hourly pull from the
 * coordinator (task 25, AGENTS.md section 25).
 *
 * The coordinator (z2m) is the time master: herdsman answers `genTime`
 * attribute reads with its host clock, timezone and DST rule. The device
 * hosts a Time *server* (the standard attributes a client may read and
 * report) and *pulls* the reference values once per hour - herdsman only
 * queues commands for devices with the Poll Control cluster, so a push would
 * have to catch the awake window by luck.
 *
 * Locking rules (AGENTS.md): requests are issued from the wake cycle under
 * the Zigbee lock; the Zigbee-context callbacks (match descriptor, read
 * response, the time interface) only copy values and set flags - no stack
 * lock, no flash I/O. The shared wall-clock state is a small struct guarded
 * by a short FreeRTOS critical section (64-bit writes are not atomic on
 * RV32; all fields here are 32-bit).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ezbee/zcl/zcl_core.h" /* ezb_zcl_core_action_callback_id_t */
#include "time_core.h"

/** Seed values for the Time cluster creation (0xFFFFFFFF = not synced). */
typedef struct {
    uint32_t utc_s;     /* Time 0x0000 */
    uint8_t  status;    /* TimeStatus 0x0001 */
    int32_t  zone_s;    /* TimeZone 0x0002 */
    uint32_t dst_start; /* DstStart 0x0003 */
    uint32_t dst_end;   /* DstEnd 0x0004 */
    int32_t  dst_shift; /* DstShift 0x0005 */
    uint32_t local_s;   /* LocalTime 0x0007 */
    uint32_t last_set_s;/* LastSetTime 0x0008 */
} time_sync_values_t;

/** Invalidate on a cold start (RESET/power-on); keep across deep sleep. */
void time_sync_reset(bool cold);

/** Current values (for the cluster creation seed). */
void time_sync_values(time_sync_values_t *out);

/** Register the Time server interface (after the endpoint is registered). */
void time_sync_interface_register(void);

/** Consume the core actions this module owns (read responses, Time writes).
 *  @return true when the action was handled. */
bool time_sync_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message);

/** Sync policy hook of the joined cycle (task context): pulls the
 *  coordinator's clock on the first cycle and then once per hour. Waits for
 *  the answer inside the same awake window (up to ~2.5 s when due). */
void time_sync_poll(int64_t now_us);

bool time_sync_valid(void);
/** ZCL UTCTime seconds now (TIME_CORE_UNKNOWN while invalid). */
uint32_t time_sync_utc_now(void);
/** Local wall-clock seconds now (TIME_CORE_UNKNOWN while invalid). */
uint32_t time_sync_local_now(void);
/** TimeStatus attribute value we serve (0 or 0x02 Synchronized). */
uint8_t time_sync_status(void);
