# PumpManager — v2 (projektangepasst für fountainer_firmware)

> Überarbeitete Fassung der generischen v1. Wesentliche Änderungen: **Blocker
> Sensor-Skalierung** benannt (v1 nimmt 0–10 bar an, verbaut ist 0–500 PSI!),
> Konfiguration über die BESTEHENDEN `Fon_*`-Datenpunkte statt einer neuen
> Config-Insel, **Protokoll-Kompatibilität** (dp_state 0–5, `set_state
> On/Off/Auto/Manual` — der Fernsteuer-AUTO-Modus fehlte in v1 komplett),
> nicht vorhandene Hardware (Not-Aus, Relay-Feedback) optionalisiert,
> Host-Testbarkeit als Pflicht, Migrationspfad von `fountain_controlling`.
> **Paket 5 von 5** — setzt Pakete 1–4 voraus; höchstes Betriebsrisiko, daher zuletzt.

## 0. BLOCKER vor Implementierungsbeginn: Anlagen-/Sensor-Kennwerte klären

Widerspruch zwischen v1 und realer Hardware (`src/device/hal.c`):

```text
v1-Annahme:  Drucksensor 0–10 bar, Systemdruck ~5 bar,
             Schwellen 4.70/5.10/3.40 bar, plausible Spannung < 3.25 V
Real (hal.c): 0,5–4,5 V  ->  0–500 PSI  ≈  0–34,5 bar  (PSI_TO_BAR),
             ADS1115 PGA ±4,096 V; Testbed misst aktuell ~0,05 bar (drucklos)
```

Vor Paketstart zu klären (Nutzer-Input / Messung an der realen Anlage):

1. Tatsächlicher Sensortyp/-bereich (0–10 bar ODER 0–500 PSI?) — ggf. `hal.c`
   korrigieren bzw. über die vorhandenen (bisher ungenutzten!) DPs
   `Fon_Sensor_Offset`/`Fon_Sensor_Scale` kalibrieren.
2. Reale Druckniveaus: geschlossen / Handventil / Speicherventil / kritisch.
3. `pressure_sensor_plausible()`-Grenzen an die reale Kette (Sensor→ADS1115) anpassen;
   Diagnosewert existiert bereits: `Fon_Sensor_Voltage_mV` (<500 mV = Bruch).

Alle v1-Zahlenwerte (4.70/5.10/3.40, k-Faktoren, Zeiten) sind daher **Konfigurations-
Startwerte**, keine Code-Konstanten.

## 1. Ziel

Deterministische, fail-safe Pumpensteuerung (SSR) auf Druckbasis mit erweiterter
Statemachine, Demand-Klassifikation, Anomalie-Score und vollständigem
Beobachtungs-Datenmodell — als Ersatz für `src/device/fountain_controlling.c`,
integriert in TaskManager (200-ms-Zyklus), EventManager, Logging und Watchdog
(`WD_PUMP`, 1 s, kritisch).

Designprinzipien der v1 bleiben: fail-safe (Fehler latchen, SSR aus, manuelle
Quittierung), nicht blockierend, Regelung/Beobachtung getrennt, zyklisch abgesichert.

## 2. Protokoll-Kompatibilität (NEU — in v1 nicht bedacht)

Server, Web-UI und Host-Tests erwarten das Fountain-v2.2-Vokabular:

- `Fon_Current_State` als dp_state **0–5** (Init/Off/On/Auto/Manual/Fault, Spec §5.2)
- Kommandos: `set_state On|Off|Auto|Manual`, `turn_on_duration`, `restart`
- Bestehende Report-Punkte: `Fon_Current_Pressure`, `Fon_Relay_Output`,
  `Fon_Run_Time`, `Fon_Remaining_Time`, `Fon_Cycles_Total`, `Fon_Sensor_Voltage_mV`

Konsequenzen:

1. **Mapping PM-State → dp_state** (Report bleibt kompatibel):

```text
PM_INIT                          -> 0 Init
PM_IDLE/PRESSURE_DROP/LOCKOUT/
PM_RECOVERING (Modus MANUAL)     -> 1 Off      (Modus AUTO -> 3 Auto)
PM_STARTING/PM_RUNNING           -> 2 On
PM_MAINTENANCE                   -> 4 Manual
PM_FAULT                         -> 5 Fault
```

2. **Betriebsmodus ergänzen** (fehlte in v1): `PM_MODE_MANUAL` (Fernsteuerung: Pumpe
   läuft nur auf `set_state On`/`turn_on_duration`) vs. `PM_MODE_AUTO` (Statemachine
   regelt selbsttätig auf Druck). `set_state Auto/Manual` schaltet den Modus —
   exakt die heutige `fountain_mode_set`-Semantik. v1s `PM_STATE_MANUAL` wird zu
   `PM_MAINTENANCE` (Wartungsmodus) umbenannt, um die Kollision aufzulösen.
