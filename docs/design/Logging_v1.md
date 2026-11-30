# Logging system — v2 (adapted to the fountainer_firmware project)

> Revised version of the generic v1. Main changes: **GraphQL replaced by
> the Fountain v2.2 protocol** (including the concrete server share of the
> work), datapoints mapped to our X-macro scheme, migration path for the
> existing `logging()` macro, partition table warning (USB milestone),
> power LOW rules. Requires the EventManager and the TaskManager.

## 1. Goal

Structured diagnostic logging that can be switched off, with two buffer tiers:

- **RAM ring buffer** (volatile, runtime logs, fetchable by the server via the protocol)
- **Flash boot/error log** (persistent, survives a reboot; WARN/ERROR/boot events)

The Linux server fetches logs **pull-based** over the existing, encrypted
Fountain v2.2 protocol and stores them permanently. The ESP only keeps buffers.

## 2. Relation to the existing code (replaces the chapter "Initial situation" of v1)

Available in THIS project:

- Fountain v2.2 WebSocket protocol, wss+mTLS (`src/components/clientside_protocol`,
  server: `fountainer_server/fountain_proto` + `server/app.py`) — **no GraphQL!**
- Datapoint system `src/components/datapoints` (X-macro `dp_list.def`, Snake_Case,
  NVS region contiguous, `DP_CFG_VERSION`) — **no dot notation `diag.log.*`!**
- Existing logging: `core/debug.c` with the `logging(target, level, tag, fmt, ...)`
  macro at ~150 call sites; levels `DBG_LVL_VERBOSE/MEDIUM/LOW`; configuration DP
  `DATA_LOGGING_ALLOW_REMOTE` (bit mask in the data_store); the remote path is
  a **no-op** today (`task_com_message_send` sends nothing) — exactly this gap
  is closed by this concept.

## 3. Architecture (v1 confirmed, bridge made concrete)

```text
Modules ─logging()──► Logging Core ──► RAM ring ──► protocol log_read (server pull)
        └─events────► Event bridge ─┘         └──► flash queue ──► logstore partition
```

- The normal log path stays short/deterministic (level check → record → ring;
  optionally a non-blocking queue send towards the flash task). No heap, no network.
- The event bridge (subscriber on the EventManager) maps SELECTED events to records
  (table below) — not every event is logged.

## 4. Log record (taken from v1)

`log_record_t` with `seq`, `boot_id`, `uptime_ms`, `event_id`, `module_id`, `level`,
`args[4]`, `text[48]`, `crc`. The semantics are in `event_id`+`args`; the server
generates readable messages from them (saves radio/flash/RAM).

Level mapping to the existing code (facade, see §8):

```text
DBG_LVL_LOW     -> LOG_LEVEL_INFO   (today's "important" messages)
DBG_LVL_MEDIUM  -> LOG_LEVEL_DEBUG
DBG_LVL_VERBOSE -> LOG_LEVEL_TRACE
(ERROR/WARN new, for error paths/watchdog/events)
```

## 5. Memory

- RAM ring: **32 KiB** static (v1 default confirmed; ~250 records).
- Flash: dedicated partition `logstore, data, 0x40, 128K`, 2 slots of 64 K each
  (current boot / previous boot), append-only, WARN/ERROR/boot only.

### ⚠️ Migration blocker partition table (new compared to v1)

A changed `partitions.csv` can **NOT be rolled out via OTA**. The `logstore`
requires a one-time USB flash including flash erase (NVS is lost → the
network.json defaults apply, as proven in the TLS rollout). **Planning:** bundle
this USB milestone with the PumpManager rollout — until then the logging system
can already go fully into operation without the flash tier (RAM ring + protocol
only); `logging_flash.c` is switched on via Kconfig/define as soon as the
partition exists.
(The alternative of an NVS error log was rejected: too small, wear on the config partition.)

## 6. Datapoints (replaces `diag.log.*` from v1)

RW/NVS (→ `DP_CFG_VERSION` bump, contiguous in the NVS region):

```text
DP( Log_Enabled,        BOOL, RW, NVS, 1, NAN, NAN, 0 )
DP( Log_Runtime_Level,  U8,   RW, NVS, 3, 0.0f, 5.0f, 0 )   /* INFO  */
DP( Log_Flash_Level,    U8,   RW, NVS, 2, 0.0f, 5.0f, 0 )   /* WARN  */
```

RO/VOLATILE (statistics, appears in the dp_report):

```text
DP( Log_Next_Seq,           U32, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( Log_Dropped,            U32, RO, VOLATILE, 0, NAN, NAN, 0 )
DP( Log_Prev_Boot_Available,BOOL,RO, VOLATILE, 0, NAN, NAN, 0 )
```

Command point following the proven `Network_Save` pattern (VOLATILE, interception
in `task_com.c` BEFORE the dp_write batch):

```text
DP( Log_Command, U8, RW, VOLATILE, 0, 0.0f, 3.0f, 0 )
    1 = clear_runtime   2 = ack_previous_boot   3 = force_flush
```

Simplification compared to v1: **no 7 module level DPs** in the first step — one
global runtime level is enough; module filters later if needed.
The legacy DP `DATA_LOGGING_ALLOW_REMOTE` (data_store bit mask) is superseded by
`Log_Enabled`/`Log_Runtime_Level` (migration in `core/debug.c`).

## 7. Protocol extension (completely replaces chapter 11 "GraphQL" of v1)

New messages in the Fountain v2.2 schema (vocabulary analogous to `dp_read`/`dp_report`):

