# Firmware Server – local WSS server on the ESP32-S3

## 1. Goal

The existing `fountainer_firmware` is to be extended by a local server that runs directly on the **ESP32-S3** under **ESP-IDF 5.5 / FreeRTOS** and waits for incoming connections on the existing Wi-Fi interface.

The local server is to run in parallel with the existing connection to the central `fountainer_server` and reuse the existing **Fountain v2.2 protocol**.

Goals:

- local access over Wi-Fi,
- encrypted communication over **WSS**,
- TLS certificates, preferably **mTLS**,
- use of the existing JSON-based Fountain v2.2 protocol,
- at most **5 parallel connections**,
- separate session state per connection,
- protection against request flooding and resource abuse,
- bounded RAM and CPU consumption,
- central synchronisation of critical resources,
- no impairment of the pump control,
- reuse of the existing authentication, HMAC, datapoint, event, logging and watchdog mechanisms.

The local server does not replace the existing cloud connection.

---

## 2. Existing firmware as the basis

The project runs on:

```text
ESP32-S3
ESP-IDF 5.5
FreeRTOS
16 MB Flash
```

Already available are, among others:

- Wi-Fi communication,
- outgoing connection to the central Fountainer server,
- WSS / TLS,
- mutual TLS,
- JSON-based Fountain v2.2 communication,
- HMAC-SHA256,
- replay protection via sequence numbers,
- nonce-based session authentication,
- Event Manager,
- datapoint system,
- atomic `dp_write` operations,
- watchdog system,
- structured logging,
- OTA,
- several FreeRTOS tasks.

The new server must not duplicate these components but reuse existing logic through clearly defined interfaces.

---

## 3. Communication stack

The existing Fountain v2.2 protocol is transported over WebSocket Secure.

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

The local server therefore must **not introduce a separate HTTP/REST protocol**.

The existing message types continue to be used, among others:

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

The existing envelope with fields such as:

```text
v
type
ts
serial
msg_id
in_reply_to
auth
```

is retained.

---

## 4. Transport role and Fountain role

An important point is the separation between the role at transport level and the role in the Fountain protocol.

### Existing cloud connection

```text
Transport:
ESP32 WSS Client  ─────►  fountainer_server WSS Server

Fountain:
ESP32 = Fountain Device / Client
Server = Fountain Server
```

### New local connection

```text
Transport:
Local Tool WSS Client  ─────►  ESP32 WSS Server

Fountain:
Local Tool = Fountain Server
ESP32      = Fountain Device
```

The ESP32 therefore remains **logically the Fountain device**, although technically it runs the WebSocket server.

This allows a large part of the existing protocol code to remain unchanged.

---

## 5. Session flow

After a successful WSS handshake the existing Fountain flow can be used:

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

A local maintenance tool therefore has to implement a small Fountain server.

In the long term a dedicated session profile can optionally be introduced:

```c
typedef enum
{
    FP_SESSION_PROFILE_CLOUD,
    FP_SESSION_PROFILE_LOCAL
} fp_session_profile_t;
```

For example:

```text
CLOUD:
hello -> hello_ack -> ota_check -> ota_none/ota_available -> RUNNING

LOCAL:
hello -> hello_ack -> RUNNING
```

Such a deviation should, however, be a defined protocol extension and not a special case in individual handlers.

---

## 6. Target architecture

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
    fountainer_server             max. 5 local clients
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
             short mutex          DP Writer Queue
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

## 7. New module

Proposed structure:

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

Shared access to resources should not be implemented directly in the network module.

For example:

```text
src/components/resource_access/
├── include/resource_access.h
└── resource_access.c
```

or in the existing datapoint module.

---

## 8. Initialisation and Wi-Fi lifecycle

`local_server_init()` is called at boot and creates the internal resources.

The actual WSS server, however, only starts once Wi-Fi/IP is up.

```text
BOOT
 │
 ▼
local_server_init()
 │
 ▼
wait for Wi-Fi/IP
 │
 ▼
start WSS server
 │
 ▼
serve connections
```

