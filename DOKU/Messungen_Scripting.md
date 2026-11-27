# Messprotokoll Scripting / RAM-Freiraum

Gerät: Devkit FNT-000002 (`esp32-441bf6cef784`, 192.168.1.101), env `esp32s3_test`.
Messung per lokalem Wartungszugang (`local_maintenance_client.py --read …`),
sofern nicht anders vermerkt mit EINER offenen lokalen WSS-Session (die Messung
selbst) und laufender Cloud-Session. Heap-Werte in Byte.

| Datum | Build | Schritt | frei (1 Sess.) | Min seit Boot | Largest | Min Stack | Log_Next_Seq / Uptime | Log_Dropped | Bemerkung |
|---|---|---|---|---|---|---|---|---|---|
| 08.11. | 4.40.2 -Og | M0 Baseline | 63 828 | 35 372 | 31 744 | 1 192 | 6 854 / 1 296 s (5,3/s) | 6 008 | Log-Flut Devkit ohne Sensoren |
| 09.11. | 4.41.0 -Og | M0b + Web-UI | 48 228 | 22 772 | 31 744 | 1 192 | 652 / 111 s | — | Web-UI :80 aktiv, Script aktiviert |
| 09.11. | 4.41.0 -Og | M1a nach RAM-Massnahmen 1–5 | 79 696 | 59 220 | 31 744 | 1 196 | 71 / 111 s (0,64/s) | 0 | Statics 112,5 -> 82,0 kB; Konsole 128 Zeilen/90 s statt 15/s; Selbsttest 53/53 |
| 09.11. | 4.41.0 -Os | M1 nach RAM-Massnahmen 1–9 | 116 208 | 95 340 | 62 464 | 1 236 | 93 / 191 s (0,49/s) | 0 | sdkconfig: -Os, WIFI_IRAM_OPT/RX_IRAM_OPT aus, RX 6/16, TX 16, IPv6/SoftAP aus; .iram0.text 95,1 -> 68,6 kB, .bss+.data 82,0 -> 79,6 kB; Web-UI-Funktionstest 401/403/200/413 ok, Cloud-Session ok; Main-Task-Stack 3584 -> 8192 (Stack-Overflow im Selbsttest unter -Os, Stack wird nach app_main freigegeben) |

| 09.11. | 4.42.0 -Os | M2 Engine einkompiliert, Arena 48 kB statisch, Script gestoppt | 65 848 | 39 320 | 31 744 | 1 080 | — | — | Statics 79,6 -> 129,1 kB (Arena 48 kB); Flash 940 kB -> 1 080 kB (Duktape ~140 kB) |
| 09.11. | 4.42.0 -Os | M3 Engine aktiv, 235-B-Script (dp.get, log) | 48 788 | 31 120 | 28 672 | — | — | — | Task-Stack 16 kB; Arena belegt ~3,5 kB (frei 45 056 / 49 152), Tick max 2 ms |
| 09.11. | 4.42.0 -Os | M4 3,7-kB-Script, **Arena 32 kB / Stack 12 kB** (Endstand) | 69 408 aktiv / 82 816 gestoppt | 47 984 | 31 744 | 1 232 | — | — | Arena belegt 17,4 kB, Spitze 21,4 kB (Kompilieren), Stack frei 6 140 / 12 288, Tick max 8 ms; leerer Heap 3,5 kB |

| 09.11. | 4.44.0 -Os | M7 OTA 4.43.0 → 4.44.0 aus der Sandbox bei **aktivem** Script (pressure_logger.js) | 89 228 (nach Reboot, Script gestoppt) | 71 344 | 38 912 | — | — | — | Sandbox-Events: offered 11:27:01, downloading, applied 11:27:18 (17 s für 1 077 248 B), Reboot, Gerät meldet sich mit 4.44.0 (Trial-Konfig rollte wie vorgesehen auf pi002 zurück, da der OTA-Reboot vor der 120-s-Bestätigung lag). Script: Engine durch OTA-Hold gestoppt, nach Reboot STOPPED (Aktiv-Flag erhalten), Size/CRC unverändert (NVS-Stufe, Partition noch nicht in der Tabelle). Heap frei 80,5 → 89,2 kB gegenüber 4.43.0 (Factory-PEMs nicht mehr statisch) |

