# Fountainer — vernetzte Brunnenpumpen-Steuerung auf ESP32-S3

> Eine industrietaugliche Firmware-/Server-Plattform, entstanden aus einer realen Aufgabe:
> **eine 8 m tiefe Brunnenpumpe (1 kW) sicher, autonom und fernwartbar zu regeln** —
> und zugleich als wiederverwendbares Fundament für weitere IoT-Projekte konzipiert.

---

## 1. Worum es geht

Ein Tiefbrunnen versorgt Haus und Garten. Die Tauchpumpe (1 kW, 8 m Förderhöhe) wird
über ein Solid-State-Relais geschaltet; die Regelgröße ist der **Leitungsdruck**, gemessen
mit einem 0,5–4,5-V-Drucktransmitter (0–500 PSI) an einem externen 16-Bit-ADC (ADS1115).
Die Firmware hält den Druck in einem konfigurierbaren Band, erkennt Fehlerbilder wie
**Trockenlauf, Leckage, Rohrbruch und defekte Rückschlagventile**, klassifiziert
Zapf-Ereignisse (Handventil vs. Tankfüllung) und meldet alles an einen Linux-Server —
verschlüsselt, signiert und offline-fest.

Das Projekt besteht aus zwei Repositories:

| Repo | Rolle | Technik |
|---|---|---|
| `fountainer_firmware` | Gerätefirmware (dieses Repo) | C, ESP-IDF 5.5, ESP32-S3, PlatformIO |
| `fountainer_server` | Betriebs-Server + Web-UI | Python (asyncio, websockets, aiohttp) |

**Umfang der Firmware:** ~11.000 Zeilen C in klar getrennten Modulen, 100 Datenpunkte,
Host-Unittests, signierte OTA-Updates, mTLS-Kommunikation.

---

## 2. Architektur auf einen Blick

```mermaid
flowchart TB
    subgraph HW["Hardware"]
        PS["Drucksensor 0,5-4,5 V<br/>(ADS1115, I2C)"]
        SSR["SSR / Pumpe 1 kW<br/>(LEDC-PWM)"]
        DHT1["AM2302 Klima (GPIO4)"]
    end

    subgraph DEVICE["src/device — Gerätelogik"]
        HAL["hal<br/>ADC-Burst, Relais,<br/>Chip-Temperatur"]
        AM["onewire_am2302<br/>Bit-Banging-Treiber,<br/>Diagnose-Telemetrie"]
        PM["pump_manager<br/>PURE Statemachine<br/>(hosttestbar, 32 Tests)"]
        PT["pump_task<br/>200-ms-Regelzyklus,<br/>Sensor-Debounce"]
        TM["task_measure<br/>Klima- & Chipsensorik"]
        CMD["command<br/>RPC-Dispatcher"]
    end

    subgraph COMP["src/components — wiederverwendbare Bausteine"]
        DP["datapoints<br/>X-Macro-Registry,<br/>Per-Key-NVS"]
        EV["event_manager<br/>Publish/Subscribe"]
        LOG["logging<br/>RAM-Ring + Flash-Tier,<br/>Server-Pull"]
        WD["watchdog<br/>5 Kanäle, RTC-Diagnose,<br/>Reboot-Bremse"]
        TSK["task_manager<br/>Task-Lebenszyklen"]
        PROTO["clientside_protocol<br/>Fountain v2.2: Envelope,<br/>HMAC, Session, WS"]
    end

    subgraph NET["src/network — Konnektivität"]
        WLAN["wlan_com"]
        COM["task_com<br/>Protokoll-Glue,<br/>Kommando-Intercepts"]
        OTA["ota_task<br/>signierte Updates"]
        NCFG["network_config<br/>Trial-Commit/Rollback"]
        LINK["link_quality/score<br/>RSSI-Bewertung, Adaption"]
    end

    subgraph SRV["fountainer_server (Linux)"]
        WSS["wss + mTLS :8443"]
        FW["Firmware-Store :8080"]
        UI["Admin-Web-UI :8010"]
    end

    PS --> HAL --> PT
    DHT1 --> AM --> TM
    PT --> PM --> PT
    PT --> SSR
    PT & TM --> DP
    DP <--> COM
    EV -.verdrahtet alle Module.- DEVICE & NET
    LOG --> COM
    WD -.überwacht.- DEVICE & NET
    CMD <--> COM
    COM <--> PROTO <--> WLAN <--> WSS
    OTA <--> FW
    UI --- WSS
```

