# Fountainer Firmware

> AI-assisted project: code, tests and documentation were developed with the help of AI tools.

[![CI](https://github.com/prometheus314/fountainer_firmware/actions/workflows/ci.yml/badge.svg)](https://github.com/prometheus314/fountainer_firmware/actions/workflows/ci.yml)

## Project Overview

Firmware for the networked, pressure-regulated control of a well pump on the
ESP32-S3. Its counterpart is the
[Fountainer server](https://github.com/prometheus314/fountainer_server).

Branches: `main` is the firmware without scripting; `feature/javascript`
adds JavaScript scripts (Duktape) and the local web UI on top of it.

## Features

- Pressure control of the pump with dry-run, overpressure and sensor-fault protection
- Encrypted server connection (WSS, mTLS, HMAC-signed control messages)
- Signed OTA updates with two app slots
- JavaScript scripts (Duktape), local web UI, local maintenance access, CANopen
- Logging with flash log, 1 Hz pressure history, watchdog with staged recovery

## Hardware Requirements

The target hardware is the Fountainer 24 V board from the project
[fountainer_hw_24v](https://github.com/prometheus314/fountainer_hw_24v)
(ESP32-S3 with 16 MB flash, DIN-rail enclosure): 0-5 V pressure sensor via
ADS1115 (I2C), pump output via solid-state relay, CAN transceiver
TJA1051, two status LEDs. This board (HW2.x) is the only supported
hardware.
Details: [docs/Hardware.md](docs/Hardware.md).

## Pin Configuration

| Function | 24 V board (HW2.x) |
|---|---|
| Pump relay (SSR, LEDC PWM) | GPIO 7 |
| I2C SDA / SCL (ADS1115) | GPIO 17 / 18 |
| CAN TX / RX / Silent | GPIO 5 / 4 / 21 |
| Status LED red / green | GPIO 15 / 16 |
| Console | UART0, GPIO 43 / 44 (CP2102N) |

Defined in `src/device/hal.c` as one fixed pin map; `hw_rev` from the factory
data is reported identity only and does not select pins.

## Software Requirements

PlatformIO (`espressif32@6.13.0`, ESP-IDF 5.5), Python 3, gcc/make for the
host tests; for the simulator additionally cmake, ninja, g++ (C++20), Boost,
OpenSSL, nlohmann-json, Catch2. Details: [docs/INSTALL.md](docs/INSTALL.md).

## Getting Started

```bash
pio run -e esp32s3 -t upload && pio device monitor   # build, flash via USB, console
```

Without your own secrets the result is an unsigned lab image; Wi-Fi and server
are configured in `src/network/network.json` (copied from the template on the
first build). Flashing, OTA and production: [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md).

## Build Instructions

```bash
pio run -e esp32s3_ota     # build the firmware
./build.sh --no-hw         # host tests + signed OTA image + simulator tests
bash test/host/run.sh      # host tests only
```

Environments: `esp32s3` (USB), `esp32s3_ota`, `esp32s3_prod` (requires CA and
signing key), `esp32s3_test` (self-test). Tests: [docs/TESTS.md](docs/TESTS.md).

## Firmware Architecture

ESP-IDF/FreeRTOS application in `src/`: `main` (startup, wiring), `core` and
`device` (control loop `pump_task`, state machine, HAL), `network` (Wi-Fi,
protocol, OTA, local server), `components` (datapoints, events, logging,
watchdog, protocol client, CANopen, scripting, web UI). Diagrams (C4) and
entry points: [docs/architecture](docs/architecture),
[docs/ORIENTATION.md](docs/ORIENTATION.md).

## Communication Interfaces

| Interface | Purpose |
|---|---|
| Wi-Fi, WSS + mTLS to the server | Datapoints, commands, logs, OTA ([protocol](docs/Protocol_Reference.md)) |
| Local WSS server, port 4443 | Maintenance access on the LAN |
| HTTP, port 80 | Web UI ([WebUI](docs/WebUI.md)) |
| CAN (TWAI), default 250 kbit/s, node ID 3 | CANopen slave ([CANopen](docs/CANopen.md)) |
| UART0 via CP2102N (USB-C), 115200 baud | Console, flashing |

## Memory Layout

16 MB flash, [`partitions.csv`](partitions.csv):

| Partition | Offset | Size | Content |
|---|---|---|---|
| `nvs` | 0x9000 | 24 KiB | Settings |
| `otadata` / `phy_init` | 0xF000 / 0x11000 | 8 / 4 KiB | OTA selection, PHY data |
| `ota_0` / `ota_1` | 0x20000 / 0x7A0000 | 7.5 MiB each | App slots |
| `logstore` | 0xF20000 | 128 KiB | Flash log |
| `factory` | 0xF40000 | 64 KiB | Factory data (identity, keys) |
| `script` | 0xF50000 | 64 KiB | Script storage |

## Versioning

`MAJOR.MINOR.PATCH` in [`version.txt`](version.txt); the build
embeds the version in the image, the server compares it for OTA.
Details: [docs/Development.md](docs/Development.md).

## Licence

Apache License 2.0, see [LICENSE](LICENSE). Third-party components (including
Duktape, MIT) and naming rights: [NOTICE](NOTICE).

## Maintainers

Melowsyne Unipessoal Lda – Sascha G. Eurich
([prometheus314](https://github.com/prometheus314)).
Further documentation: [docs/README.md](docs/README.md).
