/*
 * Pure wall clock of the device. See include/time_core.h.
 */
#include <string.h>

#include "time_core.h"

void time_core_reset(time_core_state_t *st)
{
    memset(st, 0, sizeof(*st));
}

int32_t time_core_apply_sync(time_core_state_t *st, int32_t rtc_s, uint32_t utc_s,
                             int32_t local_offset_s)
{
    /* Correction step vs what the old clock predicted right now: the drift
     * accumulated since the previous sync (0 before the first one). */
    int32_t step = 0;
    if (st->valid) {
        const int64_t predicted = (int64_t)st->sync_utc_s + (int64_t)(rtc_s - st->sync_rtc_s);
        step = (int32_t)((int64_t)utc_s - predicted);
    }

    st->valid          = true;
    st->sync_rtc_s     = rtc_s;
    st->sync_utc_s     = utc_s;
    st->local_offset_s = local_offset_s;
    return step;
}

bool time_core_valid(const time_core_state_t *st)
{
    return st->valid;
}

uint32_t time_core_utc_s(const time_core_state_t *st, int32_t rtc_s)
{
    if (!st->valid) {
        return TIME_CORE_UNKNOWN;
    }
    /* UTCTime is modulo 2^32 (the attribute value itself wraps in 2136). */
    return (uint32_t)((int64_t)st->sync_utc_s + (int64_t)(rtc_s - st->sync_rtc_s));
}

uint32_t time_core_local_s(const time_core_state_t *st, int32_t rtc_s)
{
    if (!st->valid) {
        return TIME_CORE_UNKNOWN;
    }
    return (uint32_t)((int64_t)st->sync_utc_s + (int64_t)st->local_offset_s +
                      (int64_t)(rtc_s - st->sync_rtc_s));
}
