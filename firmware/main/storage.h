/*
 * Cross-module persistence guard.
 *
 * All NVS writes live in the task that owns the data (meter task, ctrl task,
 * pressure task) and never in a Zigbee callback. The only thing that has to be
 * shared between modules is the "factory reset in progress" flag: while the
 * namespace is being erased, a late pulse/config write must not re-create a
 * key that would then survive the reboot.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Stop all persistence (set before the factory-reset erase). */
void storage_pause(void);

/** True while a factory reset is erasing NVS. */
bool storage_is_paused(void);

#ifdef __cplusplus
}
#endif