**Entwurfsprinzip:** Die Domänenlogik (`pump_manager`) ist eine *reine* C-Statemachine
ohne jede ESP-Abhängigkeit — sie läuft unverändert im Host-Testrunner auf dem PC.
Alle Querschnittsthemen (Events, Logging, Watchdog, Datenpunkte, Protokoll) sind
eigenständige Komponenten und in Folgeprojekten direkt wiederverwendbar.

---

## 3. Die Features im Einzelnen

### 3.1 Datenpunkt-Mechanik — eine Zeile, komplettes Verhalten

Jeder Zustand und jede Einstellung des Geräts ist ein **Datenpunkt**: typisiert,
zugriffsgeregelt (RO/RW), persistierbar (NVS) und mit Grenzwerten versehen. Die gesamte
Registry ist eine einzige X-Macro-Datei — **eine neue Zeile erzeugt Speicher, Validierung,
Persistenz, Netzwerk-Zugriff und UI-Darstellung in einem Schritt**. Auszug aus
`src/components/datapoints/dp_list.def` (Zeilen 100–142):

```c
DP(   Fon_Starts_Per_Hour,       U8,  RO, VOLATILE,   0, 0,       NAN,    NAN,    0     )   /*@ unit=/h @*/
/* Cumulative failed pressure readings since boot (I2C glitches etc.; a
 * sensor fault only latches after 3 CONSECUTIVE misses — debounced). */
DP(   Fon_Sensor_Err_Count,      U32, RO, VOLATILE,   0, 0,       NAN,    NAN,    0     )
/* Spread (max-min, mV) of the 4-sample ADC burst: sensor/wiring noise. */
DP(   Fon_Sensor_Noise_mV,       U16, RO, VOLATILE,   0, 0,       NAN,    NAN,    0     )   /*@ unit=mV @*/
/* Write 1 = acknowledge a latched pump fault (needs a healthy sensor);
 * polled by the pump task, always reads 0. */
DP(   Fon_Fault_Ack,             U8,  RW, VOLATILE,   0, 0,       0.0f,   1.0f,   0     )
/* Manual classification of the CURRENT/last event (0=unknown 1=none
 * 2=hand 3=tank 4=leak 5=break 6=sensor 7=maintenance); logged on change. */
DP(   Fon_Event_Label,           U8,  RW, VOLATILE,   0, 0,       0.0f,   7.0f,   0     )

/* --- Fountain configuration (RW, NVS) ----------------------------------- */
DP(   Fon_Min_Pressure,          F32, RW, NVS,      101, 2.0f,    0.0f,   10.0f,  0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Max_Pressure,          F32, RW, NVS,      102, 3.5f,    0.0f,   10.0f,  0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Alert_High_Pressure,   F32, RW, NVS,      103, 4.5f,    0.0f,   12.0f,  0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Alert_Low_Pressure,    F32, RW, NVS,      104, 0.3f,    0.0f,   10.0f,  0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Min_On_Time,           U16, RW, NVS,      105, 30,      0.0f,   3600.0f,0     )   /*@ unit=s @*/
DP(   Fon_Max_On_Time,           U16, RW, NVS,      106, 300,     10.0f,  65535.0f,0    )   /*@ unit=s @*/
DP(   Fon_Dry_Run_Detect_Time,   U16, RW, NVS,      107, 30,      1.0f,   3600.0f,0     )   /*@ unit=s @*/
/* ... */
/* --- Pump manager --------------------------------------------------------
 * Sensor full scale: keeps the original hardware value (0.5-4.5 V ->
 * 0-500 PSI = 34.47 bar) but is runtime-changeable per requirement; the
 * effective curve is bar = (V-0.5)/4.0 * Range * Fon_Sensor_Scale
 * + Fon_Sensor_Offset(mbar). Demand bands/durations classify hand valve
 * vs. tank draw; flow k-factors stay 0 until calibrated (bucket test). */
DP(   Fon_Sensor_Range_Bar,      F32, RW, NVS,      114, 34.47f,  0.1f,   100.0f, 0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Filter_Alpha,          F32, RW, NVS,      116, 0.1f,    0.01f,  1.0f,   0     )
DP(   Fon_Max_Starts_Per_Hour,   U8,  RW, NVS,      118, 10,      1.0f,   16.0f,  0     )
DP(   Fon_Hand_Min_Pressure,     F32, RW, NVS,      119, 1.7f,    0.0f,   100.0f, 0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Tank_Min_Pressure,     F32, RW, NVS,      121, 1.2f,    0.0f,   100.0f, 0     )   /*@ unit=bar dec=2 @*/
DP(   Fon_Hand_Max_Duration,     U16, RW, NVS,      123, 20,      1.0f,   1440.0f,0     )   /* min */   /*@ unit=min @*/
```

