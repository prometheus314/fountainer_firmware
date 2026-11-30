# EventManager — v2 (adapted to fountainer_firmware)

> Revised version of the generic v1: MQTT/button/UI/storage references removed,
> events mapped to this project, location and boundaries adapted to the existing
> architecture (v4.13.0, `src/main|core|network|device|components`).
> **Package 1 of 5** — no dependencies, no server part.

## Purpose

Central, FreeRTOS-based distribution layer for system events: modules publish
events without knowing their receivers; receivers subscribe without knowing the
publishers. Basis for the TaskManager lifecycle events (package 2), the logging bridge
(package 3) and the watchdog events (package 4).

The EventManager does not manage tasks and does not replace state queries:

```text
receive event -> validate -> enqueue -> distribute to subscribers
```

## Boundaries to the existing code (IMPORTANT)

- **Does NOT replace the synchronous DI probes** (`power_mgmt_providers_t.pump_idle/
  session_up`, `fp_config.link_up`): state queries stay synchronous. Events are
  notifications about the past, not queries and not commands.
- **Does NOT replace the `data_store` observer for now** (`src/core/data_store.c`,
  distribution of measured values). A later migration is optional and a separate step.
- Events describe what happened — never what another module should do
  (no `EVT_START_X_NOW`).

## Location

Standalone IDF component (reusable, like `datapoints`/`clientside_protocol`):

```text
src/components/event_manager/
    CMakeLists.txt
    include/event_manager.h        (API + config defines)
    include/system_events.h        (project-specific event list, see below)
    src/event_manager.c
```

The component is generic; the **event list** is project-specific and lives in
`system_events.h`. Registrations/bridges (who subscribes to what) belong in `src/main/`.

## Project event list (`system_events.h`)

```c
typedef enum {
    EVENT_NONE = 0,

    /* System lifecycle (published by src/main) */
    EVT_SYSTEM_BOOT,               /* after main_init, payload: reset_reason (u8) */
    EVT_SYSTEM_READY,              /* all tasks started                           */

    /* Network (published by src/network/wlan_com.c, task_com.c) */
    EVT_WLAN_CONNECTED,            /* got IP; payload: ip4 (u32)                  */
    EVT_WLAN_DISCONNECTED,         /* payload: reason (u8)                        */
    EVT_SESSION_READY,             /* hello_ack accepted (today: cb_on_ready)     */
    EVT_SESSION_LOST,

    /* OTA (published by src/network/ota_task.c) */
    EVT_OTA_STARTED,               /* payload: target_version[16]                 */
    EVT_OTA_APPLIED,
    EVT_OTA_FAILED,                /* payload: phase (u8), esp_err (i32)          */
    EVT_OTA_REJECTED_UNSIGNED,     /* signature check rejected (finish_failed)    */

    /* Pump (published by device/fountain_controlling, later PumpManager) */
    EVT_PUMP_STATE_CHANGED,        /* payload: old,new (u8,u8)                    */
    EVT_PUMP_FAULT,                /* dry run etc.; payload: fault_code (u8)      */
    EVT_PUMP_FAULT_CLEARED,

    /* Configuration / power (task_com.c, network_config.c, power_mgmt.c) */
    EVT_DP_WRITTEN,                /* dp_write applied; payload: count (u8)       */
    EVT_NETWORK_CONFIG_SAVED,      /* Network_Save 1/2                            */
    EVT_NETWORK_CONFIG_RESTORED,   /* Network_Save 3                              */
    EVT_POWER_MODE_CHANGED,        /* payload: mode (u8: 0=HIGH,1=LOW)            */

    /* TaskManager (package 2) */
    EVT_TASK_STARTED,              /* payload: task_event_info_t                  */
    EVT_TASK_STOPPED,
    EVT_TASK_CYCLE_OVERRUN,        /* on_cycle > max_runtime_ms                   */
    EVT_TASK_STACK_LOW,

    /* Watchdog (package 4) */
    EVT_WD_WARNING,
    EVT_WD_TIMEOUT,
    EVT_WD_RECOVERY_STARTED,
    EVT_WD_RECOVERY_SUCCESS,
    EVT_WD_RECOVERY_FAILED,
    EVT_WD_REBOOT_REQUESTED,
    EVT_WD_BOOT_DIAGNOSIS,         /* boot after watchdog reset detected          */

    /* Cross-cutting */
    EVT_LOW_MEMORY,
    EVT_FATAL_ERROR,

    EVENT_MAX
} system_event_t;
```

