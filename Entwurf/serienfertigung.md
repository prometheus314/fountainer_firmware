# Serienfertigung der `fountainer_firmware`

## 1. Ziel

Die bestehende `fountainer_firmware` soll von einem Entwicklungs-/Einzelgeräte-Build auf einen reproduzierbaren Serienfertigungsprozess umgestellt werden.

Ziel ist ein Build- und Provisioning-System, mit dem viele Geräte automatisiert vorbereitet werden können. Dabei soll zwischen:

1. **gemeinsamen Firmware-Daten**
2. **Build-Metadaten**
3. **geräteindividuellen Produktionsdaten**

klar getrennt werden.

Die Firmware soll weiterhin mit **VS Code**, **PlatformIO** und **ESP-IDF** gebaut werden.

Der bestehende OTA-, mTLS-, Signatur- und Datapoint-Aufbau soll erhalten bleiben und lediglich um einen strukturierten Produktionsprozess ergänzt werden.

---

# 2. Grundprinzip

Für die Serienfertigung sollten Firmware und geräteindividuelle Daten möglichst voneinander getrennt werden.

Die Firmware selbst enthält die Programmlogik und die Firmware-/Build-Version.

Geräteindividuelle Daten wie:

- Seriennummer
- Hardware-Version
- Server-Domain
- Server-Port
- Client-Zertifikat
- Client-Key
- HMAC-Key
- HMAC-Key-ID
- Produktionscharge
- Produktionsdatum
- weitere zukünftige Factory-Werte

werden separat verwaltet.

Langfristiges Ziel:

```text
                    Firmware-Quellcode
                           │
                           ▼
                    version.txt
                           │
                 gen_build_info.py
                           │
                           ▼
                generated/build_info.h
                           │
                           ▼
                 ┌───────────────────┐
                 │ gemeinsame        │
                 │ firmware.bin      │
                 └───────────────────┘
                           │
                           │
         ┌─────────────────┴───────────────────┐
         │                                     │
         ▼                                     ▼
   Device Record 0                       Device Record 1
   SN FNT-000001                         SN FNT-000002
   Server xyz                            Server xyz
   Zertifikat A                         Zertifikat B
         │                                     │
         ▼                                     ▼
 factory_FNT000001.bin                 factory_FNT000002.bin
         │                                     │
         └──────────────┬──────────────────────┘
                        ▼
                 Produktions-Flashing
```

Damit bleibt die eigentliche Firmware eines Releases für alle Geräte identisch. Nur die Factory-Daten unterscheiden sich.

---

# 3. Trennung der Daten

## 3.1 Firmware- und Release-Daten

Diese Werte gelten für einen Firmware-Release und nicht für ein einzelnes Gerät.

Beispiele:

```text
Firmware Version
Build Version
Git Commit
Build Profile
Build Date
```

Die Firmware-Version wird weiterhin über:

```text
version.txt
```

geführt.

Beispiel:

```text
4.34.0
```

Die Datei ist die zentrale Quelle für die Firmware-Version.

Zusätzlich soll ein Script eine automatisch generierte Header-Datei erzeugen.

Vorgeschlagener Pfad:

```text
generated/include/build_info.h
```

Beispiel:

```c
#pragma once

#define FOUNTAINER_FW_VERSION        "4.34.0"
#define FOUNTAINER_BUILD_VERSION     1786651234567ULL
#define FOUNTAINER_BUILD_GIT_SHA     "d82bb91"
#define FOUNTAINER_BUILD_PROFILE     "production"
```

Diese Datei wird nicht manuell bearbeitet.

Sie wird bei einem Produktions-Build automatisch erzeugt.

Der Quellcode verwendet anschließend nur noch:

```c
#include "build_info.h"
```

Beispielsweise:

```c
dp_set_str(Device_SW_Version, FOUNTAINER_FW_VERSION);
dp_set_u64(Device_Build_Version, FOUNTAINER_BUILD_VERSION);
```

---

# 4. Firmware-Version und Build-Version

