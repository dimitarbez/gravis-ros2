#!/usr/bin/env python3
"""Emulate the Mega line protocol on a PTY and inject bench-test faults."""

import argparse
import errno
import heapq
import json
import os
from pathlib import Path
import pty
import select
import signal
import time
import tty


def faults(path):
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return {}


def reply(line, config):
    if line == "read:battery":
        default = "4.00\r\nBattery Voltage: 12.00"
        if config.get("camera_pwm"):
            default = "CAMERA_PWM_V1\r\n" + default
        return config.get("battery_reply", default)
    if line == "read:dht":
        return config.get("dht_reply", "humidity:53.00%|temperature:22.50c")
    if line.startswith("servo:camera:"):
        return line if config.get("camera_pwm") and config.get("drop_camera_echo") != line else None
    if line.startswith("servo:"):
        _, axis, angle = line.split(":")
        return f"{axis}\r\n{angle}\r\nACK"
    if line.startswith("motor:"):
        return line.removeprefix("motor:") + "\r\nACK"
    return line


def run(args):
    master = None
    pending = []
    received = bytearray()
    reported_low = False
    with args.log.open("w", buffering=1) as log:
        try:
            while True:
                config = faults(args.faults)
                if config.get("disconnect"):
                    if master is not None:
                        os.close(master)
                        master = None
                        args.serial.unlink(missing_ok=True)
                        pending.clear()
                        received.clear()
                        reported_low = False
                    time.sleep(0.03)
                    continue
                if master is None:
                    master, slave = pty.openpty()
                    tty.setraw(slave)
                    target = os.ttyname(slave)
                    os.close(slave)
                    args.serial.unlink(missing_ok=True)
                    args.serial.symlink_to(target)
                    print(f"{args.serial} -> {target}", flush=True)
                if config.get("battery_low") and not reported_low:
                    heapq.heappush(pending, (time.monotonic(), b"BATTERY_LOW\r\n"))
                    reported_low = True
                if pending and pending[0][0] <= time.monotonic():
                    _, data = heapq.heappop(pending)
                    os.write(master, data)
                if not select.select([master], [], [], 0.02)[0]:
                    continue
                try:
                    received.extend(os.read(master, 512))
                except OSError as exc:
                    if exc.errno != errno.EIO:
                        raise
                    time.sleep(0.025)
                    continue
                while b"\n" in received:
                    raw, _, received = received.partition(b"\n")
                    line = raw.rstrip(b"\r").decode("ascii", errors="replace")
                    print(json.dumps({"ns": time.monotonic_ns(), "line": line}), file=log)
                    response = reply(line, config)
                    if response is not None:
                        delay = config.get("telemetry_delay_ms", 0) / 1000 if line.startswith("read:") else 0
                        heapq.heappush(pending, (time.monotonic() + delay, (response + "\r\n").encode()))
        finally:
            args.serial.unlink(missing_ok=True)
            if master is not None:
                os.close(master)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--serial", type=Path, default=Path("/tmp/gravis-fake-mega"))
    parser.add_argument("--faults", type=Path, default=Path("/tmp/gravis-fake-faults.json"))
    parser.add_argument("--log", type=Path, default=Path("/tmp/gravis-fake-commands.jsonl"))
    signal.signal(signal.SIGTERM, lambda *_: raise_interrupt())
    try:
        run(parser.parse_args())
    except KeyboardInterrupt:
        pass


def raise_interrupt():
    raise KeyboardInterrupt


if __name__ == "__main__":
    main()
