# Tests

Three levels: host tests without hardware, self-test on the device,
pressure simulator against a running test device. The 24 V board
(`fountainer_hw_24v`, HW2.x) is the only supported hardware.

## When do the tests run?

`build.sh` runs all stages on every invocation and aborts on the first
failure. There is currently no CI pipeline; `./build.sh` is run locally
before every release.

| Stage | Content | Skip |
|---|---|---|
| 1 | all host tests (below) | `--no-tests` |
| 2 | OTA image `esp32s3_ota` with version guard | `--no-fw` |
| 3 | flash the test image `esp32s3_test` to the board on USB, evaluate the self-test (only if `/dev/ttyUSB0` exists) | `--no-hw` |
| 4 | build the simulator, `ctest -R '^sim_'` | `--no-sim` |

## Host tests

Plain `gcc`, no ESP-IDF. Domain logic is deliberately written without I/O
so that it can be tested directly against the real sources; the rest
runs against mocks (`test/host/mocks/`) and stubs.

```bash
bash test/host/run.sh                                                  # pump, link, rings, CANopen, datapoints, modules, device layer, network, components
bash src/components/clientside_protocol/test/host/run_host_tests.sh   # HMAC golden vector, envelope, auth, messages, session, out-of-memory
python3 -B -m unittest tools/test_tools.py                             # build and production tools
bash test/host/scripting/run_scripting.sh                              # script store, chunks, Duktape, examples/scripts/*.js
bash test/host/web_ui/run_web_ui.sh                                    # Base64, basic auth, lockout
bash test/host/logging/run_logging.sh                                  # repeat suppression
```

Binaries end up under `$FOUNTAINER_BUILD_DIR/fw_host` (default
`~/.cache/fountainer_build`) or `$TMPDIR`. Details on the test cases:
[`test/host/README.md`](../test/host/README.md),
[Development.md](Development.md) §5, scripting tests in [Scripting.md](Scripting.md).

## Self-test on the device

`src/selftest/` is only built in with `-DFW_SELFTEST=1` (env `esp32s3_test`).
It runs at boot before CANopen/Wi-Fi and checks, among other things,
structural invariants, the pressure scenarios against the real state machine,
datapoint limits, log/pressure ring, the HMAC golden vector with mbedTLS,
HAL probes, heap reserve, scripting (store on the real partition, engine)
and web auth. Output as
`SELFTEST ...` lines; evaluated by `tools/selftest_monitor.py`:

```bash
pio run -e esp32s3_test -t upload --upload-port /dev/ttyUSB0
python3 tools/selftest_monitor.py --port /dev/ttyUSB0 --timeout 120   # expects "SELFTEST PASS"
```

The test image is not intended for production or OTA.

## Pressure simulator

`simulator/` is a Linux program based on `fountainer_client_framework`
that feeds pressure curves to a test device via the override datapoints
`Fon_Pressure_Manual` / `Fon_Pressure_Value` (15 scenarios).

```bash
cmake -S simulator -B ~/.cache/fountainer_build/simulator -G Ninja
cmake --build ~/.cache/fountainer_build/simulator
ctest --test-dir ~/.cache/fountainer_build/simulator -R '^sim_' --output-on-failure
```

The ctest cases (Catch2 + dry run of all scenarios) do not need a device.
Usage against a test device: [`simulator/README.md`](../simulator/README.md).

## Tests on hardware (manual)

- Pump scenarios as a script on the device: `examples/scripts/pump_scenarios.js`
  ([Scripting.md](Scripting.md)).
- Fault injection (Wi-Fi loss, power loss during update, tampered
  image): report in [Hardening_Tests_2026-07-10.md](Hardening_Tests_2026-07-10.md).
- Memory and load measurements: [Scripting_Measurements.md](Scripting_Measurements.md).
