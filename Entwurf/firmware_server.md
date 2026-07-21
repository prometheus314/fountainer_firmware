# Firmware Server – lokaler WSS-Server auf dem ESP32-S3

## 1. Ziel

Die bestehende `fountainer_firmware` soll um einen lokalen Server erweitert werden, der direkt auf dem **ESP32-S3** unter **ESP-IDF 5.5 / FreeRTOS** läuft und über die bestehende WLAN-Schnittstelle auf eingehende Verbindungen wartet.

Der lokale Server soll parallel zur bestehenden Verbindung zum zentralen `fountainer_server` betrieben werden und das vorhandene **Fountain-v2.2-Protokoll** wiederverwenden.

Ziele:

- lokaler Zugriff über WLAN,
- verschlüsselte Kommunikation über **WSS**,
- TLS-Zertifikate, vorzugsweise **mTLS**,
- Verwendung des bestehenden JSON-basierten Fountain-v2.2-Protokolls,
- maximal **5 parallele Verbindungen**,
- eigener Session-Zustand pro Verbindung,
- Schutz gegen Request-Flooding und Ressourcenmissbrauch,
- begrenzter RAM- und CPU-Verbrauch,
- zentrale Synchronisation kritischer Ressourcen,
- keine Beeinträchtigung der Pumpenregelung,
- Wiederverwendung vorhandener Authentifizierungs-, HMAC-, Datapoint-, Event-, Logging- und Watchdog-Mechanismen.

Der lokale Server ersetzt die bestehende Cloud-Verbindung nicht.

---

## 2. Bestehende Firmware als Grundlage

Das Projekt läuft auf:

```text
ESP32-S3
ESP-IDF 5.5
FreeRTOS
16 MB Flash
```

Bereits vorhanden sind unter anderem:

- WLAN-Kommunikation,
- ausgehende Verbindung zum zentralen Fountainer-Server,
- WSS / TLS,
- mutual TLS,
- JSON-basierte Fountain-v2.2-Kommunikation,
- HMAC-SHA256,
- Replay-Schutz über Sequenznummern,
- Nonce-basierte Session-Authentifizierung,
- Event Manager,
- Datapoint-System,
- atomare `dp_write`-Operationen,
- Watchdog-System,
- strukturiertes Logging,
- OTA,
- mehrere FreeRTOS-Tasks.

Der neue Server soll diese Komponenten nicht duplizieren, sondern vorhandene Logik über klar definierte Schnittstellen wiederverwenden.

---

## 3. Kommunikationsstack

Das vorhandene Fountain-v2.2-Protokoll wird über WebSocket Secure übertragen.

```text
TCP
 │
 ▼
TLS / mTLS
 │
 ▼
WebSocket Secure (WSS)
 │
 ▼
Subprotocol: fountain
 │
 ▼
JSON Text Frames
 │
 ▼
Fountain v2.2
```

Der lokale Server soll deshalb **kein separates HTTP-/REST-Protokoll** einführen.

Die vorhandenen Message-Typen werden weiterverwendet, unter anderem:

```text
hello
hello_ack
ota_check
ota_available
ota_none
ota_cancel
ota_status
heartbeat
dp_report
dp_read
dp_write
dp_write_result
command
command_result
device_alert
log_read
log_read_prev
log_ack_prev
log_batch
log_ack_result
```

Der bestehende Envelope mit Feldern wie:

```text
v
type
ts
serial
msg_id
in_reply_to
auth
```

bleibt erhalten.

---

## 4. Transportrolle und Fountain-Rolle

Ein wichtiger Punkt ist die Trennung zwischen der Rolle auf Transportebene und der Rolle im Fountain-Protokoll.

### Bestehende Cloud-Verbindung

```text
Transport:
ESP32 WSS Client  ─────►  fountainer_server WSS Server

Fountain:
ESP32 = Fountain Device / Client
Server = Fountain Server
```

### Neue lokale Verbindung

```text
Transport:
Local Tool WSS Client  ─────►  ESP32 WSS Server

Fountain:
Local Tool = Fountain Server
ESP32      = Fountain Device
```

Der ESP32 bleibt also **logisch das Fountain Device**, obwohl er technisch den WebSocket-Server betreibt.

Dadurch kann ein großer Teil des bestehenden Protokollcodes unverändert bleiben.

---

## 5. Session-Ablauf

Nach erfolgreichem WSS-Handshake kann der bestehende Fountain-Ablauf verwendet werden:

```text
ESP32
 │
 │ hello
 ▼
Local Client
 │
 │ hello_ack
 ▼
ESP32
 │
 │ ota_check
 ▼
Local Client
 │
 │ ota_none
 ▼
ESP32

SESSION RUNNING
```

Damit muss ein lokales Wartungsprogramm einen kleinen Fountain-Server implementieren.

Langfristig kann optional ein eigenes Session-Profil eingeführt werden:

```c
typedef enum
{
    FP_SESSION_PROFILE_CLOUD,
    FP_SESSION_PROFILE_LOCAL
} fp_session_profile_t;
```

Zum Beispiel:

```text
CLOUD:
hello -> hello_ack -> ota_check -> ota_none/ota_available -> RUNNING

LOCAL:
hello -> hello_ack -> RUNNING
```

Eine solche Abweichung sollte jedoch eine definierte Protokollerweiterung sein und kein Sonderfall in einzelnen Handlern.

---

## 6. Zielarchitektur

