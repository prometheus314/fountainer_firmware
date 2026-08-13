#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
"""build_release.py — baut den gemeinsamen, signierten Release-Build
(serienfertigung.md §15): ein firmware.bin fuer alle Geraete eines Releases.

    python3 tools/build_release.py [--env esp32s3_prod] [--allow-dirty]

Ergebnis: dist/<version>/release/{firmware.bin, bootloader.bin, partitions.bin,
ota_data_initial.bin, sha256.txt, build_manifest.json}.

SCHUTZREGEL: schreibt AUSSCHLIESSLICH nach dist/ — niemals nach
../fountainer_server/FIRMWARE_UPDATES (der Server bietet das globale "latest"
JEDEM Geraet an; ein Test-Image dort ginge per OTA auf das Betriebsgeraet).
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path

FW_ROOT = Path(__file__).resolve().parent.parent
PIO = Path.home() / ".platformio" / "penv" / "bin" / "pio"
PENV_PY = Path.home() / ".platformio" / "penv" / "bin" / "python"
ESPSECURE = Path.home() / ".platformio" / "packages" / "tool-esptoolpy" / "espsecure.py"


def run(cmd, **kw):
    """Kommando ausgeben und ausfuehren; ein Fehler bricht ab (CalledProcessError)."""
    print("+", " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def pio_build_root() -> Path:
    """Build-Wurzel von PlatformIO: PLATFORMIO_BUILD_DIR, sonst
    <PLATFORMIO_WORKSPACE_DIR>/build, sonst .pio/build im Projekt (wie build.sh)."""
    if os.environ.get("PLATFORMIO_BUILD_DIR"):
        return Path(os.environ["PLATFORMIO_BUILD_DIR"])
    if os.environ.get("PLATFORMIO_WORKSPACE_DIR"):
        return Path(os.environ["PLATFORMIO_WORKSPACE_DIR"]) / "build"
    return FW_ROOT / ".pio" / "build"


def embedded_version(bin_path: Path) -> str:
    """esp_app_desc_t.version: 32 Bytes ab Offset 48 (0x30)."""
    with open(bin_path, "rb") as f:
        f.seek(48)
        return f.read(32).rstrip(b"\0").decode(errors="replace")


def sha256(path: Path) -> str:
    """SHA-256 der Datei als Hex-String (blockweise gelesen)."""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    """Release bauen, Version und Signatur pruefen, Artefakte nach dist/ kopieren."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--env", default="esp32s3_prod")
    ap.add_argument("--allow-dirty", action="store_true",
                    help="Build trotz uncommitteter Aenderungen (wird im Manifest vermerkt)")
    args = ap.parse_args()

    version = (FW_ROOT / "version.txt").read_text().strip()
    if not version:
        sys.exit("FEHLER: version.txt ist leer")

    dirty = subprocess.run(["git", "-C", str(FW_ROOT), "status", "--porcelain"],
                           capture_output=True, text=True).stdout.strip()
    if dirty and not args.allow_dirty:
        sys.exit("FEHLER: Working tree enthaelt uncommittete Aenderungen.\n"
                 "Produktions-Build abgebrochen (--allow-dirty zum Erzwingen).")
    git_sha = subprocess.run(["git", "-C", str(FW_ROOT), "rev-parse", "--short", "HEAD"],
                             capture_output=True, text=True).stdout.strip() or "nogit"
    if dirty:
        git_sha += "-dirty"

    # Build-Version EINMAL pro Release pinnen (§4): alle Geraete identisch.
    build_version = int(time.time() * 1000)
    env = dict(os.environ,
               FOUNTAINER_BUILD_VERSION=str(build_version),
               FOUNTAINER_BUILD_PROFILE="production")

    build_dir = pio_build_root() / args.env
    fw_bin = build_dir / "firmware.bin"

    run([PIO, "run", "-e", args.env], cwd=FW_ROOT, env=env)

    # Versions-Guard (CMake liest version.txt nur zur Configure-Zeit; PlatformIO
    # reconfiguriert nicht zuverlaessig — Guard wie build.sh:26-44).
    if embedded_version(fw_bin) != version:
        print(f"Versions-Guard: Image traegt {embedded_version(fw_bin)!r}, "
              f"erwartet {version!r} -> clean rebuild")
        run([PIO, "run", "-e", args.env, "--target", "clean"], cwd=FW_ROOT)
        run([PIO, "run", "-e", args.env], cwd=FW_ROOT, env=env)
        if embedded_version(fw_bin) != version:
            sys.exit("FEHLER: Version im Image stimmt auch nach clean rebuild nicht")

    # Signatur-Pflicht (sign_firmware.py bricht bei esp32s3_prod ohnehin ab,
    # das hier ist Guertel+Hosentraeger).
    sig = subprocess.run([str(PENV_PY), str(ESPSECURE), "signature_info_v2", str(fw_bin)],
                         capture_output=True, text=True)
    if sig.returncode != 0:
        sys.exit(f"FEHLER: firmware.bin traegt keinen gueltigen Signaturblock:\n{sig.stdout}{sig.stderr}")

    # Artefakte einsammeln — flash_device.py haengt nie am Build-Verzeichnis.
    dist = FW_ROOT / "dist" / version / "release"
    assert "FIRMWARE_UPDATES" not in str(dist.resolve()), "Schutzregel 1 verletzt"
    dist.mkdir(parents=True, exist_ok=True)
    artifacts = {}
    for name in ("firmware.bin", "bootloader.bin", "partitions.bin", "ota_data_initial.bin"):
        src = build_dir / name
        if not src.exists():
            sys.exit(f"FEHLER: {src} fehlt")
        (dist / name).write_bytes(src.read_bytes())
        artifacts[name] = sha256(dist / name)
    # Flash-Parameter fuer die Produktionsstation mitnehmen.
    flasher_args = build_dir / "flasher_args.json"
    flash_cfg = {}
    if flasher_args.exists():
        (dist / "flasher_args.json").write_bytes(flasher_args.read_bytes())
        fa = json.loads(flasher_args.read_text())
        flash_cfg = fa.get("flash_settings", {})

    idf_version = "unknown"
    pdesc = build_dir / "project_description.json"
    if pdesc.exists():
        idf_version = json.loads(pdesc.read_text()).get("idf_version", "unknown")
    pio_version = subprocess.run([str(PIO), "--version"], capture_output=True,
                                 text=True).stdout.strip()

    manifest = {
        "firmware_version": version,
        "build_version": build_version,
        "git_commit": git_sha,
        "environment": args.env,
        "profile": "production",
        "dirty_build": bool(dirty),
        "firmware": {"file": "firmware.bin", "sha256": artifacts["firmware.bin"]},
        "artifacts": artifacts,
        "flash_settings": flash_cfg,
        "toolchain": {
            "platformio": pio_version,
            "esp_idf": idf_version,
            "python": sys.version.split()[0],
        },
    }
    (dist / "build_manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (dist / "sha256.txt").write_text(
        "".join(f"{h}  {n}\n" for n, h in sorted(artifacts.items())))

    print(f"\nRelease {version} (build {build_version}, git {git_sha}) -> {dist}")


if __name__ == "__main__":
    main()
