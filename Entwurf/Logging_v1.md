# Logging-System — v2 (projektangepasst für fountainer_firmware)

> Überarbeitete Fassung der generischen v1. Wesentliche Änderungen: **GraphQL durch
> das Fountain-v2.2-Protokoll ersetzt** (inkl. konkretem Server-Arbeitsanteil),
> Datenpunkte auf unser X-Macro-Schema gemappt, Migrationspfad für das bestehende
> `logging()`-Makro, Partitionstabellen-Warnung (USB-Meilenstein), Power-LOW-Regeln.
> **Paket 3 von 5** — setzt EventManager (1) und TaskManager (2) voraus.

## 1. Ziel

Strukturiertes, abschaltbares Diagnose-Logging mit zwei Pufferebenen:

- **RAM-Ringbuffer** (flüchtig, Laufzeit-Logs, vom Server per Protokoll abholbar)
- **Flash-Boot-/Fehlerlog** (persistent, überlebt Reboot; WARN/ERROR/Boot-Ereignisse)

Der Linux-Server holt Logs **pull-basiert** über das bestehende, verschlüsselte
Fountain-v2.2-Protokoll ab und speichert sie dauerhaft. Der ESP hält nur Puffer vor.

## 2. Bezug zum Bestand (ersetzt Kap. „Ausgangslage" der v1)

Vorhanden in DIESEM Projekt:

- Fountain-v2.2-WebSocket-Protokoll, wss+mTLS (`src/components/clientside_protocol`,
  Server: `fountainer_server/fountain_proto` + `server/app.py`) — **kein GraphQL!**
- Datenpunkt-System `src/components/datapoints` (X-Macro `dp_list.def`, Snake_Case,
  NVS-Region kontigu, `DP_CFG_VERSION`) — **keine Punktnotation `diag.log.*`!**
- Log-Bestand: `core/debug.c` mit `logging(target, level, tag, fmt, ...)`-Makro an
  ~150 Aufrufstellen; Level `DBG_LVL_VERBOSE/MEDIUM/LOW`; Konfigurations-DP
  `DATA_LOGGING_ALLOW_REMOTE` (Bitmaske im data_store); Remote-Pfad ist heute ein
  **No-op** (`task_com_message_send` sendet nichts) — genau diese Lücke schließt
  dieses Paket.

## 3. Architektur (v1 bestätigt, Bridge konkretisiert)

```text
Module ──logging()──► Logging Core ──► RAM-Ring ──► Protokoll log_read (Server-Pull)
        └─Events────► Event-Bridge ─┘         └──► Flash-Queue ──► logstore-Partition
```

- Der normale Logpfad bleibt kurz/deterministisch (Levelcheck → Record → Ring;
  optional non-blocking Queue-Send Richtung Flash-Task). Kein Heap, kein Netz.
- Die Event-Bridge (Subscriber am EventManager) mappt AUSGEWÄHLTE Events auf Records
  (Tabelle unten) — nicht jedes Event wird geloggt.

## 4. Logrecord (v1 übernommen)

`log_record_t` mit `seq`, `boot_id`, `uptime_ms`, `event_id`, `module_id`, `level`,
`args[4]`, `text[48]`, `crc`. Semantik liegt in `event_id`+`args`; der Server
erzeugt daraus lesbare Meldungen (spart Funk/Flash/RAM).

Level-Mapping zum Bestand (Fassade, s. §8):

```text
DBG_LVL_LOW     -> LOG_LEVEL_INFO   (heutige "wichtige" Meldungen)
DBG_LVL_MEDIUM  -> LOG_LEVEL_DEBUG
DBG_LVL_VERBOSE -> LOG_LEVEL_TRACE
(ERROR/WARN neu, für Fehlerpfade/Watchdog/Events)
```

## 5. Speicher

- RAM-Ring: **32 KiB** statisch (Default v1 bestätigt; ~250 Records).
- Flash: eigene Partition `logstore, data, 0x40, 128K`, 2 Slots à 64 K
  (aktueller Boot / vorheriger Boot), append-only, nur WARN/ERROR/Boot.

### ⚠️ Migrations-Blocker Partitionstabelle (neu gegenüber v1)