On loss of Wi-Fi:

```text
Wi-Fi disconnect
      │
      ▼
no new requests
      │
      ▼
close sessions
      │
      ▼
stop WSS server
      │
      ▼
wait for new IP
```

The existing Event Manager should be used for these state transitions.

---

## 9. ESP-IDF WebSocket server

For the WebSocket server side the ESP-IDF HTTP/WebSocket server should be used where possible.

It takes care of, among other things:

```text
TCP Listener
HTTP Upgrade
WebSocket Handshake
WebSocket Framing
Mask Handling
PING/PONG
CLOSE
Socket management
```

This means no custom WebSocket stack has to be developed.

Important: the WebSocket handler must not contain long-running application logic.

---

## 10. TLS and WSS

The local server must not be operated unencrypted.

Not recommended:

```text
ws://device/...
```

Recommended:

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

## 11. Certificate architecture

The existing firmware already has per-device certificates for the outgoing mTLS connection.

For the new server role it must be checked whether the existing device certificate is also suitable as a server certificate.

Particularly relevant are:

```text
Extended Key Usage
clientAuth
serverAuth
Subject Alternative Name
CN
```

Clean PKI structure:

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

Alternatively a certificate with both roles can deliberately be issued:

```text
clientAuth
serverAuth
```

This is an explicit PKI decision.

---

## 12. mTLS for local clients

For production devices it is recommended to authenticate local clients via certificates as well.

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

The ESP32 verifies the client certificate against a defined CA.

After that the Fountain authentication applies in addition.

Security layers:

```text
1. Wi-Fi
2. TLS
3. Server certificate
4. mTLS
5. Fountain hello / hello_ack
6. Nonces
7. HMAC-SHA256
8. Sequence / Replay Protection
9. Authorization
10. Rate Limiting
```

---

## 13. At most five parallel sessions

```c
#define LOCAL_SERVER_MAX_CLIENTS 5
```

In addition to the configuration of the ESP-IDF server, a dedicated session table is maintained:

```c
static local_session_t s_sessions[LOCAL_SERVER_MAX_CLIENTS];
```

This keeps the application model independent of internal HTTP server structures.

---

## 14. Session state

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

Example of the session context:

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

## 15. Fountain state must exist per session

With multiple connections the following values must not be global:

```text
Client Nonce
Server Nonce
RX HMAC Sequence
TX HMAC Sequence
Session State
Authentication State
msg_id
Replay State
Session-specific keys/contexts
```

The protocol state therefore has to be instantiable:

```c
typedef struct
{
    fp_state_t state;

    uint8_t client_nonce[...];
    uint8_t server_nonce[...];

    uint64_t rx_seq;
    uint64_t tx_seq;

    bool authenticated;

    /* further session data */

} fp_session_t;
```

Each local session has its own instance.

---

## 16. Separating the Fountain protocol from the transport

In the long term the existing protocol code should not be coupled directly to a WebSocket client.

Goal:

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
                         same JSON engine
                              │
                         same HMAC engine
                              │
                         same commands
                              │
                          Datapoints
