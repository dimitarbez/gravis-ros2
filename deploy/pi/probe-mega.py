#!/usr/bin/env python3
"""Record the initial firmware output and the two telemetry replies."""

import argparse
import fcntl
import os
import select
import termios
import time
import tty


def observe(fd, seconds):
    deadline = time.monotonic() + seconds
    data = bytearray()
    while (remaining := deadline - time.monotonic()) > 0:
        if not select.select([fd], [], [], remaining)[0]:
            break
        data.extend(os.read(fd, 1024))
    return data.decode("ascii", errors="replace").splitlines()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("device")
    args = parser.parse_args()
    fd = os.open(args.device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    exclusive = False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        exclusive = True
        tty.setraw(fd)
        settings = termios.tcgetattr(fd)
        settings[4] = settings[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, settings)
        print("Boot:", observe(fd, 6))
        replies = {}
        for command in ("read:battery", "read:dht"):
            os.write(fd, (command + "\n").encode("ascii"))
            replies[command] = observe(fd, 1)
            print(command, replies[command])
        battery = any(line.startswith("Battery Voltage:") for line in replies["read:battery"])
        dht = any(line.startswith("humidity:") for line in replies["read:dht"])
        return 0 if battery and dht else 1
    finally:
        if exclusive:
            fcntl.ioctl(fd, termios.TIOCNXCL)
        os.close(fd)


if __name__ == "__main__":
    raise SystemExit(main())
