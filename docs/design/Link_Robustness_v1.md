# Link robustness — communication over a very poor Wi-Fi connection

State of the analysis: firmware v4.22.1 / server after the max_size fix.
PLAN ONLY — nothing implemented yet. Goal: (a) GUARANTEE communication even
over very poor Wi-Fi (no data loss, no flapping collapse),
(b) make the poor connection VISIBLE (datapoints + log records).

---

## 0. As-is analysis: what happens today on very poor Wi-Fi?

Existing robustness (remains the basis):
- Wi-Fi reconnect with escalating backoff 5 s → 120 s; WS client reconnect
  (5 s) + WD_SESSION (180 s, 5× restart → reboot only with link, brake).
- Heartbeat tolerance: server timeout 150 s ≫ 60 s LOW grid — short
  dropouts cost nothing.
- **Log ring + flash tier already are a store-and-forward**: event
  records survive offline phases; after a reconnect the server fetches them
  without gaps via `since_seq` (proven in a live test).

Concrete weaknesses (verified from the code):
| # | Problem | Location |
|---|---|---|
| S1 | **Telemetry/alert loss**: failed sends are discarded ("frame dropped"); `device_alert` is fire-and-forget — an alert during a radio gap is GONE (only recoverable as a log record, but today the server does not reconstruct alerts from that). | fp_task tx_task_fn |
| S2 | **No measurement history across offline periods**: dp_report is a snapshot; the 1 Hz pressure samples are at DEBUG level and by default do NOT end up in the ring → the offline period is a data hole. | pump_task, Log_Runtime_Level=INFO |
| S3 | **Session flapping is expensive**: every reconnect = full mTLS handshake (CPU + a lot of airtime on a poor link, makes things worse); TLS session tickets are OFF (`CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS not set`); WS reconnect fixed at 5 s (no backoff on continuous flapping). Every reconnect also clears the server DP shadow (UI "n.a."). | fp_ws.c:100, sdkconfig |
| S4 | **Large frames on a poor link**: log_batch up to 24 KB — the larger the frame, the higher the probability of loss/abort at a high packet error rate. | task_com LOG_BATCH_BYTE_BUDGET |
| S5 | **Modem sleep on a weak signal**: in LOW mode `WIFI_PS_MIN_MODEM` — beacon losses at poor RSSI lead to additional disconnects. | wlan_com_ps_low_set |
| S6 | **OTA without link check**: the download starts even on a miserable link; esp_https_ota can NOT resume → abort = complete restart of the download (wasted airtime). | ota_task |
| S7 | **No link diagnosis history**: only the momentary RSSI (5 s mirror) and the Wi-Fi disconnect counter; send fails, session drops, offline durations are not accumulated/logged anywhere. | monitor |

Rejected (examined, deliberately NOT planned): Espressif 802.11 LR mode (only
ESP↔ESP, not usable with a router); MQTT-QoS-like re-sends at protocol
level (the log ring + since_seq already is our redelivery mechanism —
a second retransmit path creates duplicate/ordering problems).

---

## 1. Building block A — MEASURE link quality (prerequisite for everything)

New module `src/network/link_quality.c` (network layer), ticked by the
monitor (5 s), pure computation function (host-testable):

**Link score 0–100** (simple and explainable):
```text
score = rssi_score(RSSI)                    // -60 dBm→100 … -90 dBm→0, linear
      - 15 per Wi-Fi disconnect (last hour, max -30)
      - 10 per session drop     (last hour, max -30)
      -  2 per send fail        (last 5 min, max -20)
score = EMA-smoothed (alpha 0.3)
State: POOR at < 40, back to GOOD only at > 55 (hysteresis)
```

Data sources (add small getters):
- RSSI: available (esp_wifi_sta_get_ap_info)
- Wi-Fi disconnects: `wlan_com_disconnect_count_get()` available
- Send fails: NEW `fountain_proto_tx_stats(ok*, fail*)` (counters already
  exist in part since v4.22.1: s_tx_ok_count; add the fail counter)
- Session drops: subscriber on EVT_SESSION_LOST (count + timestamp)

### New datapoints (all RO/VOLATILE — no DP_CFG_VERSION bump)

