# Scripting — JavaScript engine, script store, commands and the Script_* datapoints

Component: `src/components/scripting/` (`scripting.h`, `script_store.h`,
`script_engine.h`, `js_binding.h`, `script_arena.h`, `script_runner.h`,
`script_chunks.h`, `script_proto.h`, vendored `duktape/`). Store + commands
introduced in 4.41.0, the engine in 4.42.0, the chunked protocol transfer
(`script_put`/`script_get`, §10) in 4.43.0, the flash partition tier in 4.44.0.

Status: **store + commands + datapoints + Duktape engine with its own task,
datapoint binding, execution timeout, static arena, chunked transfer from
the server (cloud and local) with upload page in the fountainer_server admin
UI, flash partition tier with NVS fallback and migration.** Example scripts:
`examples/scripts/` (each one is run through the real engine by the host
tests, §6); `pump_scenarios.js` runs the pump self-test scenarios on the
device from the script itself (§11).

---

## 1. Storage (`script_store`)

Two tiers behind one API; `script_store_max_bytes()` tells callers (save,
stage, `script_put`, Web UI) the limit of the active tier,
`script_store_has_partition()` which one it is.

**Tier 2 (4.44.0): partition `script`** — `partitions.csv`
`script, data, 0x41, 0xf50000, 0x10000` (64 kB behind `factory`, USB-only
table change like `logstore`/`factory`). Two 32-kB slots, each a 24-byte
header (`magic "SCR2", seq, size, crc, active, hcrc`) in a 32-byte area
followed by the body. A save erases the slot that is **not** live, writes
the body through a 0xFF-padded staging buffer, verifies it by a streamed
read-back CRC and only then writes the header with `seq = live + 1`; a
power loss anywhere in between leaves the old slot live. Toggling the
active flag copies the body into the other slot with a new header (one
erase per activate/stop; the flag is covered by `hcrc`). `erase` wipes the
first sector of both slots. At boot both headers are validated (magic,
header CRC, size, **body CRC**) and the higher generation wins, so a
corrupted body falls back to the older slot. Body cap:
`SCRIPT_MAX_BYTES` = 16384 — bounded by RAM (transfer and stage buffers
move instead of copying, but the compile peak in the 32-kB arena is
≈ 3.5 kB + 4.5 × source, so ≈ 6 kB is the practical limit today), not by
flash.

**Tier 1 (fallback): NVS blobs** in namespace `scr` — `body` (≤
`SCRIPT_NVS_MAX_BYTES` = 4096) and `meta` (`{magic, size, active, crc32}`).
Body first, meta last; a torn write leaves a meta whose CRC no longer
matches the body and `script_store_read()` reports "no script". `erase`
removes meta first for the same reason.

**Migration:** the first boot that finds the partition empty moves a tier-1
script (incl. active flag) into slot 0 and drops the NVS keys, so a USB
flash of the new table keeps the operator's script. A firmware without the
partition keeps working on tier 1 (OTA fleet before the table change).

## 2. States

| `Script_State` | Meaning |
|---|---|
| 0 none | nothing stored |
| 1 stored | saved, not marked active, engine not running |
| 2 active | engine running: `tick()` every second |
| 3 error | load or `tick()` failed — text in `Script_Error`, engine stopped |
| 4 stopped | engine not running; the store's active flag may still be set |

Rules:

- **Saving always lands in stored**, and stops a running engine first: the
  code in the store and the code running must never differ. An edited script
  is activated deliberately.
- **Boot**: an active-marked script rests in `stopped` unless
  `Script_Autostart` = 1, in which case `scripting_autostart()` (main, after
  the tasks are up) starts it. A script that provoked a watchdog reboot
  therefore does not come back by itself unless the operator asked for it.
- **Errors keep the active flag.** After a `tick()` exception the state is
  `error`, the store still says "active": with autostart the script would run
  again after a reboot. `Stop` clears the flag.
