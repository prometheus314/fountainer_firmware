#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Reads the board's serial console after flashing the test firmware
# (env esp32s3_test) and evaluates the on-target self-test:
#   - resets the board via DTR/RTS (CP2102N auto-reset circuit) so that the boot with
#     the self-test is captured reliably
#   - prints all "SELFTEST" lines, stops at "SELFTEST PASS|FAIL"
#   - exit 0 = PASS, 1 = FAIL, 2 = timeout/no self-test seen
#
#   python3 tools/selftest_monitor.py [--port /dev/ttyUSB0] [--timeout 120] [--all]
import argparse
import sys
import time

import serial


def reset_board(ser):
    """Restart the board via the DTR/RTS sequence."""
    # Classic ESP32 auto-reset sequence (RTS pulses EN with DTR released;
    # esptool does its hard reset like this too).
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.rts = False
    time.sleep(0.05)


def main():
    """Read the console until SELFTEST PASS/FAIL or timeout; returns the exit code."""
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--all", action="store_true", help="print every line, not only SELFTEST")
    ap.add_argument("--no-reset", action="store_true")
    args = ap.parse_args()

    try:
        ser = serial.Serial(args.port, args.baud, timeout=1)
    except serial.SerialException as e:
        print(f"selftest_monitor: cannot open port {args.port}: {e}", file=sys.stderr)
        return 2
    with ser:
        ser.reset_input_buffer()
        if not args.no_reset:
            reset_board(ser)
        deadline = time.monotonic() + args.timeout
        saw_boot = False
        while time.monotonic() < deadline:
            raw = ser.readline()
            if not raw:
                continue
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            if "rst:" in line or "ESP-ROM" in line:
                saw_boot = True
            if args.all or "SELFTEST" in line:
                print(line, flush=True)
            if "SELFTEST PASS" in line:
                return 0
            if "SELFTEST FAIL" in line:
                return 1
        print(f"selftest_monitor: timeout after {args.timeout:.0f} s"
              + ("" if saw_boot else " (no boot log seen: DTR/RTS reset has no effect?)"),
              file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