Dropped compared to v1: `EVENT_MQTT_*`, `EVENT_BUTTON_*`, UI/storage events
(the hardware/modules do not exist in this project).

## Configuration

```c
#define EVENT_MANAGER_QUEUE_LENGTH        16
#define EVENT_MANAGER_MAX_SUBSCRIBERS      8
#define EVENT_MANAGER_MAX_PAYLOAD_SIZE    64
#define EVENT_MANAGER_TASK_STACK_SIZE   4096
#define EVENT_MANAGER_TASK_PRIORITY        5
#define EVENT_MANAGER_QUEUE_TIMEOUT_MS    10
```

Payloads are **copied** on publish (no pointer lifetime problems);
subscribers get read-only access and copy on their own if needed.

## API (can be taken over unchanged from v1)

```c
esp_err_t event_manager_init(void);
esp_err_t event_manager_start(void);
esp_err_t event_manager_publish(system_event_t ev, const void *data, size_t size);
esp_err_t event_manager_publish_from_isr(system_event_t ev, const void *data,
                                         size_t size, BaseType_t *hp_woken);
esp_err_t event_manager_subscribe(system_event_t ev, event_callback_t cb);
esp_err_t event_manager_unsubscribe(system_event_t ev, event_callback_t cb);
```

The v1 reference implementation (queue + dispatch task, subscriber mutex with
callback copy before the call) can be taken over; implementation follows the project
conventions (Hungarian prefixes, English comments, Melowsyne copyright header).
`publish_from_isr` stays in the API (there are currently no ISR publishers).

## Callback rules (still valid unchanged)

Short, deterministic, non-blocking: set a status, small copies, own queue
signal — no network/flash operations, no `vTaskDelay`, no long
mutex waits. Long work is delegated to the module's own task via a signal.

## Concrete publish points in the existing code (integration list)

| Location | Event |
|---|---|
| `src/main/main.c` after `main_init` | `EVT_SYSTEM_BOOT`, after task start `EVT_SYSTEM_READY` |
| `src/network/wlan_com.c` GOT_IP / STA_DISCONNECTED | `EVT_WLAN_CONNECTED` / `EVT_WLAN_DISCONNECTED` |
| `src/network/task_com.c` `cb_on_ready` | `EVT_SESSION_READY` |
| `src/network/task_com.c` `cb_on_dp_write` (applied) | `EVT_DP_WRITTEN` |
| `src/network/network_config.c` `network_config_save_handle` | `EVT_NETWORK_CONFIG_SAVED/RESTORED` |
| `src/network/ota_task.c` (start / applied / failed / sig-reject) | `EVT_OTA_*` |
| `src/core/power_mgmt.c` `mode_apply` | `EVT_POWER_MODE_CHANGED` |
| `src/device/fountain_controlling.c` `set_state`/dry run | `EVT_PUMP_STATE_CHANGED`, `EVT_PUMP_FAULT` |

Note on the layer model: `core` modules (power_mgmt) may use the component directly
(components sit BELOW all layers, like `datapoints`).

## Diagnostic datapoint (new, VOLATILE — no DP_CFG_VERSION bump)

```text
DP( System_Event_Drops, U32, RO, VOLATILE, 0, NAN, NAN, 0 )   /* queue overflows */
```

## Initialisation order in `main_init`

```text
debug_init -> data_store_init -> dp_init -> event_manager_init + start
-> (rest as before; publishers/subscribers register in their init functions)
```

## Tests / acceptance criteria

- Host-testable: the component encapsulates the FreeRTOS calls — a host stub test (publish →
  dispatch → callback order, queue overflow → drop counter) under `test/host/`.
- Live: after OTA, `EVT_SYSTEM_BOOT/READY`, `EVT_SESSION_READY` and
  `EVT_POWER_MODE_CHANGED` appear in the log output (temporarily via a `logging()` subscriber).
- `System_Event_Drops` stays 0 in normal operation.
- No effect on the LOW power mode (dispatch task blocks on the queue).
