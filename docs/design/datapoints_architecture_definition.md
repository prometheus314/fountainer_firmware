# Datapoint system v2 — project-optimised version for fountainer_firmware

> Revision of the generic v2 definition after checking it against the real
> state (firmware v4.24.0, 78 datapoints, DP_CFG_VERSION 7; analysis of the
> current state in fountainer_firmware/datapoints_upgrade.md). Core finding:
> **about half of the target architecture ALREADY EXISTS** (object directory,
> RAM image union, flash descriptors, all-or-nothing batch, central constraints,
> system publisher, event-based network values). For a single-device project
> with 78 points, the original plan would trigger a months-long API big bang
> to solve mostly problems this project does not have.
> This version keeps the three ideas with real benefit and discards the
> rest, with reasons.

---

## 0. Review result in one table

| v2 building block | Current state in the project | Verdict |
|---|---|---|
| Object directory: union RAM image, `offsetof` offsets, const descriptors in flash, "size lives in the type" | **present, identical** (dp_store_t/dp_image_t/g_dp[]) | ✔ done |
| Batch write all-or-nothing on a snapshot + central cross-field constraints | **present** (dp_write_batch + dp_constraints_ok, incl. pbPersisted feedback) | ✔ done |
| System publisher (uptime/heap/temp/RSSI cyclic; WLAN/IP event-based through the WIFI/IP events) | **present**: main_monitor_cycle (5 s) + wlan_com event handlers mirror GOT_IP/disconnect directly | ✔ done |
| Name-based protocol binding with lookup → descriptor | **present** (dp_find, dp_read_into/dp_write_batch) | ✔ done |
| Single source of truth without double maintenance | **present** — as an X-macro (dp_list.def) instead of JSON; the compiler itself is the type/symbol validator | ✔ done (different form, see §2) |
| **Hard build validation** (contiguity, uniqueness, rule classes) | MISSING — the NVS contiguity rule and the version bump are a pure comment convention (a real class of errors!) | ➜ **adopt, as a lint instead of a generator** (§2) |
| **Persistence per datapoint instead of a layout blob** | MISSING — today EVERY layout change discards the entire configuration (no-migration reseed; three bumps within a single week, calibrated values are lost) | ➜ **adopt** — most valuable point of the plan (§3) |
| Meta export for server/UI | MISSING — DP_META/WRITABLE in index.html are maintained by hand (risk of drift, happened several times) | ➜ **adopt** (§4) |
| `self_clear` command flag | The pattern exists hand-written (Fon_Fault_Ack polling resets to 0; Network_Save/Log_Command by interception) | ➜ **adopt optionally** (§5) |
| Stable 16-bit IDs in the protocol, group ranges of 1000s/10000s | The protocol (Fountain v2.2) is NAME-based; server+UI are built entirely on it; 78 points, 1 device | ✘ discard — IDs ONLY as NVS keys (§3), not on the wire |
| Writer masks + dp_set_*_ex permission check at runtime | Write protection is solved ARCHITECTURALLY: protocol writes go through dp_write_batch without exception (rejects RO), internal writes follow the documented single-writer principle via DP_REF (1 instruction, host-tested) | ✘ discard (§6) |
| Public dp_get_*/dp_set_* API as the only access path | Collides with the deliberate DP_REF fast path (pump task mirrors ~20 values every 200 ms) | ✘ discard (§6) |
| dp_value_t union, status code enum, I64, binary search | No need without a new API; I64 unused; 78 points → linear search is demonstrably sufficient | ✘ discard |
| 7-phase migration incl. "remove DP_REF accesses" | Big-bang risk without a pressing problem | ✘ replaced by 3 stages (§7) |

---

## 1. Guiding decision: evolution instead of a rebuild

The existing system is no longer a "non-optimal legacy system" — it already
implements the core ideas of the v2 target architecture and is backed by 49 host
tests, live operation and the analysis in datapoints_upgrade.md. The
X-macro source stays the single source of truth: it produces the enum, image,
descriptors and defaults without a generator toolchain, and the C compiler
validates symbols/types for free. A JSON+generator rebuild would replace these
compile-time guarantees with home-made ones.

What the compiler CANNOT check is handled by a lean lint script (§2).

---

## 2. Stage 1 — build lint over dp_list.def (the plan's hard validation, without a generator)