```text
                          ESP32-S3
                    ESP-IDF / FreeRTOS
                             │
                             ▼
                         Wi-Fi / lwIP
                             │
              ┌──────────────┴──────────────┐
              │                             │
              ▼                             ▼
       Cloud WSS Client              Local WSS Server
              │                             │
          TLS / mTLS                    TLS / mTLS
              │                             │
              ▼                             ▼
    fountainer_server             max. 5 lokale Clients
              │                             │
              │                      Session Manager
              │                             │
              │                 ┌────┬────┬────┬────┬────┐
              │                 │ S0 │ S1 │ S2 │ S3 │ S4 │
              │                 └─┬──┴─┬──┴─┬──┴─┬──┴─┬──┘
              │                   │    │    │    │    │
              │                   ▼    ▼    ▼    ▼    ▼
              │                 Worker FreeRTOS Tasks
              │                   │    │    │    │    │
              └──────────────┬────┴────┴────┴────┴────┘
                             ▼
                     Fountain v2.2 Core
                             │
                       JSON / HMAC
                             │
                 Authentication / AuthZ
                             │
                  ┌──────────┴──────────┐
                  ▼                     ▼
               dp_read               dp_write
                  │                     │
             kurzer Mutex         DP Writer Queue
                  │                     │
                  │                     ▼
                  │               dp_writer_task
                  │                     │
                  └──────────┬──────────┘
                             ▼
                        Datapoints
                             │
                         NVS / App
```

---

## 7. Neues Modul

Vorgeschlagene Struktur:

```text
src/network/local_server/
│
├── include/
│   ├── local_server.h
│   ├── local_session.h
│   ├── local_worker.h
│   ├── local_rate_limit.h
│   ├── local_buffer_pool.h
│   └── local_protocol_transport.h
│
├── local_server.c
├── local_session.c
├── local_worker.c
├── local_rate_limit.c
├── local_buffer_pool.c
└── local_protocol_transport.c
```

Gemeinsamer Zugriff auf Ressourcen sollte nicht direkt im Netzwerkmodul implementiert werden.

Beispielsweise:

```text
src/components/resource_access/
├── include/resource_access.h
└── resource_access.c
```

oder im bestehenden Datapoint-Modul.

---

## 8. Initialisierung und WLAN-Lifecycle

`local_server_init()` wird beim Boot aufgerufen und legt interne Ressourcen an.

Der eigentliche WSS-Server startet jedoch erst nach erfolgreichem WLAN/IP-Aufbau.

```text
BOOT
 │
 ▼
local_server_init()
 │
 ▼
warte auf WLAN/IP
 │
 ▼
WSS Server starten
 │
 ▼
Verbindungen bedienen
```

Bei WLAN-Verlust:

```text
WLAN Disconnect
      │
      ▼
keine neuen Requests
      │
      ▼
Sessions schließen
      │
      ▼
WSS Server stoppen
      │
      ▼
auf neue IP warten
```

Der bestehende Event Manager sollte für diese Zustandswechsel verwendet werden.

---

## 9. ESP-IDF WebSocket-Server

Für die WebSocket-Serverseite soll nach Möglichkeit der ESP-IDF HTTP-/WebSocket-Server verwendet werden.

Er übernimmt unter anderem:

```text
TCP Listener
HTTP Upgrade
WebSocket Handshake
WebSocket Framing
Mask Handling
PING/PONG
CLOSE
Socketverwaltung
```

Damit muss kein eigener WebSocket-Stack entwickelt werden.

Wichtig: Der WebSocket-Handler darf keine lange laufende Anwendungslogik enthalten.

---

## 10. TLS und WSS

Der lokale Server soll nicht unverschlüsselt betrieben werden.

Nicht empfohlen:

```text
ws://device/...
```

Empfohlen:

```text
wss://<device-ip>:<port>/ws
```

Transport:

```text
TCP
 │
 ▼
TLS
 │
 ▼
WebSocket Secure
 │
 ▼
Fountain v2.2
```

---

## 11. Zertifikatsarchitektur

Die vorhandene Firmware besitzt bereits gerätebezogene Zertifikate für die ausgehende mTLS-Verbindung.

Für die neue Serverrolle muss geprüft werden, ob das vorhandene Gerätezertifikat auch als Serverzertifikat geeignet ist.

Relevant sind insbesondere:

```text
Extended Key Usage
clientAuth
serverAuth
Subject Alternative Name
CN
```

Saubere PKI-Struktur:

```text
                     Root CA
                        │
             ┌──────────┴──────────┐
             │                     │
             ▼                     ▼
 device-client.crt          device-server.crt
     clientAuth                 serverAuth
             │                     │
             ▼                     ▼
 Cloud mTLS Client          Local WSS Server
```

Alternativ kann bewusst ein Zertifikat mit beiden Rollen ausgestellt werden:

```text
clientAuth
serverAuth
```

Dies ist eine explizite PKI-Entscheidung.

---

## 12. mTLS für lokale Clients

Für Produktionsgeräte wird empfohlen, lokale Clients ebenfalls über Zertifikate zu authentifizieren.

```text
Local Client
     │
     │ Client Certificate
     ▼
ESP32 WSS Server
     │
     │ Server Certificate
     ▼
TLS Session
```

Der ESP32 prüft das Client-Zertifikat gegen eine definierte CA.

Danach greift zusätzlich die Fountain-Authentifizierung.

Sicherheitsschichten:

```text
1. WLAN
2. TLS
3. Server-Zertifikat
4. mTLS
5. Fountain hello / hello_ack
6. Nonces
7. HMAC-SHA256
8. Sequence / Replay Protection
9. Authorization
10. Rate Limiting
```

---

## 13. Maximal fünf parallele Sessions

```c
#define LOCAL_SERVER_MAX_CLIENTS 5
```

Zusätzlich zur Konfiguration des ESP-IDF-Servers wird eine eigene Session-Tabelle geführt:

```c
static local_session_t s_sessions[LOCAL_SERVER_MAX_CLIENTS];
```

Damit bleibt das Anwendungsmodell unabhängig von internen HTTP-Server-Strukturen.

---

## 14. Session-State

```c
typedef enum
{
    LOCAL_SESSION_FREE = 0,
    LOCAL_SESSION_CONNECTED,
    LOCAL_SESSION_HANDSHAKE,
    LOCAL_SESSION_AUTHENTICATED,
    LOCAL_SESSION_RUNNING,
    LOCAL_SESSION_CLOSING
} local_session_state_t;
```