- **OTA** (`EVT_OTA_STARTED`): the engine is stopped (state `stopped`, flag
  untouched) and activation is refused with `ota_running` until the OTA fails
  (`EVT_OTA_FAILED` / `EVT_OTA_REJECTED_UNSIGNED`); a successful OTA reboots.

## 3. Commands (`Script_Command`)

`Script_Command` is a command point like `Network_Save`: it is stripped from
the `dp_write` batch in `task_com_apply_dp_write`, executed **after** the
remaining points were applied, and always reads 0. A failing command answers
`rejected` with `"error": "<reason>"`; a successful one adds
`"script_command": <n>` to the result.

| Value | Action | Possible errors |
|---|---|---|
| 1 | save the staged upload (the body assembled from `script_put` chunks, §10; `scripting_stage`) | `no_upload`, `empty`, `too_large`, `store_failed` |
| 2 | activate: set the flag, (re)start the engine on the stored script; a running engine is restarted | `no_script`, `ota_running`, `store_failed`, `no_mem`, `load_timeout`, `already_running`, or the engine's load text, e.g. `SyntaxError: expected identifier (line 1)`, `TypeError: no tick() function` |
| 3 | reset: stop the engine, erase the store (also drops a staged upload) | `store_failed` |
| 4 | stop the engine, keep the script, clear the active flag | `store_failed` |
| other | — | `invalid_command` (state unchanged) |

`busy` is returned when the scripting mutex cannot be taken within 2 s.
Activation blocks the caller while the script task compiles and runs the top
level and `init()` (≤ `SCRIPTING_LOAD_TIMEOUT_MS` = 5 s; a 3.7-kB script
takes ~0.3 s on the ESP32-S3).

The Web UI ([WebUI.md](WebUI.md)) calls `scripting_save()` directly for
"Save" (the body arrives as the HTTP request) and `scripting_command()`
for the other buttons — one code path for browser, protocol and CAN.

## 4. Datapoints (end of `dp_list.def`, so CAN object indices stay stable)

| Datapoint | Type | Purpose |
|---|---|---|
| `Script_Command` | U8 RW VOLATILE 0–4 | command point, see §3 |
| `Script_State` | ENUM RO | see §2 |
| `Script_Size` | U16 RO (B) | bytes in the store |
| `Script_CRC` | U32 RO | CRC-32 of the stored body |
| `Script_Error` | STR RO | last error text (≤ 63 chars, cleared on success) |
| `Script_Autostart` | BOOL RW NVS 701, default 0 | run an active-marked script at boot |
| `Script_Tick_Count` | U32 RO | `tick()` calls since the engine started |
| `Script_Tick_Max_Ms` | U16 RO (ms) | longest `tick()` so far |
| `Script_Mem_Free` | U32 RO (B) | free bytes of the Duktape arena after the last tick |
| `Script_Mem_Min_Free` | U32 RO (B) | arena low-water mark since the engine started (sizing) |
| `Script_Stack_Free` | U32 RO (B) | script task stack headroom (high-water mark) |

Log events (module `LOG_MOD_SCRIPT` = 10): `SCRIPT_SAVED`/`SCRIPT_ACTIVATED`
(args size, crc), `SCRIPT_RESET`, `SCRIPT_STOPPED`, `SCRIPT_ERROR` (text),
`SCRIPT_STARTED` (args size, arena free), `SCRIPT_FAULT` (text of the
`tick()` exception or fatal error), `SCRIPT_LOG` (text from `log()`),
`SCRIPT_ENGINE` at engine exit (args ticks, tick max ms, stack free, arena
min free).

## 5. Concurrency

One mutex in `scripting.c` serialises the web task against the protocol
tasks (cloud client, local worker, CANopen) and the script task's fault
report. `script_store` itself holds no lock. Scalar `Script_*` datapoints are
written by the mutex holder (statistics by the script task); the STR point is
copied under the datapoint store lock.

The script task never calls into `scripting.c` while a command is waiting for
it: on a `tick()` error it destroys the engine, hands off (`s_hDone`) and only
then reports the fault; `scripting.c` ignores a report that arrives after a
`Stop`/`Reset` already changed the state.