Firmware-Version und Build-Version erfüllen unterschiedliche Aufgaben.

## Firmware-Version

Beispiel:

```text
4.34.0
```

Sie bezeichnet einen Software-Release.

Sie wird unter anderem für OTA-Vergleiche verwendet.

## Build-Version

Beispiel:

```text
1786651234567
```

Sie identifiziert den konkreten Build eines Releases.

Damit können beispielsweise zwei Builds derselben Firmware-Version unterschieden werden.

Beispiel:

```text
Firmware-Version: 4.34.0
Build-Version:    1786651234567
Git Commit:       d82bb91
```

Die Build-Version sollte nur einmal pro Release-Build erzeugt werden.

Wenn anschließend 100 Geräte mit diesem Release produziert werden, verwenden alle Geräte dieselbe Firmware- und Build-Version.

Nicht empfohlen:

```text
FNT-000001 -> Firmware 4.34.0 / Build 1001
FNT-000002 -> Firmware 4.34.0 / Build 1002
FNT-000003 -> Firmware 4.34.0 / Build 1003
```

Empfohlen:

```text
Release 4.34.0
Build 1786651234567
Git d82bb91

FNT-000001 -> gleiche Firmware
FNT-000002 -> gleiche Firmware
FNT-000003 -> gleiche Firmware
```

Die Geräte unterscheiden sich nur über ihre Factory-Daten.

---

# 5. Produktionsdatenbank

Geräteindividuelle Produktionsdaten sollen in einer JSON-Datei abgelegt werden.

Vorgeschlagener Pfad:

```text
production/devices.json
```

Die Datei sollte ein versioniertes Schema verwenden.

Beispiel:

```json
{
  "schema_version": 1,

  "defaults": {
    "server_port": 8443,
    "server_path": "/ws",
    "firmware_profile": "fountainer-prod"
  },

  "devices": [
    {
      "record_id": 0,
      "serial": "FNT-000001",
      "hw_revision": "HW1.0",

      "firmware_profile": "fountainer-prod",

      "server": {
        "host": "fountainer.example.com",
        "port": 8443
      },

      "security": {
        "client_cert": "secrets/FNT-000001/client.crt",
        "client_key": "secrets/FNT-000001/client.key",
        "hmac_key_id": "FNT-000001",
        "hmac_key": "secrets/FNT-000001/hmac.key"
      },

      "manufacturing": {
        "batch": "2026-08-A",
        "status": "allocated"
      }
    },

    {
      "record_id": 1,
      "serial": "FNT-000002",
      "hw_revision": "HW1.0",

      "firmware_profile": "fountainer-prod",

      "server": {
        "host": "fountainer.example.com",
        "port": 8443
      },

      "security": {
        "client_cert": "secrets/FNT-000002/client.crt",
        "client_key": "secrets/FNT-000002/client.key",
        "hmac_key_id": "FNT-000002",
        "hmac_key": "secrets/FNT-000002/hmac.key"
      },

      "manufacturing": {
        "batch": "2026-08-A",
        "status": "allocated"
      }
    }
  ]
}
```

Ein Gerät kann damit entweder über:

```text
record_id
```

oder besser über:

```text
serial
```

ausgewählt werden.

Beispiel:

```text
devices[0] -> FNT-000001
devices[1] -> FNT-000002
```

Die Seriennummer sollte trotzdem die primäre Geräteidentität sein.

Die Array-Position darf nicht die einzige Identifikation eines Gerätes darstellen, da sich diese durch Sortieren oder Entfernen von Datensätzen ändern könnte.

---

# 6. Seriennummer

Jedes Gerät erhält eine eindeutige Seriennummer.

Vorgeschlagenes Format:

```text
FNT-000001
FNT-000002
FNT-000003
...
```

Alternativ kann das bestehende numerische Format von `Device_Serial_Number` weiterverwendet werden.

Wichtig ist lediglich:

