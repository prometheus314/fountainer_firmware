# Watchdog-Konzept — v2 (projektangepasst für fountainer_firmware)

> Überarbeitete Fassung der generischen v1. Wesentliche Änderungen: **Konsolidierung
> mit den zwei bereits existierenden Watchdog-Ansätzen** dieses Projekts (der
> Connectivity-Watchdog in `fp_task.c` ist live getestet!), projektkonkrete Kanäle
> statt WD_MQTT & Co., Reboot-**Schleifenbremse** und **Init-Überwachung** ergänzt
> (beide fehlten in v1), Reboots ausschließlich über den bestehenden
> `core/system`-Pfad. **Paket 4 von 5** — setzt EventManager, TaskManager und
> Logging voraus.

## 1. Zielbild und WICHTIGSTE Anpassung: ein einziger Entscheider

Ohne Konsolidierung gäbe es DREI konkurrierende Wächter mit Reboot-Befugnis:

1. der bestehende **Connectivity-Watchdog** (`src/components/clientside_protocol/
   fp_task.c`: 180 s ohne Session → `fp_ws_restart()`; nach 5 Fehlversuchen + Link
   → `esp_restart()`; beide Stufen am 2026-07-06 live verifiziert),
2. der aufgeschobene **TWDT-Plan** (PANIC=y + Task-Subscriptions),
3. der neue **Applikations-Watchdog** aus diesem Paket.

**Zielbild:** Der Applikations-Watchdog ist der EINZIGE Entscheider über Recovery
und Reboot. Konkret:

- Die Deadline-/Eskalationslogik aus `fp_task.c` **zieht um** in den Kanal
  `WD_SESSION`. In der Protokoll-Komponente verbleiben nur: Heartbeat-Meldung
  (nach erfolgreichem hello_ack/Heartbeat-Versand) und die Recovery-AKTION
  `fp_ws_restart()` (wird vom Watchdog aufgerufen). Der `link_up`-Probe bleibt.
- Der **ESP-IDF-TWDT** wird gemäß dem aufgeschobenen Plan als harte Rückfallebene
  UNTER dem App-Watchdog aktiviert: `CONFIG_ESP_TASK_WDT_PANIC=y`, Timeout 60 s
  (> WS-Send-Timeout 10 s, > HTTP-Timeout 30 s), Subscriptions über den
  TaskManager (`twdt_subscribe`-Flag). Der App-Watchdog-Task meldet sich selbst an.
- **Alle Reboots** laufen über `core/system.system_reboot_deferred()` (bestehender
  DI-Pfad mit Pre-Reboot-Hook = sauberer WLAN-Teardown). Kein direkter
  `esp_restart()` mehr außer im TWDT-Panic-Pfad (Systemebene).

## 2. Zwei Ebenen (v1 bestätigt)

- **System-Watchdogs (ESP-IDF):** IWDT bleibt aktiv (ist er, 300 ms); TWDT neu
  konfiguriert wie oben — fängt harte Hänger (Task yieldet nie, Deadlock,
  App-Watchdog selbst tot). Nachweisbar via `System_Reset_Reason=6` (TASK_WDT).
- **Applikations-Watchdog:** Kanäle, Heartbeats nach ECHTEM Fortschritt,
  Deadlines, mehrstufige Recovery. Kernprinzip aus v1 unverändert: *niemals blind
  füttern; Heartbeat nur nach erfolgreich abgeschlossener Arbeit.*

## 3. Projektkonkrete Kanäle (ersetzt die v1-Tabelle mit WD_MQTT etc.)