```text
s2c  log_read      {since_seq, min_level, max_records}     auth=control (signed)
c2s  log_batch     {boot_id, first_seq_available, next_seq,
                    dropped_count, overflow, records[]}     in_reply_to
s2c  log_read_prev {min_level, max_records}                 signed
c2s  log_batch     (as above, boot_id = previous boot)
s2c  log_ack_prev  {boot_id}                                signed
c2s  log_ack_result{ok}
```

Record in JSON: `{seq, up_ms, ev, mod, lvl, args[], txt}` — compact, `max_records`
default 64 (mind the WS frame size/TX queue; frames > buffer have been uncritical
since the TX queue rework, but keep them small).

**Firmware share of the work:** `fountain_msgs.*` (+builder/parser), `fp_session.c`
(dispatch; response via the existing TX queue), hook-up of the logging API in
`task_com.c` (callback like `fill_snapshot`).

**Server share of the work (omitted in v1 — binding here):**

```text
fountain_proto_schema/schema.py  -> new messages, REGENERATE _messages.py
fountain_proto/session.py        -> log_read()/log_read_prev()/log_ack_prev()
server/app.py                    -> poll loop (reboot detection via boot_id,
                                    prev-boot first + ack, then sinceSeq polling),
                                    storage e.g. logs/<device>/<boot_id>.jsonl
server/web.py + index.html       -> log view (table, level filter)
tests/                           -> pytest: simulator delivers log_batch,
                                    overflow/reboot/ack cases
```

Polling intervals **adapted to LOW mode** (v1 values rejected):

```text
Boot phase (first 60 s): 2 s    Normal operation: 60 s (= LOW grid!)
Error state:             10 s
```

## 8. Migration of the existing `logging()` macro

`core/debug.h` stays API-stable (150 call sites untouched): `logging()`
becomes a facade that (a) writes locally to the console as today and (b) emits
into the new logging core (`module_id` mapped from the tag, generic
`event_id = LOG_EVT_TEXT`, text as `txt`). New/critical paths use the typed
macros `LOGE1/LOGW2/...` directly with real event IDs. The previous
remote sink hook (`debug_remote_sink_set`) is dropped without replacement (pull
instead of push).

**Addition (new):** an `esp_log_set_vprintf()` hook captures ESP-IDF's own logs
(esp-tls, websocket_client, wifi errors) and emits them as records from level
WARN upwards — in experience the most valuable diagnostics of this project (all
network diagnoses so far were based on exactly these lines).

## 9. Event bridge (selection, replaces the v1 examples)

| Event | Record |
|---|---|
| `EVT_SYSTEM_BOOT` | INFO `LOG_EVT_BOOT` args: reset_reason |
| `EVT_WLAN_DISCONNECTED` | WARN `LOG_EVT_WLAN_DISC` args: reason |
| `EVT_SESSION_READY/LOST` | INFO/WARN |
| `EVT_OTA_*` | INFO; FAILED/REJECTED_UNSIGNED → ERROR |
| `EVT_PUMP_FAULT` | ERROR args: fault_code, pressure |
| `EVT_WD_*` (watchdog concept) | WARN/ERROR incl. channel/checkpoint |
| `EVT_TASK_CYCLE_OVERRUN/STACK_LOW` | WARN |

High-frequency data (dp_report, measured values) is NOT logged via events.

## 10. Tasks & power rules

- `log_flash` task (only with the partition): queue of 32 records, low prio,
  stack 3 K — registration through the **TaskManager** is NOT needed
  (queue-driven, no cycle); TWDT subscription optional.
- **Power LOW compatibility (new):** the log path and the flash task NEVER call
  `power_mgmt_activity_note()`; a `log_read` from the server, by contrast,
  counts as a named read access and may wake the device (like a named `dp_read`
  today) — deliberately, because the server is then actively diagnosing.

## 11. Boot sequence (v1 made precise for `main_init`)

```text
debug_init (console immediately) -> logging_init_early (boot_id, ring, reset
reason, prev-slot detection; usable BEFORE dp_init) -> data_store/dp_init
-> EventManager -> TaskManager -> logging_start (load DP config, subscribe
bridge, flash task) -> remaining modules/tasks
```

Previous-boot reclaim: mark as overwritable 30 s after `EVT_SESSION_READY`,
deliver as long as present (v1 rule confirmed).

## 12. Module structure

```text
src/components/logging/
    include/logging.h  logging_events.h  logging_levels.h
    src/logging_core.c logging_ring.c logging_flash.c
        logging_event_bridge.c logging_dp.c
```

(The GraphQL files of v1 are dropped; the protocol hook-up lives in
`clientside_protocol` + `task_com.c`, not in this component.)

## 13. Acceptance criteria (v1 shortened/made precise)

- `Log_Enabled=false` → the log path only costs the fast check (no records/queues).
- The server fetches RAM logs via `log_read(sinceSeq)` over wss+mTLS; overflow is
  reported as `overflow=true` + gap; the web UI shows the logs.
- After a reboot: the server detects the new `boot_id`, fetches the previous-boot
  log, acks it; the log contains the reset reason (for a watchdog reboot
  including the channel).
- ESP-IDF error lines (esp-tls etc.) show up as WARN/ERROR records.
- The device still reaches LOW mode; chip temperature level unchanged (~40 °C LOW).
- pytest (server) and host test (ring buffer: seq/overflow/read-since) green.
- Flash tier: only with the USB milestone; switched off via define until then.
