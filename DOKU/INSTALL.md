# Installation und Bauen

Kurzanleitung fuer einen frischen Klon. Hintergruende (Build-Skripte,
Versionierung, Konventionen) stehen in [Development.md](Development.md).

## Voraussetzungen

| Werkzeug | Wofuer |
|---|---|
| PlatformIO (Core, z. B. `pip install platformio`) | Firmware-Build; zieht `espressif32@6.13.0` mit ESP-IDF 5.5 selbst |
| Python 3 | PlatformIO-Pre/Post-Skripte unter `tools/` |
| gcc, make | Host-Tests unter `test/host/` |
| cmake (>= 3.20), ninja, g++ (C++20) | Drucksimulator `simulator/` |
| `libboost-system-dev libssl-dev nlohmann-json3-dev catch2` | Simulator (wie `fountainer_client_framework`) |
| docker (optional) | nur fuer `tools/vendor_duktape.sh` (Duktape neu erzeugen) |

Board: ESP32-S3-DevKitC-1 (16 MB Flash) oder die Fountainer-Platine, per
USB angeschlossen (Konsole USB-Serial-JTAG).

## Abhaengigkeiten

- ESP-IDF und `espressif/esp_websocket_client` laedt PlatformIO bzw. der
  IDF Component Manager beim ersten Build (`managed_components/`,
  git-ignoriert).
- Duktape 2.7.0 ist eingecheckt (`src/components/scripting/duktape/`, MIT).
- Der Simulator braucht `fountainer_client_framework` als Schwester-Checkout
  (`../fountainer_client_framework`, ueberschreibbar mit
  `-DFOUNTAINER_FRAMEWORK_DIR=...`).

## Secrets und Platzhalter

Keine echten Schluessel im Repository. Ohne sie baut die Firmware trotzdem:

| Eingabe (git-ignoriert) | Ohne echte Daten |
|---|---|
| `src/network/network.json` (WLAN, Server) | wird beim ersten Build aus `network.json.example` kopiert; danach eigene Werte eintragen oder zur Laufzeit ueber die `Network_*`-Datenpunkte setzen |
| `src/network/certs/` (`ca.crt.pem`, `client.crt.pem`, `client.key.pem`) | fehlt -> Warnung, die Firmware faellt auf unverschluesseltes `ws://` zurueck (nur Labor) |
| OTA-Signierschluessel `../DO_NOT_COMMIT/CA/ota_signing/ota_signing_key.pem` | fehlt -> Image bleibt unsigniert (Warnung); signierte Geraete lehnen es per OTA ab |

Die Umgebung `esp32s3_prod` bricht ohne CA-Zertifikat und ohne Signierschluessel
bewusst ab. Aufbau der PKI und Ausstellen der Zertifikate:
[Zertifikate.md](Zertifikate.md).

## Bauen

```bash
pio run -e esp32s3_ota          # signiertes OTA-Image
./build.sh --no-hw              # Host-Tests + OTA-Image + Simulator, ohne Devkit
```

`build.sh` legt das Image als `binary/fountain-<version>.bin` ab und prueft
die eingebettete Version gegen `version.txt` (siehe
[Development.md](Development.md) §4).

## Umgebungen

| Env | Zweck |
|---|---|
| `esp32s3` | Entwicklung per USB (Flashen, Monitor) |
| `esp32s3_ota` | OTA-Image fuer den Server |
| `esp32s3_test` | wie oben plus On-Target-Selbsttest (`-DFW_SELFTEST=1`), nie fuer Produktion |
| `esp32s3_prod` | Serienfertigung: ein Image fuer alle Geraete, Identitaet aus der factory-Partition; ueber `tools/build_release.py` |

## Build ausserhalb des Quellbaums

Liegt der Checkout auf einem Laufwerk ohne Ausfuehrungsrecht (z. B. CIFS mit
`noexec`) oder soll er sauber bleiben:

```bash
export PLATFORMIO_WORKSPACE_DIR=~/.cache/fountainer_build/firmware/pio   # statt .pio/
export FOUNTAINER_BUILD_DIR=~/.cache/fountainer_build/firmware          # Host-Tests, Simulator
export TMPDIR=~/.cache/fountainer_build/firmware/tmp                    # test/host/run.sh
bash build.sh --no-hw
```

`build.sh` beachtet `PLATFORMIO_WORKSPACE_DIR`/`PLATFORMIO_BUILD_DIR`.
`flash.sh` und `tools/build_release.py` erwarten das Image noch unter `.pio/build/`.

## sdkconfig

`sdkconfig.defaults` ist die einzige Quelle. Die erzeugten
`sdkconfig.esp32s3*` werden nur neu angelegt, wenn sie fehlen; nach einer
Aenderung der Defaults also `rm sdkconfig.esp32s3*`.
