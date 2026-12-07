/*
 * LP program entry point.
 *
 * Runs once per wakeup (reed edge, LP timer alarm, HPC request) and returns;
 * the startup code then halts the core until the next event. All logic lives
 * in components/lpc_core (host-tested), the hardware seam in
 * components/lpc_hal/lp/lpc_hal_lp.c.
 */
#include "lpc_core.h"
#include "lpc_hal.h"

int main(void)
{
    lpc_core_step();

    /*
     * The HPC trigger is a one-shot wakeup source: a kick that arrived while
     * this run was executing did not schedule a wakeup and would be lost when
     * the core halts. It is latched in the PMU interrupt status, so consume it
     * here and run one more step instead of going deaf. The HPC still retries
     * its kick until applied_gen matches (that covers the few-instruction
     * window between this check and the halt).
     */
    while (lpc_hal_kick_pending()) {
        lpc_core_step();
    }

    return 0;
}
