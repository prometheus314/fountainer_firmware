# DOKU — Fountainer Firmware

Index der Projektdokumentation. Die Firmware-Version steht in
[`../version.txt`](../version.txt); Dokumente nennen ihr Pruefdatum, wo es
darauf ankommt.

## Einstieg (Deutsch)

| Dokument | Inhalt |
|---|---|
| [INSTALL.md](INSTALL.md) | Toolchain, Abhaengigkeiten, Secrets-Platzhalter, Bauen, Build ausserhalb des Quellbaums |
| [DEPLOYMENT.md](DEPLOYMENT.md) | Flashen per USB, OTA-Ablauf, Fern-Netzkonfiguration, Serienfertigung, Sicherheitsstand |
| [TESTS.md](TESTS.md) | Host-Tests, On-Target-Selbsttest, Drucksimulator, wann was automatisch laeuft |
| [ORIENTIERUNG.md](ORIENTIERUNG.md) | Verzeichnisstruktur, Tasks, Einstiegspunkte, typische Aenderungen |
| [architecture/](architecture/) | C4-Modell (`workspace.dsl`) und gerenderte Diagramme (`images/`) |

## Referenz (Englisch)

| Dokument | Inhalt |
|---|---|
| [Protocol_Reference.md](Protocol_Reference.md) | Fountain v2.2: Envelope, Nachrichten, Session-Ablauf, HMAC-Details. |
| [Datapoints.md](Datapoints.md) | X-Macro-Datenpunkt-Engine, Report-Trigger, atomare Writes, kompletter Katalog mit NVS-ids. |
| [Robustness.md](Robustness.md) | Watchdog-Kaskade, Link-Score und WLAN-Backoff, Trial-Reboot, Power-Management, Logging. |
| [Development.md](Development.md) | Build-Skripte, Versionierung und Stale-Build-Falle, Release-Ablauf, Host-Tests, Konventionen. |
| [Hardware.md](Hardware.md) | Pinbelegung, Drucksensor und Kalibrierung, Relais, Status-LEDs, CAN, Flash-Layout. |
| [Scripting.md](Scripting.md) | JavaScript-Scripting: Duktape, JS-API, Script-Store, `Script_Command`, Tests, Vendoring. |
| [WebUI.md](WebUI.md) | Lokale HTTP-Seite (Port 80): Basic-Auth, Lockout, HTTP-API, Tests. |
| [CANopen.md](CANopen.md) | CANopen-Slave: Objektverzeichnis (Datenpunkte ab 0x2000), PDOs, EMCY; EDS in [canopen/](canopen/). |

## Projektdokumente (Deutsch)

| Dokument | Inhalt |
|---|---|
| [Projektuebersicht.md](Projektuebersicht.md) | Gesamtueberblick: Zweck, Architektur, Features, Build-/Deploy-Workflow, Ausblick. |
| [Zertifikate.md](Zertifikate.md) | PKI (CA, Server, Geraete, OTA-Signatur), Ausstellen und Rotieren. |
| [Haertetests_2026-07-10.md](Haertetests_2026-07-10.md) | Fehlerinjektion am echten Geraet: WLAN-Verlust, Stromausfall beim Update, manipuliertes Image. |
| [Messungen_Scripting.md](Messungen_Scripting.md) | Speicher- und Lastmessungen zum Scripting. |

## Weitere Quellen im Repository

- [`../Entwurf/`](../Entwurf/) – historische Entwurfsdokumente; Code-Kommentare
  verweisen darauf.
- [`../test/host/README.md`](../test/host/README.md) – Host-Tests im Detail.
- [`../simulator/README.md`](../simulator/README.md) – Drucksimulator.
- [`../src/components/clientside_protocol/README.md`](../src/components/clientside_protocol/README.md) – Protokoll-Komponente.