New pre-script `tools/lint_datapoints.py`, hooked in like
`ensure_network_json.py` in platformio.ini (`extra_scripts = pre:`), aborts
the build on a rule violation. It checks exactly the class of errors that
exists only as a comment today:

```text
L1  Names unique; only [A-Za-z0-9_]; length sensibly limited
L2  NVS points form ONE contiguous block (no VOLATILE/STATIC
    in between) — today the most dangerous silent trap
L3  Command points (RW+VOLATILE) come AFTER the NVS block
L4  min <= max (where not NAN); default within min/max (NVS points);
    deadband >= 0 and only for numeric types
L5  Class rules of the plan, mapped to our columns:
      RO  + NVS      -> only Backup_* allowed (system writer)
      RW  + VOLATILE -> command point (must satisfy L3)
      STATIC         -> never RW
L6  DP_CFG_VERSION guard: SHA of the NVS block layout (names+types in
    order) is compared against a checked-in file
    (src/components/datapoints/nvs_layout.hash); layout
    changed without hash update AND version bump -> build ERROR.
    (Kills "forgot the bump" — incl. the case of equal blob size,
    which the runtime size check does NOT catch.)
```

Effort: ~150 lines of Python, no firmware code, immediate protection.
(After stage 2, L6 is dropped without replacement because the blob layout disappears.)

---

## 3. Stage 2 — persistence per datapoint (solves the reseed pain)

**Problem today:** a single new config field ⇒ version bump ⇒ the
ENTIRE configuration falls back to defaults (WLAN provisioning rescues
network.json, but calibration/limit values are gone). This is the only
structural weakness of the existing code — and exactly recommendation §8.2/8.3
of the plan.

**Adaptation to our project:** NVS keys are limited to 15 characters —
our names (e.g. `Fon_Dry_Run_Detect_Time`) do not fit. Therefore
dp_list.def gets an **ID column ONLY for NVS points** (u16, stable, never
reused — the only place where the plan's IDs are really
useful):

```c
/*  name              type acc per   id    default min  max   deadband */
DP( Fon_Min_Pressure, F32, RW, NVS,  101,  2.0f,   0.0f,10.0f, 0 )
...                                  ^^^ new; VOLATILE/STATIC: 0
```

- NVS key = `"d101"` (4–6 characters, always valid); the namespace stays "dp".
- Loading at boot: read the key for each NVS descriptor; if it is missing → default;
  type size does not match or value violates min/max → default (plan §8.3).
  Unknown keys are ignored (removed points).
- Writing: dp_config_save persists only CHANGED points (memcmp against
  an NVS shadow state or a dirty set from dp_write_batch) — less
  flash wear than today's whole blob anyway.
- **One-time migration:** on the first boot of the new version the old
  blob (if ver==7 and the size matches) is still loaded and immediately
  written back key-based; then the blob and the "ver" key are deleted. From then on: **schema
  changes without any loss of configuration**, DP_CFG_VERSION and the
  contiguity rule (L2/L3/L6) are dropped without replacement — the position of the
  points in dp_list.def becomes free as well.
- The lint then checks instead: IDs unique, 1..65534, never reused
  (deleted IDs go into a `retired_ids` list in the lint script).