3. **Fehler-Quittierung übers Protokoll** statt GPIO: `EVT_MANUAL_RESET` der v1 wird
   ein Kommandopunkt `Fon_Fault_Ack` (U8, RW, VOLATILE, Interception wie
   `Network_Save`) — bedienbar aus der Web-UI. `restart`-Kommando bleibt erhalten
   (Neustart des Pumpzyklus).

## 3. Konfiguration über Datenpunkte (ersetzt v1 §7 `pump_config_t`-Defaults)

Bereits vorhanden und JETZT endlich verdrahtet (RW/NVS):

```text
Fon_Min_Pressure        -> pressure_on_bar
Fon_Max_Pressure        -> pressure_off_bar
Fon_Min_On_Time         -> min_pump_on
Fon_Max_On_Time         -> max_pump_runtime
Fon_Dry_Run_Detect_Time -> Trockenlauferkennung (bleibt!)
Fon_Dry_Run_Min_Rise    -> Trockenlauferkennung (bleibt!)
Fon_Alert_High_Pressure -> Überdruck-Alert (bleibt)
Fon_Alert_Low_Pressure  -> critical_pressure (bisher UNGENUTZT -> jetzt verdrahtet)
Fon_Check_Valve_Timeout -> recovery timeout   (bisher UNGENUTZT -> verdrahtet)
Fon_Pressure_Drop_Rate  -> pressure_drop_confirm (bisher UNGENUTZT -> verdrahtet)
Fon_Sensor_Offset/Scale -> Sensor-Kalibrierung (bisher UNGENUTZT -> in hal/measure)
Fon_Report_Interval     -> Zeitreihen-Log-Rate (bisher UNGENUTZT -> Paket 3)
```

Neu in `dp_list.def` (RW/NVS → `DP_CFG_VERSION`-Bump; Werte = Startwerte, nach
Kennwert-Klärung §0 festlegen):

```text
Fon_Min_Off_Time (U16, s)      Fon_Filter_Alpha (F32)
Fon_Max_Starts_Per_Hour (U8)   Fon_Stable_Slope (F32, bar/s)
Fon_Hand_Min/Max_Pressure, Fon_Tank_Min/Max_Pressure (F32)  /* Demand-Bänder */
Fon_Hand/Tank/Unknown_Max_Duration (U16, min)
Fon_Flow_K_Hand, Fon_Flow_K_Tank (F32)                      /* Kalibrierung */
```

Neu RO/VOLATILE (Beobachtung; erscheinen im dp_report, kein Version-Bump):

```text
Fon_Pressure_Filtered, Fon_Pressure_Slope, Fon_Demand_State,
Fon_Anomaly_Score, Fon_Event_Duration, Fon_Event_Min_Pressure,
Fon_Est_Flow_L_Min, Fon_Est_Volume_L_Total, Fon_Fault_Code,
Fon_Starts_Per_Hour
```

Web-UI: neue DPs erscheinen automatisch in der Volltabelle; `DP_META`-Einheiten und
`WRITABLE`-Liste serverseitig ergänzen (kleiner UI-Anteil einplanen).

## 4. Statemachine (v1 übernommen, drei Anpassungen)

v1-Zustände PRESSURE_DROP/STARTING/RUNNING/RECOVERING/LOCKOUT/FAULT + Fehler-Latch
werden übernommen — sie verallgemeinern die heutige Statemachine sauber. Anpassungen:

1. `PM_STATE_MANUAL` → `PM_MAINTENANCE` (s. §2); zusätzlich Modus AUTO/MANUAL
   orthogonal zum Zustand (heutige Semantik: MANUAL startet nur auf Kommando,
   nutzt aber dieselben Schutzpfade Min-On/Max-On/Dry-Run/Critical).
2. **Dry-Run-Erkennung beibehalten** (fehlt in v1!): kein Druckanstieg
   `Fon_Dry_Run_Min_Rise` binnen `Fon_Dry_Run_Detect_Time` nach Start → FAULT
   (`PM_FAULT_DRY_RUN`). Das ist der wichtigste Brunnen-Schutz des Bestands und
   bereits host-getestet.
3. Nicht vorhandene Hardware optionalisieren: `emergency_stop`, `relay_feedback`,
   Reset-Taster → hinter `#ifdef PM_HAVE_ESTOP` etc., im Testbed deaktiviert;
   Quittierung über `Fon_Fault_Ack` (§2.3).

Fehlercodes: v1-Liste + `PM_FAULT_DRY_RUN`; `PM_FAULT_RELAY_FEEDBACK_MISMATCH`
nur unter `#ifdef`.

## 5. Mess-/Task-Architektur (an Bestand angepasst)

- **Messrate-Voraussetzung:** heute misst `task_measure` alle 5 s — der PumpManager
  braucht 5 Hz Druck (200-ms-Zyklus, 3-s-Drop-Bestätigung). Umsetzung: Druckpfad
  (`hal_pressure_read` + EMA/Slope) in den 200-ms-`TM_TASK_PUMP`-Zyklus; Klima (60 s)
  und Chip-Temp bleiben im 5-s-`TM_TASK_MEASURE`. ADS1115-Single-Shot (~10 ms) und
  I2C-Last sind unkritisch; **Power-LOW-Impact messen** (Chip-Temp-DP beobachten;
  Erwartung: vernachlässigbar, Modem-Sleep dominiert).