```

A possible transport interface:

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

The protocol core then only knows functions such as:

```c
fp_session_init(...);
fp_session_rx(...);
fp_session_send(...);
fp_session_close(...);
```

---

## 17. FreeRTOS task model

The pump control keeps a higher priority than local communication processing.

Possible starting point:

| Task | Priority | Core | Purpose |
|---|---:|---|---|
| `pump_task` | 6 | 1 | existing pump control |
| `app_wd` | 6 | 0 | existing watchdog |
| existing cloud protocol tasks | 5 | existing | cloud connection |
| `local_server` | 4 | 0 or NO_AFFINITY | WSS server |
| `dp_writer` | 4 | NO_AFFINITY | central DP writer |
| `local_worker[0..4]` | 3 | NO_AFFINITY | local requests |
| Logging | 2 | existing | logging |

Important:

```text
local_worker priority < pump_task priority
```

A network client must not preempt the pump control loop.

The concrete priorities have to be confirmed by load tests.

---

## 18. ESP32-S3 dual core / SMP

The ESP32-S3 has two CPU cores.

Workers should not be pinned unnecessarily at first:

```text
local_worker[0..4] -> NO_AFFINITY
```

Only measurements should decide whether a fixed core assignment makes sense.

The existing time-critical core assignment of the pump control is to be respected.

---

## 19. Worker model

At most five workers are provided.

It is recommended to create them once at boot and afterwards only activate them or let them wait on their queues.

```text
worker[0]
worker[1]
worker[2]
worker[3]
worker[4]
```

Example:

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

When idle the task blocks and consumes no active CPU time.

---

## 20. Static resources

For production firmware, resources should be reserved once at boot wherever possible.

Recommended:

```text
5 session structures
5 worker tasks
5 RX queues
optionally 5 TX queues
1 DP Writer Queue
fixed frame buffer pool
mutexes
counting semaphore
```

To be avoided:

```text
TaskCreate on every connect
QueueCreate on every connect
uncontrolled malloc per request
```

Advantages:

```text
deterministic RAM consumption
less heap fragmentation
no resource growth on connect/disconnect
better protection against DoS
```

---

## 21. Stack sizes

Workers process, among other things:

```text
JSON
HMAC-SHA256
Fountain Protocol
Datapoints
Logging
```

A possible starting value could be, for example:

```c
#define LOCAL_WORKER_STACK_SIZE 6144
```

This is only a starting value.

During development the stack high-water marks have to be measured.

Five unnecessarily large worker stacks in particular can consume a considerable amount of SRAM.

---

## 22. Keep the server callback as short as possible

The WSS/WebSocket handler must not:

```text
parse complex JSON
process HMAC completely
write NVS
write datapoints
execute commands
access sensors
wait for a mutex for a long time
```

It should only:

```text
check the frame size
determine the session
check the fast rate limit
reserve a frame buffer
take over the data
enqueue a descriptor
return
```

Example:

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

## 23. The queue must not block the server task

Not:

```c
xQueueSend(queue, &message, portMAX_DELAY);
```

But:

```c
xQueueSend(queue, &message, 0);
```

If the queue is full:

```text
release the frame
increment the overflow counter
drop the request
close the session on repeated abuse
```

This way a slow worker cannot block all clients.

---

## 24. Do not copy large frames through FreeRTOS queues

Unfavourable:

```c
typedef struct
{
    uint8_t data[8192];
    size_t len;
} local_request_t;
```

Better:

```c
typedef struct
{
    uint16_t buffer_id;
    uint16_t length;
    uint32_t connection_id;
} local_request_desc_t;
```

The queue only transports a small descriptor.

The actual data lives in a fixed buffer pool.

---

## 25. Frame buffer pool

Example:

```c
#define LOCAL_MAX_FRAME_SIZE    4096
#define LOCAL_FRAME_POOL_COUNT    12
```

The concrete values have to be determined from real Fountain messages.

```c
typedef struct
{
    bool used;
    uint16_t length;
    uint8_t data[LOCAL_MAX_FRAME_SIZE];
} local_frame_t;
```

Advantages:

```text
hard upper RAM limit
no heap fragmentation
no malloc depending on network data
controllable behaviour under overload
```

---

## 26. No uncontrolled network mallocs

Binding rule:

> A network client must not be able to cause uncontrolled heap consumption through the size or number of its requests.

Not directly:

```c
char *buffer = malloc(received_length);
```

But first:

```c
if (received_length > LOCAL_MAX_FRAME_SIZE)
{
    disconnect_client();
}
```

After that a buffer from the fixed pool is used.

---

## 27. Connection slots via counting semaphore

```c
static SemaphoreHandle_t s_connection_slots;
```

Initialisation:

```c
s_connection_slots =
    xSemaphoreCreateCounting(
        LOCAL_SERVER_MAX_CLIENTS,
        LOCAL_SERVER_MAX_CLIENTS);
