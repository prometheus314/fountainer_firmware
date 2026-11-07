# pressure_sim — Drucksimulator fuer die Fountainer-Firmware

Ein Linux-Kommandozeilenprogramm auf der
Public API des `fountainer_client_framework`, das dem **echten Devkit** ueber
WLAN einen Druckverlauf vorgibt. Die Firmware benutzt das Framework nicht;
genau dafuer gibt es die Override-Datenpunkte `Fon_Pressure_Manual` (BOOL) und
`Fon_Pressure_Value` (F32, bar): bei gesetztem Override ersetzt der
geschriebene Wert den Sensor in der Regelkette (`pump_task.c`, Override ist
immer "gueltig" und umgeht den Sprungfilter). Beide Punkte sind VOLATILE —
ein Reboot kehrt zum Sensor zurueck.

## Aufbau

| Datei | Inhalt |
|---|---|
| `pressure_model.hpp` | reines Kurvenmodell: `step(dt, relais) -> mbar`; Smoothstep-Boegen mit der angegebenen mittleren Steigung, Welle, periodischer Einbruch, totes System, Nachlauf, klemmendes Relais, Rohrbruch, Glitch, Rauschen (xorshift, Seed) |
| `scenarios.*` | Registry: Name, Verhalten, erwartete Firmware-Reaktion, Modellparameter |
| `cli.*` | Argumente und Overrides |
| `pressure_simulator.*` | **die** Klasse des Programms: Config, Client, Sicherheitsnetz, RestoreGuards, Takt, Statuszeile, CSV, Dry-Run-Regler |
| `main.cpp` | CLI parsen, `init()` / `run()` / `shutdown()`, SIGINT/SIGTERM -> `stop()` |
| `test/` | Catch2-Tests (Modell, Szenarien, CLI) und Dry-Run-Smoke ueber alle Szenarien |

Schleife: je Takt (Default 500 ms) ein `dp_write` mit `Fon_Pressure_Value`
(alle 10 Takte und nach jedem Reconnect zusaetzlich `Fon_Pressure_Manual=1`);
Relais, Zustand, Fault und Istdruck kommen ueber den Poller des Frameworks
(Default 1 s, ein gebuendelter `dp_read`). Zusammen ~3 Requests/s, unter dem
Rate-Budget des Frameworks (4/s) und dem Frame-Limit der Firmware.

## Bauen und Testen

```bash
# aus fountainer_firmware/: baut Host-Tests, Firmware, Simulator und fuehrt alle Tests aus
bash build.sh

# nur der Simulator (out-of-tree, der SHARE hat kein Exec-Bit):
cmake -S simulator -B ~/.cache/fountainer_build/simulator -G Ninja
cmake --build ~/.cache/fountainer_build/simulator
ctest --test-dir ~/.cache/fountainer_build/simulator -R '^sim_' --output-on-failure
```

Abhaengigkeiten wie beim Framework (`libboost-system-dev libssl-dev
nlohmann-json3-dev catch2`), das Framework wird als CMake-Unterprojekt
eingebunden (`FOUNTAINER_FRAMEWORK_DIR`, Default `../../fountainer_client_framework`).

## Benutzung

```bash
SIM=~/.cache/fountainer_build/simulator/pressure_sim
CFG=../fountainer_client_framework/config/client.esp32-441bf6cef784.json

$SIM --list                                   # alle Szenarien mit Verhalten und Erwartung
$SIM --config $CFG --scenario normal --auto --ack-fault --set-limits 2.0:3.3 --duration 300 --csv normal.csv
$SIM --config $CFG --scenario fault2-periodic-drop --period 30 --drop-to 1500 --hold 10 --rate 500 --auto --ack-fault --set-limits 2.0:3.3
$SIM --config $CFG --scenario fault3-dead --auto --ack-fault
$SIM --dry-run --scenario fault1-lowflow --speed 50 --duration 600 --csv f1.csv   # ohne Geraet
```

Ohne `--duration` laeuft der Simulator endlos; Ctrl-C beendet sauber.

Wichtige Optionen:

- `--auto` | `--manual-on` | `--off`: Pumpenmodus beim Start setzen (`set_state`); am Ende wird `Off` gesetzt.
- `--ack-fault`: ein gelatchter Fault (auf dem Devkit ohne Sensor dauerhaft `SENSOR`) wird nach Aktivieren des Overrides quittiert, sonst startet die Pumpe nie.
- `--set-limits MIN:MAX`: `Fon_Min_Pressure`/`Fon_Max_Pressure` in bar fuer den Lauf; Alarmgrenzen werden bei Bedarf konsistent mitgezogen. Baseline wird am Ende restauriert.
- `--tick-ms`, `--poll-ms`: Schreib-/Lesetakt (min. 250 ms wegen Rate-Budget).
- `--csv`: Zeitreihe `t_s,relay,state,fault,p_sim_mbar,p_dev_mbar,phase,p_filtered_mbar`.
- Modell-Overrides: `--plateau --floor --rate-up --rate-down --rate --noise --period --hold --drop-to --drop-rate --wave-high --coast --break-after --break-to --glitch-period --glitch-len`.
- `--certs-root`, `--secrets-root`: die Config nennt Docker-Pfade (`/certs`, `/secrets`); Default ist `../../DO_NOT_COMMIT/{CA,production_secrets}` relativ zur Config, alternativ `FOUNTAINER_CERTS_ROOT`/`FOUNTAINER_SECRETS_ROOT`.

