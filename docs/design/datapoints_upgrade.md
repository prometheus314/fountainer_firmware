# Datapoints: definition, storage, access and extension (upgrade guide)

State of analysis: firmware v4.23.2 (DP_CFG_VERSION 7, 76 datapoints).
Sources: `src/components/datapoints/{dp_list.def, datapoints.h, datapoints.c}`
and all call sites in the project (verified by full-text search).

---

## 1. Basic idea in one sentence

All measurement, status and configuration values of the device are **named,
typed datapoints** in ONE contiguous RAM image
("process image" as in a PLC / a small block device), described
by ONE source of truth (`dp_list.def`) from which the compiler generates
everything else — there is **no per-datapoint code at all** in the read/
write path.

```text
dp_list.def (1 line per point)
     │  X-macro, included 4 times
     ├──> dp_id_t          enum  DP_ID_<Name> … DP_COUNT         (header)
     ├──> dp_image_t       struct: one field per point (<Name>_img)(header)
     ├──> g_dp[DP_COUNT]   const descriptor table in FLASH       (C file)
     └──> dp_set_defaults  assignments ONLY for NVS points       (C file)
```

---

## 2. How a datapoint is DEFINED (the X-macro mechanism)

### 2.1 The one line

```c
/*  name               type acc persist default min   max     deadband */
DP( Fon_Min_Pressure,  F32, RW, NVS,    2.0f,   0.0f, 10.0f,  0 )
```

`dp_list.def` deliberately has **no include guard**: the file is
included several times, each time with a different definition of the `DP(...)`
macro. The example line produces:

| Where | Generated output |
|---|---|
| `datapoints.h` (enum) | `DP_ID_Fon_Min_Pressure` (position in `g_dp[]`) |
| `datapoints.h` (image) | `float Fon_Min_Pressure_img;` as a field in `dp_image_t` — the **offset follows automatically** from the struct layout |
| `datapoints.c` (descriptor) | `{ .name="Fon_Min_Pressure", .type=DP_F32, .access=DP_RW, .persist=DP_NVS, .off=offsetof(dp_image_t, Fon_Min_Pressure_img), .min=0.0f, .max=10.0f, .deadband=0 }` |
| `datapoints.c` (defaults) | `DP_REF(Fon_Min_Pressure) = 2.0f;` in `dp_set_defaults()` — **only because persist=NVS**; for VOLATILE/STATIC the line expands to nothing |

The field types come from the `DP_FIELD_<TYPE>` macro family; `STR` produces
`char name[DP_STR_MAX]` (64 bytes — SSIDs/passwords fit).

### 2.2 The memory image ("block device")

```c
typedef union {
    dp_image_t img;                    /* typed view                      */
    uint8_t    raw[sizeof(dp_image_t)];/* byte view (for generic code)    */
} dp_store_t;
dp_store_t g_dp_store;                 /* THE one RAM instance            */
#define DP_BASE    (g_dp_store.raw)
#define DP_REF(nm) (g_dp_store.img.nm##_img)
```

- **Only the value image lives in RAM** (~1.3 KB with 76 points, dominated by
  the 15 × 64-byte strings); the descriptor table `g_dp[]` is `const` and
  lives in **flash**.
- Offsets via `offsetof()` are **alignment-safe** — the compiler lays out
  the fields with natural alignment; nobody computes offsets by hand.
- The **size "lives in the type"**: `dp_type_size[]` (BOOL/U8/ENUM/I8=1,
  U16/I16=2, U32/I32/F32=4, U64=8, STR=64). Descriptor + type table are enough
  to move any slot generically: `DP_SLOT(d) = DP_BASE + d->off`,
  `DP_SIZE(d) = dp_type_size[d->type]`.

### 2.3 The three persistence classes

| persist | Meaning | Examples |
|---|---|---|
| `VOLATILE` | Measurement/status value; lives only in RAM; appears in the **periodic dp_report** | pressures, states, counters, score |
| `NVS` | Configuration; persisted as **one contiguous blob** in NVS; does NOT appear in the periodic report (only by named dp_read) | `Fon_*` limits, `Network_*`, `Log_*`, `Net_PS_Override` |
| `STATIC` | set once at `dp_init` from the identity | serial number, HW/SW version |

**Critical layout rule:** all NVS points must be **grouped (contiguous)**
in `dp_list.def`. At init, `dp_compute_cfg_region()` only determines
`[min(off) … max(off+size))` over all NVS descriptors —
if a VOLATILE point sat in between, it would be written into the NVS blob
as well and overwritten on load. This is why e.g. `Network_Save` and the
`Log_*` status points are explicitly placed **after** the NVS block (comment
"after the NVS region!" in the .def).

