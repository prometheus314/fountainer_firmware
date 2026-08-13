#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
"""flash_device.py — Produktions-Flashen eines Geraets (serienfertigung.md §21).

    python3 tools/flash_device.py --serial FNT-000001 --port /dev/ttyACM0 \
        [--version <x.y.z>] [--erase-all]

Schreibt Bootloader, Partitionstabelle, otadata, Firmware und die
geraetespezifische factory.bin aus dist/ (nie aus dem Build-Verzeichnis).
--port ist Pflicht (keine Auto-Erkennung — Fehlgriff-Schutz: es darf nur das
Produktions-/Testgeraet am angegebenen Port geflasht werden, niemals ein
Geraet im Feld). Status-Uebergang: provisioned/flashed/failed -> flashed.
"""
import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

FW_ROOT = Path(__file__).resolve().parent.parent
DEVICES_JSON = FW_ROOT / "production" / "devices.json"
PENV_PY = Path.home() / ".platformio" / "penv" / "bin" / "python"
ESPTOOL = Path.home() / ".platformio" / "packages" / "tool-esptoolpy" / "esptool.py"

# Offsets: Bootloader/Tabelle/otadata wie flasher_args.json des Builds;
# factory @0xF40000 = partitions.csv-Zeile "factory".
FLASH_MAP = [
    ("0x0", "bootloader.bin"),
    ("0x8000", "partitions.bin"),
    ("0xf000", "ota_data_initial.bin"),
    ("0x20000", "firmware.bin"),
]
FACTORY_OFFSET = "0xf40000"


def sha256(path: Path) -> str:
    """SHA-256 der Datei als Hex-String."""
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    """Artefakte gegen die Manifeste pruefen, flashen, Status auf flashed setzen."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", required=True)
    ap.add_argument("--port", required=True)
    ap.add_argument("--version", default=None)
    ap.add_argument("--erase-all", action="store_true",
                    help="Chip vorher komplett loeschen (fabrikneue Geraete)")
    args = ap.parse_args()

    version = args.version or (FW_ROOT / "version.txt").read_text().strip()
    release = FW_ROOT / "dist" / version / "release"
    devdir = FW_ROOT / "dist" / version / "devices" / args.serial
    factory_bin = devdir / "factory.bin"

    with open(DEVICES_JSON) as f:
        db = json.load(f)
    rec = next((d for d in db["devices"] if d["serial"] == args.serial), None)
    if rec is None:
        sys.exit(f"FEHLER: {args.serial} nicht in {DEVICES_JSON}")
    status = rec["manufacturing"]["status"]
    if status not in ("provisioned", "flashed", "failed"):
        sys.exit(f"FEHLER: Status {status!r} — erwartet provisioned/flashed/failed")

    build_manifest = json.loads((release / "build_manifest.json").read_text())
    mm = json.loads((devdir / "manufacturing_manifest.json").read_text())
    # Artefakte gegen die Manifeste pruefen — geflasht wird nur Verifiziertes.
    for name, want in build_manifest["artifacts"].items():
        got = sha256(release / name)
        if got != want:
            sys.exit(f"FEHLER: SHA256-Mismatch {name}: {got} != {want}")
    if sha256(factory_bin) != mm["images"]["factory_sha256"]:
        sys.exit("FEHLER: SHA256-Mismatch factory.bin")
    if mm["firmware"]["build"] != build_manifest["build_version"]:
        sys.exit("FEHLER: manufacturing_manifest gehoert zu anderem Release-Build")

    fs = build_manifest.get("flash_settings", {})
    # default_reset: esptool beherrscht den Bootloader-Eintritt ueber
    # USB-Serial-JTAG selbst (verifiziert am Testbed); haengt die Sequenz,
    # hilft manuell BOOT halten + RESET (dann ist no_reset egal).
    cmd = [str(PENV_PY), str(ESPTOOL), "--chip", "esp32s3",
           "--port", args.port, "--baud", "460800",
           "--before", "default_reset", "--after", "hard_reset"]
    if args.erase_all:
        print("Loesche kompletten Flash ...")
        subprocess.run(cmd + ["erase_flash"], check=True)
    write = cmd + ["write_flash",
                   "--flash_mode", fs.get("flash_mode", "dio"),
                   "--flash_freq", fs.get("flash_freq", "80m"),
                   "--flash_size", fs.get("flash_size", "16MB")]
    for off, name in FLASH_MAP:
        write += [off, str(release / name)]
    write += [FACTORY_OFFSET, str(factory_bin)]
    print("+", " ".join(write[2:]))
    subprocess.run(write, check=True)

    rec["manufacturing"]["status"] = "flashed"
    rec["manufacturing"]["firmware_version"] = build_manifest["firmware_version"]
    rec["manufacturing"]["build_version"] = build_manifest["build_version"]
    tmp = DEVICES_JSON.with_suffix(".json.tmp")
    with open(tmp, "w") as f:
        json.dump(db, f, indent=2, ensure_ascii=False)
        f.write("\n")
    tmp.replace(DEVICES_JSON)
    print(f"{args.serial} geflasht (fw {build_manifest['firmware_version']}, "
          f"build {build_manifest['build_version']}) — weiter mit verify_device.py")


if __name__ == "__main__":
    main()