Effort: ~120 lines in datapoints.c (rework load/save), one .def column,
host-relevant logic stays untouched (pump_manager/link_score are pure).
Rollout by OTA; the migration is backward-safe (failure ⇒ defaults
⇒ network.json seed — today's state, never worse).

---

## 4. Stage 3 — meta export for server/UI (against the hand-maintenance drift)

The plan generates `datapoints_meta.json` from JSON; we generate it from
the .def. For this the .def is extended by two OPTIONAL comment annotations per
line (stays pure C, the X-macro ignores comments):

```c
DP( Fon_Current_Pressure, F32, RO, VOLATILE, 0, 0, NAN, NAN, 0.05f ) /*@ unit=bar dec=2 */
DP( Fon_Demand_State,     ENUM,RO, VOLATILE, 0, 0, NAN, NAN, 0 )     /*@ map=demand */
```

`tools/lint_datapoints.py` (the same script) exports
`fountainer_server/server/datapoints_meta.json` from it: name, type, access,
persist, unit/dec/map hint, writable (= access RW). index.html loads the
file instead of the hand-maintained `DP_META`/`WRITABLE` constants (the map
value lists such as demand/fault stay as named tables in the JS).
UI and firmware can then no longer drift apart — the class of
errors "new DP without unit/writable entry" disappears.

---

## 5. Optional — `self_clear` as a descriptor flag

The plan detail with a good cost/benefit ratio: command points today carry
their "always reads 0" behaviour as a hand-written pattern (the pump task
resets Fon_Fault_Ack/… itself; Network_Save/Log_Command via
interception). A `SELFCLEAR` flag (new column or @ annotation) lets
dp_write_batch zero the point automatically after the commit publish — the
consumers then read a latched copy through the existing
EVT_DP_WRITTEN path or their polling as before, without reset code of their own.
Implement only if more command points are added; for the existing
four the rework alone is not worth it.

---

## 6. Deliberately DISCARDED (with reasons based on the current state)

1. **IDs on the wire / group ranges / dp_find_by_id as the primary path**:
   the Fountain v2.2 protocol, the server shadow, the UI full table, the
   config_names list and the log evaluation are name-based and proven in
   live operation. A parallel ID path doubles the test surface without measurable gain
   (frames have not been a bottleneck since the 64 K max_size fix; the log RECORDS
   have long used numeric event_ids where compactness counts).
2. **Writer masks + mandatory dp_set_*_ex API**: solves a problem
   ("internal code writes foreign points") that is prevented by architecture:
   there is EXACTLY ONE protocol write path (dp_write_batch, checks
   access/min/max/constraints — plan §7.4 checks 1–8 are already
   implemented there, except for the writer stage), and internally the
   documented single-writer principle applies (access map in
   datapoints_upgrade.md §4.7). The rework would touch ~10 modules, the 200 ms
   control loop and 49 host tests — for a class of errors that has never
   occurred in the entire project history. The DP_REF fast path
   stays the official internal interface (the plan §23 recommendation is
   hereby deliberately overruled and documented).
3. **I64, dp_value_t union, status code enum, binary search**: no need
   with 78 points/the current API; "WO" access exists in the type system and
   stays unused (known finding) — it is NOT extended but removed when the
   opportunity arises.
4. **JSON source file + code generator**: the X-macro stays (reasons in §1). The
   lint script takes over the generator's VALIDATION, the compiler the
   generator's GENERATION.

---

## 7. Placement in the event architecture

The v2 plan has no event system; the project has one (EventManager,
package 1) with a deliberate boundary that also applies to datapoints
and is laid down here:

```text
Datapoint image    = STATE     (current values; distribution: DP_REF,
                                dp_report, data_store observer)
Events             = MESSAGES  (something HAPPENED; never value transport,
                                never commands)
```

Concrete points of contact, all already implemented:
- `EVT_DP_WRITTEN` is published after every successful protocol batch
  (count as payload) → the logging bridge creates the DEBUG record; modules
  that want to react to config changes subscribe to THAT instead of
  polling (the pump task deliberately keeps reading its config 1×/s — cheap
  and deterministic; do not rework).
- The "event-based system data" from plan §15.5 are exactly the
  existing wlan_com handlers (GOT_IP → Network_* mirror under dp_lock).
- Command points trigger their EFFECT through interception (Network_Save/
  Log_Command in task_com) or owner polling (Fon_Fault_Ack) — NOT
  through events; the events report the result (EVT_NETWORK_CONFIG_SAVED/
  RESTORED, EVT_PUMP_FAULT_CLEARED).
- Open, sensible addition from plan §24: `dp_report_changes()` is
  implemented but has no caller. Activating it in fp_task between the
  periodic full reports would report BOOL/ENUM state changes (pump on/off,
  fault, demand) IMMEDIATELY instead of delayed by up to 60 s in the slow grid —
  the deadband column would take effect for the first time. Candidate for stage 1½,
  a ~20-line change (fill_snapshot path + fp_task grid).

---

## 8. Implementation order (replaces plan §19/§26)

```text
Stage 1   Lint script (L1–L6) + CI in the build        [no firmware risk]
Stage 1½  Activate dp_report_changes in fp_task        [immediate state changes]
Stage 2   ID column + key-based NVS persistence
          with one-time blob migration                  [ends the reseed pain]
Stage 3   Meta export -> server/UI reads generated
          datapoints_meta.json                          [ends the UI drift]
Optional  self_clear flag, remove WO access
Per stage: host tests + signed WLAN OTA + live verification (established).
```

Not included and not planned: API rework of the modules, wire IDs,
writer masks, JSON generator — see §6.