- jede Seriennummer ist eindeutig
- Seriennummern werden niemals erneut verwendet
- Seriennummern werden nicht automatisch überschrieben
- bereits verwendete Seriennummern bleiben dauerhaft dokumentiert

---

# 7. Server-Konfiguration

Die Server-Domain soll Bestandteil des jeweiligen Gerätedatensatzes sein.

Beispiel:

```json
"server": {
  "host": "fountainer.example.com",
  "port": 8443
}
```

Die Produktionsdaten definieren damit den Ausgangszustand eines Gerätes.

Nach dem ersten Boot können die Werte weiterhin in das normale NVS-Konfigurationssystem übernommen werden.

Damit bleibt die bestehende Remote-Konfiguration erhalten.

Konzeptionell:

```text
Factory Server
     │
     ▼
fountainer.example.com
     │
     ▼
erster Boot
     │
     ▼
Network_Server
Network_Server_Port
im normalen NVS
     │
     ▼
später remote änderbar
```

Die Factory-Konfiguration ist somit der Initialwert, während die normale Netzwerk-Konfiguration weiterhin veränderbar bleibt.

---

# 8. Eigene Factory-Partition

Für die Serienfertigung wird langfristig eine separate NVS-Partition empfohlen.

Beispiel:

```text
nvs          -> veränderbare Runtime-Konfiguration
factory      -> Geräte-/Produktionsdaten
logstore     -> persistente Logs
ota_0        -> Firmware Slot A
ota_1        -> Firmware Slot B
```

Die Factory-Partition enthält beispielsweise:

```text
Namespace: device

serial
hw_rev

server
server_port

client_cert
client_key

hmac_key
hmac_key_id

production_batch
production_date
```

Eine mögliche Ergänzung der Partitionstabelle wäre:

```csv
factory, data, nvs, <OFFSET>, 0x10000,
```

Der tatsächliche Offset muss anhand der endgültigen `partitions.csv` festgelegt werden.

Eine Größe von beispielsweise 64 KiB ist für die vorgesehenen Produktionsdaten ausreichend, sofern Zertifikate und Keys in die Größenplanung einbezogen werden.

---

# 9. Factory-Daten vs. normales NVS

Es sollte klar definiert werden, welche Daten zur Produktion gehören und welche Daten während des Betriebs verändert werden dürfen.

## Factory-Daten

Diese Werte werden bei der Herstellung festgelegt:

```text
Serial Number
Hardware Revision
Device ID
Client Certificate
Client Private Key
HMAC Key
HMAC Key ID
Factory Server
Produktionscharge
Produktionsdatum
```

## normales NVS

Diese Werte bleiben zur Laufzeit veränderbar:

```text
Wi-Fi SSID
Wi-Fi Password

Network_Server
Network_Server_Port

IP-Konfiguration

Pumpenkonfiguration
Druckgrenzen
Kalibrierwerte

Logging-Konfiguration
weitere Runtime-Einstellungen
```

Damit bleibt die vorhandene Datapoint- und NVS-Architektur erhalten.

---

# 10. Factory-Konfigurationsmodul

Der restliche Firmware-Code sollte nicht direkt auf die Factory-NVS-Partition zugreifen.

Stattdessen wird ein eigenes Modul eingeführt.

Vorgeschlagene Struktur:

```text
src/components/factory_config/
├── factory_config.c
└── include/
    └── factory_config.h
```

Beispiel:

```c
typedef struct
{
    uint64_t serial;

    char hw_version[16];

    char server_host[128];
    uint16_t server_port;

} factory_config_t;
```

API:

```c
esp_err_t factory_config_init(void);

const factory_config_t *factory_config_get(void);
```

Der restliche Quellcode verwendet nur diese Schnittstelle.

Beispiel:

```c
const factory_config_t *cfg = factory_config_get();

printf("Serial: %llu\n", cfg->serial);
```

Damit bleibt die konkrete Speicherung austauschbar.

Später könnten Factory-Werte beispielsweise teilweise aus:

- NVS
- eFuse
- verschlüsseltem NVS
- Secure Element
- DS Peripheral