| Kanal | Heartbeat-Quelle (nach Erfolg) | Deadline | Recovery-Stufen |
|---|---|---:|---|
| `WD_SESSION` | hello_ack ok / Heartbeat gesendet (`fp_task`) | 180 s | 1–5: `fp_ws_restart()` · 6: Reboot (nur wenn `link_up`) — exakt die heutige, getestete Semantik |
| `WD_MEASURE` | vollständiger `measure_cycle` (Druck gelesen + Statemachine getickt) | 15 s | 1: Log/Event · 2: Reboot |
| `WD_MONITOR` | vollständiger `monitor_cycle` | 15 s | 1: Log/Event · 2: Reboot |
| `WD_EVENT` | EventManager-Dispatch-Durchlauf (Idle-Marker) | 10 s | 1: Diagnose · 2: Reboot |
| `WD_LOGGING` | Flash-Task-Durchlauf (falls aktiv) | 30 s | nur degradieren (Flash-Ebene aus) — **nie Reboot** |
| später `WD_PUMP` | vollständiger PumpManager-Zyklus (Paket 5) | 1 s | 1: SSR sicher aus (Safety) · 2: Reboot |

Die Zyklus-Kanäle (`WD_MEASURE/MONITOR/PUMP`) speisen sich aus dem TaskManager:
sein Wrapper meldet den Heartbeat NACH erfolgreichem `on_cycle` (Rückgabewert
ESP_OK + Budget eingehalten) — einzelne Tasks fassen den Watchdog nicht selbst an.
`max_runtime_ms`-Überwachung liegt im TaskManager (Paket 2), der Watchdog
konsumiert nur dessen `EVT_TASK_CYCLE_OVERRUN`.

## 4. Heartbeats & Checkpoints (v1 übernommen, Beispiele projektiert)

Gültige Heartbeats: Druck erfolgreich gelesen UND Statemachine getickt; IP erhalten;
hello_ack akzeptiert; Heartbeat-Frame in TX-Queue übergeben; Dispatch-Queue leer.
Ungültig: Loop-Anfang, Fehlerpfade, „WLAN verbunden aber keine Session".

Checkpoints WD_SESSION (Beispiel): 100=WS connect angestoßen, 110=TLS ok,
120=hello gesendet, 130=hello_ack ok, 140=Heartbeat ok, 190=disconnect erkannt.

## 5. Recovery & Persistenz (v1 + zwei ERGÄNZUNGEN)

Recovery-Stufen je Kanal wie v1 (Diagnose → lokaler Retry → Subsystem-Neustart →
Reboot). Reboot-Grund wird VOR dem Neustart persistiert:

- **RTC_NOINIT + Magic** (kein Flash-Wear, überlebt SW-Reset): Kanal, Checkpoint,
  Fehlerzähler, Uptime, Recovery-Stufe.
- Beim Boot: Auswertung → `EVT_WD_BOOT_DIAGNOSIS` + ERROR-Record in den
  Previous-Boot-Log (Paket 3) + Spiegelung in neue VOLATILE-Datenpunkte:

```text
DP( System_WD_Last_Channel,    U8,  RO, VOLATILE, 0, NAN, NAN, 0 )
DP( System_WD_Last_Checkpoint, U16, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( System_WD_Reboot_Count,    U8,  RO, VOLATILE, 0, NAN, NAN, 0 )
```

### ERGÄNZUNG A — Reboot-Schleifenbremse (fehlte in v1!)

RTC-Zähler `wd_reboots_without_success`: inkrementiert vor jedem Watchdog-Reboot,
genullt bei erreichter Session (`EVT_SESSION_READY`) oder Power-On-Reset.
**Ab 3 Reboots ohne zwischenzeitlichen Erfolg: keine weiteren Reboots** — nur noch
Stufe-1-Recovery (Restarts) bis Power-Cycle. Verhindert die 18-min-Endlos-
Rebootschleife bei „WLAN ok, Server dauerhaft weg" (bekannte Analyse) und schützt
den Fon-AUTO-Betrieb offline.

### ERGÄNZUNG B — Init-Überwachung (fehlte in v1; Lücke am 2026-07-08 analysiert)

Der App-Watchdog läuft während `main_init` noch nicht; ein hängender `INIT_STEP`
bliebe unentdeckt (Busy-Hang: TWDT warnt nur ohne PANIC; blockierender Hang: nichts).
Lösung im Zuge dieses Pakets:

```c
esp_task_wdt_add(NULL);        /* main-Task, Anfang main_init            */
#define INIT_STEP(call)  ... esp_task_wdt_reset(); ...   /* je Schritt   */
esp_task_wdt_delete(NULL);     /* Ende main_init                          */
```
Mit TWDT 60 s + PANIC=y wird jeder Init-Hänger zu Panic→Reboot→`Reset_Reason=6`.
(Der bestehende Fail-Safe bei INIT_STEP-FEHLSCHLAG — Relais aus + Reboot 10 s —
bleibt unverändert.)

## 6. Integration Logging & EventManager (v1 gestrafft)

- Events: `EVT_WD_WARNING/TIMEOUT/RECOVERY_*/REBOOT_REQUESTED/BOOT_DIAGNOSIS`
  (bereits in `system_events.h`, Paket 1).
- Log-Records je Ereignis mit Kanal, Checkpoint, Zeit seit Heartbeat, Deadline,
  Fehlerzähler, Heap, Stack-Watermark (via `tm_get_stack_watermark`), Aktion.
- Der Watchdog bleibt funktionsfähig, wenn Logging/EventManager hängen
  (non-blocking Publish mit Timeout 0; eigene Entscheidung unabhängig davon) —
  `WD_EVENT`/`WD_LOGGING` überwachen genau diese beiden.

## 7. Konfiguration & Struktur

Zentrale Kanal-Tabelle (analog v1 `watchdog_channel_config_t`) in `src/main/`
(Projektwissen), die Komponente generisch:

```text
src/components/watchdog/
    include/app_watchdog.h  app_watchdog_types.h
    src/app_watchdog.c  app_watchdog_recovery.c  app_watchdog_persistence.c
src/main/watchdog_table.c      (Kanäle, Deadlines, Recovery-Strategien)
```

API wie v1 (`init/register_channel/heartbeat/report_failure/set_enabled`), Umsetzung
in Projektkonventionen. Watchdog-Task: Prio 6, 2-s-Prüfraster, selbst TWDT-subscribed.

## 8. Migrationsreihenfolge

```text
1. TWDT-Konfiguration (sdkconfig.defaults: PANIC=y, Timeout 60 s; sdkconfig
   regenerieren mit Backup+Diff) + Init-Überwachung (Ergänzung B).
2. Komponente app_watchdog + Kanal-Tabelle + RTC-Persistenz + Schleifenbremse.
3. TaskManager-Anbindung (Heartbeat nach on_cycle, twdt_subscribe).
4. WD_SESSION: Logik aus fp_task.c herauslösen (fp_task liefert nur noch
   Heartbeat + fp_ws_restart-Aktion; Zähler/Deadline/Reboot in den Watchdog).
   ACHTUNG: Verhalten muss dem Live-Test vom 2026-07-06 exakt entsprechen
   (180-s-Raster, 5 Restarts, Reboot nur bei link_up) — Regressionstest!
5. Logging-/Event-Anbindung; Boot-Diagnose.
6. Signiertes OTA + Live-Tests (siehe unten).
```

## 9. Test-/Abnahmekriterien (v1 projektiert)

- **Session-Test (Regression):** Server 25 min stoppen → Restarts im 180-s-Raster,
  Reboot bei Nr. 6 (nur wenn WLAN steht), `System_Reset_Reason=3` + neue
  WD-Diagnose-DPs gefüllt; nach 3 Reboots ohne Erfolg KEIN weiterer Reboot
  (Schleifenbremse), Restarts laufen weiter; Server wieder an → Erholung + Zähler 0.
- **Task-Hänger:** Debug-Kommando blockiert `measure_cycle` → `WD_MEASURE`-Timeout
  → Event/Log → Reboot; harte Endlosschleife → TWDT-Panic (`Reset_Reason=6`).
- **Init-Hänger:** künstlicher Block in einem INIT_STEP → TWDT-Reboot ≤ 60 s.
- **Logging blockiert:** Flash-Queue geflutet → Watchdog entscheidet weiter,
  `WD_LOGGING` degradiert nur.
- **Boot-Diagnose:** nach jedem WD-Reboot erscheint der Grund im Previous-Boot-Log
  und in `System_WD_Last_*`; Web-UI zeigt die DPs.
- Kein Falsch-Trigger über 24 h Normalbetrieb inkl. LOW-Modus-Zyklen und OTA.