Beispiel für den Session-Kontext:

```c
typedef struct
{
    bool active;

    uint32_t connection_id;
    int socket_fd;

    local_session_state_t state;

    uint64_t connected_us;
    uint64_t last_activity_us;

    fp_session_t protocol;
    local_rate_limit_t rate_limit;

    QueueHandle_t rx_queue;
    QueueHandle_t tx_queue;
    TaskHandle_t worker;

    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t protocol_errors;
    uint32_t auth_errors;
    uint32_t rate_violations;
    uint32_t queue_overflows;

} local_session_t;
```

---

## 15. Fountain-State muss pro Session existieren

Folgende Werte dürfen bei mehreren Verbindungen nicht global sein:

```text
Client Nonce
Server Nonce
RX HMAC Sequence
TX HMAC Sequence
Session State
Authentication State
msg_id
Replay State
Session-spezifische Schlüssel/Kontexte
```

Deshalb muss der Protocol-State instanzierbar sein:

```c
typedef struct
{
    fp_state_t state;

    uint8_t client_nonce[...];
    uint8_t server_nonce[...];

    uint64_t rx_seq;
    uint64_t tx_seq;

    bool authenticated;

    /* weitere Session-Daten */

} fp_session_t;
```

Jede lokale Session besitzt eine eigene Instanz.

---

## 16. Fountain-Protokoll vom Transport trennen

Langfristig soll der bestehende Protocol-Code nicht direkt an einen WebSocket-Client gekoppelt sein.

Ziel:

```text
                     Fountain Protocol Core
                              │
                 ┌────────────┴────────────┐
                 │                         │
                 ▼                         ▼
         Cloud Transport            Local Transport
           WSS Client                 WSS Server
                 │                         │
                 └────────────┬────────────┘
                              │
                              ▼
                        gleiche JSON Engine
                              │
                        gleiche HMAC Engine
                              │
                       gleiche Commands
                              │
                          Datapoints
```

Eine mögliche Transport-Schnittstelle:

```c
typedef struct
{
    esp_err_t (*send)(
        void *ctx,
        const char *data,
        size_t len);

    esp_err_t (*close)(void *ctx);

    void *ctx;

} fp_transport_t;
```

Der Protocol-Core kennt dann nur Funktionen wie:

```c
fp_session_init(...);
fp_session_rx(...);
fp_session_send(...);
fp_session_close(...);
```

---

## 17. FreeRTOS-Taskmodell

Die Pumpenregelung bleibt höher priorisiert als lokale Kommunikationsverarbeitung.

Möglicher Startpunkt:

| Task | Priorität | Core | Aufgabe |
|---|---:|---|---|
| `pump_task` | 6 | 1 | bestehende Pumpenregelung |
| `app_wd` | 6 | 0 | bestehender Watchdog |
| bestehende Cloud Protocol Tasks | 5 | bestehend | Cloud-Verbindung |
| `local_server` | 4 | 0 oder NO_AFFINITY | WSS Server |
| `dp_writer` | 4 | NO_AFFINITY | zentraler DP Writer |
| `local_worker[0..4]` | 3 | NO_AFFINITY | lokale Requests |
| Logging | 2 | bestehend | Logging |

Wichtig:

```text
local_worker priority < pump_task priority
```

Ein Netzwerkclient darf den Pumpenregelkreis nicht verdrängen.

Die konkreten Prioritäten müssen durch Lasttests bestätigt werden.

---

## 18. ESP32-S3 Dual-Core / SMP

Der ESP32-S3 besitzt zwei CPU-Cores.

Worker sollten zunächst nicht unnötig gepinnt werden:

```text
local_worker[0..4] -> NO_AFFINITY
```

Erst Messungen sollen entscheiden, ob eine feste Core-Zuordnung sinnvoll ist.

Die bestehende zeitkritische Core-Zuordnung der Pumpenregelung soll respektiert werden.

---

## 19. Worker-Modell

Es werden maximal fünf Worker vorgesehen.

Empfohlen ist, sie einmalig beim Boot zu erzeugen und danach nur zu aktivieren bzw. auf ihren Queues warten zu lassen.

```text
worker[0]
worker[1]
worker[2]
worker[3]
worker[4]
```

Beispiel:

```c
static void local_worker_task(void *arg)
{
    local_session_t *session = arg;

    for (;;)
    {
        local_request_desc_t req;

        if (xQueueReceive(
                session->rx_queue,
                &req,
                portMAX_DELAY) == pdTRUE)
        {
            local_process_request(session, &req);
        }
    }
}
```

Im Leerlauf blockiert der Task und verbraucht keine aktive CPU-Zeit.

---

## 20. Statische Ressourcen

Für eine Serienfirmware sollten Ressourcen möglichst einmalig beim Boot reserviert werden.

Empfohlen:

```text
5 Session-Strukturen
5 Worker-Tasks
5 RX-Queues
optional 5 TX-Queues
1 DP Writer Queue
fester Frame Buffer Pool
Mutexe
Counting Semaphore
```

Zu vermeiden:

```text
TaskCreate bei jedem Connect
QueueCreate bei jedem Connect
unkontrolliertes malloc pro Request
```

Vorteile:

```text
deterministischer RAM-Verbrauch
weniger Heap-Fragmentierung
kein Ressourcenwachstum bei Connect/Disconnect
besserer Schutz gegen DoS
```

---

## 21. Stackgrößen

Worker verarbeiten unter anderem:

```text
JSON
HMAC-SHA256
Fountain Protocol
Datapoints
Logging
```

Ein möglicher Startwert kann beispielsweise sein:

```c
#define LOCAL_WORKER_STACK_SIZE 6144
```

Dies ist nur ein Ausgangswert.

Während der Entwicklung müssen Stack High-Water-Marks gemessen werden.