- Ringbuffer für Statistik: v1 (5 Hz × 300 s ≈ 18 KB) ok — statisch, RAM-Budget passt
  (>180 KB frei).
- SSR bleibt hinter `hal_relay_set()` (LEDC); „RelayDriver"-Anforderungen der v1
  (definierter Aus-Zustand beim Boot) erfüllt `hal.c` bereits.
- Watchdog: `WD_PUMP`-Heartbeat NACH vollständigem Zyklus (Eingänge→Statemachine→
  Ausgang→Queues); Ausbleiben → Safety: SSR aus über zentrale Funktion, dann Reboot
  (Kanal-Konfiguration in Paket 4).

## 6. Logging (auf Paket 3 abgebildet, ersetzt v1 §17 CSV/SD)

- **Zeitreihe:** 1-Hz-Records (`LOG_EVT_PM_SAMPLE`, args: p_filt(mbar), slope,
  state|demand, score) in den RAM-Ring; Rate über `Fon_Report_Interval`.
- **Ereignis-Summary:** bei Event-Ende ein INFO-Record (`LOG_EVT_PM_EVENT`: Dauer,
  min/plateau/end-Druck, Volumen, max_score, Klassifikation).
- **Fehler:** ERROR-Records → Flash-Ebene (persistent), inkl. fault_code, Zustand,
  Druck, Laufzeit.
- `manual_label` der v1 → RW-DP `Fon_Event_Label` (U8, VOLATILE): Server/UI kann das
  letzte Ereignis nachträglich klassifizieren (0=unbekannt … 7=Wartung) — wertvoll
  für die spätere Auswertung; Label wandert in den Ereignis-Record.

## 7. Volumen-/Durchflussschätzung (v1 übernommen, präzisiert)

Kalibriertes Modell `Q = k·sqrt(Δp)` als Primärweg (`Fon_Flow_K_Hand/Tank`, per
Eimer-Messung bestimmt, Prozedur aus v1 §19 übernehmen); Orifice-Formel nur als
Fallback. Ohne Kalibrierung (k=0) werden Flow/Volumen als 0 gemeldet — keine
Scheingenauigkeit.

## 8. Host-Testbarkeit & Migration (PFLICHT, ersetzt v1 §23)

`fountain_controlling.c` ist host-getestet (`test/host/`, Mock-HAL) — der
PumpManager MUSS diese Eigenschaft behalten: `pump_manager_update()` bleibt frei
von I/O (v1 erfüllt das bereits).

```text
1. Kennwerte klären (§0) — BLOCKER.
2. dp_list.def erweitern (DP_CFG_VERSION-Bump), UI/DP_META nachziehen.
3. pump_manager.[ch] in src/device/pump_manager/ implementieren (Statemachine pur).
4. Host-Testsuite portieren + erweitern: alle v1-Testfälle (Normal + Fehler)
   PLUS Dry-Run, AUTO/MANUAL-Modus, set_state/turn_on_duration-Mapping,
   Fault-Ack — Tabelle v1 §22 als Grundlage.
5. Integration: TM_TASK_PUMP (200 ms), Events, Logging, WD_PUMP;
   fountain_controlling bleibt parallel (Compile-Flag PM_USE_LEGACY) bis Abnahme.
6. Rollout GEBÜNDELT mit dem logstore-USB-Meilenstein (Paket 3): einmalig
   USB-Flash (neue Partitionstabelle + PumpManager), danach wieder OTA-only.
7. Live-Abnahme am drucklosen Testbed: IDLE/Sensor-Diagnose/Fault-Pfade;
   Druck-Szenarien per Host-Simulation; reale Demand-Kalibrierung an der Anlage.
8. Nach Abnahme: fountain_controlling entfernen, Host-Tests umziehen.
```

## 9. Akzeptanzkriterien

- Alle Host-Tests grün (alt + neu, inkl. Dry-Run und Modus-Mapping).
- Web-UI/Server unverändert bedienbar: `set_state`-Buttons, `Fon_Current_State`
  0–5, `turn_on_duration`, `restart`; neue Beobachtungs-DPs in der Volltabelle.
- Fehler latchen, SSR aus, `Fon_Fault_Ack` quittiert nur bei plausiblem Sensor
  und ausreichendem Druck.
- Taktschutz (`Fon_Max_Starts_Per_Hour`) und Ereignis-Dauergrenzen wirksam
  (LEAK_SUSPECT-Klassifikation im Log).
- `WD_PUMP` verifiziert (künstlicher Zyklus-Block → SSR aus + Reboot).
- Kein Regressionsverlust: Min-On/Min-Off/Max-Runtime/Dry-Run verhalten sich
  mindestens wie heute (Referenz: bestehende Host-Tests).