---

## 3. Life cycle at boot (`dp_init`)

```text
1. Create mutex; nvs_flash_init (heals NO_FREE_PAGES/NEW_VERSION by erase)
2. memset(g_dp_store, 0)                 -> everything 0 / empty strings
3. dp_compute_cfg_region()               -> [s_cfg_off, +s_cfg_size)
4. dp_set_defaults()                     -> compile-time defaults of the NVS points
5. dp_config_load()                      -> accept the NVS blob ONLY if
      key "ver" == DP_CFG_VERSION  AND  blob length == s_cfg_size
      otherwise: warning, defaults stay  (first boot / schema change)
6. Set identity (serial as U64, HW/SW version as STR)
7. s_last = image                        -> baseline for on-change reports
```

**Upgrade behaviour (important!):** a firmware update that increases
`DP_CFG_VERSION` (or merely changes the blob SIZE) deliberately discards the
stored configuration completely — there is **no field migration**. After that
the compile-time defaults apply; in the project
`network_config_defaults_apply()` (main, outside the component) then pulls the
WLAN/server provisioning from the embedded `network.json`.
Practical consequence: after every version bump, individually adjusted
values (e.g. calibrated `Fon_Flow_K_*`) are back at their defaults — before such
updates, save them via `dp_read` if needed and restore them via `dp_write` afterwards.

---

## 4. How ACCESS works — the four paths

### 4.1 Typed: `DP_REF(<Name>)` — the app path

```c
DP_REF(Fon_Current_Pressure) = flBar;      /* write      */
float p = DP_REF(Fon_Pressure_Filtered);   /* read       */
```
Expands to a direct struct field access (`g_dp_store.img.X_img`) —
**one instruction**, no lookup, no function. Compile error on
typos in the name (unlike the string lookup).

**Atomicity rules (the threading foundation):**
- A naturally aligned scalar of **≤ 4 bytes** can be read/written atomically
  on the ESP32 (Xtensa, 32-bit) → measurement updates by their
  ONE owner need **no lock** (single-writer principle: e.g.
  only the monitor writes `System_Uptime`, only the pump task `Fon_*` values).
- **Not lock-free safe**: `U64` (8 bytes, torn read possible — only affects
  the serial number, which is constant after init), `STR` (memcpy over
  64 bytes) and any **multi-field consistency** or **read-modify-write**
  on foreign points.

### 4.2 Coarse lock: `dp_lock(ticks)` / `dp_unlock()`

A single non-recursive FreeRTOS mutex over the WHOLE image.
Usage patterns in the project (verified):
- `pump_task.c mirror_dps()`: ~18 related Fon_/Log mirrors in
  one block (the server should see a consistent set).
- `wlan_com.c` GOT_IP: the three `Network_IP/Subnet/Gateway` strings
  (STR ⇒ lock required) in one go.
- `link_quality.c`, `network_config.c` likewise.
The high-level API (4.4) takes the mutex internally — app code needs it only
for its own multi-field transactions. Convention: **keep it short**, no
logging/IO under the lock (logging() itself reads the data_store).

### 4.3 Generic: descriptor + `DP_GET`/`DP_SET`

```c
const dp_desc_t *d = dp_find("Fon_Min_Pressure");   /* linear name lookup     */
float v; DP_GET(&v, d);                              /* memcpy(size from type) */
```
`dp_raw_get/set` are size-switched memcpys (1/2/4/8/N) — correct for any
alignment, a single load/store instruction for the usual sizes.
This path carries the entire protocol layer: **defining a new
datapoint never touches the read/write path.**

### 4.4 High-level JSON API (protocol mapping)

All four functions first take a **complete snapshot** under the mutex
(`memcpy` of the image onto the stack) and then work lock-free
on the copy — consistency without long lock times:

| Function | Protocol | Behaviour |
|---|---|---|
| `dp_read_into(names, out, unknown)` | `dp_read` → `dp_report` | empty/missing `names` = **full snapshot of ALL points** (including NVS/STATIC!); named list = exactly those; unknown ones optionally to `unknown_out` |
| `dp_write_batch(dp, errors, &persisted)` | `dp_write` → `dp_write_result` | see 4.5 — atomic, all-or-nothing |
| `dp_report_full(out)` | periodic `dp_report` | **only VOLATILE** points (measurement/status); also resets the on-change baseline `s_last` |
| `dp_report_changes(out)` | on-change report | only VOLATILE points that are "reportable": discrete (BOOL/ENUM) always on change, F32 only if `|new−old| ≥ deadband`; the baseline is updated per reported point. **Side finding: currently not called from anywhere** — the report path uses only `dp_report_full` on the `Fon_Report_Interval` grid (10 s / 60 s in the slow grid). The `deadband` column therefore has no effect at present (prepared infrastructure). |
| `dp_refresh()` | before every report | refreshes computed values — today only `System_Memory_Free` (the other system metrics are written directly by the monitor task; the TODO comment in the function is historical) |