## 6. Tests

- Host: `test/host/scripting/run_scripting.sh` — own section with an
  in-memory NVS mock (`mocks/nvs.h`, with failure injection), a budgeted
  `multi_heap` mock (`mocks/multi_heap.h`) and a runner mock
  (`mocks/script_runner_mock.c`):
  `test_script_store.c` (CRC vector, round trip, reboot persistence, active
  flag, erase, limits, body/meta write failures, torn body — on the NVS tier
  and, with the in-memory `mocks/esp_partition.h` (NOR semantics, failure
  injection), on the partition tier: slot alternation, generation pick,
  flag copy, read-back/erase failures keep the old slot, bit-flipped body
  falls back to the older slot, migration from NVS, downgrade),
  `test_scripting_core.c` (state machine, error reasons, datapoint mirror,
  staging, engine control via the runner mock: restart, save-while-active,
  fault path, OTA hold, autostart rule) and
  `test_script_engine.c` — the **real Duktape** (vendored `duktape.c`) on the
  arena mock with the real `datapoints.c`: load errors with line numbers,
  `init()`, `dp.get` types, `dp.set` (bounds, read-only, forbidden, NVS
  unchanged), `dp.list`, `log`, `now`, runtime exception, execution timeout
  (auto-advancing mock clock), arena exhaustion, error sanitising, a 100-tick
  leak check with memory figures printed (M2/M3 host values),
  `test_script_chunks.c` (Base64 vectors and round trips, chunk order,
  retry of the last chunk, gaps, header change mid-transfer, CRC/size/
  Base64 errors, 4096-B maximum in 11 chunks, `script_chunks_get` bounds),
  `test_script_proto.c` (`script_put`/`script_get` as cJSON command messages
  through the real `scripting.c`: staged → `Script_Command` 1 → stored,
  download reassembles identically, every error answer, reset drops an open
  transfer, 6000-B upload/download on the partition tier) and `test_script_examples.c` (every `examples/scripts/*.js`
  loads in the real engine and runs 1500 ticks on a pressure/relay profile
  with dry-run phases without an exception and keeps ≥ 4 kB arena reserve
  at the compile peak; prints size, log count and arena use per script —
  `pump_scenarios.js` (6.4 kB, peak 28.6 kB) marks the practical upper limit).
- On target: selftest suite 8 (`suite_scripting`) on the real NVS and the
  real task: activate → ticks counted → stop; syntax error, missing `tick()`,
  `tick()` exception and endless loop each end in `error` with the expected
  text; a 1000-B script travels through `script_proto_command` as three
  `script_put` chunks, is saved with `Script_Command` 1 and read back through
  `script_get`; the tier is printed and a 6000-B script (4096 B on tier 1)
  is saved, read back, re-saved into the other slot, flagged and found again
  by `script_store_init`. A provisioned script and its active flag are
  restored around the test.
- Server side (`../fountainer_server/tests/test_script.py`): chunk helpers,
  end-to-end against the device simulator and the admin web API.

## 7. Engine (`script_engine`, `script_arena`, `script_runner`)

**Duktape 2.7.0** (MIT, `duktape/`), generated by `tools/vendor_duktape.sh`
from the original tarball (SHA-256 checked) with the profile
`low_memory.yaml` + `rom_builtins.yaml`: built-in strings and objects live in
flash (ROM), the global object is a small RAM object inheriting from the ROM
global; no ES6+, no Buffer/typed arrays, no JX/JC/CBOR, no `Date` built-in
(`now()` replaces it), no tracebacks, but **verbose errors with line numbers**
(`AUGMENT_ERROR_CREATE` + `PC2LINE` + function file names: a few bytes per
function). Since 4.45.0 also **no RegExp** (a `/re/` literal or a RegExp
argument to `replace`/`split`/`match` is a SyntaxError/TypeError; string
arguments keep working), no `Duktape` object (`Duktape.gc/fin/act`), no
Annex B (`escape`, `substr`) and no default allocators (the engine passes
the arena triplet). `JSON` stays (handy for `log(JSON.stringify(o))`);
finalizer support stays because Duktape 2.7.0 does not build without it.
C recursion limits are lowered (compiler 60 levels, native calls 60,
mark-and-sweep 64, JSON 50) so the 12-kB task stack is a hard bound.
Flash cost: ≈ 140 kB (4.44.0), see `docs/Scripting_Measurements.md` M10 for 4.45.0. The Duktape tooling needs Python 2, so the script
runs it in a `python:2.7-slim` container (docker).

