/*
 * Compile-time configuration of the LP-core pulse counter and timer table.
 *
 * Pure logic: no ESP-IDF or peripheral headers may be included from this
 * component. Values marked "after measurement" are initial guesses recorded in
 * AGENTS.md (section 18) and are revisited on the bench.
 */
#pragma once

/** Number of software timers multiplexed onto the single LP alarm. */
#define LPC_MAX_TIMERS 5

/** Reed input channels: 0 = GPIO0 (meter 1), 1 = GPIO1 (meter 2). */
#define LPC_CHANNEL_COUNT 2

/** First timer id owned by the HPC and the number of such timers (ids 2..3). */
#define LPC_HP_TIMER_FIRST 2
#define LPC_HP_TIMER_COUNT 2

/** Timer ids that belong to the HPC: firing any of them wakes the HPC. */
#define LPC_HP_TIMER_MASK ((((1u << LPC_HP_TIMER_COUNT) - 1u) << LPC_HP_TIMER_FIRST))

/**
 * LP-internal heartbeat timer: it fires every LPC_HEARTBEAT_MS and proves to
 * the HPC that the LP core still runs. The HPC restarts the LP core when the
 * heartbeat stops for VEDGA_LP_WATCHDOG_S seconds (see lpc_link).
 */
#define LPC_HEARTBEAT_TIMER (LPC_HP_TIMER_FIRST + LPC_HP_TIMER_COUNT)
#define LPC_HEARTBEAT_MS 10000

/**
 * Debounce window in milliseconds: a level change is confirmed only if the
 * level survives the whole window. Must be longer than the reed bounce
 * (measured 0.1-2 ms) and shorter than the shortest closed/open interval of
 * the reed. The ITELMA WFW2 meters (impulse output "10") close the reed for
 * ~0.6 s every 10 litres, so 50 ms is a wide margin below the closure and
 * well above the bounce.
 */
#define LPC_COUNTER_DEBOUNCE_MS 50

/** Wake the HPC after this many pulses of any channel since the last wake. */
#define LPC_COUNTER_WAKEUP 1

/**
 * HPC-side watchdog: the HPC restarts the LP core when its heartbeat stops for
 * this many seconds (implemented by lpc_link). Kept above the heartbeat period
 * with a wide margin; re-visited together with the HPC keepalive period.
 */
#define LPC_WATCHDOG_S 60

/** The LP timer counter is 48 bits wide; differences wrap modulo 2^48. */
#define LPC_TICKS_MASK 0x0000FFFFFFFFFFFFULL