Eine geänderte `partitions.csv` ist **NICHT per OTA ausrollbar**. Der `logstore`
erfordert einmalig USB-Flash inkl. Flash-Erase (NVS geht verloren → network.json-
Defaults greifen, wie beim TLS-Rollout erprobt). **Planung:** diesen USB-Meilenstein
mit dem PumpManager-Rollout (Paket 5) bündeln — bis dahin kann das Paket ohne
Flash-Ebene (nur RAM-Ring + Protokoll) bereits vollständig in Betrieb gehen;
`logging_flash.c` wird per Kconfig/Define zugeschaltet, sobald die Partition existiert.
(Alternative NVS-Fehlerlog wurde verworfen: zu klein, Wear auf der Config-Partition.)

## 6. Datenpunkte (ersetzt `diag.log.*` aus v1)

RW/NVS (→ `DP_CFG_VERSION`-Bump, kontigu in die NVS-Region):

```text
DP( Log_Enabled,        BOOL, RW, NVS, 1, NAN, NAN, 0 )
DP( Log_Runtime_Level,  U8,   RW, NVS, 3, 0.0f, 5.0f, 0 )   /* INFO  */
DP( Log_Flash_Level,    U8,   RW, NVS, 2, 0.0f, 5.0f, 0 )   /* WARN  */
```

RO/VOLATILE (Statistik, erscheint im dp_report):

```text
DP( Log_Next_Seq,           U32, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( Log_Dropped,            U32, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( Log_Prev_Boot_Available,BOOL,RO, VOLATILE, 0, NAN, NAN, 0 )
```

Kommandopunkt nach dem erprobten `Network_Save`-Muster (VOLATILE, Interception in
`task_com.c` VOR dem dp_write-Batch):

```text
DP( Log_Command, U8, RW, VOLATILE, 0, 0.0f, 3.0f, 0 )
    1 = clear_runtime   2 = ack_previous_boot   3 = force_flush
```

Vereinfachung gegenüber v1: **keine 7 Modul-Level-DPs** im ersten Schritt — ein
globales Runtime-Level genügt; Modul-Filter später bei Bedarf.
Der Alt-DP `DATA_LOGGING_ALLOW_REMOTE` (data_store-Bitmaske) wird durch
`Log_Enabled`/`Log_Runtime_Level` abgelöst (Migration in `core/debug.c`).

## 7. Protokoll-Erweiterung (ersetzt Kap. 11 „GraphQL" der v1 vollständig)

Neue Nachrichten im Fountain-v2.2-Schema (Vokabular analog `dp_read`/`dp_report`):

```text
s2c  log_read      {since_seq, min_level, max_records}     auth=control (signiert)
c2s  log_batch     {boot_id, first_seq_available, next_seq,
                    dropped_count, overflow, records[]}     in_reply_to
s2c  log_read_prev {min_level, max_records}                 signiert
c2s  log_batch     (wie oben, boot_id = vorheriger Boot)
s2c  log_ack_prev  {boot_id}                                signiert
c2s  log_ack_result{ok}
```

Record im JSON: `{seq, up_ms, ev, mod, lvl, args[], txt}` — kompakt, `max_records`
Default 64 (WS-Frame-Größe/TX-Queue beachten; Frames > Buffer sind seit dem
TX-Queue-Umbau unkritisch, aber klein halten).

**Arbeitsanteil Firmware:** `fountain_msgs.*` (+Builder/Parser), `fp_session.c`
(Dispatch; Antwort über die bestehende TX-Queue), Anbindung Logging-API in
`task_com.c` (Callback wie `fill_snapshot`).

**Arbeitsanteil Server (in v1 unterschlagen — hier verbindlich):**

```text
fountain_proto_schema/schema.py  -> neue Messages, _messages.py REGENERIEREN
fountain_proto/session.py        -> log_read()/log_read_prev()/log_ack_prev()
server/app.py                    -> Poll-Loop (Reboot-Erkennung via boot_id,
                                    prev-boot zuerst + ack, dann sinceSeq-Polling),
                                    Ablage z.B. logs/<device>/<boot_id>.jsonl
server/web.py + index.html       -> Log-Ansicht (Tabelle, Level-Filter)
tests/                           -> pytest: Simulator liefert log_batch,
                                    Overflow-/Reboot-/Ack-Fälle
```

Polling-Intervalle **an den LOW-Modus angepasst** (v1-Werte verworfen):

```text
Bootphase (erste 60 s): 2 s     Normalbetrieb: 60 s (= LOW-Raster!)
Fehlerzustand:          10 s
```

## 8. Migration des bestehenden `logging()`-Makros

