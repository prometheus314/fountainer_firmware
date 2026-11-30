# Fountainer Firmware

## Project Overview

Firmware fuer die vernetzte, druckgeregelte Steuerung einer Brunnenpumpe auf
dem ESP32-S3. Gegenstelle ist der
[Fountainer-Server](https://github.com/prometheus314/fountainer_server).

## Features

- Druckregelung der Pumpe mit Trockenlauf-, Ueberdruck- und Sensorfehler-Schutz
- Verschluesselte Server-Anbindung (WSS, mTLS, HMAC-signierte Steuernachrichten)
- Signierte OTA-Updates mit zwei App-Slots
- JavaScript-Scripte (Duktape), lokale Web-UI, lokaler Wartungszugang, CANopen
- Logging mit Flash-Log, 1-Hz-Druckhistorie, Watchdog mit gestufter Wiederherstellung

## Hardware Requirements

Zielhardware ist die Fountainer-24-V-Platine aus dem Projekt
[fountainer_hw_24v](https://github.com/prometheus314/fountainer_hw_24v)
(ESP32-S3 mit 16 MB Flash, Hutschienengehaeuse): Drucksensor 0-5 V ueber
ADS1115 (I2C), Pumpenausgang ueber Solid-State-Relais, CAN-Transceiver
TJA1051, zwei Status-LEDs. Zum Entwickeln und fuer den Selbsttest laeuft die
Firmware auch auf einem ESP32-S3-DevKitC-1 (16 MB Flash).
Details: [DOKU/Hardware.md](DOKU/Hardware.md).

## Pin Configuration

| Funktion | 24-V-Platine (HW2.x) | DevKitC-1 |
|---|---|---|
| Pumpenrelais (SSR, LEDC-PWM) | GPIO 7 | GPIO 5 |
| I2C SDA / SCL (ADS1115) | GPIO 17 / 18 | GPIO 8 / 7 |
| CAN TX / RX / Silent | GPIO 5 / 4 / 21 | – |
| Status-LED rot / gruen | GPIO 15 / 16 | – |
| Konsole | UART0, GPIO 43 / 44 | USB-Serial-JTAG |

Definiert in `src/device/hal.c`; die Pinbelegung wird zur Laufzeit ueber
`hw_rev` aus den Factory-Daten gewaehlt (`HW2...` = Platine, sonst DevKit).

## Software Requirements

PlatformIO (`espressif32@6.13.0`, ESP-IDF 5.5), Python 3, gcc/make fuer die
Host-Tests; fuer den Simulator zusaetzlich cmake, ninja, g++ (C++20), Boost,
OpenSSL, nlohmann-json, Catch2. Details: [DOKU/INSTALL.md](DOKU/INSTALL.md).

## Getting Started

```bash
pio run -e esp32s3 -t upload && pio device monitor   # bauen, per USB flashen, Konsole
```

Ohne eigene Secrets entsteht ein unsigniertes Labor-Image; WLAN und Server
stehen in `src/network/network.json` (wird beim ersten Build aus der Vorlage
kopiert). Flashen, OTA und Fertigung: [DOKU/DEPLOYMENT.md](DOKU/DEPLOYMENT.md).

## Build Instructions

```bash
pio run -e esp32s3_ota     # Firmware bauen
./build.sh --no-hw         # Host-Tests + signiertes OTA-Image + Simulator-Tests
bash test/host/run.sh      # nur Host-Tests
```

Umgebungen: `esp32s3` (USB), `esp32s3_ota`, `esp32s3_prod` (verlangt CA und
Signierschluessel), `esp32s3_test` (Selbsttest). Tests: [DOKU/TESTS.md](DOKU/TESTS.md).

## Firmware Architecture

ESP-IDF/FreeRTOS-Anwendung in `src/`: `main` (Start, Verdrahtung), `core` und
`device` (Regelschleife `pump_task`, Zustandsautomat, HAL), `network` (WLAN,
Protokoll, OTA, lokaler Server), `components` (Datenpunkte, Events, Logging,
Watchdog, Protokoll-Client, CANopen, Scripting, Web-UI). Diagramme (C4) und
Einstiegspunkte: [DOKU/architecture](DOKU/architecture),
[DOKU/ORIENTIERUNG.md](DOKU/ORIENTIERUNG.md).

## Communication Interfaces

| Schnittstelle | Zweck |
|---|---|
| WLAN, WSS + mTLS zum Server | Datenpunkte, Kommandos, Logs, OTA ([Protokoll](DOKU/Protocol_Reference.md)) |
| Lokaler WSS-Server, Port 4443 | Wartungszugang im LAN |
| HTTP, Port 80 | Web-UI ([WebUI](DOKU/WebUI.md)) |
| CAN (TWAI), Standard 250 kbit/s, Node-ID 3 | CANopen-Slave ([CANopen](DOKU/CANopen.md)) |
| USB-Serial-JTAG / UART0, 115200 Baud | Konsole, Flashen |

## Memory Layout

16 MB Flash, [`partitions.csv`](partitions.csv):

| Partition | Offset | Groesse | Inhalt |
|---|---|---|---|
| `nvs` | 0x9000 | 24 KiB | Einstellungen |
| `otadata` / `phy_init` | 0xF000 / 0x11000 | 8 / 4 KiB | OTA-Auswahl, PHY-Daten |
| `ota_0` / `ota_1` | 0x20000 / 0x7A0000 | je 7,5 MiB | App-Slots |
| `logstore` | 0xF20000 | 128 KiB | Flash-Log |
| `factory` | 0xF40000 | 64 KiB | Factory-Daten (Identitaet, Schluessel) |
| `script` | 0xF50000 | 64 KiB | Script-Speicher |

## Versioning

`MAJOR.MINOR.PATCH` in [`version.txt`](version.txt); der Build
bettet die Version ins Image ein, der Server vergleicht sie fuer OTA.
Details: [DOKU/Development.md](DOKU/Development.md).

## Licence

Apache License 2.0, siehe [LICENSE](LICENSE). Drittkomponenten (u. a. Duktape,
MIT) und Namensrechte: [NOTICE](NOTICE).

## Maintainers

Melowsyne Unipessoal Lda – Sascha G. Eurich
([prometheus314](https://github.com/prometheus314)).
Weitere Dokumentation: [DOKU/README.md](DOKU/README.md).