geladen werden, ohne dass die Anwendung angepasst werden muss.

---

# 11. Zertifikate und Schlüssel

Die Firmware verwendet bereits geräteindividuelle TLS-Zertifikate und Keys.

Für die Serienfertigung sollten diese Werte pro Gerät erzeugt und verwaltet werden.

Beispiel:

```text
production/
└── secrets/
    ├── FNT-000001/
    │   ├── client.crt
    │   ├── client.key
    │   └── hmac.key
    │
    ├── FNT-000002/
    │   ├── client.crt
    │   ├── client.key
    │   └── hmac.key
    │
    └── ...
```

Private Keys sollten nicht direkt als Klartext in `devices.json` gespeichert werden.

Nicht empfohlen:

```json
{
  "client_key": "-----BEGIN PRIVATE KEY-----..."
}
```

Empfohlen:

```json
{
  "client_key": "secrets/FNT-000001/client.key"
}
```

Noch besser ist es, die eigentlichen Secrets vollständig außerhalb des Git-Repositories abzulegen.

Beispiel:

```text
fountainer_firmware/
production-data/
CA/
```

Die JSON-Datei enthält dann lediglich Referenzen auf die jeweiligen Dateien.

---

# 12. Vorgeschlagene Projektstruktur

```text
fountainer_firmware/
│
├── version.txt
├── platformio.ini
├── partitions.csv
│
├── production/
│   ├── devices.json
│   └── schema/
│       └── devices.schema.json
│
├── generated/
│   └── include/
│       └── build_info.h
│
├── tools/
│   ├── create_devices.py
│   ├── build_release.py
│   ├── build_device.py
│   ├── gen_build_info.py
│   ├── gen_factory_nvs.py
│   ├── flash_device.py
│   ├── verify_device.py
│   └── sign_firmware.py
│
└── dist/
```

Secrets können außerhalb des Repositorys abgelegt werden.

Beispielsweise:

```text
../fountainer_production_secrets/
├── FNT-000001/
├── FNT-000002/
└── ...
```

---

# 13. Script `create_devices.py`

Dieses Script erzeugt neue Gerätedatensätze.

Beispiel:

```bash
python tools/create_devices.py \
    --count 20 \
    --batch 2026-08-A \
    --hw-revision HW1.0 \
    --server fountainer.example.com
```

Ergebnis:

```text
FNT-000001
FNT-000002
FNT-000003
...
FNT-000020
```

Das Script ergänzt automatisch:

```text
production/devices.json
```

Zusätzlich kann es:

- Seriennummern vergeben
- Zertifikate erzeugen oder anfordern
- HMAC-Keys erzeugen
- HMAC-Key-IDs vergeben
- Produktionscharge setzen
- Secret-Verzeichnisse erzeugen
- Daten validieren

## Sicherheitsprüfungen

Das Script muss mindestens prüfen:

```text
Seriennummer eindeutig
record_id eindeutig
Zertifikat eindeutig
HMAC-Key-ID eindeutig
Servername vorhanden
Hardware-Version vorhanden
Pflichtfelder vorhanden
keine bereits verwendete Seriennummer
```

Ein existierender Datensatz darf niemals stillschweigend überschrieben werden.

---

# 14. Script `gen_build_info.py`

Dieses Script erzeugt die Build-Informationen.

Eingaben:

```text
version.txt
Git Commit
Build-Zeitpunkt
Build-Profil
```

Ausgabe:

```text
generated/include/build_info.h
```

Beispiel:

```c
#ifndef FOUNTAINER_BUILD_INFO_H
#define FOUNTAINER_BUILD_INFO_H

#define FOUNTAINER_FW_VERSION        "4.34.0"
#define FOUNTAINER_BUILD_VERSION     1786651234567ULL
#define FOUNTAINER_BUILD_GIT_SHA     "d82bb91"
#define FOUNTAINER_BUILD_PROFILE     "production"

#endif
```

Optional können zusätzlich erzeugt werden:

```c
#define FOUNTAINER_BUILD_DATE        "2026-08-13"
#define FOUNTAINER_BUILD_TIME        "20:45:00"
```

Für eine eindeutige Identifikation sollten Firmware-Version, Build-Version und Git Commit ausreichend sein.

---

# 15. Release-Build

Zusätzlich zum gerätebezogenen Script sollte es ein Script geben, das den gemeinsamen Firmware-Build erzeugt.

Beispiel:

```bash
python tools/build_release.py
```

Ablauf:

```text
1. version.txt lesen

2. Git-Status prüfen

3. Git Commit bestimmen

4. Build-Version erzeugen

5. build_info.h erzeugen

6. PlatformIO Production Build starten

7. Firmware signieren

8. SHA256 erzeugen

9. Release-Manifest erzeugen

10. Artefakte nach dist/ kopieren
```

Optional sollte ein Production-Build bei nicht committed Änderungen abgebrochen werden.

Beispiel:

```text
ERROR:
Working tree contains uncommitted changes.
Production build aborted.
```

Damit ist jeder Serien-Build später eindeutig reproduzierbar.

---

# 16. Script `build_device.py`

Dieses Script verarbeitet einen ausgewählten Gerätedatensatz.

Empfohlene Verwendung:

```bash
python tools/build_device.py --serial FNT-000123
```

Alternativ:

```bash
python tools/build_device.py --device 123
```

Die Seriennummer ist jedoch die bessere Schnittstelle.

Ablauf:

```text
1. devices.json laden

2. Gerät suchen

3. Datensatz validieren

4. Release-Information laden

5. Factory-NVS-Daten erzeugen

6. Factory-Partition erzeugen

7. Manufacturing Manifest erzeugen

8. Artefakte in dist/ ablegen
```

Langfristig sollte dieses Script nicht erneut die komplette Firmware kompilieren.

Es erzeugt nur noch die gerätespezifischen Produktionsartefakte.

---

# 17. Übergangslösung für den bestehenden Code

Derzeit werden gerätespezifische Zertifikate in die Firmware eingebettet.

Daher empfiehlt sich eine Umsetzung in zwei Stufen.

## Stufe 1

Zunächst bleibt das bestehende Zertifikat-Embedding erhalten.

```text
devices.json
     │
     ▼
build_device.py --serial FNT-000123
     │
     ├── build_info.h
     ├── device_config.h
     ├── certs_gen.c
     │
     ▼
FNT-000123-firmware.bin
```

Damit kann die Produktionsdatenbank und das neue Build-System eingeführt werden, ohne sofort große Änderungen am TLS-Code vorzunehmen.

## Stufe 2

Anschließend werden die geräteindividuellen Daten aus dem Firmware-Binary entfernt.

```text
gemeinsame firmware.bin

+

FNT-000123 factory.bin
```

Dadurch wird die Firmware für alle Geräte desselben Releases identisch.

Das ist langfristig die bevorzugte Architektur.

---

# 18. Factory-NVS-Generator

Das Script:

```text
tools/gen_factory_nvs.py
```

liest:

```text
production/devices.json
```

und erzeugt zunächst eine temporäre Datei:

```text
build/factory/FNT-000123.csv
```

Beispiel:

```csv
key,type,encoding,value
device,namespace,,
serial,data,string,FNT-000123
hw_rev,data,string,HW1.0
server,data,string,fountainer.example.com
server_port,data,u16,8443
```

Zusätzlich werden Zertifikate und Keys aufgenommen.

Aus dieser Datei wird anschließend:

```text
factory.bin
```

erzeugt.

Die temporären Dateien sollten nach dem Build gelöscht werden, insbesondere wenn Secrets enthalten sind.

---

# 19. Manufacturing Manifest

Für jedes Gerät sollte automatisch ein Produktionsmanifest erzeugt werden.

Beispiel:

```text
dist/4.34.0/devices/FNT-000123/manufacturing_manifest.json
```

Inhalt:

```json
{
  "serial": "FNT-000123",

  "firmware": {
    "version": "4.34.0",
    "build": 1786651234567,
    "git": "d82bb91"
  },

  "hardware": {
    "revision": "HW1.0"
  },

  "server": {
    "host": "fountainer.example.com",
    "port": 8443
  },

  "production": {
    "batch": "2026-08-A"
  },

  "images": {
    "firmware_sha256": "...",
    "factory_sha256": "..."
  }
}
```

Damit kann später jederzeit nachvollzogen werden:

```text
Welche Firmware wurde auf dieses Gerät geschrieben?

Welche Build-Version wurde verwendet?

Welcher Git Commit wurde verwendet?

Welche Hardware-Version besitzt das Gerät?

Welche Serverkonfiguration wurde ab Werk verwendet?

Zu welcher Produktionscharge gehört das Gerät?
```

---

# 20. Ausgabe-Verzeichnis

Empfohlene Struktur:

```text
dist/
└── 4.34.0/
    │
    ├── release/
    │   ├── firmware.bin
    │   ├── firmware.signed.bin
    │   ├── build_manifest.json
    │   └── sha256.txt
    │
    └── devices/
        │
        ├── FNT-000001/
        │   ├── factory.bin
        │   └── manufacturing_manifest.json
        │
        ├── FNT-000002/
        │   ├── factory.bin
        │   └── manufacturing_manifest.json
        │
        └── FNT-000003/
            ├── factory.bin
            └── manufacturing_manifest.json
```

Optional kann zusätzlich ein vollständiges Flash-Image erzeugt werden:

```text
fullflash.bin
```

Damit könnte ein Gerät in einem einzelnen Flash-Vorgang vollständig programmiert werden.

---

# 21. Produktions-Flashing

Das Produktionsgerät wird später über ein eigenes Script programmiert.

Beispiel:

```bash
python tools/flash_device.py \
    --serial FNT-000123 \
    --port COM7
```

Ablauf:

```text
Gerät anschließen
     │
     ▼
ESP32-S3 erkennen
     │
     ▼
Gerätedatensatz laden
     │
     ▼
Datensatz validieren
     │
     ▼
Bootloader schreiben
     │
     ▼
Partition Table schreiben
     │
     ▼
Firmware schreiben
     │
     ▼
Factory Partition schreiben
     │
     ▼
Gerät neu starten
     │
     ▼
Produktionsprüfung
     │
     ▼
PASS / FAIL
```

---

# 22. Produktionsprüfung

Nach dem Flashen sollte das Script das Gerät automatisch überprüfen.

Beispielsweise über USB/Serial.

Zu prüfen sind mindestens:

```text
Seriennummer
Hardware-Version
Firmware-Version
Build-Version

Factory-Daten lesbar
Zertifikate vorhanden
Server-Domain korrekt
Server-Port korrekt

Wi-Fi-Initialisierung möglich
NVS funktionsfähig

Firmware startet ohne Reset-Loop
```

Optional:

```text
TLS-Verbindung
Server-Handshake
Datapoint-Kommunikation
Sensor-Grundtest
Relais-Ausgang
Watchdog
OTA-Check
```

Erst nach erfolgreicher Prüfung erhält das Gerät den Produktionsstatus:

```text
PASS
```

---

# 23. Status eines Gerätedatensatzes

Der Datensatz sollte einen Produktionsstatus besitzen.

Beispiel:

```json
"manufacturing": {
  "batch": "2026-08-A",
  "status": "allocated"
}
```

Mögliche Statuswerte:

```text
allocated
provisioned
flashed
tested
passed
failed
shipped
retired
```

Beispiel nach erfolgreicher Produktion:

```json
"manufacturing": {
  "batch": "2026-08-A",
  "status": "passed",
  "firmware_version": "4.34.0",
  "build_version": 1786651234567
}
```

Damit kann die JSON-Datei gleichzeitig als einfache Produktionsdatenbank verwendet werden.

Für größere Stückzahlen kann sie später durch eine SQLite- oder Server-Datenbank ersetzt werden.