`core/debug.h` bleibt API-stabil (150 Aufrufstellen unangetastet): `logging()`
wird zur Fassade, die (a) wie heute lokal auf die Konsole schreibt und (b) in den
neuen Logging Core emittiert (`module_id` aus dem Tag gemappt, generische
`event_id = LOG_EVT_TEXT`, Text als `txt`). Neue/kritische Pfade nutzen direkt die
typisierten Makros `LOGE1/LOGW2/...` mit echten Event-IDs. Der bisherige
Remote-Sink-Hook (`debug_remote_sink_set`) entfällt ersatzlos (Pull statt Push).

**Ergänzung (neu):** `esp_log_set_vprintf()`-Hook fängt die ESP-IDF-eigenen Logs ein
(esp-tls-, websocket_client-, wifi-Fehler) und emittiert sie ab Level WARN als
Records — erfahrungsgemäß die wertvollsten Diagnosen dieses Projekts (alle bisherigen
Netzwerk-Diagnosen basierten auf genau diesen Zeilen).

## 9. Event-Bridge (Auswahl, ersetzt v1-Beispiele)

| Event | Record |
|---|---|
| `EVT_SYSTEM_BOOT` | INFO `LOG_EVT_BOOT` args: reset_reason |
| `EVT_WLAN_DISCONNECTED` | WARN `LOG_EVT_WLAN_DISC` args: reason |
| `EVT_SESSION_READY/LOST` | INFO/WARN |
| `EVT_OTA_*` | INFO; FAILED/REJECTED_UNSIGNED → ERROR |
| `EVT_PUMP_FAULT` | ERROR args: fault_code, pressure |
| `EVT_WD_*` (Paket 4) | WARN/ERROR inkl. Kanal/Checkpoint |
| `EVT_TASK_CYCLE_OVERRUN/STACK_LOW` | WARN |

Hochfrequentes (dp_report, Messwerte) wird NICHT über Events geloggt.

## 10. Tasks & Power-Regeln

- `log_flash`-Task (nur mit Partition): Queue 32 Records, Prio niedrig, Stack 3 K —
  Registrierung über den **TaskManager** ist NICHT nötig (queue-getrieben, kein
  Zyklus); TWDT-Anmeldung optional.
- **Power-LOW-Verträglichkeit (neu):** Der Logpfad und der Flash-Task rufen NIEMALS
  `power_mgmt_activity_note()` auf; ein `log_read` vom Server gilt dagegen als
  benannter Lesezugriff und darf (wie heute benanntes `dp_read`) aufwecken — bewusst,
  weil der Server dann aktiv diagnostiziert.

## 11. Boot-Ablauf (v1 präzisiert auf `main_init`)

```text
debug_init (Konsole sofort) -> logging_init_early (boot_id, Ring, Reset-Grund,
Prev-Slot-Erkennung; VOR dp_init nutzbar) -> data_store/dp_init -> EventManager
-> TaskManager -> logging_start (DP-Konfig laden, Bridge subscriben, Flash-Task)
-> übrige Module/Tasks
```

Previous-Boot-Reclaim: 30 s nach `EVT_SESSION_READY` als überschreibbar markieren,
liefern solange vorhanden (v1-Regel bestätigt).

## 12. Modulstruktur

```text
src/components/logging/
    include/logging.h  logging_events.h  logging_levels.h
    src/logging_core.c logging_ring.c logging_flash.c
        logging_event_bridge.c logging_dp.c
```

(GraphQL-Dateien der v1 entfallen; Protokoll-Anbindung liegt in
`clientside_protocol` + `task_com.c`, nicht in dieser Komponente.)

## 13. Akzeptanzkriterien (v1 gekürzt/präzisiert)

- `Log_Enabled=false` → Logpfad kostet nur den Fast-Check (keine Records/Queues).
- Server holt RAM-Logs per `log_read(sinceSeq)` über wss+mTLS; Overflow wird als
  `overflow=true` + Lücke gemeldet; Web-UI zeigt die Logs.
- Nach Reboot: Server erkennt neue `boot_id`, holt Previous-Boot-Log, ack't ihn;
  Log enthält Reset-Grund (bei Watchdog-Reboot inkl. Kanal, Paket 4).
- ESP-IDF-Fehlerzeilen (esp-tls etc.) erscheinen als WARN/ERROR-Records.
- Gerät erreicht weiterhin den LOW-Modus; Chip-Temp-Niveau unverändert (~40 °C LOW).
- pytest (Server) und Host-Test (Ringbuffer: seq/overflow/read-since) grün.
- Flash-Ebene: erst mit dem USB-Meilenstein (Paket 5); bis dahin per Define aus.
