# TaskManager — v2 (adapted to fountainer_firmware)

> Revised version of the generic v1: placeholder tasks (data_reader,
> graphql_pull/push) replaced by the real tasks of this project, location and
> boundaries adapted to the existing architecture, cycle/stack monitoring added
> (groundwork for the watchdog, package 4). **Package 2 of 5** — requires package 1
> (EventManager).

## Purpose

Generic lifecycle and periodic layer on top of FreeRTOS for cyclic
application tasks: registration, start, cooperative stop, fixed time grid
(`xTaskDelayUntil`), central configuration (interval/stack/priority/core) —
plus **monitoring** (cycle runtime, stack watermark) reported through the
EventManager. Does not replace the FreeRTOS scheduler.

Domain logic is supplied as a callback triple instead of its own endless loop:

```c
esp_err_t <task>_start(tm_task_ctx_t *ctx);   /* once       */
esp_err_t <task>_cycle(tm_task_ctx_t *ctx);   /* every period_ms; returns!    */
esp_err_t <task>_stop (tm_task_ctx_t *ctx);   /* on cooperative stop          */
```

## Scope in THIS project (most important adaptation)

**Managed by the TaskManager (app tasks):**

| Task ID | Current source | Period | Stack | Prio | Core |
|---|---|---:|---:|---:|---:|
| `TM_TASK_MEASURE` | `src/device/task_measure.c` (own loop → on_cycle) | 5000 ms¹ | 4096 | 4 | 1 |
| `TM_TASK_MONITOR` | `src/main/main.c` `monitor_task` (→ on_cycle) | 5000 ms | 4096 | 3 | 0 |
| later `TM_TASK_PUMP` | PumpManager (package 5) | 200 ms | 4096 | 6 | 1 |

¹ drops to 200 ms for the pressure path with package 5 (see PumpManager_v1.md §Measurement rate).

**Deliberately NOT managed by the TaskManager:**

- `fp_task`, `fp_tx` — live in the standalone component
  `src/components/clientside_protocol` (stays self-contained/reusable).
- the `esp_websocket_client` task (third-party managed component).
- `com_starter` (`src/network/task_com.c`) — one-time, blocks on a semaphore
  by design.
- OTA task (`ota_run`) — **one-shot**, no periodic model. Optionally a
  `tm_register_oneshot()` extension later; in the first step it stays as it is.
- `reboot` task (`core/system`) — trivial one-shot.

The conversion effort is small: both existing loops are already cleanly cyclic;
the body of `task_measure_run` becomes `measure_cycle()`.

## Location

```text
src/components/task_manager/          (generic, reusable component)
    CMakeLists.txt
    include/task_manager.h
    src/task_manager.c

src/main/task_table.c / task_table.h  (PROJECT-SPECIFIC: IDs, configuration,
                                       g_task_definitions[], registration helpers)
```

Deviation from v1: `task_ids.h`/`task_manager_config.h`/`task_manager_tasks.*`
are merged into ONE project-specific table in `src/main/` —
the component stays free of project knowledge (layer model).

## API (can be taken over from v1, extended by monitoring)

```c
typedef struct {
    const char *name;
    tm_task_callback_t on_start, on_cycle, on_stop;
    void *user_arg;
    uint32_t period_ms;
    uint32_t max_runtime_ms;      /* NEW: budget per on_cycle; 0 = unlimited   */
    uint32_t stack_size;
    UBaseType_t priority;
    BaseType_t core_id;
    bool twdt_subscribe;          /* NEW: subscribe task to the ESP-IDF TWDT   */
} tm_periodic_task_def_t;

esp_err_t tm_init(void);
esp_err_t tm_register_periodic(tm_task_id_t id, const tm_periodic_task_def_t *def);
esp_err_t tm_start(tm_task_id_t id);
esp_err_t tm_stop(tm_task_id_t id, TickType_t timeout);
esp_err_t tm_start_all(void);
esp_err_t tm_stop_all(TickType_t timeout_per_task);
bool      tm_should_stop(tm_task_ctx_t *ctx);
void     *tm_get_arg(tm_task_ctx_t *ctx);
tm_task_id_t tm_get_id(tm_task_ctx_t *ctx);

/* NEW: for the watchdog (package 4) and diagnostics */
TaskHandle_t tm_get_handle(tm_task_id_t id);
uint32_t     tm_get_last_cycle_ms(tm_task_id_t id);     /* runtime of last cycle   */
UBaseType_t  tm_get_stack_watermark(tm_task_id_t id);
```

`TASK_MANAGER_MAX_TASKS`: **8** (instead of 20 in v1) — static RAM, we really need 3.

## Wrapper behaviour (v1 + monitoring)

```text
on_start()
while (!stop_requested) {
    t0 = esp_timer_get_time()
    on_cycle()                       -> only log errors (as in v1)
    dt = ... 
    if (max_runtime_ms && dt > max_runtime_ms)
        event_manager_publish(EVT_TASK_CYCLE_OVERRUN, {id, dt})
    if (twdt_subscribe) esp_task_wdt_reset()      /* only after a complete cycle */
    xTaskDelayUntil(&last_wake, period_ticks)
}
on_stop(); finished_sem; vTaskDelete(NULL)
```

Lifecycle events through the EventManager: `EVT_TASK_STARTED/STOPPED` with
`task_event_info_t {tm_task_id_t id; int reason;}`.

**Stack monitoring moves here:** the TaskManager checks the watermarks of all
registered tasks in its own context (or triggered by the monitor cycle) and
publishes `EVT_TASK_STACK_LOW` (threshold 128 words, edge-triggered). Replaces
`task_health_check()` in `src/main/main.c`.

## Callback rules (unchanged from v1)

- no endless loop, no permanent blocking, blocking APIs with a timeout
- return once the work is done (`xQueueReceive(..., pdMS_TO_TICKS(100))` pattern)

## Migration (concrete steps)

```text
1. Create component src/components/task_manager (v1 reference impl. + extensions).
2. src/main/task_table.c: define TM_TASK_MEASURE + TM_TASK_MONITOR.
3. task_measure.c: loop body → measure_start/cycle/stop; remove task_measure_start()
   and the TaskHandle export (now done by the TaskManager).
4. main.c: monitor_task body → monitor_cycle; remove task_health_check()
   (replaced by the TaskManager stack watch); start sequence:
   tm_init → tm_register_configured → tm_start_all (instead of individual starts).
5. Host tests + build + signed OTA + live verification:
   dp_report keeps running on the 10 s / 60 s grid, System_* DPs still filled,
   EVT_TASK_STARTED×2 visible, LOW mode cycle unchanged.
```

## Limits (from v1, confirmed for the project)

Suitable: cyclic measuring/processing/monitoring. Not intended for: ISRs,
permanent server loops (WS client!), low-level drivers, a replacement for the
scheduler or for the protocol component.