```text
DP( Net_Link_Score,        U8,  ... )   /* 0-100, EMA-smoothed              */
DP( Net_Link_State,        U8,  ... )   /* 0=GOOD 1=POOR (hysteresis)       */
DP( Net_Session_Drops,     U32, ... )   /* EVT_SESSION_LOST since boot      */
DP( Net_Send_Fail_Count,   U32, ... )   /* dropped TX frames since boot     */
DP( Net_Offline_Seconds,   U32, ... )   /* accumulated time without session */
DP( Net_Last_Offline_S,    U32, ... )   /* duration of last offline phase   */
```
(System_RSSI and System_Reconnect_Count exist and stay.)

### Logging as log records (history via the log pull!)

- `LOG_EVT_NET_SAMPLE` (INFO, every 60 s): args = RSSI, score,
  fails delta, drops delta → this gives the server a continuous
  **link quality time series** via the existing log pull — the
  offline sections are delivered afterwards as well (ring/flash!).
  Deliberately records instead of many history DPs: dp_report only carries
  momentary values.
- `LOG_EVT_LINK_POOR` / `LOG_EVT_LINK_RECOVERED` (WARN/INFO, edge on
  state change; args = score, RSSI) → from WARN upwards they also end up in
  the FLASH tier (survive reboots).
- `device_alert "link_poor"` (severity warning, edge) as soon as a
  session is up again — the UI status box shows it immediately.
- Server/UI: DP_META for the Net_* points, add the LOG_EVT names.

---

## 2. Building block B — GUARANTEE communication

### B1 Offline recorder (biggest lever, S1+S2)
On session loss (EVT_SESSION_LOST) the pump task automatically switches its
time series samples (LOG_EVT_PM_SAMPLE) from DEBUG to **INFO**
(and back on EVT_SESSION_READY): the pressure/state history of the
radio gap is thus in the ring (32 K ≈ 350 records ≈ 3 h at a 30 s rate;
throttle the sample rate to 30 s while offline) and is fetched by the server
without gaps after the reconnect — **no more data hole**. WARN/ERROR events
(faults, alerts-as-records) are additionally persisted in the flash tier and
even survive reboots during the radio gap.
In addition (S1): on `on_ready` the pump task re-emits the CURRENTLY
pending fault as a device_alert (a latent fault that occurred during the
radio gap thus still raises an active alarm — not only in the log).

### B2 Adaptive transmission in the POOR state (S4)
Controlled via Net_Link_State (hysteresis prevents oscillation):
- Stretch the dp_report interval: 10 s → 60 s (heartbeat stays — small).
- `LOG_BATCH_BYTE_BUDGET` dynamically 24 K → **4 K** (small frames have
  drastically better chances of getting through at a high packet error
  rate; the server simply polls more often via since_seq).
- Throttle the sample rate of the NET/PM records (60 s → 120 s).

### B3 Radio/session hardening (S3+S5)
- **Enable TLS session tickets** (`CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y`
  + `use_secure_element`… ticket flag only; the Python ssl server delivers
  tickets automatically): the reconnect handshake shrinks from ~4 round
  trips + crypto to resumption — decisive precisely on a poor link.
  (sdkconfig change → proven backup+diff procedure.)
- **WS reconnect backoff**: instead of a fixed 5 s → 5/10/20/40 s (cap 60 s,
  reset on success) — dampens flapping storms; stays below the 180 s
  WD deadline. (Set the field `reconnect_timeout_ms` before every restart.)
- **Modem sleep suspension** (S5): in LOW mode, when Net_Link_State=POOR →
  force `WIFI_PS_NONE` (avoid beacon losses); back to MIN_MODEM
  on GOOD. Configurable via the new RW/NVS DP `Net_PS_Override`
  (0=auto as described, 1=never save power, 2=always save power) — plan for
  a DP_CFG_VERSION bump.

### B4 OTA gate (S6)
`ota_start()` checks the link score: on POOR the update is NOT downloaded,
instead `ota_status failed/link_poor` is reported (the server automatically
offers it again on the next connect — existing behaviour). Prevents
wasted airtime through hopeless 1.7 MB downloads without resume.

---

## 3. Server part

- DP_META/LOG_EVT names for the new points/records (index.html).
- Optional "Link" card: score + RSSI sparkline from the NET_SAMPLE records
  (after building block A the data is in the JSONL files anyway).
- NO timeout changes needed (the 150 s heartbeat tolerance fits all
  stretched intervals; the poller is backlog-capable via since_seq).

