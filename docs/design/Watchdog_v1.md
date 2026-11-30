# Watchdog concept — v2 (adapted to the fountainer_firmware project)

> Revised version of the generic v1. Main changes: **consolidation
> with the two watchdog approaches that already exist** in this project (the
> connectivity watchdog in `fp_task.c` has been tested live!), project-specific
> channels instead of WD_MQTT & co., reboot **loop brake** and **init
> monitoring** added (both were missing in v1), reboots exclusively through the
> existing `core/system` path. Requires the EventManager, the TaskManager and
> logging.

## 1. Target picture and the MOST IMPORTANT adaptation: a single decision-maker

Without consolidation there would be THREE competing guards with the authority
to reboot:

1. the existing **connectivity watchdog** (`src/components/clientside_protocol/
   fp_task.c`: 180 s without a session → `fp_ws_restart()`; after 5 failed
   attempts + link → `esp_restart()`; both stages verified live),
2. the deferred **TWDT plan** (PANIC=y + task subscriptions),
3. the new **application watchdog** from this concept.

**Target picture:** the application watchdog is the ONLY decision-maker on
recovery and reboot. Specifically:

- The deadline/escalation logic from `fp_task.c` **moves** into the channel
  `WD_SESSION`. What remains in the protocol component is only: the heartbeat
  report (after a successful hello_ack/heartbeat send) and the recovery ACTION
  `fp_ws_restart()` (called by the watchdog). The `link_up` probe stays.
- The **ESP-IDF TWDT** is enabled according to the deferred plan as a hard
  fallback level BELOW the app watchdog: `CONFIG_ESP_TASK_WDT_PANIC=y`, timeout
  60 s (> WS send timeout 10 s, > HTTP timeout 30 s), subscriptions through the
  TaskManager (`twdt_subscribe` flag). The app watchdog task subscribes itself.
- **All reboots** go through `core/system.system_reboot_deferred()` (existing
  DI path with pre-reboot hook = clean Wi-Fi teardown). No direct
  `esp_restart()` any more except in the TWDT panic path (system level).

## 2. Two levels (v1 confirmed)

- **System watchdogs (ESP-IDF):** the IWDT stays active (it is, 300 ms); the
  TWDT is newly configured as above — catches hard hangs (task never yields,
  deadlock, app watchdog itself dead). Provable via `System_Reset_Reason=6`
  (TASK_WDT).
- **Application watchdog:** channels, heartbeats after REAL progress,
  deadlines, multi-stage recovery. Core principle from v1 unchanged: *never
  feed blindly; heartbeat only after successfully completed work.*

## 3. Project-specific channels (replaces the v1 table with WD_MQTT etc.)

| Channel | Heartbeat source (after success) | Deadline | Recovery stages |
|---|---|---:|---|
| `WD_SESSION` | hello_ack ok / heartbeat sent (`fp_task`) | 180 s | 1–5: `fp_ws_restart()` · 6: reboot (only if `link_up`) — exactly today's tested semantics |
| `WD_MEASURE` | complete `measure_cycle` (pressure read + state machine ticked) | 15 s | 1: log/event · 2: reboot |
| `WD_MONITOR` | complete `monitor_cycle` | 15 s | 1: log/event · 2: reboot |
| `WD_EVENT` | EventManager dispatch pass (idle marker) | 10 s | 1: diagnosis · 2: reboot |
| `WD_LOGGING` | flash task pass (if active) | 30 s | degrade only (flash tier off) — **never reboot** |
| later `WD_PUMP` | complete PumpManager cycle | 1 s | 1: SSR safely off (safety) · 2: reboot |

The cycle channels (`WD_MEASURE/MONITOR/PUMP`) are fed by the TaskManager:
its wrapper reports the heartbeat AFTER a successful `on_cycle` (return value
ESP_OK + budget met) — individual tasks do not touch the watchdog themselves.
`max_runtime_ms` monitoring lives in the TaskManager, the watchdog
only consumes its `EVT_TASK_CYCLE_OVERRUN`.

## 4. Heartbeats & checkpoints (taken from v1, examples adapted to the project)

Valid heartbeats: pressure read successfully AND state machine ticked; IP
obtained; hello_ack accepted; heartbeat frame handed to the TX queue; dispatch
queue empty.
Invalid: start of loop, error paths, "Wi-Fi connected but no session".

Checkpoints WD_SESSION (example): 100=WS connect triggered, 110=TLS ok,
120=hello sent, 130=hello_ack ok, 140=heartbeat ok, 190=disconnect detected.

## 5. Recovery & persistence (v1 + two ADDITIONS)

Recovery stages per channel as in v1 (diagnosis → local retry → subsystem
restart → reboot). The reboot reason is persisted BEFORE the restart:

- **RTC_NOINIT + magic** (no flash wear, survives a SW reset): channel,
  checkpoint, error counter, uptime, recovery stage.
- At boot: evaluation → `EVT_WD_BOOT_DIAGNOSIS` + ERROR record in the
  previous-boot log (logging concept) + mirroring into new VOLATILE datapoints:

```text
DP( System_WD_Last_Channel,    U8,  RO, VOLATILE, 0, NAN, NAN, 0 )
DP( System_WD_Last_Checkpoint, U16, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( System_WD_Reboot_Count,    U8,  RO, VOLATILE, 0, NAN, NAN, 0 )
```

### ADDITION A — Reboot loop brake (was missing in v1!)

RTC counter `wd_reboots_without_success`: incremented before every watchdog
reboot, zeroed when a session is reached (`EVT_SESSION_READY`) or on power-on
reset.
**From 3 reboots without success in between: no further reboots** — only
stage 1 recovery (restarts) until a power cycle. Prevents the 18 min endless
reboot loop with "Wi-Fi ok, server permanently gone" (known analysis) and
protects the fountain AUTO operation while offline.

### ADDITION B — Init monitoring (was missing in v1)

The app watchdog is not yet running during `main_init`; a hanging `INIT_STEP`
would go undetected (busy hang: the TWDT only warns without PANIC; blocking
hang: nothing).
Solution as part of this concept:

```c
esp_task_wdt_add(NULL);        /* main task, start of main_init          */
#define INIT_STEP(call)  ... esp_task_wdt_reset(); ...   /* per step     */
esp_task_wdt_delete(NULL);     /* end of main_init                        */
```
With TWDT 60 s + PANIC=y every init hang becomes panic→reboot→`Reset_Reason=6`.
(The existing fail-safe on INIT_STEP FAILURE — relays off + reboot 10 s —
stays unchanged.)

## 6. Integration with logging & EventManager (v1 tightened)

- Events: `EVT_WD_WARNING/TIMEOUT/RECOVERY_*/REBOOT_REQUESTED/BOOT_DIAGNOSIS`
  (already in `system_events.h`).
- Log records per event with channel, checkpoint, time since heartbeat,
  deadline, error counter, heap, stack watermark (via
  `tm_get_stack_watermark`), action.
- The watchdog stays functional if logging/EventManager hang
  (non-blocking publish with timeout 0; its own decision independent of that) —
  `WD_EVENT`/`WD_LOGGING` monitor exactly these two.

## 7. Configuration & structure

Central channel table (analogous to v1 `watchdog_channel_config_t`) in
`src/main/` (project knowledge), the component generic:

```text
src/components/watchdog/
    include/app_watchdog.h  app_watchdog_types.h
    src/app_watchdog.c  app_watchdog_recovery.c  app_watchdog_persistence.c
src/main/watchdog_table.c      (channels, deadlines, recovery strategies)
```

API as in v1 (`init/register_channel/heartbeat/report_failure/set_enabled`),
implemented in project conventions. Watchdog task: prio 6, 2 s check grid,
itself TWDT-subscribed.

## 8. Migration order

```text
1. TWDT configuration (sdkconfig.defaults: PANIC=y, timeout 60 s; regenerate
   sdkconfig with backup+diff) + init monitoring (addition B).
2. Component app_watchdog + channel table + RTC persistence + loop brake.
3. TaskManager hook-up (heartbeat after on_cycle, twdt_subscribe).
4. WD_SESSION: extract the logic from fp_task.c (fp_task only delivers the
   heartbeat + fp_ws_restart action; counter/deadline/reboot go to the watchdog).
   ATTENTION: the behaviour must match the live test exactly
   (180 s grid, 5 restarts, reboot only on link_up) — regression test!
5. Logging/event hook-up; boot diagnosis.
6. Signed OTA + live tests (see below).
```

## 9. Test/acceptance criteria (v1 adapted to the project)

- **Session test (regression):** stop the server for 25 min → restarts on the
  180 s grid, reboot at no. 6 (only if Wi-Fi is up), `System_Reset_Reason=3` +
  new WD diagnosis DPs filled; after 3 reboots without success NO further
  reboot (loop brake), restarts continue; server back on → recovery +
  counter 0.
- **Task hang:** a debug command blocks `measure_cycle` → `WD_MEASURE` timeout
  → event/log → reboot; hard endless loop → TWDT panic (`Reset_Reason=6`).
- **Init hang:** artificial block in an INIT_STEP → TWDT reboot ≤ 60 s.
- **Logging blocked:** flash queue flooded → the watchdog keeps deciding,
  `WD_LOGGING` only degrades.
- **Boot diagnosis:** after every WD reboot the reason shows up in the
  previous-boot log and in `System_WD_Last_*`; the web UI shows the DPs.
- No false trigger over 24 h of normal operation including LOW mode cycles
  and OTA.
