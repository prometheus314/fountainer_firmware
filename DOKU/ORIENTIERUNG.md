# Orientierung im Code

Wegweiser fuer Einsteiger. Architekturbilder: [README](../README.md#architektur).

## Verzeichnisstruktur

| Pfad | Inhalt |
|---|---|
| `src/main/` | `main.c` (Bootsequenz, Verdrahtung, 5-s-Monitor), `task_table.c`, `watchdog_table.c` |
| `src/device/` | Pumpenlogik (`pump_manager` rein, `pump_task`), Messung, `command`, `hal`, AM2302, Status-LEDs, CANopen-Bindung |
| `src/network/` | WLAN, Protokoll-Anbindung `task_com`, OTA, `network_config`, Link-Score, `local_server/` (WSS :4443) |
| `src/core/` | Reboot-Pfad, Debug-Ausgabe, Power-Management, `data_store` |
| `src/components/` | wiederverwendbare Komponenten ohne Pumpenwissen: `datapoints`, `clientside_protocol`, `event_manager`, `task_manager`, `logging`, `watchdog`, `canopen`, `pressure_history`, `factory_config`, `scripting`, `web_ui` |
| `src/selftest/` | On-Target-Selbsttest (nur `esp32s3_test`) |
| `test/host/` | Host-Tests mit Mocks und Stubs |
| `simulator/` | Drucksimulator (C++) |
| `tools/` | PlatformIO-Pre/Post-Skripte, Serienfertigung, Vendoring |
| `examples/scripts/` | Beispiel-Scripte (JavaScript), werden im Host-Test ausgefuehrt |
| `DOKU/` | Dokumentation; `Entwurf/` enthaelt historische Entwurfsdokumente, auf die Code-Kommentare verweisen |

## Schichten

Die Komponenten unter `src/components/` bekommen ihr Anwendungswissen nur
ueber injizierte Callbacks und Tabellen: `fp_config_t` (Protokoll),
`dp_list.def` (Datenpunkte), `system_events.h` (Events),
`task_table.c`/`watchdog_table.c` (Tasks, Ueberwachung).

## Tasks

| Task | Prio | Core | Takt | Aufgabe |
|---|---|---|---|---|
| `pump_task` | 6 | 1 | 200 ms | Druckregelung, sicherheitskritisch |
| `app_wd` | 6 | 0 | 2 s | Watchdog-Kanaele |
| `reboot` | 6 | – | einmalig | verzoegerter, sauberer Neustart |
| `canopen` | 5 | 0 | 10 ms | CANopen-Slave (TWAI) |
| `event_mgr` | 5 | – | Queue | Event-Verteilung |
| `fp_task` / `fp_tx` | 5 | – | 1 s / Queue | Protokoll-Supervisor / serialisiertes Senden |
| `com_starter` | 5 | 1 | Semaphore | startet das Protokoll nach WLAN-Verbindung |
| `task_measure` | 4 | 1 | 5 s | Klimamessung |
| `ota` | 4 | – | bei Bedarf | Download und Pruefung |
| `main_monitor` | 3 | 0 | 5 s | System-Datenpunkte |
| `local_worker` | 3 | – | Queue | lokaler WSS-Server |
| `httpd` (Web-UI) | 3 | – | Anfrage | HTTP :80 |
| `log_flash` | 2 | – | Queue | Flash-Log schreiben |
| `script` | 2 | 0 | 1 s | Benutzer-Script (Duktape), nur wenn aktiv |

Periodische Tasks stehen in `src/main/task_table.c`, die Ueberwachungskanaele
in `src/main/watchdog_table.c`.

## Einstiegspunkte

- Boot: `app_main()` -> `main_init()` in `src/main/main.c` (Reihenfolge der Initialisierung).
- Regelung: `pump_task_cycle()` in `src/device/pump_task.c`, Entscheidungen in `pump_manager.c`.
- Protokoll: `task_com_start()` in `src/network/task_com.c` (Callbacks fuer `dp_write`, Kommandos, Logs).
- Datenpunkte: `src/components/datapoints/dp_list.def`.
- Events: `src/components/event_manager/include/system_events.h`.

## Typische Aenderungen

### Neuer Datenpunkt

1. Eine `DP(...)`-Zeile in `dp_list.def` ergaenzen; NVS-ids nie
   wiederverwenden ([Datapoints.md](Datapoints.md)).
2. Schreiber/Leser im Modul ueber `DP_REF(...)` bzw. die Setter.
3. `tools/lint_datapoints.py` prueft beim Build; CANopen-EDS und Server-Metadaten
   werden neu erzeugt (`DOKU/canopen/`).
4. Grenzen/Querbezuege ggf. im Host-Test `test/host/test_datapoints.c` absichern.

### Neues Kommando (RPC)

1. Zuordnung und Ausfuehrung in `src/device/command.c` (einzige Stelle, die
   Steuerfunktionen aufruft).
2. Test in `test/host/test_command.c`.
3. Server-Seite und [Protocol_Reference.md](Protocol_Reference.md) nachziehen.

Fuer einfache Aktionen reicht oft ein Kommando-Datenpunkt (wie
`Fon_Pump_Command`), der dann auch ueber CANopen und Scripte erreichbar ist.

### Neue periodische Aufgabe

Eintrag in `task_table.c` (Takt, Laufzeitbudget, Stack, Prioritaet, Core),
bei Bedarf einen Watchdog-Kanal in `watchdog_table.c`. Kommunikation mit
anderen Tasks nur ueber den Event-Manager.

### Neuer Event

Event-ID in `system_events.h`, Publizieren mit `event_manager_publish()`,
Abonnieren mit `event_manager_subscribe()`.

### Neustart

Immer ueber `system_reboot_deferred()` (sauberer WLAN-Abbau).

## Weitere Doku

Protokoll [Protocol_Reference.md](Protocol_Reference.md) · Robustheit
[Robustness.md](Robustness.md) · Hardware [Hardware.md](Hardware.md) ·
Scripting [Scripting.md](Scripting.md) · Gesamtueberblick
[Projektuebersicht.md](Projektuebersicht.md).
