# Tests

Drei Ebenen: Host-Tests ohne Hardware, Selbsttest auf dem Geraet,
Drucksimulator gegen ein laufendes Devkit.

## Wann laufen die Tests?

`build.sh` fuehrt bei jedem Lauf alle Stufen aus und bricht beim ersten
Fehler ab. Es gibt derzeit keine CI-Pipeline; vor jedem Release wird
`./build.sh` lokal ausgefuehrt.

| Stufe | Inhalt | Ueberspringen |
|---|---|---|
| 1 | alle Host-Tests (unten) | `--no-tests` |
| 2 | OTA-Image `esp32s3_ota` mit Versions-Guard | `--no-fw` |
| 3 | Test-Image `esp32s3_test` auf das USB-Devkit flashen, Selbsttest auswerten (nur wenn `/dev/ttyACM0` existiert) | `--no-hw` |
| 4 | Simulator bauen, `ctest -R '^sim_'` | `--no-sim` |

## Host-Tests

Reines `gcc`, kein ESP-IDF. Domaenenlogik ist bewusst ohne I/O geschrieben,
damit sie direkt gegen die echten Quellen getestet werden kann; der Rest
laeuft gegen Mocks (`test/host/mocks/`) und Stubs.

```bash
bash test/host/run.sh                                                  # Pumpe, Link, Ringe, CANopen, Datenpunkte, Module, Geraeteschicht, Netzwerk, Komponenten
bash src/components/clientside_protocol/test/host/run_host_tests.sh   # HMAC-Goldvektor, Envelope, Auth, Nachrichten, Session, Speichermangel
python3 -B -m unittest tools/test_tools.py                             # Build- und Fertigungswerkzeuge
bash test/host/scripting/run_scripting.sh                              # Script-Store, Chunks, Duktape, examples/scripts/*.js
bash test/host/web_ui/run_web_ui.sh                                    # Base64, Basic-Auth, Lockout
bash test/host/logging/run_logging.sh                                  # Wiederholungs-Unterdrueckung
```

Binaries landen unter `$FOUNTAINER_BUILD_DIR/fw_host` (Default
`~/.cache/fountainer_build`) bzw. `$TMPDIR`. Einzelheiten zu den Testfaellen:
[`test/host/README.md`](../test/host/README.md),
[Development.md](Development.md) §5, Scripting-Tests in [Scripting.md](Scripting.md).

## Selbsttest auf dem Geraet

`src/selftest/` wird nur mit `-DFW_SELFTEST=1` (Env `esp32s3_test`)
eingebaut. Er laeuft beim Boot vor CANopen/WLAN und prueft u. a.
Struktur-Invarianten, die Druckszenarien gegen den echten Zustandsautomaten,
Datenpunkt-Grenzen, Log-/Druckring, den HMAC-Goldvektor mit mbedTLS,
HAL-Proben, Heap-Reserve, Scripting (Store auf der echten Partition, Engine)
und Web-Auth. Ausgabe als
`SELFTEST ...`-Zeilen; ausgewertet von `tools/selftest_monitor.py`:

```bash
pio run -e esp32s3_test -t upload --upload-port /dev/ttyACM0
python3 tools/selftest_monitor.py --port /dev/ttyACM0 --timeout 120   # erwartet "SELFTEST PASS"
```

Das Test-Image ist nicht fuer Produktion oder OTA gedacht.

## Drucksimulator

`simulator/` ist ein Linux-Programm auf Basis von `fountainer_client_framework`,
das einem Devkit ueber die Override-Datenpunkte `Fon_Pressure_Manual` /
`Fon_Pressure_Value` Druckverlaeufe vorgibt (15 Szenarien).

```bash
cmake -S simulator -B ~/.cache/fountainer_build/simulator -G Ninja
cmake --build ~/.cache/fountainer_build/simulator
ctest --test-dir ~/.cache/fountainer_build/simulator -R '^sim_' --output-on-failure
```

Die ctest-Faelle (Catch2 + Dry-Run aller Szenarien) brauchen kein Geraet.
Benutzung gegen ein Devkit: [`simulator/README.md`](../simulator/README.md).

## Tests auf Hardware (manuell)

- Pumpenszenarien als Script auf dem Geraet: `examples/scripts/pump_scenarios.js`
  ([Scripting.md](Scripting.md)).
- Fehlerinjektion (WLAN-Verlust, Stromausfall waehrend Update, manipuliertes
  Image): Protokoll in [Haertetests_2026-07-10.md](Haertetests_2026-07-10.md).
- Speicher- und Lastmessungen: [Messungen_Scripting.md](Messungen_Scripting.md).
