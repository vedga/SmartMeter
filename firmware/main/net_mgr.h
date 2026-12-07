/*
 * Network outcome of the deep-sleep wake cycle (task 19, AGENTS.md 19.1).
 *
 * The Zigbee stack runs in its own task; its app signals arrive in the Zigbee
 * context. This module only records the outcome (joined / knows the network
 * but it is absent / factory new / membership rejected) and wakes the cycle
 * orchestrator through an event group. The time-consuming commissioning
 * procedures (steering window) are driven by the orchestrator, which may take
 * the Zigbee lock.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ezbee/app_signals.h"
#include "ezbee/bdb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NET_STATE_IDLE = 0,      /* the stack has not started yet */
    NET_STATE_STARTING,      /* stack started, no outcome yet */
    NET_STATE_JOINED,        /* on the network, reachable */
    NET_STATE_UNREACHABLE,   /* knows the network, the network is not there */
    NET_STATE_FACTORY_NEW,   /* not on a network: steering needed */
    NET_STATE_REJECTED,      /* membership refused (TC rejoin) / left: reset */
    NET_STATE_JOIN_FAILED,   /* the steering window expired */
} net_state_t;

/** Create the synchronisation objects. Call once in the cycle start. */
void net_mgr_init(void);

/** The stack task has been started (esp_zigbee_start() returned and the ZCL
 *  device model exists). */
void net_mgr_stack_started(void);

/** Wait until the stack task is up (the ZCL model exists, attributes may be
 *  published); returns false on timeout. */
bool net_mgr_wait_started(uint32_t timeout_ms);

/** Current state (the orchestrator polls it after net_mgr_wait()). */
net_state_t net_mgr_state(void);

/** Human-readable state name (logs). */
const char *net_mgr_state_str(net_state_t state);

/**
 * Wait until the network outcome resolves (JOINED, UNREACHABLE, FACTORY_NEW,
 * REJECTED) or the timeout expires.
 *
 * @return the state at the moment the wait ended (STARTING on timeout).
 */
net_state_t net_mgr_wait(uint32_t timeout_ms);

/**
 * Run the network-steering window: retry the commissioning procedure once a
 * second until the device joins or the window expires.
 *
 * @param window_ms Window length.
 * @param tick      Optional callback run once a second inside the window (the
 *                  cycle uses it to drain the LP counter: water keeps flowing
 *                  while the device steers).
 * @return NET_STATE_JOINED or NET_STATE_JOIN_FAILED.
 */
net_state_t net_mgr_join_window(uint32_t window_ms, void (*tick)(void));

/** True when the device is on the network. */
bool net_mgr_joined(void);

/** Local network reset (the device was removed from the network while it was
 *  asleep): leave, then the next window steers. Takes the Zigbee lock. */
void net_mgr_reset_network(void);

/** A reset gesture was detected (BOOT hold): keep the device awake until the
 *  asynchronous leave completes (signalled by EZB_ZDO_SIGNAL_LEAVE) or the
 *  internal deadline expires, otherwise the NIB survives and the next wake
 *  rejoins the old network. Call from the button event (button task). */
void net_mgr_expect_reset(void);

/** True while a network reset is still in flight. */
bool net_mgr_reset_pending(void);

/** Zigbee context hooks, called from the app signal handler. */
void net_mgr_on_signal(ezb_app_signal_type_t type, ezb_bdb_comm_status_t status, bool factory_new);
void net_mgr_on_leave(void);

#ifdef __cplusplus
}
#endif