| 09.11. | 4.44.0 -Os | M6 Dreifachlast: Cloud (pi002) + lokale WSS-Session + Web-UI-Polling (2 Requests/s, 60 s), Script aktiv (4 947 B auf der Partition) | 72 988 … 73 300 | 52 848 (seit Boot inkl. Selbsttest) | 31 744 | — | — | — | Script-Arena frei 27 728 / min 25 748 (4,9-kB-Script, meist Kommentar), Stack frei 6 148, Tick max 1 ms; Web-Polling veraendert den freien Heap nur um ~0,3 kB; nach dem USB-Flash (Partitionstabelle) wurde das 853-B-Script aus NVS in die Partition migriert (Size/CRC gleich, `max` 16384) |
| 09.11. | 4.44.0 -Os | M8 Dauerlauf 60 min: Cloud (pi002) + lokale WSS-Session (`devtest.py soak`, alle 30 s dp_read, alle 5 min set_state), Script aktiv (4 947 B) | 70 380 … 73 560 | 40 328 | — | — | — | — | 120 Messpunkte, 0 Reconnects, 0 WD-Reboots, Uptime 3 635 s; Pumpe im SENSOR-Fault (Devkit ohne Sensor), set_state On 12x `not_permitted` wie erwartet. Das Minimum 40 328 fiel auf zwei ABGEWIESENE zweite lokale Verbindungen (11:42–11:44, LOCAL_SERVER_MAX_CLIENTS 1): der TLS-Handshake einer Verbindung, die danach mangels Slot geschlossen wird, kostet kurzzeitig ≈ 20 kB — vorher/nachher Min 60 764; kein Zusammenhang mit dem Scripting |
| 09.11. | 4.44.0 -Os | M9 Pumpentest VOM SCRIPT AUS (`examples/scripts/pump_scenarios.js`, 6 414 B, 11 Szenarien des Firmware-Selbsttests ueber Fon_Pressure_Manual/_Value + Fon_Pump_Command, 12:58–13:26) | 72 220 | 60 364 | 31 744 | — | — | — | **11 PASS, 0 FAIL** (normal, fault3-dead DRY_RUN t=31, pipebreak CRITICAL_LOW t=26, hand HAND ohne Fault, tank DRY_RUN t=43 [Befund], overpressure kein Start, manual-timed, manual-unlim MAX_RUNTIME t=60, fault1-lowflow MAX_RUNTIME t=60, fault2-drop 3 Starts -> TOO_MANY_STARTS t=202, leak 3 Starts -> TOO_MANY_STARTS t=423). Script: 1 678 Ticks, Arena frei 16 048 / min 12 832 (Spitze 19,9 kB on-target; Host-Mock 28,6 kB), Stack frei 5 872, Tick max 88 ms im Lauf, 318 ms im Abschluss-Tick (6 NVS-Schreibvorgaenge — Flash dominiert die Tick-Dauer, Exec-Timeout zaehlt Bytecodes). 8 282 Druck-Schreibvorgaenge, 0 Abstuerze; Schwellen/Konfig am Ende exakt auf die Gerätewerte zurueckgestellt (Min 5,0 / Max 6,5 / Alarm 0,2/9,5 / Starts 10 / MaxOn 240). Laeufe 1+2 (12:41, 12:47) abgebrochen: Aus-Befehl setzt Min-Aus-Zeit neu (+15 s Startverzug) bzw. Devkit-Schwellen nicht Default (sofortiger AUTO-Start bei 3,6 bar) — beides im Script beruecksichtigt (Scripting.md §11) |

Host-Richtwerte (test_script_engine, 64-bit-Allocator-Mock): leerer Heap 3 968 B,
302-B-Script 2 662 B nach Laden, 2 390 B nach 100 Ticks + GC (kein Leck).
Faustregel Arena-Spitze ≈ 3,5 kB + 4,5 × Scriptgröße → 4-kB-Script ≈ 22 kB,
32-kB-Arena mit ~10 kB Reserve. M5 (10-kB-Script) entfällt bei
SCRIPT_MAX_BYTES 4096 (NVS-Stufe); mit der Script-Partition (4.44.0, Store bis 16 kB)
bleibt die Arena der begrenzende Faktor (≈ 6 kB Quelle). M7 siehe Tabelle; M6 und Dauerlauf unten.

Zwischenstand RAM-Freiraum (M0b → M1): freier Heap **48,2 → 116,2 kB (+68 kB)**, Min seit
Boot 22,8 → 95,3 kB, Largest 31,7 → 62,5 kB. Abnahmekriterium „≥ +50 kB" erfüllt;
OTA aus der Sandbox (M7) und 60-min-Dauerlauf (M8) am 09.11. erledigt, siehe Tabelle.