Insbesondere fünf unnötig große Worker-Stacks können erheblichen SRAM verbrauchen.

---

## 22. Server-Callback möglichst kurz halten

Der WSS-/WebSocket-Handler darf nicht:

```text
komplexes JSON parsen
HMAC komplett verarbeiten
NVS schreiben
Datapoints schreiben
Commands ausführen
Sensoren ansprechen
lange auf Mutex warten
```

Er soll nur:

```text
Frame-Größe prüfen
Session bestimmen
schnelles Rate-Limit prüfen
Frame-Buffer reservieren
Daten übernehmen
Descriptor in Queue einfügen
zurückkehren
```

Beispiel:

```c
esp_err_t local_ws_handler(...)
{
    if (frame_len > LOCAL_MAX_FRAME_SIZE)
    {
        local_session_force_close(session);
        return ESP_FAIL;
    }

    if (!local_rate_fast_allow(session, frame_len))
    {
        local_session_rate_violation(session);
        return ESP_OK;
    }

    local_frame_t *frame = local_buffer_acquire();

    if (frame == NULL)
    {
        local_session_overload(session);
        return ESP_OK;
    }

    local_request_desc_t desc =
    {
        .frame = frame,
        .length = frame_len
    };

    if (xQueueSend(session->rx_queue, &desc, 0) != pdTRUE)
    {
        local_buffer_release(frame);
        local_session_queue_overflow(session);
    }

    return ESP_OK;
}
```

---

## 23. Queue darf den Server-Task nicht blockieren

Nicht:

```c
xQueueSend(queue, &message, portMAX_DELAY);
```

Sondern:

```c
xQueueSend(queue, &message, 0);
```

Ist die Queue voll:

```text
Frame freigeben
Overflow Counter erhöhen
Request verwerfen
bei wiederholtem Missbrauch Session schließen
```

Dadurch kann ein langsamer Worker nicht alle Clients blockieren.

---

## 24. Große Frames nicht durch FreeRTOS-Queues kopieren

Ungünstig:

```c
typedef struct
{
    uint8_t data[8192];
    size_t len;
} local_request_t;
```

Besser:

```c
typedef struct
{
    uint16_t buffer_id;
    uint16_t length;
    uint32_t connection_id;
} local_request_desc_t;
```

Die Queue transportiert nur einen kleinen Descriptor.

Die eigentlichen Daten liegen in einem festen Buffer-Pool.

---

## 25. Frame Buffer Pool

Beispiel:

```c
#define LOCAL_MAX_FRAME_SIZE    4096
#define LOCAL_FRAME_POOL_COUNT    12
```

Die konkreten Werte müssen anhand realer Fountain-Nachrichten festgelegt werden.

```c
typedef struct
{
    bool used;
    uint16_t length;
    uint8_t data[LOCAL_MAX_FRAME_SIZE];
} local_frame_t;
```

Vorteile:

```text
harte RAM-Obergrenze
keine Heap-Fragmentierung
kein malloc abhängig von Netzwerkdaten
kontrollierbares Verhalten bei Überlast
```

---

## 26. Keine unkontrollierten Netzwerk-mallocs

Verbindliche Regel:

> Ein Netzwerkclient darf durch Größe oder Anzahl seiner Requests keinen unkontrollierten Heap-Verbrauch verursachen.

Nicht direkt:

```c
char *buffer = malloc(received_length);
```

Sondern zuerst:

```c
if (received_length > LOCAL_MAX_FRAME_SIZE)
{
    disconnect_client();
}
```

Danach wird ein Buffer aus dem festen Pool verwendet.

---

## 27. Verbindungsslots über Counting Semaphore

```c
static SemaphoreHandle_t s_connection_slots;
```

Initialisierung:

```c
s_connection_slots =
    xSemaphoreCreateCounting(
        LOCAL_SERVER_MAX_CLIENTS,
        LOCAL_SERVER_MAX_CLIENTS);
```

Neue Verbindung:

```c
if (xSemaphoreTake(s_connection_slots, 0) != pdTRUE)
{
    /* keine Session verfügbar */
}
```

Beim Disconnect:

```c
xSemaphoreGive(s_connection_slots);
```

Das Semaphore repräsentiert fünf verfügbare Session-Ressourcen.

---

## 28. Session Allocation und Cleanup

Session Allocation muss zentral erfolgen.

Beim Disconnect:

```text
Session CLOSING
      │
      ▼
keine neuen Frames annehmen
      │
      ▼
RX/TX Queue leeren
      │
      ▼
Frame Buffer freigeben
      │
      ▼
Fountain State löschen
      │
      ▼
Nonces / HMAC State löschen
      │
      ▼
Socket-Zuordnung entfernen
      │
      ▼
Connection Slot freigeben
      │
      ▼
Session FREE
```

Sensitive Sessiondaten sollten beim Reset überschrieben werden.

---

## 29. Rate Limiting

Das Verbindungsmaximum von fünf schützt nicht vor einem einzelnen Client, der tausende Requests sendet.

Deshalb besitzt jede Session einen eigenen Rate-Limiter.

Empfohlen ist ein **Token Bucket**.

Beispiel:

```text
Capacity: 20 Tokens
Refill:    5 Tokens/s
```

Ein Client darf damit kurze Bursts senden, aber nicht dauerhaft beliebig viele Requests.

---

## 30. Rate-Limit-Struktur

```c
typedef struct
{
    float tokens;
    float capacity;
    float refill_per_second;

    int64_t last_refill_us;

    uint32_t violations;
    int64_t violation_window_start_us;

} local_rate_limit_t;
```

Als monotone Zeitbasis kann `esp_timer_get_time()` verwendet werden.

Es wird kein separater Rate-Limiter-Task benötigt.

---

## 31. Unterschiedliche Request-Kosten

Möglicher Startwert:

| Request | Token-Kosten |
|---|---:|
| einfacher Status | 1 |
| `heartbeat` | 1 |
| `dp_read` | 1 |
| `dp_write` | 3 |
| `command` | 3 |
| `log_read` | 5 |
| ungültige Nachricht | 2 + Strike |

Die Werte müssen durch Lasttests angepasst werden.

---

## 32. Mehrstufiger Überlastschutz

Empfohlen werden mindestens:

```text
1. Connection Limit
2. Frame Size Limit
3. Request Rate Limit
4. Byte Rate Limit
5. Queue Depth Limit
6. Buffer Pool Limit
7. Invalid Message Strikes
8. Authentication Failure Strikes
9. Session Timeouts
```

Beispielhafte Startwerte:

```text
max clients           = 5
max frame             = 4096 oder 8192 Byte
queue depth           = 4 bis 8
token bucket capacity = 20
refill                = 5 Requests/s
```

Die endgültigen Werte werden gemessen und nicht geraten.

---

## 33. Disconnect-Policy

Beispiel:

| Ereignis | Reaktion |
|---|---|
| einmaliges Rate-Limit | Request verwerfen |
| wiederholtes Rate-Limit | Disconnect |
| Frame über Maximalgröße | sofort Disconnect |
| ungültiges JSON | Strike |
| mehrfach ungültiges JSON | Disconnect |
| falsche Message Type | Fehlerantwort / Strike |
| HMAC ungültig | Auth Strike |
| mehrfach HMAC ungültig | Disconnect |
| Replay / Sequenzfehler | Disconnect |
| RX Queue dauerhaft voll | Disconnect |
| Handshake Timeout | Disconnect |
| Idle Timeout | Disconnect |

Beispielsweise:

```text
3 Rate-Verstöße innerhalb 10 Sekunden -> Session schließen
```

---

## 34. Authentifizierung und Authorization

Eine Verbindung ist nicht vertrauenswürdig, nur weil sie aus dem lokalen WLAN kommt.

Vor kritischen Operationen müssen gelten:

```text
TLS erfolgreich
mTLS erfolgreich, wenn aktiviert
Fountain Session authentifiziert
HMAC gültig
Sequenz gültig
Authorization ausreichend
```

`dp_write` und kritische Commands werden erst im authentifizierten Zustand erlaubt.

Optional vorbereitetes Rechtemodell:

```c
typedef enum
{
    LOCAL_PERM_NONE = 0,
    LOCAL_PERM_READ,
    LOCAL_PERM_CONTROL,
    LOCAL_PERM_ADMIN
} local_permission_t;
```

Beispiel:

```text
READ:
dp_read
status
heartbeat

CONTROL:
dp_write
normale Commands

ADMIN:
reboot
Netzwerkänderungen
kritische Konfiguration
```

---

## 35. Gemeinsame Ressourcen

Mehrere lokale Sessions, die Cloud-Verbindung und interne Tasks können gleichzeitig auf gemeinsame Ressourcen zugreifen.

Beispiele:

```text
Datapoints
NVS
Netzwerk-Konfiguration
Factory-Konfiguration
Logging
Hardwarezustände
```

Nicht empfohlen ist ein einzelner globaler Mutex für die gesamte Firmware.

Jede Ressource erhält einen klaren Synchronisationsmechanismus.

---

## 36. Mutex und Semaphore richtig einsetzen

```text
Datapoint Store -> Mutex
5 Session Slots -> Counting Semaphore
```

Für exklusiven gemeinsamen Zugriff werden FreeRTOS-Mutexe verwendet.

Für eine begrenzte Zahl gleichartiger Ressourcen werden Counting Semaphores verwendet.

---

## 37. Datapoint-Zugriff zentralisieren

Netzwerk-Worker sollen nicht direkt interne Datapoint-Strukturen oder NVS manipulieren.

Ziel:

```text
Connection Worker
        │
        ▼
Resource API
        │
        ▼
Validation
        │
        ▼
zentraler Zugriff
```

Der vorhandene atomare `dp_write`-Mechanismus wird beibehalten.

---

## 38. Zentraler Datapoint Writer Task

Für Writes wird ein Single-Writer-Modell empfohlen.

```text
Cloud Protocol ──────┐
Local Worker 0 ──────┤
Local Worker 1 ──────┤
Local Worker 2 ──────┤
Local Worker 3 ──────┤
Local Worker 4 ──────┤
interne Module ──────┤
                     ▼
                dp_write_queue
                     │
                     ▼
                dp_writer_task
                     │
                     ▼
                 Validation
                     │
                     ▼
                  Datapoints
                     │
                     ▼
                     NVS
```

Vorteile:

```text
keine parallelen Writes
klare Reihenfolge
atomare Transaktionen
leichteres Logging
leichtere Rechteprüfung
weniger Deadlock-Risiko
```

---

## 39. Datapoint Reads

Reads verwenden einen kurzen Snapshot-Lock:

```text
Mutex lock
   │
   ▼
Werte in lokalen Snapshot kopieren
   │
   ▼
Mutex unlock
   │
   ▼
JSON erzeugen
   │
   ▼
HMAC erzeugen
   │
   ▼
WSS senden
```

Kein Netzwerk-I/O darf unter einem Datapoint-Mutex erfolgen.

---

## 40. Locking-Regeln

Verbindliche Regeln:

```text
Keine Netzwerkoperation unter Ressourcen-Mutex.
Keine lange JSON-Verarbeitung unter Ressourcen-Mutex.
Möglichst nie zwei Locks gleichzeitig halten.
Session-/Netzwerk-Lock nicht halten, während dp_mutex angefordert wird.
```

Falls mehrere Locks unvermeidbar sind, wird eine feste Reihenfolge dokumentiert.

---

## 41. TX-Serialisierung

Wie bei der bestehenden Cloud-Kommunikation darf nicht aus mehreren Tasks gleichzeitig auf denselben WebSocket gesendet werden.

Pro Session:

```text
Worker
Command Handler
Event Handler
      │
      ▼
Session TX Queue
      │
      ▼
ein definierter TX-Owner
      │
      ▼
WebSocket
```

Auch `dp_report`, `device_alert` und Event-getriebene Nachrichten müssen über diesen serialisierten TX-Pfad laufen.

---

## 42. Watchdog-Verhalten

Ein fehlerhafter oder bösartiger Client darf keinen vollständigen Geräte-Reboot verursachen.

Eskalation:

```text
Client Problem
     │
     ▼
Session schließen
```

Bei interner Session-Störung:

```text
Session Reset
```

Bei lokalem Serverproblem:

```text
Server stoppen
      │
      ▼
Servermodul neu initialisieren
```

Nur ein echter systemweiter Deadlock soll zum globalen Watchdog-Reboot führen.

---

## 43. Session Timeouts

Vorzusehen sind mindestens:

```text
TLS / WS Handshake Timeout
Fountain hello Timeout
hello_ack Timeout
Authentication Timeout
Idle Timeout
Pending Request Timeout
```

Timeouts führen zum kontrollierten Session-Cleanup.

---

## 44. Logging

Neue strukturierte Events können sein:

```text
LOCAL_SERVER_STARTED
LOCAL_SERVER_STOPPED
LOCAL_CLIENT_CONNECTED
LOCAL_CLIENT_AUTH_OK
LOCAL_CLIENT_AUTH_FAILED
LOCAL_CLIENT_DISCONNECTED
LOCAL_RATE_LIMIT
LOCAL_QUEUE_OVERFLOW
LOCAL_FRAME_TOO_LARGE
LOCAL_PROTOCOL_ERROR
LOCAL_SESSION_TIMEOUT
LOCAL_SESSION_FORCED_CLOSE
LOCAL_BUFFER_POOL_EXHAUSTED
```

Flood-Ereignisse dürfen selbst nicht den Flash-Log fluten.

Beispiel:

```text
erstes Ereignis loggen
anschließend maximal eine Zusammenfassung alle 30 Sekunden
```

---

## 45. Monitoring-Datapoints

Empfohlen:

```text
Local_Server_Enabled
Local_Server_Clients
Local_Server_Max_Clients
Local_Server_Connections_Total
Local_Server_RX_Frames
Local_Server_TX_Frames
Local_Server_RX_Bytes
Local_Server_TX_Bytes
Local_Server_Rate_Drops
Local_Server_Auth_Failures
Local_Server_Protocol_Errors
Local_Server_Queue_Overflows
Local_Server_Buffer_Exhaustions
Local_Server_Forced_Disconnects
```

Damit kann auch der zentrale Server den Zustand des lokalen Servers überwachen.

---

## 46. Hardwarezugriffe

Lokale Clients dürfen Hardware nicht direkt manipulieren.

Nicht:

```text
WebSocket Worker -> GPIO
```

Sondern:

```text
WebSocket Worker
      │
      ▼
Fountain command
      │
      ▼
bestehender Command Handler
      │
      ▼
Pumpen-/HAL-Logik
```

Damit bleiben bestehende Sicherheitsprüfungen erhalten.

---

## 47. Kritische Commands

Befehle wie:

```text
reboot
Netzwerkänderung
Pumpenzustand
Fault Reset
OTA
```

müssen:

```text
authentifiziert
autorisiert
validiert
geloggt
```

werden.

---

## 48. OTA

Für lokale Sessions gibt es zwei Möglichkeiten.

### Variante A – vollständiges bestehendes Fountain-Verhalten

Der lokale Client implementiert:

```text
ota_check
ota_none
ota_available
```

Vorteil: maximaler Wiederverwendungsgrad.

### Variante B – lokales Session-Profil

Lokale Sessions überspringen den OTA-Schritt.

Dies benötigt eine definierte Protokollerweiterung.

Für die erste Implementierung wird Variante A bevorzugt.

---

## 49. RAM-Budget

Vor Serienfreigabe muss ein RAM-Budget erstellt werden.

Verbraucher sind unter anderem:

```text
5 Worker Stacks
5 RX Queues
optional 5 TX Queues
5 Fountain Session Contexts
Frame Buffer Pool
TLS Server
bis zu 5 TLS Sessions
JSON Parser
HTTP/WebSocket Server
bestehender Cloud WSS Client
bestehende Pumpen-/Logging-/OTA-Tasks
```

Besonders TLS kann pro Verbindung erheblichen RAM benötigen.

Deshalb müssen gemessen werden:

```text
Free Heap
Minimum Free Heap
Largest Free Block
Internal RAM
Stack High Water Marks
```

Falls PSRAM vorhanden und geeignet ist, kann separat geprüft werden, welche nicht zeitkritischen Buffer dort liegen dürfen. Kritische TLS-/DMA-/Stack-Anforderungen müssen mit den ESP-IDF-Speicheranforderungen abgeglichen werden.

---

## 50. Fünf TLS-Sessions müssen praktisch verifiziert werden

Die Architektur soll fünf Verbindungen unterstützen.

Ob fünf gleichzeitig aktive WSS-/TLS-Sessions auf der konkreten Zielhardware mit ausreichender Reserve möglich sind, muss gemessen werden.

Falls nötig werden angepasst:

```text
TLS Buffergrößen
Frame Size
Worker Stack
Buffer Pool
Queue Depth
HTTP Server Konfiguration
maximale Sessionzahl
```

Die Zahl fünf soll erst nach Lasttests endgültig freigegeben werden.

---

## 51. CPU-Budget

Rechenintensive Operationen:

```text
TLS Handshake
Zertifikatsprüfung
RSA/ECC je nach PKI
HMAC-SHA256
JSON Parsing
JSON Serialisierung
WebSocket Framing
Datapoint Snapshots
Logging
```

Auch bei fünf aktiven Clients muss der Pumpenregelkreis seine Zeitvorgaben einhalten.

