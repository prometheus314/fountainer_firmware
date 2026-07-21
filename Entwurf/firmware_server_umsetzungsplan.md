# Umsetzungsplan „Firmware-Server" (lokaler WSS-Server auf dem ESP32-S3)

> Konzept: `Entwurf/firmware_server.md` · Arbeitspakete AP1–AP8 unten.

## Context

`Entwurf/firmware_server.md` spezifiziert einen lokalen WSS-Server AUF dem
ESP32-S3: Wartungs-Clients im WLAN verbinden sich per wss:// direkt aufs Gerät
und sprechen das bestehende Fountain-v2.2-Protokoll. Der ESP32 bleibt logisch
das Fountain-DEVICE (sendet hello, signiert c2s) — nur die Transportrolle dreht
sich. Die Cloud-Verbindung läuft parallel weiter.

**Verbundenes Projekt:** `../fountainer_client_framework/Entwuerfe/
fountainer_client_framework_basis.md` beschreibt die Linux-C++-Anwendung
(`fountainer_client`, Boost.Asio/Beast + OpenSSL), die sich als
Transport-CLIENT mit diesem Firmware-Server verbindet und in einer späteren
Stufe die Fountain-SERVER-Rolle spielt (wie das Python-Wartungstool).
Die Abschnitte „Konsistenz mit fountainer_client" unten halten beide Pläne
zertifikats- und protokollseitig deckungsgleich.

**Zentrale Explorations-Erkenntnisse** (3 Deep-Dives, verifiziert):
- Der Protokoll-Core ist **bereits instanzierbar** (aller State in
  `fp_session_t`, fp_auth/Builder stateless, Host-Tests linken ohne
  Transport/FreeRTOS). Der Singleton liegt nur in der Task-Schicht
  (`s_ctx`, fp_task.c:45). Konzept-§15 ist im Kern erfüllt.
- **Read-only-Gate ist rein konfigurativ**: NULL-Callbacks für
  on_command/on_dp_write lassen die Session automatisch signierte
  „rejected"-Antworten senden (fp_session.c:263-289) — kein Protokoll-Fork.
