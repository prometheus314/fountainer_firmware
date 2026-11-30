# Hardware — Wiring, Sensors, Calibration

Target: the **Fountainer 24 V board** from the
[fountainer_hw_24v](https://github.com/prometheus314/fountainer_hw_24v)
project (ESP32-S3-WROOM-1U-N16R8, 16 MB flash, DIN-rail enclosure). Schematic,
layout and the circuit design notes live there; this document describes how
the firmware drives the board.

All direct hardware access is encapsulated in `src/device/hal.{c,h}`
(pattern: every function returns `bool`, `true` = ok); the status LEDs have
their own module `src/device/status_led.{c,h}`.

## 1. Pin assignment

Pin map `s_stPinsHw2` in `src/device/hal.c`, selected at runtime when the
factory `hw_rev` starts with `HW2`. Net names as in the KiCad schematic.

| GPIO | Net | Function | Notes |
|---|---|---|---|
| 7 | `SSR_SIG` | pump output | gate of Q1 (low-side switch of X2), LEDC PWM; R19 pulls the gate low while the pin floats during boot |
| 17 | `ADS1115IDGS_SDA` | I2C SDA → ADS1115 | 10 kΩ pull-up on the board |
| 18 | `ADS1115IDGS_SCL` | I2C SCL → ADS1115 | 10 kΩ pull-up on the board |
| 15 | `led_config_red` | status LED D6 (red) | active low |
| 16 | `led_config_green` | status LED D5 (green) | active low |
| 5 | `CAN_TX` | → TJA1051T/3 TXD | TWAI controller |
| 4 | `CAN_RX` | ← TJA1051T/3 RXD | push-pull output of the transceiver — never driven |
| 21 | `CAN_PWDN` | → TJA1051T/3 S | HIGH = silent (boot default), LOW = normal (`hal_can_standby_set`) |
| 43 / 44 | `TX_CP2102N` / `RX_CP2102N` | UART0 console via CP2102N (J1, USB-C) | the only console on this board |
| 39–42 | `JTCK` … `JTMS` | JTAG pad field J4 | not touched by the firmware |

Connectors: X3 24 V supply, X2 SSR control output, J2 pressure sensor
(5 V supply, 0–5 V signal, GND), J3 CAN (CANH/CANL), J1 USB-C, J4 JTAG.

GPIOs without a function on this board (among them the unrouted IO6) are
driven HIGH at boot (`unused_pins_park_high`) so that no input floats.
Strapping pins (0, 3, 45, 46) and the flash/PSRAM pins (35–37 on the N16R8
module) stay at their reset defaults.

### Development kit

For development and the on-target self-test the same image runs on an
ESP32-S3-DevKitC-1 (16 MB flash, console on USB-Serial-JTAG). Without factory
data or with any other `hw_rev` the firmware uses the pin map `s_stPinsHw1`:
SSR on GPIO 5, I2C SDA / SCL on GPIO 8 / 7, ADS1115 input without divider,
no status LEDs, no CAN transceiver (`hal_can_available()` is false).

## 2. Pressure sensor path

The line-pressure sensor is a **0–5 V** analog transducer (original full
scale 500 PSI = 34.47 bar) on connector J2, read through an **ADS1115**
16-bit ADC on the I2C bus (address 0x48, input AIN0) — not the ESP32's
internal ADC.

Signal chain on the board: J2 → TVS1 → FB1 → R17 (10 kΩ) → R20 (15 kΩ) to
GND, C25–C27 and the clamp D11 → AIN0. The divider R17/R20 scales the signal
by 0.6 (5 V → 3.0 V) because the ADS1115 runs from 3.3 V; the firmware
divides by the same factor (`flSensorVdiv` in the pin map) before applying
the sensor curve. The input filter has a time constant of about 67 ms, so a
pressure step is fully visible after roughly 0.3 s.

ADC configuration: single-shot, AIN0 against GND, PGA ±4.096 V, 250 SPS.
Every reading is a burst of four conversions; the lowest and the highest are
dropped and the middle two averaged.

Conversion (`hal_pressure_read`, which returns mV and bar from one burst):

```
bar = clamp((V − 0.5 V) / 4.0 V × range) × scale + offset
```

The curve is **runtime-calibratable** via datapoints — no reflash:

| Datapoint | Meaning | Default |
|---|---|---|
| `Fon_Sensor_Range_Bar` | full-scale range | 34.47 bar (500 PSI) |
| `Fon_Sensor_Scale` | multiplicative correction | 1.0 |
| `Fon_Sensor_Offset` | additive correction (mbar) | 0 |

`pump_task` re-applies the calibration from the datapoints once per second
(`hal_pressure_calibration_set`), so a `dp_write` takes effect immediately.

**Wiring diagnostics:** the spread of each burst
(max − min, in sensor-mV) is exposed as `hal_pressure_noise_mv_get()` and
reported via the `Fon_Sensor_Noise_mV` datapoint — an early indicator of
grounding or cabling problems. Read errors count into
`Fon_Sensor_Err_Count`; the raw pin voltage is visible as
`Fon_Sensor_Voltage_mV`.

## 3. Pump relay

The pump (1 kW) is switched by an external solid-state relay on connector
X2. The board switches only the 24 V control signal of that relay: GPIO 7
(`SSR_SIG`) drives the gate of the low-side MOSFET Q1 through R18; R19 keeps
the gate low while the ESP32 starts, D7 clamps the turn-off spike of the
control line. The pin is driven through the LEDC peripheral (1 kHz, 10 bit;
on = full duty, off = 0). Only `pump_task` commands the relay in normal operation
(`hal_relay_set/get`); the watchdog's pre-reboot hook forces it **OFF**
before any escalated reboot, and `main_init` failure paths do the same —
the pump never stays energized through a firmware restart.

## 4. Status LEDs

Two LEDs (D6 red, D5 green), both active low (`status_led.c`):

- power-on: red and green light for 5 s, then off
- pump output switched on: green blinks once per second
- otherwise: green is lit while the server session is up, off without one

## 5. CAN

TJA1051T/3 transceiver (3.3 V logic levels through its VIO pin) on the TWAI
controller, bus on J3 with common-mode choke FL3 and ESD clamp NUP2105;
120 Ω termination R24 via DIP switch S3. The transceiver stays in silent
mode (`CAN_PWDN` high) until the CANopen slave is enabled. Protocol and
object dictionary: [CANopen.md](CANopen.md).

## 6. On-chip peripherals

- **Internal temperature sensor** (`hal_internal_temp_read`) →
  `System_Temperature`.
- **Naming note:** the HAL entry point is `hal_setup()`, not `hal_init()` —
  the latter collides with a global symbol in the ESP-IDF Wi-Fi blob
  (`libpp.a`).

## 7. Flash layout

`partitions.csv` (16 MB):

| Partition | Offset | Size | Purpose |
|---|---|---|---|
| `nvs` | 0x9000 | 24 K | config datapoints, network config, trial flag |
| `otadata` | 0xf000 | 8 K | active-slot record (A/B OTA) |
| `phy_init` | 0x11000 | 4 K | RF calibration |
| `ota_0` | 0x20000 | 7.5 M | firmware slot A |
| `ota_1` | 0x7a0000 | 7.5 M | firmware slot B |
| `logstore` | 0xf20000 | 128 K | persistent WARN/ERROR log tier (2×64 K slots, runtime-detected) |
| `factory` | 0xf40000 | 64 K | device identity and `hw_rev`, written by the production station |
| `script` | 0xf50000 | 64 K | user script ([Scripting.md](Scripting.md)) |

The bootloader and partition table are **not** OTA-updatable by design —
changing them requires USB.
