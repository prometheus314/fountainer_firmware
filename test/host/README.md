# Host Tests (fountainer_firmware)

Logic modules that do not depend on real hardware are tested on a normal
Linux host — **without ESP-IDF, using plain `gcc`**. Both modules under test
are *pure* (no I/O, no FreeRTOS, no datapoint access): inputs go in as
parameters, outputs come back as return values — so **no mocks are needed**
and the real source files are compiled directly.

## `test_pump_manager.c` — pump state machine

Tests the real `src/device/pump_manager.c`. A fake clock and fake pressure
values drive the state machine through the safety-relevant scenarios:

- legacy guarantees: minimum on/off times, dry-run detection (no pressure
  rise → fault), no start above the OFF threshold, AUTO hysteresis
  (start below `Fon_Min_Pressure`, stop at `Fon_Max_Pressure`), maximum
  runtime cutoff;
- newer behavior: pressure-drop confirmation, recovering/lockout handling,
  demand classification (hand/tank/leak-suspect), leak suspicion,
  starts-per-hour guard, fault acknowledgement.

Each step asserts the internal state **and** the relay output **and** the
reportable `Fon_Current_State`.

## `test_link_score.c` — link scorer

Tests the real `src/network/link_score.c` (Link_Robustness_v1): RSSI base
curve, penalty caps, EMA smoothing, and the POOR/GOOD hysteresis (40/55).

## Build & run

```bash
bash test/host/run.sh          # all pure tests + run_datapoints.sh + run_modules.sh
bash test/host/run_modules.sh  # module tests only
```

The pure tests are compiled directly against the real sources (no copies,
no mock include path); the datapoint and module tests add `mocks/` and
cJSON from the PlatformIO IDF package. Binaries go to
`$FOUNTAINER_BUILD_DIR/fw_host` (default `~/.cache/fountainer_build`, the
SHARE mount is noexec). Every runner exits non-zero on the first failure;
`build.sh` runs them all before the firmware build.

## Module tests (`run_modules.sh`)

Modules that touch ESP-IDF (datapoints, HAL, events, NVS, timers) are built
against light **mocks** (`mocks/`: esp_err, esp_timer with a controllable
clock, nvs with an in-memory u8 store and a blob write counter, freertos
semphr as a real pthread mutex, driver/gpio) and **stubs** (`stubs_common.c`:
logging sink with last/previous message, deferred reboot, event manager
with subscriber delivery, HAL relay/pressure/calibration/noise, structured
log emit counters, alerts, pressure history, data store). The shared check
macro is `src/selftest/tcheck.h` (also used by the on-target selftest;
`TCHECK_VERBOSE=1 run_modules.sh` prints every PASS line).

| Test | Unit under test | Covers |
|------|-----------------|--------|
| `test_pump_scenarios.c` | `src/selftest/pump_scenarios.c` + `pump_manager.c` | 13 pressure scenarios with the firmware defaults (normal, fault 1 low flow, fault 2 periodic drop, fault 3 dead pump, pipe break, leak, sensor fail, hand, tank, overpressure, manual timed/unlimited): expected fault, start count, demand class, off threshold, max runtime. The same scenarios run on the devkit. |
| `test_command.c` | `src/device/command.c` | protocol mapping (case-sensitive target_state, duration steps x 30 s, unknown/NULL), execution against pump stubs, result fields, reboot sequence (relay off, then `system_reboot_deferred(800)`), `wd_fault`. |
| `test_network_config.c` | `src/network/network_config.c` + real `datapoints.c` + cJSON | defaults from embedded `network.json` (only when unprovisioned, password never logged), backup/restore with flash-wear skip, `Network_Save` 1..4 and unknown, trial state machine across simulated reboots (arm, trial boot, confirm, timeout rollback, power-loss rollback, marker surfacing). |
| `test_pump_task.c` | `src/device/pump_task.c` + `pump_manager.c` + real `datapoints.c` | init/calibration from datapoints, 1 Hz pressure history, sensor debounce (3 misses -> SENSOR fault, alert, event), fault ack via `Fon_Fault_Ack`, jump filter with re-sync and candidate reset, `Fon_Pressure_Manual/Value` override, `Fon_Pump_Command`, AUTO cycle with min-on, relay failure edges, over-pressure alert hysteresis, sample log rate with/without session and poor link, fault re-alert on reconnect, shutdown. |