---

# 24. PlatformIO-Integration

PlatformIO bleibt für den eigentlichen Firmware-Build verantwortlich.

Der Produktionsprozess wird jedoch von den Python-Scripts gesteuert.

Empfohlen:

```text
Python Production Script
        │
        ▼
generierte Dateien
        │
        ▼
PlatformIO
        │
        ▼
ESP-IDF Build
        │
        ▼
Post-Build Signing
```

Die bestehende PlatformIO-Konfiguration sollte um ein klares Production-Environment ergänzt werden.

Beispiel:

```ini
[env:esp32s3_prod]
platform = espressif32
framework = espidf
board = esp32-s3-devkitc-1

extra_scripts =
    pre:tools/platformio_prebuild.py
    post:tools/platformio_postbuild.py
```

Geräte sollten nicht als einzelne PlatformIO-Environments angelegt werden.

Nicht empfohlen:

```text
env:FNT000001
env:FNT000002
env:FNT000003
...
```

Empfohlen:

```text
env:esp32s3_prod
```

Die Geräteauswahl erfolgt außerhalb von PlatformIO über:

```bash
python tools/build_device.py --serial ...
```

---

# 25. Build-Reproduzierbarkeit

Jeder Produktions-Build sollte eindeutig dokumentiert werden.

Mindestens:

```text
Firmware Version
Build Version
Git Commit
PlatformIO Environment
ESP-IDF Version
Build Profile
Firmware SHA256
```

Beispiel `build_manifest.json`:

```json
{
  "firmware_version": "4.34.0",
  "build_version": 1786651234567,
  "git_commit": "d82bb91",

  "environment": "esp32s3_prod",

  "firmware": {
    "file": "firmware.signed.bin",
    "sha256": "..."
  }
}
```

Optional können zusätzlich Tool-Versionen gespeichert werden.

Beispiel:

```json
"toolchain": {
  "platformio": "...",
  "esp_idf": "5.5",
  "python": "..."
}
```

---

# 26. Git-Regeln

Generierte und geheime Dateien sollten nicht in Git eingecheckt werden.

Beispiel `.gitignore`:

```gitignore
# Generated build files
generated/
dist/
build/

# Production secrets
production/secrets/

# Temporary factory data
*.factory.csv
*.factory.bin
```

Ob `devices.json` selbst im Repository gespeichert wird, hängt davon ab, welche Daten darin enthalten sind.

Wenn die Datei ausschließlich ungefährliche Produktionsmetadaten enthält, kann sie versioniert werden.

Wenn sie sensible Informationen enthält, sollte sie ebenfalls außerhalb des Repositorys liegen.

---

# 27. Sicherheitsregeln

Für die Serienfertigung sollten folgende Regeln gelten:

1. Private Keys niemals direkt im Quellcode speichern.
2. Private Keys niemals in Git einchecken.
3. HMAC-Keys niemals in Git einchecken.
4. Produktions-Scripts dürfen existierende Seriennummern nicht überschreiben.
5. Produktions-Builds sollten nur aus einem definierten Git Commit entstehen.
6. Jedes erzeugte Binary erhält einen SHA256-Hash.
7. Jedes Gerät erhält ein Manufacturing Manifest.
8. Produktionsvorgänge müssen als PASS oder FAIL protokolliert werden.
9. Temporäre Dateien mit Secrets werden nach Verwendung gelöscht.
10. Irreversible eFuse-Schritte werden getrennt vom normalen Build-/Flash-Prozess behandelt.

---

# 28. Empfohlener Gesamtworkflow

## Schritt 1 – Firmware-Version festlegen

```bash
cat version.txt
```

Beispiel:

```text
4.34.0
```

---

## Schritt 2 – Release bauen

```bash
python tools/build_release.py
```

Ergebnis:

```text
dist/4.34.0/release/
```

mit:

```text
firmware.signed.bin
build_manifest.json
sha256.txt
```

---

## Schritt 3 – neue Geräte anlegen

