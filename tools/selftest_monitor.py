#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Liest die serielle Konsole des Devkits nach dem Flashen der Test-Firmware
# (env esp32s3_test) und wertet den On-Target-Selbsttest aus:
#   - setzt das Board per DTR/RTS zurueck (USB-Serial-JTAG), damit der Boot
#     mit dem Selbsttest sicher mitgelesen wird
#   - druckt alle "SELFTEST"-Zeilen, bricht bei "SELFTEST PASS|FAIL" ab
#   - Exit 0 = PASS, 1 = FAIL, 2 = Timeout/kein Selbsttest gesehen
#
#   python3 tools/selftest_monitor.py [--port /dev/ttyACM0] [--timeout 120] [--all]
import argparse
import sys
import time

import serial


def reset_board(ser):
    """Board ueber die DTR/RTS-Sequenz neu starten."""
    # Klassische ESP32-Auto-Reset-Sequenz; der USB-Serial-JTAG des S3 wertet
    # DTR/RTS gleichartig aus (so macht es auch esptool fuer den Hard-Reset).
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.rts = False
    time.sleep(0.05)


def main():
    """Konsole mitlesen bis SELFTEST PASS/FAIL oder Timeout; liefert den Exit-Code."""
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--all", action="store_true", help="jede Zeile ausgeben, nicht nur SELFTEST")
    ap.add_argument("--no-reset", action="store_true")
    args = ap.parse_args()

    try:
        ser = serial.Serial(args.port, args.baud, timeout=1)
    except serial.SerialException as e:
        print(f"selftest_monitor: Port {args.port} nicht offen: {e}", file=sys.stderr)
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
        print(f"selftest_monitor: Timeout nach {args.timeout:.0f} s"
              + ("" if saw_boot else " (kein Boot-Log gesehen: Reset per DTR/RTS wirkt nicht?)"),
              file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