The protocol flow (call chain, verified):
```text
fp_task (60/10 s grid) ──> fp_session_dp_report_send(NULL)
     └─> cfg->fill_snapshot  ==  task_com cb_fill_snapshot
              ├─ dp_refresh()
              ├─ names? dp_read_into(names, …)     (answer to dp_read)
              └─ else   dp_report_full(…)          (periodic report)
```

### 4.5 The write path in detail (`dp_write_batch`) — atomic & validated

```text
1. Snapshot of the image into a PRIVATE tmp (under lock)
2. Per batch entry:   dp_find  ─ unknown?          -> "unknown_name"
                      access != RW?                -> "read_only"
                      dp_value_from_json into tmp:
                        JSON type matches?         -> "type_mismatch"
                        min/max (numeric only)?    -> "out_of_range"
                        (BOOL: real JSON bool; U64: decimal/hex STRING;
                         STR: strncpy + forced NUL)
3. dp_constraints_ok(tmp): DOMAIN cross-field rules over the RESULT
   (e.g. min<max pressure, alert bands, min<max runtime, report 1..3600)
   -> "constraint_violation" with the name of the violator
4. Any error => return false, NOTHING committed; errors{} names
   EVERY culprit (the server shows them in the dp_write_result)
5. Commit under lock — deliberately NOT copying the whole tmp back:
     a) only the NVS config REGION (so that measurement values that
        arrived in parallel in the VOLATILE area are not overwritten)
     b) plus EXACTLY the RW VOLATILE fields written in the batch
        (command points such as Fon_Fault_Ack/Fon_Event_Label — historical
        bug: up to v4.18.1 these were silently discarded)
6. dp_config_save(): region as ONE NVS blob + "ver" key; if that fails,
   it reports *pbPersisted=false and task_com appends "warning":"nvs_save_failed"
   to the dp_write_result (a RAM-only change is visible to the server)
```

### 4.6 Command points + interception (pattern outside the component)

RW VOLATILE points serve as **command channels** ("always reads 0"):
- `Network_Save` (1=persist, 2=persist+reboot, 3=backup restore) and
  `Log_Command` (1=clear ring, 2=prev-boot ack, 3=flush) are intercepted in
  `task_com.cb_on_dp_write` **BEFORE** the generic batch and
  removed from the batch — their side effects (NVS persist, reboot,
  log management) do not belong in the datapoint component.
- `Fon_Fault_Ack`/`Fon_Event_Label`, by contrast, go THROUGH the batch (since
  the 4.5 commit fix) and are **polled** by the pump task (200 ms cycle:
  read, act on ≠0, reset to 0).

### 4.7 Access map (who uses what — current state)

| Module | DP_REF write | dp_lock | High-level |
|---|---|---|---|
| `device/pump_task` | all `Fon_*` measurement values + log/WD mirrors | ✓ (mirror, command poll, config read) | — |
| `device/task_measure` | chip temp | — (single scalars) | — |
| `main/main` (monitor) | `System_*`, `Log_*` status, WD diagnostics | — | — |
| `core/power_mgmt` | `System_Power_Mode` | — | — |
| `network/wlan_com` | `Network_IP/…` mirror | ✓ (strings!) | — |
| `network/link_quality` | `Net_*` | ✓ (pack of six) | — |
| `network/network_config` | defaults/backup/restore | ✓ | `dp_config_save`, `dp_find` |
| `network/task_com` | — | — | `dp_read_into`, `dp_write_batch`, `dp_report_full`, `dp_refresh` |

Server side (for completeness): web API `/api/dp_read` (named,
reads live — including NVS/STATIC) and `/api/dp_write`; the UI "shadow" is
fed from the periodic `dp_report`s and cleared on every reconnect
("n.a." until fresh values arrive); the server fetches the NVS config points
once after connect by a named dp_read (`config_names` list).

---

## 5. UPGRADE GUIDE: defining a new datapoint (checklist)