Kernideen der Mechanik:

- **Stabile NVS-IDs pro Punkt** („Per-Key-Store"): Jeder persistente Punkt hat eine feste
  ID und liegt als eigener NVS-Eintrag. Punkte können beliebig umsortiert, ergänzt oder
  entfernt werden — **gespeicherte Kundenkonfiguration überlebt jedes Firmware-Update**,
  inklusive automatischer Einmal-Migration vom älteren Blob-Format.
- **Deadband-Reporting:** F32-Punkte melden sich nur bei relevanter Änderung — das
  1-Sekunden-Änderungsreporting bleibt auch über schwache Funkstrecken schlank.
- **Build-Lint + UI-Metadaten:** Ein Pre-Build-Skript (`tools/lint_datapoints.py`) erzwingt
  Namens-, Grenzwert- und ID-Regeln und exportiert Einheiten/Dezimalstellen/Enum-Mappings
  als JSON — **die Web-UI generiert ihre komplette Datenpunkt-Ansicht daraus**, ohne
  doppelte Pflege.

### 3.2 Kommunikationsprotokoll „Fountain v2.2" — RPC, Telemetrie, OTA in einem

Eigenes, schlankes JSON-Protokoll über **WebSocket Secure mit beidseitigem mTLS**
(private CA, Gerätezertifikate). Jede Nachricht steckt in einem **HMAC-SHA256-signierten
Envelope** mit kanonischer JSON-Serialisierung — Manipulation oder Replay fällt sofort auf.

Das Protokoll vereint drei Rollen:

1. **Remote Procedure Calls:** Der Server ruft Gerätefunktionen auf (`command`:
   set_state/restart/reboot …, `dp_read`, `dp_write` mit Batch-Semantik) und erhält
   typgeprüfte, quittierte Antworten (`command_result`, `mac_mismatch`-Schutz).
2. **Telemetrie:** zustandsgetriebene `dp_report`-Meldungen (Änderungsreporting mit
   Deadband) plus Heartbeat mit Uptime/RSSI.
3. **Log-Transport & OTA-Signalisierung:** Der Server *zieht* Logs in quittierten
   Batches (`log_read`/`log_batch`/`log_ack`), auch rückwirkend aus der Zeit **vor dem
   letzten Reboot**; beim Verbindungsaufbau prüft `ota_check` auf neue Firmware.

### 3.3 OTA-Updates — signiert, gebremst, selbstheilend

- Images sind **RSA-3072-signiert (Secure Boot V2)**; das Gerät verifiziert die Signatur
  vor dem Umschalten der Boot-Partition. Unsignierte Images werden abgelehnt und geloggt.
- Der Server bietet Updates nur beim Session-Aufbau an (`ota_check` → `ota_available`
  mit SHA-256 und Download-URL); das Gerät lädt über einen separaten Firmware-Endpunkt.
- Ein **Link-Gate** verschiebt Updates bei schlechter Funkverbindung, ein
  Versions-Guard im Build verhindert Images mit veralteter eingebetteter Version
  (Ursache klassischer Endlos-Update-Schleifen — hier durch Werkzeug abgesichert).
- Fortschritt und Ergebnis laufen als `ota_status`-Telemetrie zurück in die UI.

```mermaid
sequenceDiagram
    participant G as Gerät (ESP32-S3)
    participant S as Server (wss, mTLS)
    participant F as Firmware-Store

    G->>S: hello (Seriennummer, FW-Version, HMAC)
    S->>G: hello_ack (Session etabliert)
    G->>S: ota_check
    alt neuere Version vorhanden & Link gut
        S->>G: ota_available (Version, SHA-256, URL, signiert)
        G->>F: GET /firmware/fountain-x.y.z.bin
        F-->>G: signiertes Image (RSA-3072)
        G->>G: Signatur prüfen, Partition wechseln
        G->>S: ota_status: applied (100 %)
        G->>G: Reboot in neue Firmware
        G->>S: hello (neue Version) → ota_none
    else aktuell / Link schlecht
        S->>G: ota_none (Gate: Update verschoben)
    end
```

### 3.4 Backup- & Trial-Mechanismus — Fernkonfiguration ohne Angstschweiß

Netzwerkparameter (SSID, Passwort, IP-Modus, Server-Adresse) sind über Datenpunkte
fernänderbar — mit doppeltem Netz:

- **Backup-Satz:** Die zuletzt *funktionierende* Konfiguration liegt als eigener
  `Backup_*`-Datenpunktsatz in NVS.
- **Trial-Reboot:** Neue WLAN-Zugangsdaten werden erst **probeweise** aktiviert. Baut das
  Gerät nicht binnen **120 s** eine vollständige Server-Session auf, rollt es automatisch
  auf die alten Werte zurück und meldet den Fehlschlag — ein Tippfehler im WLAN-Passwort
  kann das Gerät im Brunnenschacht nicht mehr stranden lassen. Ein NVS-Zustandsautomat
  übersteht dabei auch Stromausfälle mitten im Test.

### 3.5 Eventmanagement — entkoppelte Module

Ein zentraler **Publish/Subscribe-Eventmanager** verdrahtet die Module, ohne dass sie
sich kennen: `EVT_SYSTEM_BOOT`, `EVT_SESSION_READY/LOST`, `EVT_PUMP_FAULT`,
`EVT_NETWORK_CONFIG_RESTORED`, `EVT_LINK_POOR` … Wer reagieren will, abonniert —
z. B. bestätigt der Session-Ready-Subscriber den WLAN-Trial und aktualisiert den
Backup-Satz. Neue Reaktionen entstehen ohne Umbau der Sender.

### 3.6 Logging — vom RAM-Ring bis zur Vorboot-Forensik

- **Zweistufig:** 16-KB-RAM-Ring (mit Wiederholungs-Unterdrückung) für das Laufende + 2×64-KB-**Flash-Tier** (hinter den
  OTA-Slots, zur Laufzeit erkannt) für Persistenz über Reboots.
- **Server-Pull statt Push:** Der Server holt Logs in quittierten Batches ab — nichts
  geht verloren, auch nicht bei Verbindungsabrissen; nach einem Absturz liefert
  `log_read_prev` die Records des **vorherigen Boots** nach.
- **Offline-Recorder:** Ohne Session zeichnet das Gerät Pumpen-Telemetrie im 30-s-Raster
  weiter auf und liefert die Lücke lückenlos nach — nachgewiesen mit einem erzwungenen
  150-s-Funkloch.
- **Strukturierte Records:** Stabile Event-IDs + zwei Argumente statt Textparsing —
  die gleiche Infrastruktur trug in diesem Projekt komplette **Ferndiagnosen** (z. B.
  Verdrahtungsfehler eines Sensors über Handshake-Phasen-Telemetrie eingegrenzt,
  ohne ein Oszilloskop anzuschließen).

### 3.7 Watchdog — Überwachung mit Gedächtnis

Fünf logische Kanäle (Session, Messung, Monitor, Events, Pumpe) füttern einen
zentralen Watchdog. Besonderheiten:

- Der Session-Kanal zählt nur **erfolgreich gesendete** Frames — halboffene
  TCP-Verbindungen („Wedges") können sich nicht als gesund tarnen.
- **RTC-Diagnosespeicher:** Beim Watchdog-Reset überlebt die Täter-Information den
  Reboot und landet im ersten Log-Batch.
- **Reboot-Bremse:** Maximal 3 Watchdog-Neustarts in Folge, danach abwartender
  Sicherheitszustand statt Bootschleife.

### 3.8 Link-Robustheit — ausgelegt für schlechtes WLAN im Schacht

Ein RSSI-basierter **Link-Score** (EMA-geglättet, mit Hysterese POOR/GOOD) steuert
Anpassungen im Betrieb: gedrosseltes Report-Raster, reduzierte Log-Batchgrößen,
WLAN-Powersave-Steuerung und das OTA-Gate. Alle Adaptionen sind über ein
Test-Kommando deterministisch nachweisbar gemacht worden.

### 3.9 Pumpenlogik — testbar wie ein Bibliotheksmodul

Die Statemachine kennt Zustände von `IDLE` über `RUNNING` bis `FAULT` und erkennt:
Trockenlauf (fehlender Druckaufbau), Leckverdacht (zyklisches Nachpumpen),
Rohrbruch (Druckabfall unter Last), klemmende Rückschlagventile, Sensorausfall
(3× debounced) und zu häufige Anläufe. Ereignisse werden nach Druckbändern und Dauer
als *Handventil* oder *Tankfüllung* klassifiziert und mit Volumenschätzung geloggt.
**32 Host-Unittests** decken die Übergänge ab — ausführbar ohne Hardware, in Sekunden.

---

## 4. Ausblick: Datenpunkte als Trainingsgrundlage für ein Tiny-LLM

Die Logging-Pipeline ist bewusst als **Datensammlung für maschinelles Lernen** angelegt:
Zeitreihen-Records (`PM_SAMPLE`: gefilterter Druck, Druckgradient, Zustand/Anforderung)
und Ereignis-Zusammenfassungen (`PM_EVENT`: Dauer, Minimaldruck, Volumen) bilden
zusammen mit den manuellen Labels (`Fon_Event_Label`) einen wachsenden, beschrifteten
Datensatz des realen Pumpenverhaltens.

Geplanter Ausbau: ein **kompaktes On-Device-Modell („Tiny LLM"/TinyML) direkt auf dem
ESP32-S3** (Vektorinstruktionen der S3-Architektur), das aus diesen Mustern
Anomalien früher erkennt als die regelbasierte Logik — z. B. schleichende Leckagen oder
alternde Rückschlagventile. Der Datenpunkt `Fon_Anomaly_Score` ist als Ausgabekanal
dafür bereits reserviert; die Regelung bleibt deterministisch, das Modell liefert
Zweitmeinung und Frühwarnung.

## 5. Wiederverwendung: eine Plattform, nicht nur ein Projekt

Alle Komponenten unter `src/components/` sind bewusst projektneutral geschnitten
(eigene Include-Verzeichnisse, keine Abhängigkeit zur Pumpenlogik):

- `datapoints` — deklarative Zustands-/Konfigurations-Registry mit Persistenz
- `clientside_protocol` — signierter, sessionbasierter Geräte-Link mit RPC & OTA
- `event_manager`, `task_manager`, `logging`, `watchdog` — Betriebs-Grundausstattung

Ein neues Gerät (andere Sensorik, andere Aktorik) braucht im Kern nur: eigene
`dp_list.def`, eigene Gerätetreiber, eigene Domänen-Statemachine. Server, UI,
Sicherheit, OTA und Diagnose sind fertig.

---

## 6. Build- & Deployment-Workflow

Der komplette Release-Zyklus sind zwei Kommandos (alle Pfade relativ, die
Repos liegen als Geschwisterordner nebeneinander):

```bash
./build.sh                                  # baut + signiert + verifiziert
./OTA_update.sh binary/fountain-4.31.1.bin  # deployt zum Server
```

- **`build.sh`** baut das OTA-Image (PlatformIO env `esp32s3_ota`), hängt den
  RSA-3072-Signaturblock an (Post-Script) und legt das Ergebnis versioniert
  unter `binary/fountain-<version>.bin` ab. Eingebaut ist der **Versions-Guard**:
  Er liest die tatsächlich eingebettete Version aus dem App-Descriptor des
  Binaries und erzwingt bei Abweichung von `version.txt` einen Clean-Rebuild —
  die Wurzel klassischer Endlos-OTA-Schleifen ist damit werkzeugseitig
  ausgeschlossen.
- **`OTA_update.sh <datei>`** prüft Image-Magic und eingebettete Version und
  kopiert die Datei nach `../fountainer_server/FIRMWARE_UPDATES/` — dabei wird
  der Zieldateiname **aus der eingebetteten Version abgeleitet**, Dateiname und
  gemeldete Version können also nie auseinanderlaufen. Der Server bietet das
  Image beim nächsten `ota_check` des Geräts an.
- **`flash.sh`** bleibt für die Erstinbetriebnahme: USB-Flash + serieller
  Monitor (`./flash.sh`) bzw. Build+Deploy in einem (`./flash.sh ota`).
- Im Build laufen automatisch: Datenpunkt-Lint + UI-Meta-Export,
  `network.json`/Zertifikats-Embedding, Build-Zeitstempel-Generierung
  (`Device_Build_Version`) und die Signierung.

Details zur PKI (Struktur, Neuausstellung von Zertifikaten, Key-Rotation):
siehe [Zertifikate.md](Zertifikate.md).

---

## 7. Qualitäts- und Sicherheitsmerkmale (Kurzliste)

| Bereich | Maßnahme |
|---|---|
| Transport | WebSocket Secure, **mTLS** mit privater CA, TLS-Session-Tickets |
| Nachrichten | **HMAC-SHA256**-Envelopes, kanonisches JSON, Replay-Schutz |
| Firmware | **Secure Boot V2 / RSA-3072-signierte OTA-Images** |
| Konfiguration | Trial-Commit mit **automatischem 120-s-Rollback**, Backup-Satz in NVS |
| Robustheit | Watchdog-Kanäle mit RTC-Forensik, Reboot-Bremse, Offline-Recorder |
| Testbarkeit | Pure-C-Statemachine mit **32 Host-Tests**, Protokoll-**Golden-Tests** (ABI-konsistenter Host-Runner), **Härtetest-Serie** (siehe [Haertetests_2026-07-10.md](Haertetests_2026-07-10.md)) |
| Toolchain | Datenpunkt-**Lint im Build**, UI-Metadaten-Export, Versions-Guard gegen OTA-Schleifen, Build-Zeitstempel-Datenpunkt (`Device_Build_Version`) |
| Betrieb | ~30+ signierte OTA-Zyklen inkl. bestandener Störfalltests (Funkabriss, Stromausfall im/nach Update, manipuliertes Image), Ferndiagnose rein über Log-Telemetrie |

---

## 8. Technische Eckdaten

- **MCU:** ESP32-S3 (Dual-Core Xtensa LX7, 16 MB Flash), ESP-IDF 5.5, PlatformIO
- **Messkette:** ADS1115 (16 Bit, 4-fach-Burst mit Trimmed Mean gegen Ausreißer),
  konfigurierbare Sensorkurve (Range/Scale/Offset zur Laufzeit)
- **Klimasensorik:** AM2302, pin-parametrisierter Treiber (mehrsensorfähig) mit
  Verdrahtungs-Ferndiagnose (Handshake-Phase, Leitungs-Ruhepegel, Roh-Frames)
- **Regelzyklus:** 200 ms, EMA-Druckfilter, Sprungfilter, 3× Sensor-Debounce
- **Server:** Python asyncio; Geräte-WSS (8443, mTLS), Firmware-HTTPS (8080),
  Admin-Web-UI (8010) mit live generierter Datenpunkt-Ansicht
- **Codeumfang Firmware:** ~11.000 Zeilen C, 100 Datenpunkte (47 persistent)