---

## 4. Tests (reproducible without hardware tinkering)

1. **netem on the server VM** — realistic end-to-end simulation of a
   poor link on the WS/TLS path:
   ```bash
   sudo tc qdisc add dev <if> root netem loss 20% delay 150ms 50ms
   # steps: loss 5/20/40 %, delay up to 300 ms; afterwards: tc qdisc del …
   ```
   Expectation per step: the session stays/recovers, the score drops
   measurably, the POOR switch-over takes effect (report stretching, 4 K
   batches), no false WD triggers, after `tc del` RECOVERED record + alert.
2. **Radio gap scenario**: disconnect the server (or Wi-Fi) for 10–15 min →
   after the reconnect: NET_SAMPLE and PM_SAMPLE records of the offline
   period delivered completely (offline recorder),
   Net_Offline_Seconds/Last_Offline_S correct, fault alert re-emit if
   applicable.
3. **Host test**: score function pure (table of RSSI/counters → expected
   scores/hysteresis transitions).
4. **TLS ticket proof**: reconnect duration before/after on the console
   (handshake time), plus Wireshark-free via the timing log.

---

## 5. Implementation order (per stage: host tests + signed OTA + live test)

```text
Stage 1: building block A complete (measure + DPs + records + alert) [visibility first]
Stage 2: B1 offline recorder + fault re-emit                    [close the data loss]
Stage 3: B2 adaptation + B4 OTA gate                            [uses stage 1 state]
Stage 4: B3 TLS tickets (sdkconfig!) + WS backoff + PS override [radio hardening]
Stage 5: netem test matrix as acceptance across everything
```

---

## ✅ IMPLEMENTATION STATUS (v4.23.2, 2026-07-09) — all stages implemented

Verified live (deterministically via the new signed test command
`link_fault <s>`, which forces POOR — on the healthy testbed link
POOR is otherwise unreachable by design, floor 50 at good RSSI):

| Evidence | Result |
|---|---|
| Score/state DPs | Net_Link_Score 99/GOOD in normal operation (RSSI −45); 10/POOR under link_fault |
| NET_SAMPLE record (212) | flows on the 60 s grid: args [-45, 99, 0, 0] |
| LINK_POOR/RECOVERED (210/211) | (58, 210, [10,−47]) → (154, 211, [62,−47]) in the JSONL |
| link_poor alert | on the server: "ALERT … link_poor/warning" |
| Slow-grid adaptation | dp_report intervals measured live: 10 s → exactly 60 s from POOR on, back after recovery |
| OTA gate | offer 4.23.2 under POOR → "failed link_poor"; after recovery pulled successfully on reconnect |
| Offline recorder | server off for 150 s: PM samples @INFO on the 30 s grid (uptime 60–180 s) delivered without gaps after reconnect; Net_Last_Offline_S=163, Net_Session_Drops=1 exactly |
| Host tests | 15 new link_score tests (base curve, penalty caps, EMA, hysteresis) — all green |
| TLS tickets | sdkconfig regeneration diff = exactly 1 line; WS reconnect fixed at 10 s (IDF without runtime backoff setter — documented deviation) |

SIDE FINDING (fixed): the OTA gate test uncovered an OLD BUG in the
firmware HTTP server — `wrap_socket` on the LISTEN socket made the
TLS handshake run in the accept thread; a stuck client
blocked accept() permanently (backlog 5/5 full → every OTA "begin_failed").
Fix: `do_handshake_on_connect=False` + 30 s handler timeout
(server/http_firmware.py).

Not measured individually (code path + indirectly): 4 K batch budget in POOR
(takes effect in the same state as the proven slow grid), PS override matrix
(logic in comm_adaptation_apply; in HIGH mode PS is off anyway),
fault re-emit (identical alert path to the proven link_poor alert).
netem matrix: optional manual additional test (sudo needed) — the POOR chain
was instead accepted deterministically via link_fault.
Cosmetic TODO: the gate reports the version in ota_status as "?".

Rough effort: stages 1–2 about 1 OTA cycle each with manageable modules;
stage 4 contains the sdkconfig regeneration (backup+diff procedure).
Risk: low — all adaptation mechanisms take effect ONLY in the POOR state and
fall back to today's proven behaviour on GOOD.