**Arena**: `SCRIPTING_ARENA_BYTES` (32 kB) of `.bss` registered with
ESP-IDF's `multi_heap` (TLSF) at every engine start — deterministic,
fragmentation reset per run, and an exhausted arena gives the script a
`RangeError` instead of touching the system heap. Measured on the development board:
empty heap ≈ 3.5 kB; a 3.7-kB script occupies 17 kB after loading with a
compile peak of 21 kB; a 300-B script ≈ 2.5 kB. Rule of thumb: peak ≈
3.5 kB + 4.5 × source size — a 4-kB script fits with ~10 kB spare, ≈ 6 kB is
the practical maximum in the 32-kB arena (the store allows 16 kB, §1).

**Task** (`script_runner.c`): created on activation (`SCRIPTING_TASK_STACK`
12 kB, priority 2, core 0 — the pump loop stays on core 1), deleted on
stop/error so an idle device pays only for the arena. It compiles, runs the
top level, calls `init()` once and then `tick()` every `SCRIPTING_TICK_MS`
(1000 ms, the tick's own duration is subtracted), forces a mark-and-sweep
every 60 ticks and mirrors the statistics datapoints after every tick.
Measured stack use ≈ 6 kB.

**Execution timeout**: each call (top level, `init()`, every `tick()`) gets
`SCRIPTING_EXEC_TIMEOUT_MS` = 200 ms; Duktape's interrupt counter asks
`script_engine_timeout_check()` every 256k bytecode instructions (≈ 50–100 ms
on the ESP32-S3), so an endless loop ends after ≈ 250–300 ms with
`RangeError: execution timeout (line N)`. Compiling is not covered (it is not
bytecode execution) and bounded by `SCRIPTING_LOAD_TIMEOUT_MS` instead.

**Fatal errors** (Duktape internal inconsistency / throw outside a protected
call — not expected in normal operation): logged as `SCRIPT_FAULT`, the fault
is reported, and the script task is suspended for good (the heap is no longer
trustworthy); a reboot clears it, the pump controller keeps running.

## 8. JavaScript API

A script is an ES5 program that defines `function tick()` and optionally
`function init()`:

```js
var armed = false;
function init() { log('started ' + now()); }
function tick() {
  var p = dp.get('Fon_Current_Pressure');      // bar
  if (p < 1.2 && !armed) { armed = true; log('low pressure ' + p.toFixed(2)); }
  if (p > 1.5) armed = false;
}
```

| Call | Meaning |
|---|---|
| `dp.get(name)` | current value: BOOL → `boolean`, STR → `string`, everything else → `number`; unknown name → `ReferenceError`, write-only → `TypeError` |
| `dp.set(name, value)` | write through `dp_write_batch` — type, bounds, cross constraints and the pump safety rules apply exactly as for a `dp_write` from the server; returns `true` when applied, `false` when an NVS-backed point already held the value (no flash write); throws `Error("<name>: <code>")` on rejection (`out_of_range`, `type_mismatch`, …), `TypeError` for read-only points and for `Script_*`, `Network_Save`, `Log_Command` |
| `dp.list()` | array of all datapoint names |
| `log(text)` | INFO record `SCRIPT_LOG` (text truncated by the log ring) and the console line `[script] …` |
| `now()` | milliseconds since boot (uint32, wraps after 49 days — use differences) |

Error texts carry the script line (`TypeError: 'System_Uptime' is read-only
(line 2)`), are limited to 63 characters and stripped of quotes/control
characters so they fit `Script_Error` and the JSON of the web UI.

Write to NVS-backed configuration points sparingly: every changed value is a
flash write (the unchanged case is skipped). Command points
(`Fon_Pump_Command`, `Fon_Fault_Ack`, …) and volatile points are free.

## 9. Sizes, build flags

| Define (`scripting.h`) | Default | Note |
|---|---|---|
| `SCRIPTING_ARENA_BYTES` | 32 kB | static; see §7 for the measured rule of thumb |
| `SCRIPTING_TASK_STACK` | 12288 | script task; measured use ≈ 6 kB |
| `SCRIPTING_TASK_PRIO` / `_CORE` | 2 / 0 | below every control/telemetry task |
| `SCRIPTING_TICK_MS` | 1000 | `tick()` period |
| `SCRIPTING_EXEC_TIMEOUT_MS` | 200 | per call |
| `SCRIPTING_LOAD_TIMEOUT_MS` | 5000 | task start + compile + top level + `init()` |
| `SCRIPTING_GC_EVERY_TICKS` | 60 | forced mark-and-sweep |
| `SCRIPTING_LOG_TO_CONSOLE` | 1 | `log()` also prints to the serial console |

Measured heap impact (development board, `docs/Scripting_Measurements.md`): −33 kB static
(arena) and −13 kB while a script runs (task stack); the engine code adds
≈ 140 kB of flash.

## 10. Protocol transfer (`script_put` / `script_get`, 4.43.0)

Both are ordinary **signed `command` messages** (auth scope *control*), so
they work over the cloud session and the local maintenance server alike:
`task_com_apply_command` hands them to `script_proto_command()` before the
pump command map. The body travels in chunks of `SCRIPT_CHUNK_RAW` = 384
bytes (512 Base64 characters), which keeps every frame under the device's
1-kB WebSocket buffer; a 4096-B script needs 11 chunks, the 16-kB maximum 43.

| Command | Fields (S→C) | `command_result` |
|---|---|---|
| `script_put` | `seq` (0-based chunk index), `total` (chunk count), `size` (body bytes ≤ `script_store_max_bytes()`: 16384 / 4096 on tier 1), `crc` (CRC-32 of the whole body, reflected, poly 0xEDB88320), `data` (Base64 ≤ 512 chars) | `applied` + `received` (bytes so far); on the last chunk also `staged: true`. `rejected` + `error`: `bad_request`, `too_large`, `seq_mismatch`, `bad_base64`, `chunk_size`, `size_mismatch`, `crc_mismatch`, `no_mem`, `busy` |
| `script_get` | `seq` (chunk index, default 0) | `applied` + `seq`, `total`, `size`, `crc`, `data`; `rejected` + `no_script` / `bad_request` (seq out of range) / `no_mem` / `busy` |

Rules of the assembler (`script_chunks.c`, pure, host-tested):

- `seq` 0 opens a transfer and drops any open one; the other chunks must
  arrive in order with the same `total`/`size`/`crc` header, otherwise
  `seq_mismatch` and the transfer is dropped (the server restarts at 0).
- A repeat of the chunk just accepted is answered `applied` again
  (idempotent retry after a lost `command_result`).
- Every chunk except the last must decode to exactly 384 bytes, the last to
  the remainder (`chunk_size`); the CRC is checked once the body is complete.
- The completed body is handed to the stage (`scripting_stage_take`); it is **not** saved
  yet. The server then writes `Script_Command` 1 (save) and, if wanted,
  2 (activate) — the same command point the Web UI and CAN use, so the
  state machine of §2/§3 is unchanged. `Script_Command` 3 (reset) also drops
  an open transfer.
- One transfer at a time (static state under its own mutex); the buffer
  (≤ 16 kB heap) lives only between the first and the last chunk and then
  **moves** into the staging buffer (`scripting_stage_take`, no copy);
  `script_get` reads only the requested 384-B range
  (`script_store_read_range`), never the whole body.

Server side (`fountainer_server`): `DeviceSession.script_put(source,
save=True, activate=False)`, `script_get()`, `script_command(n)`
(`fountain_proto/session.py`, helpers in `fountain_proto/script_transfer.py`),
admin-UI page **Script** (textarea, file picker, upload & save / upload &
activate / download / activate / stop / reset, live `Script_*` state), REST
`POST /api/script_put|script_get|script_command`, and
`local_maintenance_client.py --script-put FILE [--activate]`,
`--script-get [FILE]`, `--script-command N` and `--log-read [SEQ] [--script-log]`
(device log, optionally only the scripting records) for the local path. The
admin page also shows a **Script log** feed: the server's log poller sorts the
records of module `script` (events 1000–1008: saved/activated/stopped/error/
fault and the script's `log()` lines) into `script_logs` (last 100,
`/api/devices`), so PASS/FAIL lines of a device-side test appear next to the
upload buttons:

```bash
~/sandbox_venv/bin/python ../fountainer_server/local_maintenance_client.py \
    --host 192.168.1.101 --device esp32-441bf6cef784 \
    --script-put examples/scripts/pressure_logger.js --activate
```

## 11. Pump test driven by the script (`examples/scripts/pump_scenarios.js`, 4.44.0)

The pressure scenarios of the firmware self-test
(`src/selftest/pump_scenarios.c`, host test `test_pump_scenarios`) can be run
on the real device **from the script itself** instead of over Wi-Fi with the
CLI simulator (`simulator/`): the script feeds the pressure override
(`Fon_Pressure_Manual` / `Fon_Pressure_Value`), steers the pump through
`Fon_Pump_Command` (4 Manual, 2 Off, 3 Auto, 1 On), acknowledges with
`Fon_Fault_Ack` and checks `Fon_Fault_Code`, the relay edges
(`Fon_Relay_Output`) and `Fon_Demand_State` against the expectation of each
scenario. Every scenario ends with a log line `PASS <name>: <starts> starts,
fault <code> t=<s>/<s>` or `FAIL <name>: <reason>`, the run with
`pump_scenarios END: <n> PASS, <m> FAIL`. **Only on a device without a pump connected** —
the override drives the real control chain, so on a pump the relay would
switch.

| Scenario | Pressure model (mbar, 1-s steps) | Expectation |
|---|---|---|
| `normal` | 40 → 3600 at 500/s while running | 1 start, no fault, AUTO off ≥ `Fon_Max_Pressure` |
| `fault3-dead` | stays at 40 | DRY_RUN (4) within 34 s, 1 start |
| `pipebreak` | 3600, after 20 s → 100 at 2000/s | CRITICAL_LOW (2) within 42 s, demand PIPE_BREAK (5) |
| `hand` | 3600, tap 5..65 s: 1850 with pump / 900 without | 1 start, no fault, demand HAND (2) |
| `tank` | 3600, tap 5..65 s: 1400 / 500 | DRY_RUN (4) within 52 s, demand TANK (3) — documented finding |
| `overpressure` | 4800 | no start, no fault |
| `manual-timed` | 40 → 3600, Manual On, Off after 60 s | 1 start, no fault |
| `manual-unlim` | 40 → 3600, Manual On, `Fon_Max_On_Time` 60 | MAX_RUNTIME (3) within 64 s |
| `fault1-lowflow` | 40 → 800 at 10/s, `Fon_Max_On_Time` 60 | MAX_RUNTIME (3) within 64 s |
| `fault2-drop` | 40 → 3600; 30 s after each off → 1500 at 500/s, 2 s hold | TOO_MANY_STARTS (5) after budget starts |
| `leak` | 3600, falls 20/s to 40 while off | TOO_MANY_STARTS (5) after budget starts |

Differences from the C self-test, all deliberate:

- The thresholds are set to the self-test defaults for the run
  (`Fon_Min_Pressure` 2.0, `Fon_Max_Pressure` 3.5, `Fon_Alert_Low/High_Pressure`
  0.3/4.5 bar) and restored at the end in the order alert-high, max, min,
  alert-low (cross constraints). Finding from the second run (2026-11-09): the
  device carried Min 5.0 / Max 6.5 / alerts 0.2/9.5 bar / `Fon_Max_On_Time`
  240 s from earlier tests, so every scenario started at once (3.6 bar < ON)
  and `hand` latched DRY_RUN — the C self-test always runs on defaults.
- `hand-shallow` (documented finding, rise 0.096 < 0.1 bar) is left out to
  stay inside the 32-kB arena; `tank` covers the same DRY_RUN finding.

- The model steps once per `tick()` (1 s) instead of every 200 ms; rates are
  applied per second. The pump manager is **not** re-initialised between
  scenarios, so the script sets Manual (and Off, but only while the relay
  is on), waits 15 s for the EMA to settle on the start pressure,
  acknowledges a latched fault and then waits until 31 s have passed since
  the last relay-off (min-off gate) before it starts the scenario. Fault
  times therefore get a tolerance of +2 s. Finding from the first run
  (2026-11-09): an explicit Off command (`Fon_Pump_Command` 2) restarts the
  min-off timer even when the relay is already off — the following AUTO
  start was delayed by ≈ 15 s and `fault3-dead` latched DRY_RUN at t = 46 s
  instead of ≤ 34 s; hence Off only while running, and the wait counts from
  that command.
- Short run: `Fon_Max_On_Time` is set to 60 s for `manual-unlim` and
  `fault1-lowflow` (instead of 300 s), and the starts budget for
  `fault2-drop`/`leak` is `Fon_Starts_Per_Hour + 3` written to
  `Fon_Max_Starts_Per_Hour` (instead of 10) — the hourly window would
  otherwise span the whole run and the expectation adapts to the starts
  already counted (expected starts = budget − counted; the 16-entry start
  ring saturates at 16). These two scenarios run last, the configuration is
  restored in the final step (`Fon_Max_Starts_Per_Hour` 16 during the run,
  baseline afterwards; about 16 NVS writes in total). The start history
  (16-entry ring) survives across scenarios and across runs within an hour —
  reboot the device before a repeat.
- `sensor-fail` is not reproducible: the override always counts as a valid
  sensor (same limit as the CLI simulator).
- If the script is stopped halfway, restore by hand: the six configuration
  points above, `Fon_Pressure_Manual` false, `Fon_Pump_Command` 2.

Run: upload through the Web UI or `--script-put examples/scripts/pump_scenarios.js
--activate` (§10) and read the results on the serial console (`[script]` lines),
with `local_maintenance_client.py --log-read --script-log`, or on the server's
admin page **Script** (feed "Script log", fed by the log poller, ≤ 60 s delay;
the 2026-11-09 run is in the server's device log as events 1007). The whole run takes about 35 min. With
6.4 kB of source the script is the largest example: arena peak 28.6 kB on the
host, i.e. the practical limit of the 32-kB arena (§7, §9).

Results 2026-11-09 (development board, 4.44.0, run 3 after the two findings above):
**11 PASS, 0 FAIL** in 28 min — DRY_RUN at 31 s (`fault3-dead`), CRITICAL_LOW
6 s after the break, HAND classified without fault, DRY_RUN at 43 s for
`tank` (documented finding), no start above ON, MAX_RUNTIME at exactly 60 s
(`manual-unlim`, `fault1-lowflow`), TOO_MANY_STARTS after the budget
(`fault2-drop` 202 s, `leak` 423 s); configuration restored to the device
values. Script figures: arena min free 12 832 B on target, stack free 5 872,
tick max 88 ms during the run and 318 ms in the final restore tick (six NVS
writes — flash time, not bytecode, so the execution timeout does not fire).
Details: `docs/Scripting_Measurements.md` M9.