## Sicherheit

- Ohne `--force` akzeptiert der Simulator nur das Devkit `esp32-441bf6cef784`.
- Die Produktionspumpe (`192.168.1.51` / `esp32-a1b2c3d4e5f6`) wird **immer** abgewiesen, auch mit `--force`.
- `DatapointRestoreGuard` sichert die Baseline von Override- und Schwellen-Punkten; `shutdown()` (auch per Destruktor) stellt sie wieder her und setzt die Pumpe `Off`, falls ein Modus gesetzt wurde. Bei Verbindungsverlust im Moment des Beendens wird das gemeldet; nach einem Reboot des Geraets sind die VOLATILE-Punkte ohnehin zurueckgesetzt.

## Szenarien

| Name | Verhalten | Erwartete Firmware-Reaktion |
|---|---|---|
| `normal` | EIN: 40 -> 3500 mbar mit 500 mbar/s, konstant; AUS: 500 mbar/s auf 40 | AUTO-Hysterese zwischen Min und Max, kein Fault. **Plateau muss ueber Fon_Max_Pressure liegen** (EMA erreicht einen exakt gleichen Grenzwert nie): `--set-limits 2.0:3.3` oder `--plateau 3600` |
| `fault1-lowflow` | 40 -> 800 mit 10 mbar/s, dann Welle 800..1100 (`--period`); AUS 100 mbar/s | Max nie erreicht: MAX_RUNTIME (3) nach Fon_Max_On_Time, ggf. DRY_RUN (4) |
| `fault2-periodic-drop` | normal + alle 30 s: 3500 -> 1500 mit 500 mbar/s, 10 s halten, zurueck | Einbruch bei laufender Pumpe: Demand-Klassifikation, kein Fault solange > Alert_Low |
| `fault3-dead` | Rauschen 30..50 mbar, Relais wirkungslos | DRY_RUN (4) nach Fon_Dry_Run_Detect_Time |
| `leak` | AUS-Abbau nur 20 mbar/s | Nachstarts, TOO_MANY_STARTS (5) nach Fon_Max_Starts_Per_Hour |
| `checkvalve` | AUS-Abbau 1750 mbar/s (2 s) | PRESSURE_DROP -> RECOVERING -> LOCKOUT (Fon_Check_Valve_Timeout) |
| `overpressure` | Plateau 4800, 3 s Nachlauf nach AUS | Ueberdruck-`device_alert` (> Alert_High), kein Start ueber Max |
| `pipebreak` | 20 s nach Plateau Einbruch auf 200 mbar | CRITICAL_LOW (2) |
| `noisy` | normal +-150 mbar | EMA/Stable_Slope filtern, kein Fehlstart |
| `slowrise` | Anstieg 3 mbar/s | DRY_RUN (4) |
| `sensor-glitch` | alle 15 s fuer 1 s Wert 0 | Override gilt immer als gueltig: SENSOR-Fault so nicht erreichbar (dokumentierte Grenze), beobachtbar ggf. CRITICAL_LOW |
| `hand` / `tank` | Plateau 1700..2000 bzw. 1200..1600 mbar, AUS 300 mbar/s | Demand HAND/TANK, LEAK_SUSPECT nach Fon_Hand/Tank_Max_Duration |
| `relay-stuck` | ab erstem EIN steigt der Druck relaisunabhaengig bis 4800 | Ueberdruck-Alarm, Widerspruch Relais-Soll/Druck |
| `fast-cycle` | 3000 mbar/s rauf und runter | Fon_Min_On/Off_Time begrenzen die Zykluslaenge |

## Befunde vom Devkit (2026-11-07, fw 4.40.2)

- Kette verifiziert: 301/301 `dp_write` applied in 150 s, Istdruck folgt dem Sollwert mit ~0,5..1 s (Polltakt + EMA), Override/Schwellen/Modus am Ende restauriert.
- Das Devkit meldet ohne Sensor dauerhaft `FAULT/SENSOR` (gelatcht); daher `--ack-fault`. Nach dem Quittieren mit aktivem Override startet AUTO sofort (0,04 bar < Min).
- Plateau == Max (3,5 bar): die Pumpe schaltet nie ab (`pressure_filtered_bar >= off_bar` mit EMA alpha 0,1 wird nie wahr). Mit Max 3,3 bar pendelt AUTO wie erwartet.
- Start direkt nach einem Lauf mit 3,5 bar: die Firmware-EMA stand noch hoch, der Sollwert 0,04 bar sah wie ein Rohrbruch aus -> CRITICAL_LOW (korrektes Verhalten: `event_start_bar >= critical`). Der Simulator wartet deshalb vor Quittierung/Start, bis `Fon_Pressure_Filtered` den Startwert erreicht hat, und setzt beim Beenden erst `Off`, dann den Override zurueck.
