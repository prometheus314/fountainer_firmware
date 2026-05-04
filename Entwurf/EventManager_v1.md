# EventManager — v2 (projektangepasst für fountainer_firmware)

> Überarbeitete Fassung der generischen v1: MQTT-/Button-/UI-/Storage-Bezüge entfernt,
> Events auf dieses Projekt gemappt, Ablageort und Abgrenzungen an die bestehende
> Architektur (v4.13.0, `src/main|core|network|device|components`) angepasst.
> **Paket 1 von 5** — keine Abhängigkeiten, kein Server-Anteil.

## Zweck

Zentrale, FreeRTOS-basierte Verteilschicht für Systemereignisse: Module veröffentlichen
Ereignisse, ohne ihre Empfänger zu kennen; Empfänger abonnieren, ohne die Publisher zu
kennen. Grundlage für TaskManager-Lifecycle-Events (Paket 2), die Logging-Bridge
(Paket 3) und die Watchdog-Events (Paket 4).

Der EventManager verwaltet keine Tasks und ersetzt keine Zustandsabfragen:

```text
Event empfangen -> validieren -> in Queue stellen -> an Subscriber verteilen
```

## Abgrenzung zum Bestand (WICHTIG)

- **Ersetzt NICHT die synchronen DI-Probes** (`power_mgmt_providers_t.pump_idle/
  session_up`, `fp_config.link_up`): Zustandsabfragen bleiben synchron. Events sind
  Meldungen über Vergangenes, keine Abfragen und keine Kommandos.
- **Ersetzt zunächst NICHT den `data_store`-Observer** (`src/core/data_store.c`,
  Messwertverteilung). Eine spätere Migration ist optional und ein eigener Schritt.
- Events beschreiben, was passiert ist — nie, was ein anderes Modul tun soll
  (kein `EVT_START_X_NOW`).

## Ablageort

Eigenständige IDF-Komponente (wiederverwendbar, wie `datapoints`/`clientside_protocol`):

```text
src/components/event_manager/
    CMakeLists.txt
    include/event_manager.h        (API + Konfig-Defines)
    include/system_events.h        (projektspezifische Event-Liste, s.u.)
    src/event_manager.c
```

Die Komponente ist generisch; die **Event-Liste** ist projektspezifisch und liegt in
`system_events.h`. Registrierungen/Bridges (wer abonniert was) gehören nach `src/main/`.

## Projekt-Event-Liste (`system_events.h`)

```c
typedef enum {
    EVENT_NONE = 0,

    /* System-Lebenszyklus (publiziert von src/main) */
    EVT_SYSTEM_BOOT,               /* nach main_init, Payload: reset_reason (u8) */
    EVT_SYSTEM_READY,              /* alle Tasks gestartet                        */

    /* Netzwerk (publiziert von src/network/wlan_com.c, task_com.c) */
    EVT_WLAN_CONNECTED,            /* IP erhalten; Payload: ip4 (u32)             */
    EVT_WLAN_DISCONNECTED,         /* Payload: reason (u8)                        */
    EVT_SESSION_READY,             /* hello_ack akzeptiert (heute: cb_on_ready)   */
    EVT_SESSION_LOST,

    /* OTA (publiziert von src/network/ota_task.c) */
    EVT_OTA_STARTED,               /* Payload: target_version[16]                 */
    EVT_OTA_APPLIED,
    EVT_OTA_FAILED,                /* Payload: phase (u8), esp_err (i32)          */
    EVT_OTA_REJECTED_UNSIGNED,     /* Signaturprüfung verworfen (finish_failed)   */

    /* Pumpe (publiziert von device/fountain_controlling bzw. später PumpManager) */
    EVT_PUMP_STATE_CHANGED,        /* Payload: old,new (u8,u8)                    */
    EVT_PUMP_FAULT,                /* Dry-Run etc.; Payload: fault_code (u8)      */
    EVT_PUMP_FAULT_CLEARED,

    /* Konfiguration / Energie (task_com.c, network_config.c, power_mgmt.c) */
    EVT_DP_WRITTEN,                /* dp_write applied; Payload: count (u8)       */
    EVT_NETWORK_CONFIG_SAVED,      /* Network_Save 1/2                            */
    EVT_NETWORK_CONFIG_RESTORED,   /* Network_Save 3                              */
    EVT_POWER_MODE_CHANGED,        /* Payload: mode (u8: 0=HIGH,1=LOW)            */

    /* TaskManager (Paket 2) */
    EVT_TASK_STARTED,              /* Payload: task_event_info_t                  */
    EVT_TASK_STOPPED,
    EVT_TASK_CYCLE_OVERRUN,        /* on_cycle > max_runtime_ms                   */
    EVT_TASK_STACK_LOW,

    /* Watchdog (Paket 4) */
    EVT_WD_WARNING,
    EVT_WD_TIMEOUT,
    EVT_WD_RECOVERY_STARTED,
    EVT_WD_RECOVERY_SUCCESS,
    EVT_WD_RECOVERY_FAILED,
    EVT_WD_REBOOT_REQUESTED,
    EVT_WD_BOOT_DIAGNOSIS,         /* Boot nach Watchdog-Reset erkannt            */

    /* Querschnitt */
    EVT_LOW_MEMORY,
    EVT_FATAL_ERROR,

    EVENT_MAX
} system_event_t;
```

