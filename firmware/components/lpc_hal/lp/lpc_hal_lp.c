/*
 * Hardware adapter of the LP-core pulse counter (LP binary only).
 *
 * This file is compiled into the ULP program by main/CMakeLists.txt; it is not
 * part of the HPC build. The pure logic in lpc_core.c calls only the functions
 * declared in lpc_hal.h, and host tests replace this implementation with a
 * CMock mock.
 */
#include "lpc_hal.h"
#include "lpc_shared.h"

#include "soc/pmu_reg.h"
#include "soc/pmu_struct.h"
#include "hal/pmu_ll.h"

#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_lp_timer_shared.h"
#include "ulp_lp_core_utils.h"

/* Reed inputs: channel 0 = GPIO0 (LP_IO 0), channel 1 = GPIO1 (LP_IO 1). */
static lp_io_num_t pin_io(uint32_t channel)
{
    return channel ? LP_IO_NUM_1 : LP_IO_NUM_0;
}

uint64_t lpc_hal_ticks(void)
{
    return ulp_lp_core_lp_timer_get_cycle_count();
}

uint32_t lpc_hal_ticks_per_s(void)
{
    /* Calibrated RTC_SLOW ticks per second; the same conversion the timer
     * alarm setter uses, so elapsed-time accounting and alarm arming stay
     * consistent with each other. */
    return (uint32_t)ulp_lp_core_lp_timer_calculate_sleep_ticks(1000000);
}

uint32_t lpc_hal_level(uint32_t channel)
{
    /* Test hook: the HPC may inject a level so the state machine can be driven
     * without jumper wires. In production test_inject is always zero. */
    if (lpc_shared.test_inject & (1u << channel)) {
        return lpc_shared.test_level[channel];
    }
    return ulp_lp_core_gpio_get_level(pin_io(channel));
}

void lpc_hal_pins_arm(void)
{
    /* The HPC puts the pads into the RTC function and enables the pull-ups
     * before the binary is loaded; the LP-side IO clock and the trigger
     * configuration are set here because the LP program is their only writer. */
    for (uint32_t ch = 0; ch < 2; ch++) {
        const lp_io_num_t io = pin_io(ch);

        ulp_lp_core_gpio_init(io);
        ulp_lp_core_gpio_output_disable(io);
        ulp_lp_core_gpio_input_enable(io);
        ulp_lp_core_gpio_pullup_enable(io);

        /* ANYEDGE: an edge that arrives while the LP core is running stays
         * pending in the RTC IO status and wakes the core right after the
         * halt, so no edge is lost between the level read and the next sleep. */
        ulp_lp_core_gpio_intr_enable(io, GPIO_INTR_ANYEDGE);
    }
}

void lpc_hal_alarm_us(uint64_t us)
{
    ulp_lp_core_lp_timer_intr_enable(true);
    ulp_lp_core_lp_timer_set_wakeup_time(us);
}

void lpc_hal_alarm_cancel(void)
{
    ulp_lp_core_lp_timer_disable();
}

void lpc_hal_wake_hp(void)
{
    ulp_lp_core_wakeup_main_processor();
}

bool lpc_hal_kick_pending(void)
{
    if (pmu_ll_lp_get_interrupt_raw(&PMU) & PMU_HP_SW_TRIGGER_INT_RAW) {
        pmu_ll_lp_clear_intsts_mask(&PMU, PMU_HP_SW_TRIGGER_INT_CLR);
        return true;
    }
    return false;
}