**Findings and their status** (see the `BEFUND` comments):

- Jump filter — FIXED 2026-11-07: dropped jump samples used to count against
  `PUMP_SENSOR_FAIL_LIMIT` (3) < `PUMP_JUMP_RESYNC_N` (5), so a real level
  change always latched SENSOR before the re-sync could accept it. Dropped
  jump samples now have their own debounce limit `PUMP_JUMP_FAIL_LIMIT` (8):
  a consistent new level re-syncs after 5 samples without a fault, while
  inconsistent jumping (candidate changes) still latches SENSOR after 8.
- Dry-run reference — REFINED 2026-11-07: `start_bar` is now pulled down to
  the lowest *filtered* pressure seen while running (was: the EMA-lagged
  value at switch-on), so the required rise is measured from the trough. A
  dry pump never raises the pressure from any point, so the guard keeps its
  strength; the margin for dip-and-recover demands grows (hand: reference
  1.640 instead of 1.689 bar).
- Dry-run guard vs. demand bands — OPEN (operator decision): the hand band
  (1.7–2.0 bar) and the tank band (1.2–1.6 bar) lie *below* the ON
  threshold (2.0 bar). A demand whose plateau sits just below ON (scenario
  `hand-shallow`: trough 1.754, plateau 1.85, rise 0.096 < 0.1 bar) or a tank
  fill whose pressure falls monotonically onto the tank plateau (scenario
  `tank`) never rises by `Fon_Dry_Run_Min_Rise` and latches DRY_RUN after
  30 s. From the pressure alone this is indistinguishable from "dry pump,
  tap closed at that pressure"; suspending the guard inside a band would
  mean running dry until `Fon_Max_On_Time` (5 min). Both scenarios assert
  the current behaviour. Remedies are configuration, not firmware:
  `Fon_Dry_Run_Min_Rise` 0.05 bar (hand-shallow passes), a hand band
  further below ON, or `Fon_Dry_Run_Detect_Time` longer than a tank fill.
  `PS_TRACE=<scenario>` (host only) prints a 1 Hz trace of raw/filtered
  pressure, the dry-run reference and the state to stderr.

## Further runners

`run.sh` also calls three runners that cover the remaining layers. Each
brings its own mock directory, which is searched before `mocks/`:

| Runner | Mocks | Units under test |
|--------|-------|------------------|
| `run_device.sh` | `mocks_device/` | `hal.c` (both pin maps), `onewire_am2302.c`, `status_led.c`, `task_measure.c`, `canopen_task.c` behind a TWAI mock, `data_store.c`, `debug.c`, `system.c`, `power_mgmt.c`, task and watchdog tables, further `pump_manager`/`command` edge cases |
| `run_network.sh` | `mocks_network/` | local maintenance server (`local_server.c`, `local_protocol.c`, rate limit, buffer pool), `task_com.c`, `ota_task.c`, `wlan_com.c`, `link_quality.c`, `net_utils.c` |
| `run_components.sh` | `mocks_components/` | `event_manager`, `task_manager`, `app_watchdog`, `logging_core`/`_bridge`/`_flash`, `pressure_history`, `factory_config`, datapoint NVS persistence, further `co_core` edge cases |

Protocol host tests (golden HMAC vector, envelope, authentication, message
bodies, session state machine, allocation failures, WebSocket glue, protocol
task) live separately in the component:

```bash
cd src/components/clientside_protocol && ./test/host/run_host_tests.sh
```