```

New connection:

```c
if (xSemaphoreTake(s_connection_slots, 0) != pdTRUE)
{
    /* no session available */
}
```

On disconnect:

```c
xSemaphoreGive(s_connection_slots);
```

The semaphore represents five available session resources.

---

## 28. Session allocation and cleanup

Session allocation must be done centrally.

On disconnect:

```text
Session CLOSING
      │
      ▼
accept no new frames
      │
      ▼
drain RX/TX queue
      │
      ▼
release frame buffers
      │
      ▼
clear Fountain state
      │
      ▼
clear nonces / HMAC state
      │
      ▼
remove socket mapping
      │
      ▼
release connection slot
      │
      ▼
Session FREE
```

Sensitive session data should be overwritten on reset.

---

## 29. Rate limiting

The connection maximum of five does not protect against a single client sending thousands of requests.

Each session therefore has its own rate limiter.

A **token bucket** is recommended.

Example:

```text
Capacity: 20 Tokens
Refill:    5 Tokens/s
```

This allows a client to send short bursts, but not an arbitrary number of requests permanently.

---

## 30. Rate limit structure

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

`esp_timer_get_time()` can be used as the monotonic time base.

No separate rate limiter task is needed.

---

## 31. Different request costs

Possible starting values:

| Request | Token cost |
|---|---:|
| simple status | 1 |
| `heartbeat` | 1 |
| `dp_read` | 1 |
| `dp_write` | 3 |
| `command` | 3 |
| `log_read` | 5 |
| invalid message | 2 + strike |

The values have to be adjusted through load tests.

---

## 32. Multi-level overload protection

At least the following are recommended:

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

Example starting values:

```text
max clients           = 5
max frame             = 4096 or 8192 bytes
queue depth           = 4 to 8
token bucket capacity = 20
refill                = 5 requests/s
```

The final values are measured, not guessed.

---

## 33. Disconnect policy

Example:

| Event | Reaction |
|---|---|
| single rate limit hit | drop request |
| repeated rate limit hit | disconnect |
| frame above maximum size | immediate disconnect |
| invalid JSON | strike |
| repeated invalid JSON | disconnect |
| wrong message type | error response / strike |
| HMAC invalid | auth strike |
| HMAC repeatedly invalid | disconnect |
| replay / sequence error | disconnect |
| RX queue permanently full | disconnect |
| handshake timeout | disconnect |
| idle timeout | disconnect |

For example:

```text
3 rate violations within 10 seconds -> close session
```

---

## 34. Authentication and authorization

A connection is not trustworthy merely because it comes from the local Wi-Fi.

Before critical operations the following must hold:

```text
TLS successful
mTLS successful, if enabled
Fountain session authenticated
HMAC valid
sequence valid
authorization sufficient
```

`dp_write` and critical commands are only allowed in the authenticated state.

Optionally prepared permission model:

```c
typedef enum
{
    LOCAL_PERM_NONE = 0,
    LOCAL_PERM_READ,
    LOCAL_PERM_CONTROL,
    LOCAL_PERM_ADMIN
} local_permission_t;
```

Example:

```text
READ:
dp_read
status
heartbeat

CONTROL:
dp_write
normal commands

ADMIN:
reboot
network changes
critical configuration
```

---

## 35. Shared resources

Several local sessions, the cloud connection and internal tasks can access shared resources at the same time.

Examples:

```text
Datapoints
NVS
Network configuration
Factory configuration
Logging
Hardware states
```

A single global mutex for the whole firmware is not recommended.

Each resource gets a clear synchronisation mechanism.

---

## 36. Using mutexes and semaphores correctly

```text
Datapoint Store -> Mutex
5 Session Slots -> Counting Semaphore
```

FreeRTOS mutexes are used for exclusive shared access.

Counting semaphores are used for a limited number of identical resources.

---

## 37. Centralising datapoint access

Network workers must not manipulate internal datapoint structures or NVS directly.

Goal:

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
central access
```

