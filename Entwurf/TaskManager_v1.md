# TaskManager — v2 (projektangepasst für fountainer_firmware)

> Überarbeitete Fassung der generischen v1: Platzhalter-Tasks (data_reader,
> graphql_pull/push) durch die realen Tasks dieses Projekts ersetzt, Ablageort und
> Grenzen an die bestehende Architektur angepasst, Zyklus-/Stack-Überwachung ergänzt
> (Vorleistung für den Watchdog, Paket 4). **Paket 2 von 5** — setzt Paket 1
> (EventManager) voraus.

## Zweck

Generische Lifecycle- und Periodik-Schicht über FreeRTOS für zyklische
Applikations-Tasks: Registrierung, Start, kooperatives Stoppen, festes Zeitraster
(`xTaskDelayUntil`), zentrale Konfiguration (Intervall/Stack/Priorität/Core) —
plus **Überwachung** (Zykluslaufzeit, Stack-Watermark) mit Meldung über den
EventManager. Ersetzt nicht den FreeRTOS-Scheduler.

Fachlogik wird als Callback-Tripel geliefert statt als eigene Endlosschleife:

```c
esp_err_t <task>_start(tm_task_ctx_t *ctx);   /* einmalig  */
esp_err_t <task>_cycle(tm_task_ctx_t *ctx);   /* alle period_ms; kehrt zurück! */
esp_err_t <task>_stop (tm_task_ctx_t *ctx);   /* beim kooperativen Stopp        */
```

## Geltungsbereich in DIESEM Projekt (wichtigste Anpassung)

**Unter TaskManager-Verwaltung kommen (App-Tasks):**

| Task-ID | heutige Quelle | Periode | Stack | Prio | Core |
|---|---|---:|---:|---:|---:|
| `TM_TASK_MEASURE` | `src/device/task_measure.c` (eigene Schleife → on_cycle) | 5000 ms¹ | 4096 | 4 | 1 |
| `TM_TASK_MONITOR` | `src/main/main.c` `monitor_task` (→ on_cycle) | 5000 ms | 4096 | 3 | 0 |
| später `TM_TASK_PUMP` | PumpManager (Paket 5) | 200 ms | 4096 | 6 | 1 |

¹ sinkt mit Paket 5 auf 200 ms für den Druckpfad (siehe PumpManager_v1.md §Messrate).

**Bewusst NICHT unter TaskManager-Verwaltung:**

- `fp_task`, `fp_tx` — leben in der eigenständigen Komponente
  `src/components/clientside_protocol` (bleibt in sich geschlossen/wiederverwendbar).
- der `esp_websocket_client`-Task (fremde Managed-Component).
- `com_starter` (`src/network/task_com.c`) — einmalig, blockiert designgemäß auf
  einer Semaphore.
- OTA-Task (`ota_run`) — **One-Shot**, kein periodisches Modell. Optional später eine
  `tm_register_oneshot()`-Erweiterung; im ersten Schritt bleibt er wie er ist.
- `reboot`-Task (`core/system`) — trivialer One-Shot.

Umbauaufwand ist klein: beide Bestands-Schleifen sind bereits sauber zyklisch;
`task_measure_run`-Rumpf wird zu `measure_cycle()`, die Klima-Unterperiode (60 s)
bleibt interne Zählerlogik im Callback.

## Ablageort

```text
src/components/task_manager/          (generische, wiederverwendbare Komponente)
    CMakeLists.txt
    include/task_manager.h
    src/task_manager.c

src/main/task_table.c / task_table.h  (PROJEKTSPEZIFISCH: IDs, Konfiguration,
                                       g_task_definitions[], Registrierhelfer)
```

Abweichung zu v1: `task_ids.h`/`task_manager_config.h`/`task_manager_tasks.*`
werden zu EINER projektspezifischen Tabelle in `src/main/` zusammengefasst —
die Komponente bleibt frei von Projektwissen (Schichtenmodell).

## API (aus v1 übernehmbar, um Überwachung erweitert)

```c
typedef struct {
    const char *name;
    tm_task_callback_t on_start, on_cycle, on_stop;
    void *user_arg;
    uint32_t period_ms;
    uint32_t max_runtime_ms;      /* NEU: Budget je on_cycle; 0 = unbegrenzt   */
    uint32_t stack_size;
    UBaseType_t priority;
    BaseType_t core_id;
    bool twdt_subscribe;          /* NEU: Task beim ESP-IDF-TWDT anmelden      */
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

/* NEU: für Watchdog (Paket 4) und Diagnose */
TaskHandle_t tm_get_handle(tm_task_id_t id);
uint32_t     tm_get_last_cycle_ms(tm_task_id_t id);     /* Laufzeit letzter Zyklus */
UBaseType_t  tm_get_stack_watermark(tm_task_id_t id);
```

`TASK_MANAGER_MAX_TASKS`: **8** (statt 20 in v1) — statischer RAM, real brauchen wir 3.

## Wrapper-Verhalten (v1 + Überwachung)

```text
on_start()
while (!stop_requested) {
    t0 = esp_timer_get_time()
    on_cycle()                       -> Fehler nur loggen (wie v1)
    dt = ... 
    if (max_runtime_ms && dt > max_runtime_ms)
        event_manager_publish(EVT_TASK_CYCLE_OVERRUN, {id, dt})
    if (twdt_subscribe) esp_task_wdt_reset()      /* nur nach vollständigem Zyklus */
    xTaskDelayUntil(&last_wake, period_ticks)
}
on_stop(); finished_sem; vTaskDelete(NULL)
```

Lifecycle-Events über den EventManager: `EVT_TASK_STARTED/STOPPED` mit
`task_event_info_t {tm_task_id_t id; int reason;}`.

**Stack-Überwachung wandert hierher:** der TaskManager prüft im eigenen Kontext
(oder vom Monitor-Zyklus getriggert) die Watermarks aller registrierten Tasks und
publiziert `EVT_TASK_STACK_LOW` (Schwelle 128 Wörter, edge-triggered). Ersetzt
`task_health_check()` in `src/main/main.c`.

## Callback-Regeln (unverändert aus v1)

- keine Endlosschleife, keine dauerhafte Blockierung, blockierende APIs mit Timeout
- nach erledigter Arbeit zurückkehren (`xQueueReceive(..., pdMS_TO_TICKS(100))`-Muster)

## Migration (konkrete Schritte)

```text
1. Komponente src/components/task_manager anlegen (v1-Referenzimpl. + Erweiterungen).
2. src/main/task_table.c: TM_TASK_MEASURE + TM_TASK_MONITOR definieren.
3. task_measure.c: Schleifenrumpf → measure_start/cycle/stop; task_measure_start()
   und den TaskHandle-Export entfernen (macht jetzt der TaskManager).
4. main.c: monitor_task-Rumpf → monitor_cycle; task_health_check() entfernen
   (ersetzt durch TaskManager-Stack-Watch); Start-Sequenz:
   tm_init → tm_register_configured → tm_start_all (statt Einzelstarts).
5. Host-Tests + Build + signiertes OTA + Live-Verifikation:
   dp_report läuft weiter im 10-s-/60-s-Raster, System_*-DPs weiter gefüllt,
   EVT_TASK_STARTED×2 sichtbar, LOW-Modus-Zyklus unverändert.
```

## Grenzen (aus v1, projektbestätigt)

Geeignet: zyklisches Messen/Verarbeiten/Überwachen. Nicht vorgesehen: ISRs,
dauerhafte Server-Loops (WS-Client!), Low-Level-Treiber, Ersatz für Scheduler
oder für die Protokoll-Komponente.