Gestrichen gegenüber v1: `EVENT_MQTT_*`, `EVENT_BUTTON_*`, UI-/Storage-Events
(Hardware/Module existieren in diesem Projekt nicht).

## Konfiguration

```c
#define EVENT_MANAGER_QUEUE_LENGTH        16
#define EVENT_MANAGER_MAX_SUBSCRIBERS      8
#define EVENT_MANAGER_MAX_PAYLOAD_SIZE    64
#define EVENT_MANAGER_TASK_STACK_SIZE   4096
#define EVENT_MANAGER_TASK_PRIORITY        5
#define EVENT_MANAGER_QUEUE_TIMEOUT_MS    10
```

Payloads werden beim Publish **kopiert** (keine Pointer-Lebensdauer-Probleme);
Subscriber erhalten nur Lesezugriff und kopieren bei Bedarf selbst.

## API (unverändert aus v1 übernehmbar)

```c
esp_err_t event_manager_init(void);
esp_err_t event_manager_start(void);
esp_err_t event_manager_publish(system_event_t ev, const void *data, size_t size);
esp_err_t event_manager_publish_from_isr(system_event_t ev, const void *data,
                                         size_t size, BaseType_t *hp_woken);
esp_err_t event_manager_subscribe(system_event_t ev, event_callback_t cb);
esp_err_t event_manager_unsubscribe(system_event_t ev, event_callback_t cb);
```

Die v1-Referenzimplementierung (Queue + Dispatch-Task, Subscriber-Mutex mit
Callback-Kopie vor dem Aufruf) ist übernehmbar; Umsetzung in den Projektkonventionen
(ungarische Präfixe, englische Kommentare, Melowsyne-Copyright-Header).
`publish_from_isr` bleibt in der API (derzeit gibt es keine ISR-Publisher).

## Callback-Regeln (unverändert gültig)

Kurz, deterministisch, nicht blockierend: Status setzen, kleine Kopien, eigenes
Queue-Signal — keine Netzwerk-/Flash-Operationen, kein `vTaskDelay`, keine langen
Mutex-Wartezeiten. Lange Arbeit wird per Signal an die eigene Modul-Task delegiert.

## Konkrete Publish-Punkte im Bestandscode (Integrationsliste)

| Stelle | Event |
|---|---|
| `src/main/main.c` nach `main_init` | `EVT_SYSTEM_BOOT`, nach Task-Start `EVT_SYSTEM_READY` |
| `src/network/wlan_com.c` GOT_IP / STA_DISCONNECTED | `EVT_WLAN_CONNECTED` / `EVT_WLAN_DISCONNECTED` |
| `src/network/task_com.c` `cb_on_ready` | `EVT_SESSION_READY` |
| `src/network/task_com.c` `cb_on_dp_write` (applied) | `EVT_DP_WRITTEN` |
| `src/network/network_config.c` `network_config_save_handle` | `EVT_NETWORK_CONFIG_SAVED/RESTORED` |
| `src/network/ota_task.c` (Start / applied / failed / sig-reject) | `EVT_OTA_*` |
| `src/core/power_mgmt.c` `mode_apply` | `EVT_POWER_MODE_CHANGED` |
| `src/device/fountain_controlling.c` `set_state`/Dry-Run | `EVT_PUMP_STATE_CHANGED`, `EVT_PUMP_FAULT` |

Hinweis Schichtenmodell: `core`-Module (power_mgmt) dürfen die Komponente direkt
nutzen (Komponenten liegen UNTER allen Schichten, wie `datapoints`).

## Diagnose-Datenpunkt (neu, VOLATILE — kein DP_CFG_VERSION-Bump)

```text
DP( System_Event_Drops, U32, RO, VOLATILE, 0, NAN, NAN, 0 )   /* Queue-Überläufe */
```

## Initialisierungsreihenfolge in `main_init`

```text
debug_init -> data_store_init -> dp_init -> event_manager_init + start
-> (Rest wie bisher; Publisher/Subscriber registrieren in ihren init-Funktionen)
```

## Tests / Akzeptanzkriterien

- Host-testbar: Komponente kapselt FreeRTOS-Aufrufe — ein Host-Stub-Test (Publish →
  Dispatch → Callback-Reihenfolge, Queue-Überlauf → Drop-Zähler) unter `test/host/`.
- Live: nach OTA erscheinen `EVT_SYSTEM_BOOT/READY`, `EVT_SESSION_READY`,
  `EVT_POWER_MODE_CHANGED` in der Log-Ausgabe (temporär via `logging()`-Subscriber).
- `System_Event_Drops` bleibt im Normalbetrieb 0.
- Kein Einfluss auf den LOW-Power-Modus (Dispatch-Task blockiert auf Queue).
