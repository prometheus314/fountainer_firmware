# pressure_sim — pressure simulator for the Fountainer firmware

A Linux command line program on the public API of the
`fountainer_client_framework` that feeds a pressure curve to a **real
test device** over Wi-Fi. The firmware does not use the framework; this is exactly
what the override datapoints `Fon_Pressure_Manual` (BOOL) and
`Fon_Pressure_Value` (F32, bar) are for: with the override set, the written
value replaces the sensor in the control chain (`pump_task.c`, the override is
always "valid" and bypasses the jump filter). Both points are VOLATILE —
a reboot returns to the sensor.

## Structure

| File | Content |
|---|---|
| `pressure_model.hpp` | pure curve model: `step(dt, relay) -> mbar`; smoothstep arcs with the given mean slope, wave, periodic drop, dead system, coast, stuck relay, pipe break, glitch, noise (xorshift, seed) |
| `scenarios.*` | registry: name, behaviour, expected firmware reaction, model parameters |
| `cli.*` | arguments and overrides |
| `pressure_simulator.*` | **the** class of the program: config, client, safety net, RestoreGuards, tick, status line, CSV, dry-run controller |
| `main.cpp` | parse the CLI, `init()` / `run()` / `shutdown()`, SIGINT/SIGTERM -> `stop()` |
| `test/` | Catch2 tests (model, scenarios, CLI) and a dry-run smoke test over all scenarios |

Loop: per tick (default 500 ms) one `dp_write` with `Fon_Pressure_Value`
(every 10 ticks and after every reconnect additionally `Fon_Pressure_Manual=1`);
relay, state, fault and actual pressure come from the framework's poller
(default 1 s, one bundled `dp_read`). Together ~3 requests/s, below the
framework's rate budget (4/s) and the firmware's frame limit.

## Building and testing

```bash
# from fountainer_firmware/: builds host tests, firmware, simulator and runs all tests
bash build.sh

# the simulator only (out-of-tree):
cmake -S simulator -B ~/.cache/fountainer_build/simulator -G Ninja
cmake --build ~/.cache/fountainer_build/simulator
ctest --test-dir ~/.cache/fountainer_build/simulator -R '^sim_' --output-on-failure
```

Dependencies as for the framework (`libboost-system-dev libssl-dev
nlohmann-json3-dev catch2`); the framework is included as a CMake subproject
(`FOUNTAINER_FRAMEWORK_DIR`, default `../../fountainer_client_framework`).

## Usage

```bash
SIM=~/.cache/fountainer_build/simulator/pressure_sim
CFG=../fountainer_client_framework/config/client.esp32-441bf6cef784.json

$SIM --list                                   # all scenarios with behaviour and expectation
$SIM --config $CFG --scenario normal --auto --ack-fault --set-limits 2.0:3.3 --duration 300 --csv normal.csv
$SIM --config $CFG --scenario fault2-periodic-drop --period 30 --drop-to 1500 --hold 10 --rate 500 --auto --ack-fault --set-limits 2.0:3.3
$SIM --config $CFG --scenario fault3-dead --auto --ack-fault
$SIM --dry-run --scenario fault1-lowflow --speed 50 --duration 600 --csv f1.csv   # without device
```

Without `--duration` the simulator runs endlessly; Ctrl-C quits cleanly.

Important options:

- `--auto` | `--manual-on` | `--off`: set the pump mode at start (`set_state`); `Off` is set at the end.
- `--ack-fault`: a latched fault (permanently `SENSOR` on a test device without sensor) is acknowledged after the override is enabled, otherwise the pump never starts.
- `--set-limits MIN:MAX`: `Fon_Min_Pressure`/`Fon_Max_Pressure` in bar for the run; alarm limits are moved along consistently if needed. The baseline is restored at the end.
- `--tick-ms`, `--poll-ms`: write/read period (min. 250 ms because of the rate budget).
- `--csv`: time series `t_s,relay,state,fault,p_sim_mbar,p_dev_mbar,phase,p_filtered_mbar`.
- Model overrides: `--plateau --floor --rate-up --rate-down --rate --noise --period --hold --drop-to --drop-rate --wave-high --coast --break-after --break-to --glitch-period --glitch-len`.
- `--certs-root`, `--secrets-root`: the config names Docker paths (`/certs`, `/secrets`); the default is `../../DO_NOT_COMMIT/{CA,production_secrets}` relative to the config, alternatively `FOUNTAINER_CERTS_ROOT`/`FOUNTAINER_SECRETS_ROOT`.