The existing atomic `dp_write` mechanism is retained.

---

## 38. Central datapoint writer task

A single-writer model is recommended for writes.

```text
Cloud Protocol ──────┐
Local Worker 0 ──────┤
Local Worker 1 ──────┤
Local Worker 2 ──────┤
Local Worker 3 ──────┤
Local Worker 4 ──────┤
internal modules ────┤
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

Advantages:

```text
no parallel writes
clear ordering
atomic transactions
easier logging
easier permission checks
lower deadlock risk
```

---

## 39. Datapoint reads

Reads use a short snapshot lock:

```text
Mutex lock
   │
   ▼
copy values into a local snapshot
   │
   ▼
Mutex unlock
   │
   ▼
build JSON
   │
   ▼
compute HMAC
   │
   ▼
send over WSS
```

No network I/O may happen while a datapoint mutex is held.

---

## 40. Locking rules

Binding rules:

```text
No network operation under a resource mutex.
No long JSON processing under a resource mutex.
If at all possible never hold two locks at the same time.
Do not hold the session/network lock while dp_mutex is being requested.
```

If several locks are unavoidable, a fixed order is documented.

---

## 41. TX serialisation

As with the existing cloud communication, several tasks must not send on the same WebSocket at the same time.

Per session:

```text
Worker
Command Handler
Event Handler
      │
      ▼
Session TX Queue
      │
      ▼
one defined TX owner
      │
      ▼
WebSocket
```

`dp_report`, `device_alert` and event-driven messages also have to go through this serialised TX path.

---

## 42. Watchdog behaviour

A faulty or malicious client must not cause a full device reboot.

Escalation:

```text
Client problem
     │
     ▼
close session
```

On an internal session fault:

```text
Session Reset
```

On a local server problem:

```text
stop server
      │
      ▼
re-initialise server module
```

Only a real system-wide deadlock should lead to the global watchdog reboot.

---

## 43. Session timeouts

At least the following are to be provided:

```text
TLS / WS Handshake Timeout
Fountain hello Timeout
hello_ack Timeout
Authentication Timeout
Idle Timeout
Pending Request Timeout
```

Timeouts lead to a controlled session cleanup.

---

## 44. Logging

New structured events could be:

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

Flood events must not themselves flood the flash log.

Example:

```text
log the first event
afterwards at most one summary every 30 seconds
```

---

## 45. Monitoring datapoints

Recommended:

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

This also lets the central server monitor the state of the local server.

---

## 46. Hardware access

Local clients must not manipulate hardware directly.

Not:

```text
WebSocket Worker -> GPIO
```

But:

```text
WebSocket Worker
      │
      ▼
Fountain command
      │
      ▼
existing command handler
      │
      ▼