- **RAM ist der harte Engpass**: ~36-45 KB pro TLS-Server-Session (IDF-Doku:
  „~40kB"), Gerät hat ~128 KB frei / ~98 KB min, kein PSRAM →
  **5 Sessions unmöglich, Start mit 2** (User-Freigabe liegt vor).
- ESP-IDF 5.5.3 bringt esp_https_server + WS-Support mit; mTLS = nur
  `cacert_pem` setzen (⇒ VERIFY_REQUIRED). Beides ist in sdkconfig noch AUS.
- PKI: kein Kombi-Profil vorhanden; openssl.cnf wird von gen_pki.sh
  regeneriert → neue Section muss ins Script. `copy_extensions=copy`
  erlaubt SAN via CSR.
- Python-`DeviceSession` ist transport-agnostisch → Wartungstool ohne
  neuen Protokollcode.
- Falle: `dp_report_full` resettet die On-Change-Baseline (datapoints.c:279)
  — lokale Voll-Snapshots würden der Cloud die Deltas stehlen → neue
  non-resetting-Variante nötig; `dp_read_into` (benannte Reads) ist safe.

**Entscheidungen des Users:** Kombi-Zertifikat (clientAuth+serverAuth, ein
Paar für beide Rollen) · mTLS Pflicht · Port 4443 · Read-only zuerst (§58) ·
max. 2 Sessions initial (5 nur nach Messungen) · Betriebsgerät unantastbar,
Tests nur am Devkit FNT-000001.

## Arbeitspakete

### AP1 — PKI: Dual-EKU-Gerätezertifikat + FNT-000001-Re-Provisionierung
Dateien: `DO_NOT_COMMIT/CA/gen_pki.sh`, `DO_NOT_COMMIT/CA/issue_device_cert.sh`,
`fountainer_firmware/production/devices.json`
- gen_pki.sh-Heredoc: neue Section `[v3_device]` — KU critical
  digitalSignature+keyEncipherment, EKU clientAuth,serverAuth (kein SAN in
  der cnf; SAN via CSR `-addext`, z. B. `DNS:<device_id>.local`).
- issue_device_cert.sh: optionale Parameter `[extensions]` (Default
  v3_client — Bestandsaufrufer unverändert) und `[basename]` (Default client
  — erlaubt `client_v2.*` neben dem alten Paar, Überschreib-Schutz bleibt).
- Neu ausstellen: `client_v2.*` mit v3_device für FNT-000001.
- **Client-Zertifikate** (Struktur nach fountainer_client_framework_basis.md
  §15 — jede Client-Identität eigenes Zert, sperr-/rotier-/identifizierbar)
  unter `DO_NOT_COMMIT/CA/clients/<identity>.crt|.key` (v3_client):
  - `service-tool-01` — das Python-Wartungs-/Testtool (AP7)
  - `service-laptop-01` — die C++-Anwendung `fountainer_client`
    (deren Phase-2/3-Tests brauchen genau diese Dateien: root_ca.crt,
    client.crt, client.key)
- devices.json → `client_v2.*`; Factory-NVS über bestehende Pipeline
  (gen_factory_nvs/flash_device) neu erzeugen + flashen. KEINE
  factory_config-Änderung (ein Paar dient beiden Rollen).
- Verify: EKUs per openssl; Client-Rolle gegen Python-Server (Session
  RUNNING); Server-Rolle vorab host-seitig via `openssl s_server/s_client`
  mit Wartungs-Zert. Rollback: altes Paar bleibt auf Platte.

### AP2 — Protokoll-Core: schließbar + Zwei-Instanzen-Beweis (host-only)
Dateien: `clientside_protocol/{include/fp_session.h, src/fp_session.c,
src/fp_task.c, test/host/test_session.c}`
- `fp_session_close()`: Nonces/kid wischen (memset), Replay/Seq/Flags
  resetten (~15 LOC).
- `ws_send_adapter` (fp_task.c:130) nutzt endlich sein `ctx` statt der
  globalen txq — byteidentisches Verhalten, letzte Singleton-Kopplung weg.
- Bewusst verschoben: fp_transport_t-Struct, msg_id-Zähler (Header-Kommentar).
- Host-Test: ZWEI Sessions interleaved (getrennte Nonces/Replay-Fenster,
  Cross-Replay muss scheitern, close-Zeroization) (~150 LOC).
- Verify: run_host_tests.sh grün (Golden-Vektor = Wire-Kompat-Beweis),
  Cloud-Smoke am Devkit.

### AP3 — sdkconfig (zur Laufzeit inert)
`sdkconfig.defaults`: `CONFIG_ESP_HTTPS_SERVER_ENABLE=y`,
`CONFIG_HTTPD_WS_SUPPORT=y`, `CONFIG_LWIP_MAX_SOCKETS=16`. Kommentarblock
mit Mess-Hebeln (NICHT geflippt): IN_CONTENT_LEN 16384→4096 (GLOBAL —
Cloud-Revalidierung!), MBEDTLS_DYNAMIC_BUFFER, Session-Tickets, ECP-Pruning.
Verify: Build + Cloud-Regression (No-op) + Heap-Baseline **M0**.

### AP4 — local_server-Modul: WSS-Transport-Skelett (noch ohne Fountain)
Neu: `src/network/local_server/{local_server,local_session,local_buffer_pool,
local_rate_limit}.c/.h`; Init in main neben task_com.
Konstanten: MAX_CLIENTS 2 · PORT 4443 · MAX_FRAME 4096 · POOL 6 (24 KB) ·
RX_QUEUE 8 · Bucket 20/5 pro s.
- httpd_ssl: servercert/key = `task_com_tls_client_cert_get()/key_get()`
  (Kombi-Zert), `cacert_pem = task_com_tls_ca_get()` ⇒ mTLS erzwungen;
  `max_open_sockets=2`, `task_priority=4` (explizit, unter pump 6/Cloud 5),
  **`lru_purge_enable=false`** (sonst wirft httpd aktive Session für den
  3. Client raus — am Semaphore vorbei!), Tickets aus.
- WS-URI `/ws`, Subprotocol "fountain". Handler kurz (§22): Slot per
  Counting-Semaphore (Take 0), Frame-Size-Check → forced close,
  Token-Bucket, Pool-Buffer, Descriptor-Queue (nur {buffer_id,len,idx}) —
  Send mit Timeout 0.
- **EIN gemeinsamer Worker** (prio 3, 6144, NO_AFFINITY) für beide Sessions
  (spart Stack+Queue; Per-Session-Worker erst mit 5-Session-Ziel).
  Queue-Timeout 1 s = Timeout-Scan (§43).
- TX nur aus dem Worker via `httpd_ws_send_data_async` (§41).
- Lifecycle an EVT_WLAN_CONNECTED/DISCONNECTED (Muster com_starter_task);
  Stop: httpd_ssl_stop, Queue drainen, Buffers freigeben, Slots zurück.
- Verify (Python-Probe mit Wartungs-Zert): mTLS ok / ohne Zert abgelehnt;
  2 Clients ok, 3. abgewiesen; Oversize→Disconnect; Flood→Drops;
  100× WLAN-Toggle ohne Leak; **Messung M1** (Heap 0/1/2 Sessions +
  Handshake-Peak, Cloud läuft, Pumpentiming unberührt) = Go/No-Go für 2.

### AP5 — Fountain über lokalen Transport (read-only)
Dateien: neu `local_server/local_protocol.c`; `datapoints.c/.h`
(+`dp_report_full_noreset`, ~25 LOC); local_session.c (embed fp_session_t).
- Eine gemeinsame lokale `fp_config_t`: Identität/HMAC aus denselben
  factory-Quellen wie task_com; `fill_snapshot` → benannt `dp_read_into`,
  voll `dp_report_full_noreset` (Cloud-Baseline unberührt);
  **on_command/on_dp_write/fill_log_batch = NULL** (= Read-only-Gate,
  automatisch signierte "rejected"); on_ready/on_session_lost/on_alive/
  fill_changes/on_ota = NULL (keine Cloud-Events/Watchdog/Baseline);
  **kein power_mgmt_activity_note()** in lokalen Callbacks.
- Ablauf §48 Variante A: Client-Connect → Worker: fp_session_init
  (send=local_transport, ctx=Session) + hello_send → Client antwortet
  hello_ack → Gerät ota_check → Client ota_none → RUNNING. Kein
  periodischer Tick — reines Request/Response.
- Verify: Wartungstool-Handshake, dp_read benannt+voll; dp_write/command
  → "rejected"; 2 parallele Sessions mit unabhängigen HMAC-Sequenzen;
  Replay/Falsch-HMAC abgelehnt; **Baseline-Diebstahl-Regression** (lokales
  1-Hz-Snapshot-Polling, Cloud-Deltas bleiben korrekt).

### AP6 — Monitoring-DPs + strukturiertes Logging
Dateien: `dp_list.def`, Monitor-Zyklus (main.c), logging-Events, Lint.
- Neue DPs: `Local_Server_Enabled` (BOOL RW, **NVS-id 501**, neuer
  `Local_=5xx`-Block; gated Serverstart) · Clients, Connections_Total,
  Rate_Drops, Auth_Failures, Forced_Disconnects (RO VOLATILE) ·
  **`System_Largest_Free_Block`** (heap_caps_get_largest_free_block —
  bisher ungesampelt, entscheidend für 16-KB-TLS-Allocs).
- Log-Events LOCAL_* mit Flood-Zusammenfassung (§44: 1. Event, dann max.
  1 Summary/30 s).
- Verify: Lint grün; Cloud sieht Local_*-DPs (§45); Flood flutet nicht
  den Flash-Log.

### AP7 — Python-Wartungstool + Last-/Sicherheitstests + RAM-Messkampagne
Neu: `fountainer_server/local_maintenance_client.py` (~100-150 LOC).
- `websockets.connect(wss://<ip>:4443/ws, subprotocols=["fountain"], ssl=ctx)`
  — CA gepinnt, `check_hostname=False` (DHCP-IP; dokumentierte Abweichung),
  Client-Zert `CA/clients/service-tool-01.*`; **kein Bearer** lokal
  (mTLS+HMAC genügen — dokumentiert);
  `fountain_proto.DeviceSession` unverändert (handshake() beantwortet
  hello + ota_check→ota_none von selbst), HMAC-Key/kid aus devices.json.
- Testsubset §54 (read-only): 1/2 Clients + 3. abgewiesen; Flood 100/s und
  1000/s (dp_read, invalid-JSON) → Drossel/Disconnect, Pumpe+Cloud stabil,
  kein TWDT-Reboot; Frame am/über Limit; falsches Zert/CA/HMAC/Seq/Replay/
  Nonce; WLAN-Verlust-Cleanup; 1000× connect-auth-read-disconnect
  (Heap-Leak via System_*-DPs über die Cloud beobachtet).
- **Messmatrix M2**: Heap 0/1/2, Handshake-Peaks + Dauer bei DFS 80 MHz,
  Stack-High-Water (httpd, Worker) → Entscheidung 2 halten / 1 / AP3-Hebel.

### AP8 — Release-Gating + Doku
- CONTROL-Phase (dp_write/Commands) erst nach: ≥24 h Soak (2 lokal + Cloud +
  Pumpe) mit flachem Heap-Trend, 0 WD-Reboots; numerisches RAM-Gate aus M2
  (z. B. min-free >40 KB, largest block >20 KB); Rechtemodell §34
  (Cert-CN→Rolle) entworfen; Writes über denselben atomaren dp-Pfad mit
  §38-Review; Log-Pulls zusätzlich am 11-KB-malloc-Gate.
- Doku: PKI-Entscheid, Abweichungen (kein Bearer, kein Hostname-Verify),
  Port, Messtabellen.

## Konsistenz mit fountainer_client (C++-Framework-Basis)

Verbindliche Abstimmung beider Pläne — Abweichungen im C++-Konzept werden
so aufgelöst:

**Zertifikatsstruktur** (fountainer_client_framework_basis.md §12–§22):
- ESP32-Serverrolle: **Kombi-Zertifikat clientAuth+serverAuth** (`[v3_device]`,
  ein Paar pro Gerät) — bewusste, dokumentierte Abweichung von §19/§20 des
  C++-Konzepts (dort „Trennung bevorzugt"): getrennte Rollen-Zerts pro Gerät
  bleiben eine spätere Produktions-Evolution (siehe „Bewusst verschoben");
  Gründe: ein Factory-NVS-Paar, keine factory_config-Änderung, ~6 KB weniger
  statisches RAM, Testbed-Reversibilität.
- Linux-Clients: **eigene Identität pro Client** (§15) unter
  `DO_NOT_COMMIT/CA/clients/` — ausgestellt in AP1 (`service-tool-01`,
  `service-laptop-01`), Ausstellung weiterer via
  `issue_device_cert.sh <identity> <out> v3_client <basename>`.
- Der C++-Client lädt root_ca.crt/client.crt/client.key als **externe
  Dateien** (§16/§17) — die AP1-Ausgabepfade sind die Quelle; Deployment
  nach /etc/fountainer/ ist Sache des Client-Projekts.
- **Hostname-/IP-Prüfung** (§25/§26): Geräte-IP ist DHCP-dynamisch, das
  Server-Zert trägt nur den optionalen DNS-SAN `<device_id>.local`.
  Vereinbarte Strategie für BEIDE Clients (Python + C++): CA-Pinning +
  Peer-Verify AN, Hostname-Verifikation AUS (C++-Config braucht dafür ein
  Flag, z. B. `verify_hostname: false`); Umstieg auf mDNS-Namen + echte
  SAN-Prüfung ist als spätere Stufe notiert.

**Protokoll/Transport** (Korrekturen ggü. den Beispielen im C++-Konzept):
- **Port 4443**, nicht 8443 (das Beispiel-client.json in §9 zeigt den
  Cloud-Port; fürs lokale Gerät gilt wss://<geraete-ip>:4443/ws).
- Subprotocol `fountain`, nur **Text-Frames** (§49/§50 konsistent).
- **Frame-Limits**: der Firmware-Server erzwingt LOCAL_MAX_FRAME_SIZE 4096 —
  der C++-Client MUSS TX-Frames ≤ 4096 B halten (statt der 64 KiB aus §41;
  RX-seitig darf er großzügiger bleiben, Geräteantworten sind ≤ 4096 B).
- **Kein Bearer-Header** am lokalen Upgrade und keine device_id-Query —
  Identität kommt aus mTLS + dem hello des Geräts (Abweichung vom
  Cloud-Server, dokumentiert).
- **Rollen-Inversion** (firmware_server.md §4): der C++-Client ist
  Transport-CLIENT, aber künftiger Fountain-SERVER — sein späterer
  `FountainProtocolHandler` (§44) muss semantisch das Python-Vorbild
  `fountain_proto.DeviceSession` spiegeln: hello empfangen → hello_ack
  (server_nonce, kid) → signierten ota_check-Proof VERIFIZIEREN → ota_none
  → RUNNING; s2c-Control-Nachrichten (dp_read/dp_write/command) signieren
  (HMAC-SHA256, 13-Feld-Kontext, JCS-Kanonisierung mit shortest-round-trip-
  Floats!), AntiReplay pro Richtung. Referenzen: fountain_proto/session.py,
  auth.py, DOKU/Protocol_Reference.md; der Golden-Vektor
  (tests/test_auth_golden.py) ist der Interop-Nachweis auch für C++.
- **HMAC-Key-Verteilung**: der C++-Client braucht später den Geräte-HMAC-Key
  (kid "1") aus der Produktions-DB/Registry — NICHT im Klartext in
  client.json ablegen (analog Private-Key-Regel §14); Bezugsweg wird in der
  Fountain-Stufe des Client-Projekts definiert.
- In der Read-only-Phase des Firmware-Servers erhalten dp_write/command vom
  Gerät signierte „rejected"-Antworten — der C++-Client muss das als
  regulären Zustand behandeln (kein Fehler/Reconnect).
- Der Verbindungs-Lifecycle des C++-Konzepts (Reconnect-Backoff §34,
  Fehlerklassen §36) passt zum Server-Verhalten: Slots voll (3. Client) ⇒
  TLS-Abbruch → als *Temporary* einstufen (Backoff), Zertifikatsfehler ⇒
  *Authentication/Configuration* (kein schnelles Endlos-Reconnect —
  wichtig, sonst füllt der Client die Auth-Failure-Strikes des Geräts).

## Reihenfolge & Cloud-Schutzregel

AP1 → AP2 → AP3 → AP4 → AP5 → AP6 → AP7 → AP8 (AP1‖AP2 möglich, AP6‖AP5).
**Jedes AP endet mit Cloud-Regression** (run_host_tests.sh + Testbed-Session).
Einzige Cloud-Berührungspunkte: neu ausgestelltes Zert (AP1, Rollback
vorhanden) und geteilte mbedTLS-Config (AP3-Hebel bewusst nicht geflippt).
Die Pumpe wird nie geflasht; alles geht auf FNT-000001 via /dev/ttyACM0.

## Risiken

1. **RAM (#1)**: 2×TLS ≈ 80-90 KB + Handshake-Peaks vs. ~128/98 KB. Harte
   Gates M0/M1/M2 + Largest-Block-Telemetrie; Hebel-Leiter: 1 Session →
   Tickets → IN_CONTENT_LEN 4096 (Cloud-Retest!) → DYNAMIC_BUFFER → Kurven.
2. Cloud-Regression über geteiltes Zert/mbedTLS — explizite Re-Validierung,
   altes Zert als Rollback.
3. TWDT 60 s PANIC vs. RSA-3072-Handshake im httpd-Task (bei DFS 80 MHz
   sekundenlang) — Dauer messen; Option: kurzer PM-Lock nur für Handshakes.
4. **lru_purge**: muss AUS bleiben, sonst wird die Semaphore-Policy umgangen
   (expliziter 3.-Client-Test).
5. httpd-Prio explizit 4; Pumpentiming unter Flood verifizieren.
6. Baseline-Diebstahl strukturell gelöst (noreset + kein fill_changes) +
   eigener Regressionstest.
7. Cleanup-Leaks (WLAN-Verlust, harte Closes) — 100er/1000er-Zyklen-Tests.

## Bewusst verschoben

LOCAL-Session-Profil (ota_check überspringen, §48 B) · Rechtemodell §34
(Voraussetzung CONTROL) · 5 Sessions + Per-Session-Worker + fp_transport_t ·
PSRAM · Bearer am Upgrade · mDNS/.local + Hostname-Verify · Session-Tickets ·
msg_id-Zähler · **getrennte Server-/Client-Zertifikate pro Gerät**
(cloud_client.* + local_server.*, vom C++-Konzept §19 bevorzugt — erst als
Produktions-Evolution, wenn das Kombi-Zert-Testbed stabil ist; braucht dann
zwei weitere Factory-NVS-Keys + factory_config-Felder) · Fountain-Schicht
des C++-Clients (dort eigenes Projekt fountainer_client_framework, baut auf
dessen Transport-Basis auf).

## Kern-Dateien

- `clientside_protocol/src/fp_session.c` + `include/fp_session.h`
  (fp_session_close, NULL-Callback-Gate)
- `src/network/task_com.c` (TLS-Getter, fp_config-Muster, Lifecycle-Präzedenz)
- `src/components/datapoints/datapoints.c` + `dp_list.def`
  (dp_report_full_noreset, Local_*-DPs)
- `DO_NOT_COMMIT/CA/gen_pki.sh` + `issue_device_cert.sh` ([v3_device])
- `src/network/local_server/*` (neu, ~800 LOC)
- `fountainer_server/local_maintenance_client.py` (neu)

Gesamtumfang grob ~1,4-1,8 kLOC. Verifikation je AP wie oben; Gesamtnachweis
= AP7-Testkatalog + Schluss-Audit (Pumpe online, Cloud-Verhalten unverändert).
