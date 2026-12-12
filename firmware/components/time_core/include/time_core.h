/*
 * Pure wall clock of the device (task 25, AGENTS.md section 25).
 *
 * The device keeps one authoritative clock: the RTC counter (monotonic,
 * survives deep sleep) plus an offset to the coordinator's UTC time captured
 * at the last sync. Local time is derived as UTC + offset, where the offset
 * itself comes from the coordinator at every sync (LocalTime - Time; the
 * coordinator applies TimeZone and its DST rule) - the device never stores a
 * configured timezone of its own.
 *
 * Time representation: ZCL UTCTime - uint32 seconds since
 * 2000-01-01 00:00:00 UTC (0xFFFFFFFF = unknown/not set).
 *
 * Pure logic: no ESP-IDF headers. The adapter (main/time_sync.c) keeps the
 * state in RTC memory and feeds the RTC counter in whole seconds.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/** ZCL UTCTime "time is not set" (also the attribute default). */
#define TIME_CORE_UNKNOWN 0xFFFFFFFFu

/** Wall-clock state; lives in RTC memory (adapter side). */
typedef struct {
    bool     valid;
    int32_t  sync_rtc_s;     /* RTC counter (whole seconds) at the sync instant */
    uint32_t sync_utc_s;     /* coordinator UTC seconds at the same instant */
    int32_t  local_offset_s; /* local - UTC at the sync instant */
} time_core_state_t;

/** Invalidate the clock (cold start, RESET, power-on). */
void time_core_reset(time_core_state_t *st);

/**
 * Record a sync: the coordinator said `utc_s` (and the local offset) while
 * the RTC counter read `rtc_s`.
 *
 * @return The correction step: new wall time minus the wall time the old
 *         clock predicted at the same instant (seconds; 0 before the first
 *         sync). Logged by the adapter - it is the drift measurement (E2).
 */
int32_t time_core_apply_sync(time_core_state_t *st, int32_t rtc_s, uint32_t utc_s,
                             int32_t local_offset_s);

/** True after the first successful sync. */
bool time_core_valid(const time_core_state_t *st);

/** ZCL UTCTime seconds for the given RTC reading (TIME_CORE_UNKNOWN while
 *  invalid; wraps modulo 2^32 like the attribute). */
uint32_t time_core_utc_s(const time_core_state_t *st, int32_t rtc_s);

/** Local wall-clock seconds for the given RTC reading (TIME_CORE_UNKNOWN
 *  while invalid). */
uint32_t time_core_local_s(const time_core_state_t *st, int32_t rtc_s);
