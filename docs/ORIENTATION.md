# Finding Your Way Around the Code

A guide for newcomers. Architecture diagrams: [README](../README.md#firmware-architecture).

## Directory structure

| Path | Content |
|---|---|
| `src/main/` | `main.c` (boot sequence, wiring, 5 s monitor), `task_table.c`, `watchdog_table.c` |
| `src/device/` | Pump logic (`pump_manager` pure, `pump_task`), measurement, `command`, `hal`, status LEDs, CANopen binding |
| `src/network/` | Wi-Fi, protocol binding `task_com`, OTA, `network_config`, link score, `local_server/` (WSS :4443) |
| `src/core/` | Reboot path, debug output, power management, `data_store` |
| `src/components/` | reusable components without pump knowledge: `datapoints`, `clientside_protocol`, `event_manager`, `task_manager`, `logging`, `watchdog`, `canopen`, `pressure_history`, `factory_config`, `scripting`, `web_ui` |
| `src/selftest/` | On-target self-test (`esp32s3_test` only) |
| `test/host/` | Host tests with mocks and stubs |
| `simulator/` | Pressure simulator (C++) |
| `tools/` | PlatformIO pre/post scripts, series production, vendoring |
| `examples/scripts/` | Example scripts (JavaScript), executed in the host test |
| `docs/` | Documentation; `docs/design/` contains historical design documents that code comments refer to |

## Layers

The components under `src/components/` get their application knowledge only
through injected callbacks and tables: `fp_config_t` (protocol),
`dp_list.def` (datapoints), `system_events.h` (events),
`task_table.c`/`watchdog_table.c` (tasks, supervision).

## Tasks

| Task | Prio | Core | Period | Purpose |
|---|---|---|---|---|
| `pump_task` | 6 | 1 | 200 ms | Pressure control, safety-critical |
| `app_wd` | 6 | 0 | 2 s | Watchdog channels |
| `reboot` | 6 | – | once | delayed, clean restart |
| `canopen` | 5 | 0 | 10 ms | CANopen slave (TWAI) |
| `event_mgr` | 5 | – | queue | Event dispatch |
| `fp_task` / `fp_tx` | 5 | – | 1 s / queue | Protocol supervisor / serialised sending |
| `com_starter` | 5 | 1 | semaphore | starts the protocol after the Wi-Fi connection |
| `task_measure` | 4 | 1 | 5 s | Chip temperature |
| `ota` | 4 | – | on demand | Download and verification |
| `main_monitor` | 3 | 0 | 5 s | System datapoints |
| `local_worker` | 3 | – | queue | local WSS server |
| `httpd` (web UI) | 3 | – | request | HTTP :80 |
| `log_flash` | 2 | – | queue | Writing the flash log |
| `script` | 2 | 0 | 1 s | User script (Duktape), only when active |

Periodic tasks are listed in `src/main/task_table.c`, the supervision channels
in `src/main/watchdog_table.c`.

## Entry points

- Boot: `app_main()` -> `main_init()` in `src/main/main.c` (initialisation order).
- Control: `pump_task_cycle()` in `src/device/pump_task.c`, decisions in `pump_manager.c`.
- Protocol: `task_com_start()` in `src/network/task_com.c` (callbacks for `dp_write`, commands, logs).
- Datapoints: `src/components/datapoints/dp_list.def`.
- Events: `src/components/event_manager/include/system_events.h`.

## Typical changes

### New datapoint

1. Add a `DP(...)` line to `dp_list.def`; never reuse NVS ids
   ([Datapoints.md](Datapoints.md)).
2. Writers/readers in the module via `DP_REF(...)` or the setters.
3. `tools/lint_datapoints.py` checks during the build; the CANopen EDS and
   the server metadata are regenerated (`docs/canopen/`).
4. Cover limits/cross-references in the host test `test/host/test_datapoints.c` where needed.

### New command (RPC)

1. Mapping and execution in `src/device/command.c` (the only place that
   calls control functions).
2. Test in `test/host/test_command.c`.
3. Update the server side and [Protocol_Reference.md](Protocol_Reference.md).

For simple actions a command datapoint (like `Fon_Pump_Command`) is often
enough; it is then also reachable via CANopen and scripts.

### New periodic task

Entry in `task_table.c` (period, runtime budget, stack, priority, core),
plus a watchdog channel in `watchdog_table.c` if needed. Communicate with
other tasks only through the event manager.

### New event

Event ID in `system_events.h`, publish with `event_manager_publish()`,
subscribe with `event_manager_subscribe()`.

### Restart

Always via `system_reboot_deferred()` (clean Wi-Fi shutdown).

## Further documentation

Protocol [Protocol_Reference.md](Protocol_Reference.md) · robustness
[Robustness.md](Robustness.md) · hardware [Hardware.md](Hardware.md) ·
scripting [Scripting.md](Scripting.md) · overall overview
[Project_Overview.md](Project_Overview.md).