Bei Überlast werden lokale Clients gedrosselt oder getrennt – nicht die Pumpenregelung verlangsamt.

---

## 52. Vollständiger RX-Datenfluss

```text
WLAN Client
    │
    ▼
TLS / mTLS
    │
    ▼
WebSocket
    │
    ▼
ESP-IDF WS Handler
    │
    ▼
Frame Length Check
    │
    ▼
Session Lookup
    │
    ▼
Fast Rate Check
    │
    ▼
Frame Buffer Pool
    │
    ▼
Session RX Queue
    │
    ▼
Worker Task
    │
    ▼
JSON Parser
    │
    ▼
Fountain Envelope Validation
    │
    ▼
HMAC / Replay Validation
    │
    ▼
Authentication
    │
    ▼
Authorization
    │
    ├───────────────┐
    ▼               ▼
 dp_read          dp_write
    │               │
 Snapshot       Writer Queue
    │               │
    └───────┬───────┘
            ▼
        Response
            │
            ▼
       Session TX
            │
            ▼
           WSS
```

---

## 53. Implementierungsphasen

### Phase 1 – Servergrundgerüst

```text
local_server Modul
WLAN Start/Stop
TLS / WSS Endpoint
1 Testverbindung
connect/disconnect
ping/pong
```

### Phase 2 – Session Manager

```text
5 Session Slots
Connection IDs
Counting Semaphore
Session Lifecycle
Cleanup
```

Tests:

```text
1 Client
5 Clients
6. Client
wiederholtes Connect/Disconnect
```

### Phase 3 – Worker, Queues und Buffer Pool

```text
5 statische Worker
5 RX Queues
Frame Buffer Pool
Queue Overflow Handling
```

### Phase 4 – Rate Limiter

```text
Token Bucket
Frame Size Limit
Byte Rate
Queue Limit
Violation Counter
Forced Disconnect
```

### Phase 5 – Fountain Protocol Refactoring

```text
Protocol Core
Transport Adapter
instanzierbares fp_session_t
```

### Phase 6 – Eine lokale Fountain Session

Zunächst:

```text
hello
hello_ack
ota_check
ota_none
dp_read
```

### Phase 7 – Fünf Fountain Sessions

Tests:

```text
5 parallele Handshakes
5 unabhängige HMAC-Sequenzen
5 parallele dp_read
Disconnect einzelner Sessions
```

### Phase 8 – Datapoint Synchronisation

```text
DP Read Snapshot Lock
DP Writer Queue
dp_writer_task
```

Erst danach `dp_write` freigeben.

### Phase 9 – Commands

```text
Authentication
Authorization
Validation
Logging
```

### Phase 10 – Monitoring und Watchdog

```text
Local Server Datapoints
Structured Logs
Session Timeouts
Server Recovery
Watchdog Integration
```

---

## 54. Last- und Sicherheitstests

### Parallelität

```text
1 Client
2 Clients
5 Clients
6. Client wird abgewiesen
```

### Dauerbetrieb

```text
5 lokale Clients
+ Cloud-Verbindung
+ Pumpenregelung
+ Logging
über mehrere Stunden
```

### Request Flood

```text
100 Requests/s
1000 Requests/s
dauerhaft dp_read
dauerhaft ungültiges JSON
```

Erwartung:

```text
Client wird gedrosselt oder getrennt
Pumpenregelung läuft weiter
kein Watchdog-Reboot
kein Heap-Leak
```

### Frame-Angriffe

```text
Frame genau am Limit
Frame 1 Byte über Limit
viele kleine Frames
fragmentierte Frames
ungültige Frames
```

### Auth-Angriffe

```text
falsches Zertifikat
unbekannte CA
falscher HMAC
falsche Sequenz
Replay
falscher Nonce
```

### Datapoint-Parallelität

```text
Cloud dp_write
+
Local Session 0 dp_write
+
Local Session 1 dp_write
+
interne Firmwarezugriffe
```

Erwartung:

```text
keine Datenkorruption
deterministische Reihenfolge
atomare Writes
keine Deadlocks
```

### WLAN-Ausfall

```text
5 aktive lokale Sessions
+ Cloud Session
+ WLAN disconnect
```

Erwartung:

```text
Sessions sauber schließen
Queues leeren
Buffer freigeben
Server stoppen
keine Leaks
```

### Disconnect während Write

Ein `dp_write` darf nicht halb ausgeführt werden.

Erwartung:

```text
vollständige atomare Transaktion
oder keine Transaktion
```

### Heap-Leak-Test

Tausendfach:

```text
connect
authenticate
dp_read
disconnect
```

Überwachen:

```text
free heap
minimum free heap
largest free block
buffer pool
session slots
queue usage
```

---

## 55. Verantwortlichkeiten der Module

### `local_server.c`

```text
Start / Stop
ESP-IDF Server
TLS-Konfiguration
WebSocket Endpoint
Connection Events
```

Keine Fountain-Business-Logik.

### `local_session.c`

```text
Session Allocation
Session State
Connection IDs
Timeouts
Cleanup
Statistiken
```

### `local_worker.c`

```text
RX Queue
Fountain Frames an Protocol Core übergeben
Responses abwickeln
Session Lifecycle
```

### `local_rate_limit.c`

```text
Token Bucket
Byte Rate
Violation Window
Strike Counter
Disconnect Decision
```

### `local_buffer_pool.c`

```text
feste RX Buffer
Allocation
Release
Pool Statistik
```

### `local_protocol_transport.c`

```text
Fountain Protocol Core
        ↕
Local WSS Transport
```

---

## 56. Fehler- und Close-Gründe

Beispiel:

```c
typedef enum
{
    LOCAL_ERR_NONE = 0,
    LOCAL_ERR_NO_SESSION,
    LOCAL_ERR_TOO_MANY_CLIENTS,
    LOCAL_ERR_FRAME_TOO_LARGE,
    LOCAL_ERR_BUFFER_EXHAUSTED,
    LOCAL_ERR_QUEUE_FULL,
    LOCAL_ERR_RATE_LIMIT,
    LOCAL_ERR_JSON,
    LOCAL_ERR_PROTOCOL,
    LOCAL_ERR_AUTH,
    LOCAL_ERR_REPLAY,
    LOCAL_ERR_TIMEOUT,
    LOCAL_ERR_INTERNAL
} local_error_t;
```

Close-Gründe:

```c
typedef enum
{
    LOCAL_CLOSE_NORMAL = 0,
    LOCAL_CLOSE_WIFI_LOST,
    LOCAL_CLOSE_RATE_LIMIT,
    LOCAL_CLOSE_FRAME_TOO_LARGE,
    LOCAL_CLOSE_QUEUE_OVERFLOW,
    LOCAL_CLOSE_AUTH_FAILED,
    LOCAL_CLOSE_REPLAY,
    LOCAL_CLOSE_PROTOCOL_ERROR,
    LOCAL_CLOSE_TIMEOUT,
    LOCAL_CLOSE_SERVER_STOP,
    LOCAL_CLOSE_INTERNAL_ERROR
} local_close_reason_t;
```

---

## 57. Zentrale Designregeln

1. Maximal fünf lokale Sessions.
2. Jede Session besitzt einen eigenen Fountain-State.
3. Cloud- und lokale Sessions verwenden denselben Fountain-Core.
4. Der lokale Transport verwendet WSS.
5. TLS-/Zertifikatsprüfung wird nicht umgangen.
6. mTLS wird für Produktion empfohlen.
7. Lokales WLAN bedeutet nicht automatisch Vertrauen.
8. Der WebSocket-Handler blockiert nicht.
9. Große Frames werden nicht durch FreeRTOS-Queues kopiert.
10. Netzwerkdaten dürfen keinen unkontrollierten Heap-Verbrauch verursachen.
11. Feste Frame-Buffer werden bevorzugt.
12. Worker laufen unterhalb der Pumpenregelungspriorität.
13. Datapoint-Writes werden zentral serialisiert.
14. Reads verwenden kurze Snapshots.
15. Kein Netzwerk-I/O unter Ressourcen-Mutex.
16. Kein Clientfehler führt direkt zum Geräte-Reboot.
17. Logs selbst werden gegen Flooding geschützt.
18. Jede Session besitzt Rate- und Queue-Limits.
19. Framegrößen werden vor Verarbeitung geprüft.
20. Sessionressourcen werden beim Disconnect vollständig freigegeben.
21. TLS-RAM und CPU-Last werden vor Freigabe von fünf Sessions gemessen.
22. Hardwarezugriffe laufen nur über bestehende sichere Anwendungslogik.
23. Das Fountain-Protokoll wird nicht für den lokalen Server kopiert oder geforkt.

---

## 58. Empfohlene erste Version

Die erste Implementierung bleibt bewusst klein:

```text
WSS Server
TLS Zertifikat
1 bis 5 Sessions
Session Manager
statische Worker
Frame Pool
Rate Limiter

Fountain:
hello
hello_ack
ota_check
ota_none
dp_read
```

Noch nicht sofort freigeben:

```text
dp_write
kritische Commands
Netzwerkänderungen
reboot
lokale OTA-Steuerung
```

Erst wenn die Basis unter Last stabil ist, werden schreibende und kritische Funktionen aktiviert.

---

## 59. Offene Punkte vor Implementierungsbeginn

### TLS / PKI

```text
Eigenes Server-Zertifikat pro Gerät?
Oder ein Zertifikat mit clientAuth + serverAuth?
Welche CA darf lokale Clients ausstellen?
Ist mTLS zwingend?
```

### Netzwerk

```text
Welcher Port?
Server immer aktiv?
Local_Server_Enabled konfigurierbar?
```

### Limits

```text
maximale Fountain-Frame-Größe
Token-Bucket Capacity
Requests pro Sekunde
Byte-Limit
RX Queue Depth
Frame Pool Count
Idle Timeout
```

### Fountain

```text
vollständiger bestehender OTA-Handshake
oder später Local Session Profile?
```

### Rechte

```text
Welche Identitäten erhalten READ?
Welche CONTROL?
Welche ADMIN?
```

### Ressourcen

```text
Reichen fünf parallele TLS-Sessions mit ausreichender RAM-Reserve?
Welche CPU-Last entsteht beim gleichzeitigen TLS-/JSON-/HMAC-Betrieb?
```

Diese Werte sollen anhand der realen Hardware und Messungen festgelegt werden.

---

## 60. Zusammenfassung

Der lokale Firmware-Server wird als zusätzlicher abgesicherter Kommunikationsweg in die vorhandene Fountainer-Architektur integriert.

Die wesentlichen Entscheidungen sind:

```text
ESP32-S3 / FreeRTOS von Anfang an berücksichtigen
WSS statt unverschlüsseltem WebSocket
TLS-Zertifikate und vorzugsweise mTLS
Fountain v2.2 wiederverwenden
ESP32 bleibt logisch Fountain Device
maximal fünf unabhängige Sessions
eigener Protocol-State pro Session
statische Worker und begrenzte Queues
fester Frame Buffer Pool
Token-Bucket + Queue-Limit + Frame-Limit
zentrale Datapoint-Schreibzugriffe
kurze Mutex-Zeiten
keine Netzwerkoperationen unter Locks
kein Client darf die Pumpenregelung beeinträchtigen
Sessionfehler führen zu Session-Reset statt Geräte-Reboot
TLS-RAM und CPU werden vor Serienfreigabe vermessen
```

Damit entsteht eine Architektur, die das vorhandene Kommunikations- und Sicherheitsmodell wiederverwendet, mehrere lokale Teilnehmer kontrolliert zulässt und gleichzeitig die begrenzten Ressourcen sowie das Echtzeitverhalten des ESP32-S3 respektiert.