pump / HAL logic
```

This preserves the existing safety checks.

---

## 47. Critical commands

Commands such as:

```text
reboot
network change
pump state
Fault Reset
OTA
```

must be:

```text
authenticated
authorised
validated
logged
```

before they are executed.

---

## 48. OTA

There are two options for local sessions.

### Variant A – complete existing Fountain behaviour

The local client implements:

```text
ota_check
ota_none
ota_available
```

Advantage: maximum degree of reuse.

### Variant B – local session profile

Local sessions skip the OTA step.

This requires a defined protocol extension.

Variant A is preferred for the first implementation.

---

## 49. RAM budget

Before production release a RAM budget has to be drawn up.

Consumers include:

```text
5 Worker Stacks
5 RX Queues
optionally 5 TX Queues
5 Fountain Session Contexts
Frame Buffer Pool
TLS Server
up to 5 TLS sessions
JSON Parser
HTTP/WebSocket Server
existing cloud WSS client
existing pump / logging / OTA tasks
```

TLS in particular can require considerable RAM per connection.

Therefore the following have to be measured:

```text
Free Heap
Minimum Free Heap
Largest Free Block
Internal RAM
Stack High Water Marks
```

If PSRAM is present and suitable, it can be checked separately which non-time-critical buffers may be placed there. Critical TLS/DMA/stack requirements have to be reconciled with the ESP-IDF memory requirements.

---

## 50. Five TLS sessions have to be verified in practice

The architecture is to support five connections.

Whether five simultaneously active WSS/TLS sessions are possible on the concrete target hardware with sufficient reserve has to be measured.

If necessary the following are adjusted:

```text
TLS buffer sizes
Frame Size
Worker Stack
Buffer Pool
Queue Depth
HTTP server configuration
maximum number of sessions
```

The number five is only to be finally released after load tests.

---

## 51. CPU budget

Compute-intensive operations:

```text
TLS Handshake
certificate verification
RSA/ECC depending on the PKI
HMAC-SHA256
JSON Parsing
JSON serialisation
WebSocket Framing
Datapoint Snapshots
Logging
```

Even with five active clients the pump control loop must meet its timing requirements.

Under overload, local clients are throttled or disconnected – the pump control is not slowed down.

---

## 52. Complete RX data flow

```text
Wi-Fi Client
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

## 53. Implementation phases

### Phase 1 – Server skeleton

```text
local_server module
Wi-Fi start/stop
TLS / WSS Endpoint
1 test connection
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
1 client
5 clients
6th client
repeated connect/disconnect
```

### Phase 3 – Workers, queues and buffer pool

```text
5 static workers
5 RX Queues
Frame Buffer Pool
Queue Overflow Handling
```

### Phase 4 – Rate limiter

```text
Token Bucket
Frame Size Limit
Byte Rate
Queue Limit
Violation Counter
Forced Disconnect
```

### Phase 5 – Fountain protocol refactoring

```text
Protocol Core
Transport Adapter
instantiable fp_session_t
```

### Phase 6 – One local Fountain session

Initially:

```text
hello
hello_ack
ota_check
ota_none
dp_read
```

### Phase 7 – Five Fountain sessions

Tests:

```text
5 parallel handshakes
5 independent HMAC sequences
5 parallel dp_read
disconnect of individual sessions
```

### Phase 8 – Datapoint synchronisation

```text
DP Read Snapshot Lock
DP Writer Queue
dp_writer_task
```

Only then release `dp_write`.

### Phase 9 – Commands

```text
Authentication
Authorization
Validation
Logging
```

### Phase 10 – Monitoring and watchdog

```text
Local Server Datapoints
Structured Logs
Session Timeouts
Server Recovery
Watchdog Integration
```

---

## 54. Load and security tests

### Concurrency

```text
1 client
2 clients
5 clients
6th client is rejected
```

### Endurance operation

```text
5 local clients
+ cloud connection
+ pump control
+ logging
over several hours
```

### Request flood

```text
100 requests/s
1000 requests/s
continuous dp_read
continuous invalid JSON
```

Expectation:

```text
client is throttled or disconnected
pump control keeps running
no watchdog reboot
no heap leak
```

### Frame attacks

```text
frame exactly at the limit
frame 1 byte above the limit
many small frames
fragmented frames
invalid frames
```

### Auth attacks

```text
wrong certificate
unknown CA
wrong HMAC
wrong sequence
replay
wrong nonce
```

### Datapoint concurrency

```text
Cloud dp_write
+
Local Session 0 dp_write
+
Local Session 1 dp_write
+
internal firmware accesses
```

Expectation:

```text
no data corruption
deterministic ordering
atomic writes
no deadlocks
```

### Wi-Fi outage

```text
5 active local sessions
+ cloud session
+ Wi-Fi disconnect
```

Expectation:

```text
close sessions cleanly
drain queues
release buffers
stop server
no leaks
```

### Disconnect during write

A `dp_write` must not be executed halfway.

Expectation:

```text
complete atomic transaction
or no transaction
```

### Heap leak test

A thousand times:

```text
connect
authenticate
dp_read
disconnect
```

