#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
"""register_server_devices.py — traegt ein Produktionsgeraet in die
Geraete-Registry des fountainer_server ein (devices.json).

    python3 tools/register_server_devices.py --serial FNT-000001

Strikt additiv: existierende Eintraege (insbesondere das Betriebsgeraet
esp32-a1b2c3d4e5f6) werden NIEMALS veraendert; eine bereits registrierte
device_id fuehrt zum Abbruch. Die Registry wird nur beim Serverstart
gelesen -> danach Server neu starten (bash stop.sh && bash start.sh).
"""
import argparse
import json
import sys
from pathlib import Path

FW_ROOT = Path(__file__).resolve().parent.parent
DEVICES_JSON = FW_ROOT / "production" / "devices.json"


def main():
    """Geraet aus production/devices.json in die Server-Registry eintragen."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", required=True, help="FNT-Label, z. B. FNT-000001")
    ap.add_argument("--server-repo", default="../fountainer_server")
    args = ap.parse_args()

    with open(DEVICES_JSON) as f:
        db = json.load(f)
    rec = next((d for d in db["devices"] if d["serial"] == args.serial), None)
    if rec is None:
        sys.exit(f"FEHLER: {args.serial} nicht in {DEVICES_JSON}")

    secrets_root = FW_ROOT / db["defaults"]["secrets_root"]
    hmac_hex = (secrets_root / rec["security"]["hmac_key"]).read_text().strip()
    if len(bytes.fromhex(hmac_hex)) != 32:
        sys.exit("FEHLER: hmac.key ist kein 32-Byte-Hex-Key")

    srv_json = (FW_ROOT / args.server_repo / "devices.json").resolve()
    with open(srv_json) as f:
        registry = json.load(f)

    device_id = rec["device_id"]
    if device_id in registry:
        sys.exit(f"FEHLER: {device_id} ist bereits in {srv_json} registriert — "
                 f"Eintraege werden niemals ueberschrieben")

    registry[device_id] = {
        "serial": f"{int(rec['serial_u64'], 16):016X}",
        "bearer_token": rec["security"]["bearer_token"],
        "auth_keys": {rec["security"]["hmac_key_id"]: hmac_hex},
    }

    tmp = srv_json.with_suffix(".json.tmp")
    with open(tmp, "w") as f:
        json.dump(registry, f, indent=2)
        f.write("\n")
    tmp.replace(srv_json)

    print(f"registriert: {device_id} (serial {registry[device_id]['serial']}) in {srv_json}")
    print("Neustart noetig: cd ../fountainer_server && bash stop.sh && bash start.sh")
    print("(Das Betriebsgeraet faellt dabei ~15 s offline und verbindet sich neu —")
    print(" vor weiteren Schritten im Admin-Web pruefen, dass es wieder online ist.)")


if __name__ == "__main__":
    main()
