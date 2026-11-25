# Web UI — local HTTP maintenance page

Component: `src/components/web_ui/` (`web_ui.h`, `web_auth.h`, `web_server.c`,
`web_auth.c`, `web/index.html`). Introduced in 4.41.0.

---

## 1. What it is

A single page served by the device itself at `http://<device-ip>/`:

- a heading ("Fountainer Script"),
- a textarea holding the user script (JavaScript, run by the Duktape engine —
  [Scripting.md](Scripting.md) §7/§8),
- four buttons: **Speichern**, **Aktivieren**, **Stoppen**, **Zurücksetzen**,
- a status line (`Script_State`, size, CRC, last error; while active also
  ticks, longest tick, arena/stack headroom, refreshed every 5 s).

Every button is a thin wrapper around the `Script_Command` datapoint, so the
same actions are reachable through the Fountain protocol (cloud or local
`wss://…:4443`) and over CAN — see [Scripting.md](Scripting.md).

## 2. Transport and why plain HTTP

The device already runs an `esp_https_server` instance on port 4443, but it
enforces **mTLS** (client certificate mandatory) and is therefore unreachable
for a browser. `esp_https_server` cannot serve TLS and plaintext from one
instance, and a second TLS instance would cost ~40 kB of heap the device does
not have (no PSRAM). The Web UI is therefore a **second, plain-HTTP
`esp_http_server` instance on port 80** (control port 32770; 32768 is the
cloud client's, 32769 the local server's).

Consequence, decided on 2026-11-09: Basic-Auth credentials travel in clear
text inside the WLAN. Mitigations: `Web_Enabled` can switch the instance off
at runtime, the login is disabled until a password is configured, and the
lockout below limits guessing.

Resource footprint: httpd task 6 kB stack, priority 3 (below pump 6, cloud 5,
local server 4), max. 3 sockets, LRU purge on. Request bodies are read into a
transient heap buffer (≤ `script_store_max_bytes()`: 16 kB with the script
partition, 4 kB on the NVS tier) and freed immediately; `GET /api/script`
streams the body in 1-kB pieces (`httpd_resp_send_chunk`).

## 3. Login (Basic-Auth) and lockout

| Datapoint | Type | Meaning |
|---|---|---|
| `Web_Enabled` | BOOL RW NVS 710, default 1 | start/stop the instance; applied on write (EVT_DP_WRITTEN) and on WLAN up/down |
| `Web_User` | STR RW NVS 711 | login name; **empty = `admin`** |
| `Web_Password` | STR RW NVS 712 | password; **empty = login disabled** (every request → 403) |
| `Web_Auth_Failures` | U32 RO | failed logins since boot |

Gate order per request (`auth_gate` in `web_server.c`):

1. no password configured → `403 login disabled: set the Web_Password datapoint first`
2. locked → `429` + `Retry-After: 60`
3. `Authorization: Basic …` missing/invalid → `401` + `WWW-Authenticate: Basic realm="Fountainer"`
   (the browser shows its login dialog). A request **without** the header is
   the browser's normal first round trip and is not counted as a failure.

Lockout (`web_auth.c`, pure, host-tested): 5 consecutive failures lock the
login for 60 s; a successful login clears the counter; an expired lock opens a
fresh window. The credential comparison is constant-time over the whole
`user:password` string; the Base64 decoder is strict (RFC 4648, padding only
at the end).

Provisioning from the testbed (local maintenance client):

```
local_maintenance_client.py --host <ip> --device <id> --write Web_User=admin
local_maintenance_client.py --host <ip> --device <id> --write Web_Password=<secret>
```

## 4. HTTP API

| Method | Path | Body / result |
|---|---|---|
| GET | `/` | the page (`text/html`) |
| GET | `/api/status` | `{"state":2,"size":123,"crc":"CBF43926","error":"","max":16384,"ticks":17,"tick_max_ms":8,"mem_free":15316,"mem_min_free":11348,"stack_free":6140}` |
| GET | `/api/script` | stored script as `text/plain` (empty when none) |
| POST | `/api/script` | body = script text → `scripting_save` ("Speichern"); `413` above `max` |
| POST | `/api/activate` | `Script_Command = 2` |
| POST | `/api/reset` | `Script_Command = 3` (stop + erase) |
| POST | `/api/stop` | `Script_Command = 4` |

Command results: `{"ok":true}` or `400 {"ok":false,"error":"<reason>"}` with
the reasons listed in [Scripting.md](Scripting.md) §3 — for `activate` the
engine's load error, e.g. `SyntaxError: expected identifier (line 1)`.
`/api/activate` returns only after the script compiled and ran its top level
and `init()` (up to 5 s).

Quick check from a shell:

```
curl -u admin:<secret> http://<ip>/api/status
curl -u admin:<secret> --data-binary @script.js -H 'Content-Type: text/plain' http://<ip>/api/script
curl -u admin:<secret> -X POST http://<ip>/api/activate
```

## 5. Page embedding

`web/index.html` is the source; `tools/gen_web_pages.py` (PlatformIO
pre-script, also runnable standalone) turns it into `src/web_pages_gen.c`
(`g_web_index_html`, `g_web_index_html_len`), git-ignored like the other
generated `*_gen.c` files. No external JS/CSS, ~2.2 kB.

## 6. Tests

- Host: `test/host/web_ui/run_web_ui.sh` → `test_web_auth.c` (Base64 vectors
  and syntax errors, Basic-Auth parsing and comparison, lockout timing).
- On target (`env esp32s3_test`): selftest suite 9 (`suite_web_auth`).
- The httpd routes are exercised manually with `curl` / a browser (see §4);
  the handlers themselves are thin wrappers around `scripting_*`.

## 7. Known limitations / next steps

- Plain HTTP (see §2). Option for later: browser-importable server
  certificate on a TLS instance, if the RAM budget allows.
- `Web_Password` is readable through `dp_read` like `Network_Password` today.
- Script size: 16 kB with the `script` partition (4.44.0), 4 kB on the
  NVS-blob fallback (`max` in `/api/status`); the practical limit is the
  32-kB arena (≈ 6 kB source). Formerly: bounded by the NVS tier; a dedicated flash
  partition lifts it (USB-only partition-table change).