```bash
python tools/create_devices.py \
    --count 20 \
    --batch 2026-08-A \
    --hw-revision HW1.0 \
    --server fountainer.example.com
```

---

## Schritt 4 – Gerät provisionieren

```bash
python tools/build_device.py \
    --serial FNT-000123
```

Ergebnis:

```text
dist/4.34.0/devices/FNT-000123/
```

---

## Schritt 5 – Gerät flashen

```bash
python tools/flash_device.py \
    --serial FNT-000123 \
    --port COM7
```

---

## Schritt 6 – Gerät überprüfen

Automatisch oder separat:

```bash
python tools/verify_device.py \
    --serial FNT-000123 \
    --port COM7
```

Ergebnis:

```text
PASS
```

oder:

```text
FAIL
```

---

# 29. Langfristiges Ziel

Der vollständige Produktionsprozess sollte am Ende so aussehen:

```text
                    RELEASE
                       │
                       ▼
              version.txt = 4.34.0
                       │
                       ▼
                build_release.py
                       │
                       ▼
             gemeinsame firmware.bin
                       │
                       │
              PRODUCTION DATABASE
                       │
          ┌────────────┼────────────┐
          ▼            ▼            ▼
     FNT-000001   FNT-000002   FNT-000003
          │            │            │
          ▼            ▼            ▼
     factory.bin  factory.bin  factory.bin
          │            │            │
          ▼            ▼            ▼
        FLASH        FLASH        FLASH
          │            │            │
          ▼            ▼            ▼
         TEST         TEST         TEST
          │            │            │
          ▼            ▼            ▼
         PASS         PASS         PASS
```

---

# 30. Empfohlene Umsetzung in Phasen

## Phase 1 – Produktionsdatenbank

Einführen von:

```text
production/devices.json
tools/create_devices.py
```

Zunächst werden Seriennummer, Hardware-Version, Serverdaten und Security-Dateipfade verwaltet.

---

## Phase 2 – Build-Information

Bestehendes `gen_build_info.py` erweitern.

Erzeugen von:

```text
generated/include/build_info.h
```

mit:

```text
Firmware Version
Build Version
Git Commit
Build Profile
```

---

## Phase 3 – Gerätebezogener Build-Orchestrator

Einführen von:

```text
tools/build_device.py
```

Aufruf:

```bash
python tools/build_device.py --serial FNT-000123
```

In dieser Phase können Zertifikate zunächst weiterhin wie bisher in die Firmware eingebettet werden.

---

## Phase 4 – Factory-Partition

Einführen einer eigenen:

```text
factory
```

NVS-Partition.

Geräteindividuelle Werte werden aus dem Firmware-Binary entfernt und in:

```text
factory.bin
```

verschoben.

Ab diesem Zeitpunkt kann ein Firmware-Binary für alle Geräte desselben Releases verwendet werden.

---

## Phase 5 – Produktionsstation

Einführen von:

```text
tools/flash_device.py
tools/verify_device.py
```

Diese Scripts übernehmen:

```text
Flashen
Readback
Validierung
Funktionstest
PASS/FAIL
Manufacturing Manifest
```

---

# 31. Wichtigste Architekturentscheidung

Die wichtigste Trennung lautet:

```text
Firmware Release
        ≠
Geräteidentität
```

Die Firmware-Version beschreibt die Software.

Die Build-Version beschreibt einen konkreten Build dieser Software.

Die Seriennummer beschreibt das physische Gerät.

Factory-Daten beschreiben die individuelle Konfiguration und Sicherheitsidentität des Gerätes.

Diese Informationen sollten nicht unnötig miteinander vermischt werden.

Dadurch wird die Serienfertigung:

- reproduzierbar
- skalierbar
- nachvollziehbar
- OTA-freundlich
- sicherer
- einfacher automatisierbar

und der bestehende Fountainer-Code kann schrittweise auf diese Struktur umgestellt werden, ohne die bestehende Firmware-Architektur vollständig neu aufzubauen.