### Case A — measurement/status value (RO, VOLATILE) — the most common, "free"

```text
1. One line in dp_list.def, in the matching thematic block:
   DP( Fon_New_Value, F32, RO, VOLATILE, 0, NAN, NAN, 0 )
   (default/min/max are meaningless for VOLATILE; deadband is only relevant
    if dp_report_changes is ever activated)
2. NO version bump. The position in the .def is free (outside the NVS block).
3. Write via DP_REF from EXACTLY ONE owner task; ≤4-byte scalar
   without a lock, STR/multi-field under dp_lock.
4. It appears automatically: in the periodic dp_report, in the full dp_read
   and in the server UI full table. Optionally add DP_META
   (unit/map) on the server side in server/static/index.html.
```

### Case B — configuration value (RW, NVS) — with migration consequences!

```text
1. Insert the line INSIDE the contiguous NVS block of dp_list.def
   (between Fon_Min_Pressure … Net_PS_Override), with a sensible
   default and min/max (the write validation!).
2. Increase DP_CFG_VERSION in datapoints.h by 1 — MANDATORY: the blob layout
   changes (even appending changes the size, and the load checks
   ver AND size).
3. Be aware: on the first boot of the update ALL NVS points are reset to
   their defaults (no migration); network.json re-seeds the
   network provisioning. Save adjusted values beforehand!
4. Does the value belong to a domain rule? -> extend dp_constraints_ok in
   datapoints.c (error code constraint_violation).
5. Connect the consumer (e.g. pump_task config_from_dps reads 1×/s).
6. Server side: WRITABLE list + DP_META in index.html if needed.
7. NOT contained in the periodic report — if the server should have it in
   the shadow after connect: add it to the config_names list in
   server/app.py.
```

### Case C — command point (RW, VOLATILE, "always reads 0")

```text
1. Line AFTER the NVS block (mind the comment!), min/max = valid
   command range:  DP( X_Command, U8, RW, VOLATILE, 0, 0.0f, 3.0f, 0 )
2. No version bump.
3. Choose the execution:
   a) POLLING by the owner task (pattern Fon_Fault_Ack): read in the
      cycle, act on ≠0, reset to 0 under dp_lock. Simple,
      latency = cycle.
   b) INTERCEPTION in task_com.cb_on_dp_write BEFORE the batch (pattern
      Network_Save/Log_Command): for side effects that must happen
      immediately or before/after the batch commit (persist, reboot) — REMOVE
      the value from the batch duplicate, otherwise it takes effect twice.
4. Add to WRITABLE on the server side; document the semantics as a comment
   in the .def AND as a meta hint in the UI.
```

### Common mistakes (from the project history)

- **NVS point outside the block** → does not end up in the blob or tears
  the region apart (compute takes min..max over the offsets!).
- **Version bump forgotten** → the old blob is loaded, the new fields
  carry random old bytes of their neighbour (the size check catches ONLY
  size changes; same size + changed order would go unnoticed —
  therefore: bump on EVERY layout change, including reordering).
- **Expecting RW VOLATILE semantics from before v4.18.2**: the batch now
  commits these fields individually — check the readback in the dp_write_result.
- Copying a **STR via DP_REF without a lock** (not atomic) — always dp_lock.
- **Wire formats**: U64 goes over the wire as a hex STRING ("%016llX",
  accepts decimal/hex via strtoull); BOOL requires a real JSON true/false
  (not a 0/1 number!); F32 write values are subject to the JCS float rule of the
  signature layer (the server sends whole-number floats as int — fix of an old bug).

---

## 6. Peculiarities & open points (recorded during this analysis)

1. `dp_report_changes` + `deadband` column: fully implemented,
   **currently without a caller** (the periodic full report covers everything).
   Candidate for the future: on-change between the full reports for
   BOOL/ENUM (report state changes immediately instead of up to 60 s latency in
   the slow grid).
2. `dp_refresh()` contains a historical TODO comment; in reality the
   monitor task fills the system metrics directly — only `System_Memory_Free`
   is still updated here (redundant with Min_Memory in the
   monitor: harmless, but could be unified).
3. The header refers to a `DATAPOINTS.md` that does not (any longer) exist
   in the repo — this document replaces it.
4. `dp_find` is a linear string comparison over 76 entries — fully
   sufficient for the call frequency (dp_write/named reads); with a
   later catalogue of >200 points a hash/sorted variant should be considered.
5. `WO` (write-only) is provided for in the type system but is not used by
   any point (and not filtered out by the read path — a WO point would
   still be readable today).