Monitor:

```text
free heap
minimum free heap
largest free block
buffer pool
session slots
queue usage
```

---

## 55. Module responsibilities

### `local_server.c`

```text
Start / Stop
ESP-IDF Server
TLS configuration
WebSocket Endpoint
Connection Events
```

No Fountain business logic.

### `local_session.c`

```text
Session Allocation
Session State
Connection IDs
Timeouts
Cleanup
Statistics
```

### `local_worker.c`

```text
RX Queue
hand Fountain frames to the protocol core
handle responses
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
fixed RX buffers
Allocation
Release
pool statistics
```

### `local_protocol_transport.c`

```text
Fountain Protocol Core
        ↕
Local WSS Transport
```

---

## 56. Error and close reasons

Example:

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

Close reasons:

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

## 57. Central design rules

1. At most five local sessions.
2. Each session has its own Fountain state.
3. Cloud and local sessions use the same Fountain core.
4. The local transport uses WSS.
5. TLS/certificate verification is not bypassed.
6. mTLS is recommended for production.
7. Local Wi-Fi does not automatically mean trust.
8. The WebSocket handler does not block.
9. Large frames are not copied through FreeRTOS queues.
10. Network data must not cause uncontrolled heap consumption.
11. Fixed frame buffers are preferred.
12. Workers run below the pump control priority.
13. Datapoint writes are serialised centrally.
14. Reads use short snapshots.
15. No network I/O under a resource mutex.
16. No client error leads directly to a device reboot.
17. The logs themselves are protected against flooding.
18. Each session has rate and queue limits.
19. Frame sizes are checked before processing.
20. Session resources are released completely on disconnect.
21. TLS RAM and CPU load are measured before five sessions are released.
22. Hardware access only goes through existing safe application logic.
23. The Fountain protocol is not copied or forked for the local server.

---

## 58. Recommended first version

The first implementation deliberately stays small:

```text
WSS Server
TLS certificate
1 to 5 sessions
Session Manager
static workers
Frame Pool
Rate Limiter

Fountain:
hello
hello_ack
ota_check
ota_none
dp_read
```

Not to be released right away:

```text
dp_write
critical commands
network changes
reboot
local OTA control
```

Only once the base is stable under load are the writing and critical functions enabled.

---

## 59. Open points before the start of implementation

### TLS / PKI

```text
A separate server certificate per device?
Or one certificate with clientAuth + serverAuth?
Which CA may issue local clients?
Is mTLS mandatory?
```

### Network

```text
Which port?
Server always active?
Local_Server_Enabled configurable?
```

### Limits

```text
maximum Fountain frame size
Token Bucket Capacity
requests per second
byte limit
RX Queue Depth
Frame Pool Count
Idle Timeout
```

### Fountain

```text
complete existing OTA handshake
or a Local Session Profile later?
```

### Permissions

```text
Which identities get READ?
Which CONTROL?
Which ADMIN?
```

### Resources

```text
Are five parallel TLS sessions possible with sufficient RAM reserve?
What CPU load results from simultaneous TLS/JSON/HMAC operation?
```

These values are to be determined from the real hardware and measurements.

---

## 60. Summary

The local firmware server is integrated into the existing Fountainer architecture as an additional secured communication path.

The essential decisions are:

```text
take ESP32-S3 / FreeRTOS into account from the start
WSS instead of unencrypted WebSocket
TLS certificates and preferably mTLS
reuse Fountain v2.2
ESP32 remains logically the Fountain device
at most five independent sessions
separate protocol state per session
static workers and bounded queues
fixed frame buffer pool
token bucket + queue limit + frame limit
central datapoint write access
short mutex hold times
no network operations under locks
no client may impair the pump control
session errors lead to a session reset instead of a device reboot
TLS RAM and CPU are measured before production release
```

The result is an architecture that reuses the existing communication and security model, admits several local participants in a controlled way and at the same time respects the limited resources and the real-time behaviour of the ESP32-S3.
