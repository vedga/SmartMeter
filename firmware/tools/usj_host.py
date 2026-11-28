#!/usr/bin/env python3
"""USB-Serial/JTAG log & command host for ESP32-C6 boards (Super Mini).

Why this exists: opening the CDC tty (/dev/ttyACM*) makes the kernel assert
DTR/RTS, and the ESP32-C6 USB-Serial/JTAG peripheral wires those lines to
EN/GPIO9 — so ANY terminal/monitor resets the chip into the ROM download
mode. This tool talks to the device over raw libusb (CDC data interface),
never touching the control line state, so the application keeps running.

Requires: pip install pyusb

Usage:
    python3 tools/usj_host.py [--vid 0x303a] [--pid 0x1001] [--serial SN]
                              [--fifo PATH] [--log PATH]

    Commands are read line-by-line from the FIFO and sent to the device as-is;
    everything the device sends is appended to the log file.

Typical session (defaults match the AGENTS.md examples):
    python3 tools/usj_host.py                       # terminal 1
    echo 'led steering' > /tmp/opencode/cmd.fifo    # send a command
    tail -f /tmp/opencode/device.log                # watch device output

On SIGTERM/SIGINT the CDC data interface is released and the kernel driver is
re-attached so esptool/idf.py can use the tty again.
"""
import argparse
import os
import signal
import sys
import threading
import time

try:
    import usb.core
    import usb.util
except ImportError:
    sys.exit("pyusb is required: pip install pyusb")


class UsjHost:
    def __init__(self, vid, pid, serial, fifo_path, log_path):
        self.vid, self.pid, self.serial = vid, pid, serial
        self.fifo_path, self.log_path = fifo_path, log_path
        self.dev = None
        self.in_ep = self.out_ep = None
        self.detached = []
        self.running = True

    # -- device ------------------------------------------------------------
    def open_device(self):
        kwargs = {"idVendor": self.vid, "idProduct": self.pid}
        if self.serial:
            kwargs["serial"] = self.serial
        dev = usb.core.find(**kwargs)
        if dev is None:
            raise RuntimeError(f"USB device {self.vid:04x}:{self.pid:04x} not found")
        for i in range(dev.bNumInterfaces if hasattr(dev, "bNumInterfaces") else 3):
            try:
                if dev.is_kernel_driver_active(i):
                    dev.detach_kernel_driver(i)
                    self.detached.append(i)
            except (NotImplementedError, usb.core.USBError):
                pass
        dev.set_configuration(1)
        cfg = dev.get_active_configuration()
        intf = cfg[(1, 0)]  # CDC data interface (bulk in/out)
        self.in_ep = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
        self.out_ep = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        self.dev = dev

    def cleanup(self, *_):
        self.running = False
        try:
            usb.util.dispose_resources(self.dev)
        except Exception:
            pass
        # Give the tty back to the kernel (esptool/monitor need cdc_acm).
        for i in reversed(getattr(self, "detached", [])):
            try:
                self.dev.attach_kernel_driver(i)
            except Exception:
                pass
        sys.exit(0)

    # -- io ----------------------------------------------------------------
    def reader(self, logf):
        while self.running:
            try:
                data = self.in_ep.read(256, timeout=500)
                if data:
                    logf.write(bytes(data).decode(errors="replace"))
                    logf.flush()
            except usb.core.USBError as e:
                if e.errno == 110:  # timeout, no data
                    continue
                logf.write(f"\n[reader error: {e}]\n")
                logf.flush()
                time.sleep(1)
                try:
                    self.open_device()
                    logf.write("[reconnected]\n")
                    logf.flush()
                except Exception as e2:
                    logf.write(f"[reconnect failed: {e2}]\n")
                    logf.flush()
                    time.sleep(2)

    def sender(self, logf):
        if not os.path.exists(self.fifo_path):
            os.mkfifo(self.fifo_path)
        while self.running:
            with open(self.fifo_path) as f:
                for line in f:
                    line = line.rstrip("\n")
                    if not line:
                        continue
                    try:
                        self.out_ep.write(line.encode() + b"\n", timeout=2000)
                        logf.write(f"[host sent {line!r}]\n")
                    except usb.core.USBError as e:
                        logf.write(f"[write error: {e}]\n")

    def run(self):
        signal.signal(signal.SIGTERM, self.cleanup)
        signal.signal(signal.SIGINT, self.cleanup)
        while True:
            try:
                self.open_device()
                break
            except Exception as e:
                print(f"waiting for device: {e}", file=sys.stderr)
                time.sleep(2)
        logf = open(self.log_path, "a", buffering=1)
        logf.write("\n[host connected via libusb]\n")
        threading.Thread(target=self.reader, args=(logf,), daemon=True).start()
        self.sender(logf)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--vid", type=lambda v: int(v, 0), default=0x303A, help="USB vendor id (default Espressif)")
    p.add_argument("--pid", type=lambda v: int(v, 0), default=0x1001, help="USB product id (default USB-Serial/JTAG)")
    p.add_argument("--serial", help="USB serial number (optional)")
    p.add_argument("--fifo", default="/tmp/opencode/cmd.fifo", help="command FIFO path")
    p.add_argument("--log", default="/tmp/opencode/device.log", help="device log path")
    args = p.parse_args()
    UsjHost(args.vid, args.pid, args.serial, args.fifo, args.log).run()


if __name__ == "__main__":
    main()
