/*
 * Shared state of the LP-core pulse counter.
 *
 * One instance (`lpc_shared`) lives in LP RAM: it survives LP core halts and
 * HPC resets, and the HPC reads it through the generated ulp_*.h header
 * (`extern uint32_t ulp_lpc_shared[]`, cast to lpc_shared_t *).
 *
 * Access rules:
 *  - pulse[], since_wake[], timer_ms[], applied_gen[] and the diagnostics are
 *    written by the LP core only;
 *  - req_ms[], req_gen[] are written by the HPC only (the request block);
 *  - the HPC reads everything else and never writes it.
 *
 * The struct contains 32-bit fields only: it must stay 4-byte aligned on both
 * cores.
 */
#pragma once

#include <stdint.h>

#include "lpc_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* --- written by the LP core, read by the HPC ------------------------- */

    /** Confirmed pulses since the LP program was loaded (1 pulse = 1 litre). */
    uint32_t pulse[LPC_CHANNEL_COUNT];

    /** Pulses of the channel since the last wakeup request to the HPC. */
    uint32_t since_wake[LPC_CHANNEL_COUNT];

    /** Remaining time of each timer in milliseconds (0 = timer inactive). */
    uint32_t timer_ms[LPC_MAX_TIMERS];

    /** Last request generation copied into the timer cells by the LP core. */
    uint32_t applied_gen[LPC_MAX_TIMERS];

    /** Diagnostics: reference counter value at the last arming (split 48-bit). */
    uint32_t last_ticks_hi;
    uint32_t last_ticks_lo;

    /** Diagnostics: number of LP core runs since the binary was loaded. */
    uint32_t wake_count;

    /** Diagnostics: 0xA5 while the LP program runs. */
    uint32_t boot_flag;

    /** Diagnostics: worst observed wakeup overshoot in milliseconds. */
    uint32_t late_max_ms;

    /** Internal: non-zero after the cold-start level synchronisation. */
    uint32_t initialized;

    /** Internal: last confirmed level of each channel (1 = open). */
    uint32_t last_level[LPC_CHANNEL_COUNT];

    /** Internal: the first stable transition of a pulse pair was seen. */
    uint32_t half[LPC_CHANNEL_COUNT];

    /* --- bounce diagnostics (written by the LP core, read by the HPC) ---- */

    /** Level changes seen per channel since the binary was loaded (a clean
     *  pulse costs 2; more means bounce or interference). */
    uint32_t edges[LPC_CHANNEL_COUNT];

    /** Debounce windows that expired with the level changed again: the
     *  recorded transition did not survive its window. */
    uint32_t unstable[LPC_CHANNEL_COUNT];

    /** Longest observed series of consecutive level changes, each one inside
     *  the previous debounce window (bounce burst length). */
    uint32_t series_max[LPC_CHANNEL_COUNT];

    /** Internal: level changes in the current debounce series. */
    uint32_t series[LPC_CHANNEL_COUNT];

    /* --- written by the HPC, read by the LP core ------------------------- */

    /** HPC timer request: interval in milliseconds (0 = cancel the timer). */
    uint32_t req_ms[LPC_MAX_TIMERS];

    /** HPC timer request generation; a bump publishes the request. */
    uint32_t req_gen[LPC_MAX_TIMERS];

    /* --- test-build helpers (test_app, CONFIG_LPC_TEST_HOOKS) ------------- */

    /** Bit n set: the LP core reads the injected level of channel n instead of
     *  the pad (host-driven state machine, no jumper wires). */
    uint32_t test_inject;

    /** Injected levels for the channels, 0 = closed to GND, 1 = open. */
    uint32_t test_level[LPC_CHANNEL_COUNT];

    /** Non-zero: the LP program spins forever (watchdog test). */
    uint32_t test_hang;
} lpc_shared_t;

/** The single shared instance (LP RAM). */
extern lpc_shared_t lpc_shared;

#ifdef __cplusplus
}
#endif
