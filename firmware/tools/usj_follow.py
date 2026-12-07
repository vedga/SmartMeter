#!/usr/bin/env python3
"""Re-enumeration-tolerant USB-Serial/JTAG log follower for deep-sleep boards.

`usj_host.py` is the right tool for a always-on board: it claims the CDC data
interface once and keeps it. In the deep-sleep mode of task 19 the device
reboots on every wakeup, so the USB-Serial/JTAG peripheral re-enumerates every
few seconds and the long-lived handle goes stale (the blocking read never
returns). This tool instead re-opens the device in a loop: it claims the CDC
data interface, drains what is available for a bounded time, then releases it
and starts over. Output is appended to the log file; reconnects are noted.

Requires: pip install pyusb

Usage:
    python3 tools/usj_follow.py [--vid 0x303a] [--pid 0x1001] [--log PATH]
"""
import argparse
import sys
import time

try:
    import usb.core
    import usb.util
except ImportError:
    sys.exit("pyusb is required: pip install pyusb")


def drain(dev, logf, seconds):
    """Read from the CDC data interface for a bounded time."""
    claimed = False
    for _ in range(5):
        try:
            usb.util.claim_interface(dev, 1)
            claimed = True
            break
        except usb.core.USBError:
            time.sleep(0.1)
    if not claimed:
        logf.write("[claim busy]\n")
        logf.flush()
        return
    cfg = dev.get_active_configuration()
    intf = cfg[(1, 0)]
    in_ep = usb.util.find_descriptor(
        intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
    if in_ep is None:
        return
    end = time.time() + seconds
    while time.time() < end:
        try:
            data = in_ep.read(1024, timeout=200)
        except usb.core.USBError as e:
            if getattr(e, "errno", None) == 110:  # timeout, no data
                continue
            return  # the device went away (deep sleep): let the caller re-open
        if data:
            logf.write(bytes(data).decode("utf-8", "replace"))
            logf.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vid", default="0x303a")
    ap.add_argument("--pid", default="0x1001")
    ap.add_argument("--log", default="/tmp/opencode/device.log")
    ap.add_argument("--window", type=float, default=2.5, help="seconds to drain per attach")
    args = ap.parse_args()

    vid, pid = int(args.vid, 0), int(args.pid, 0)
    with open(args.log, "a") as logf:
        while True:
            dev = usb.core.find(idVendor=vid, idProduct=pid)
            if dev is None:
                time.sleep(0.2)
                continue
            logf.write("[attached]\n")
            logf.flush()
            for i in range(3):
                try:
                    if dev.is_kernel_driver_active(i):
                        dev.detach_kernel_driver(i)
                except Exception:
                    pass
            drain(dev, logf, args.window)
            logf.write("[detached]\n")
            logf.flush()
            try:
                usb.util.dispose_resources(dev)
            except Exception:
                pass
            time.sleep(0.1)


if __name__ == "__main__":
    main()