## Safety

- Without `--force` the simulator accepts only the lab test device `esp32-441bf6cef784`.
- The production pump (`192.168.1.51` / `esp32-a1b2c3d4e5f6`) is **always** rejected, even with `--force`.
- `DatapointRestoreGuard` saves the baseline of the override and threshold points; `shutdown()` (also via the destructor) restores it and sets the pump `Off` if a mode was set. A connection loss at the moment of quitting is reported; after a reboot of the device the VOLATILE points are reset anyway.

## Scenarios

| Name | Behaviour | Expected firmware reaction |
|---|---|---|
| `normal` | ON: 40 -> 3500 mbar at 500 mbar/s, constant; OFF: 500 mbar/s down to 40 | AUTO hysteresis between min and max, no fault. **The plateau must be above Fon_Max_Pressure** (the EMA never reaches an exactly equal limit): `--set-limits 2.0:3.3` or `--plateau 3600` |
| `fault1-lowflow` | 40 -> 800 at 10 mbar/s, then wave 800..1100 (`--period`); OFF 100 mbar/s | Max never reached: MAX_RUNTIME (3) after Fon_Max_On_Time, possibly DRY_RUN (4) |
| `fault2-periodic-drop` | normal + every 30 s: 3500 -> 1500 at 500 mbar/s, hold 10 s, back | Drop while the pump runs: demand classification, no fault as long as > Alert_Low |
| `fault3-dead` | noise 30..50 mbar, relay without effect | DRY_RUN (4) after Fon_Dry_Run_Detect_Time |
| `leak` | OFF decay only 20 mbar/s | Restarts, TOO_MANY_STARTS (5) after Fon_Max_Starts_Per_Hour |
| `checkvalve` | OFF decay 1750 mbar/s (2 s) | PRESSURE_DROP -> RECOVERING -> LOCKOUT (Fon_Check_Valve_Timeout) |
| `overpressure` | plateau 4800, 3 s coast after OFF | Overpressure `device_alert` (> Alert_High), no start above max |
| `pipebreak` | 20 s after the plateau, collapse to 200 mbar | CRITICAL_LOW (2) |
| `noisy` | normal +-150 mbar | EMA/Stable_Slope filter it, no false start |
| `slowrise` | rise 3 mbar/s | DRY_RUN (4) |
| `sensor-glitch` | every 15 s the value 0 for 1 s | The override always counts as valid: a SENSOR fault cannot be reached this way (documented limit), possibly CRITICAL_LOW observable |
| `hand` / `tank` | plateau 1700..2000 or 1200..1600 mbar, OFF 300 mbar/s | Demand HAND/TANK, LEAK_SUSPECT after Fon_Hand/Tank_Max_Duration |
| `relay-stuck` | from the first ON the pressure rises to 4800 regardless of the relay | Overpressure alarm, relay setpoint and pressure contradict each other |
| `fast-cycle` | 3000 mbar/s up and down | Fon_Min_On/Off_Time limit the cycle length |

## Findings on the development board (fw 4.40.2)

- Chain verified: 301/301 `dp_write` applied in 150 s, the actual pressure follows the setpoint within ~0.5..1 s (poll period + EMA), override/thresholds/mode restored at the end.
- Without a sensor the device permanently reports `FAULT/SENSOR` (latched); hence `--ack-fault`. After acknowledging with the override active, AUTO starts immediately (0.04 bar < min).
- Plateau == max (3.5 bar): the pump never switches off (`pressure_filtered_bar >= off_bar` with EMA alpha 0.1 never becomes true). With max 3.3 bar AUTO cycles as expected.
- Start right after a run at 3.5 bar: the firmware EMA was still high, the setpoint 0.04 bar looked like a pipe break -> CRITICAL_LOW (correct behaviour: `event_start_bar >= critical`). The simulator therefore waits before acknowledging/starting until `Fon_Pressure_Filtered` has reached the start value, and on quitting first sets `Off`, then resets the override.
