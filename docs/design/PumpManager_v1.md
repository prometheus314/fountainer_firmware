# PumpManager — v2 (adapted to fountainer_firmware)

> Revised version of the generic v1. Main changes: **blocker
> sensor scaling** named (v1 assumes 0–10 bar, the installed sensor is 0–500 PSI!),
> configuration through the EXISTING `Fon_*` datapoints instead of a new
> config island, **protocol compatibility** (dp_state 0–5, `set_state
> On/Off/Auto/Manual` — the remote-control AUTO mode was missing from v1 entirely),
> hardware that does not exist (emergency stop, relay feedback) made optional,
> host testability mandatory, migration path from `fountain_controlling`.
> **Package 5 of 5** — requires packages 1–4; highest operational risk, hence last.

## 0. BLOCKER before implementation starts: clarify plant/sensor characteristics

Contradiction between v1 and the real hardware (`src/device/hal.c`):

```text
v1 assumption: pressure sensor 0–10 bar, system pressure ~5 bar,
               thresholds 4.70/5.10/3.40 bar, plausible voltage < 3.25 V
Real (hal.c):  0.5–4.5 V  ->  0–500 PSI  ≈  0–34.5 bar  (PSI_TO_BAR),
               ADS1115 PGA ±4.096 V; testbed currently measures ~0.05 bar (unpressurised)
```

To be clarified before the package starts (user input / measurement on the real plant):

1. Actual sensor type/range (0–10 bar OR 0–500 PSI?) — correct `hal.c` if
   necessary, or calibrate through the existing (so far unused!) DPs
   `Fon_Sensor_Offset`/`Fon_Sensor_Scale`.
2. Real pressure levels: closed / hand valve / tank valve / critical.
3. Adapt the `pressure_sensor_plausible()` limits to the real chain (sensor→ADS1115);
   a diagnostic value already exists: `Fon_Sensor_Voltage_mV` (<500 mV = broken wire).

All v1 numeric values (4.70/5.10/3.40, k factors, times) are therefore **configuration
start values**, not code constants.

## 1. Goal

Deterministic, fail-safe pump control (SSR) based on pressure, with an extended
state machine, demand classification, anomaly score and a complete
observation data model — as a replacement for `src/device/fountain_controlling.c`,
integrated into TaskManager (200 ms cycle), EventManager, logging and watchdog
(`WD_PUMP`, 1 s, critical).

The design principles of v1 remain: fail-safe (faults latch, SSR off, manual
acknowledgement), non-blocking, control/observation separated, cyclically safeguarded.

## 2. Protocol compatibility (NEW — not considered in v1)

Server, web UI and host tests expect the Fountain v2.2 vocabulary:

- `Fon_Current_State` as dp_state **0–5** (Init/Off/On/Auto/Manual/Fault, spec §5.2)
- Commands: `set_state On|Off|Auto|Manual`, `turn_on_duration`, `restart`
- Existing report points: `Fon_Current_Pressure`, `Fon_Relay_Output`,
  `Fon_Run_Time`, `Fon_Remaining_Time`, `Fon_Cycles_Total`, `Fon_Sensor_Voltage_mV`

Consequences:

1. **Mapping PM state → dp_state** (the report stays compatible):

```text
PM_INIT                          -> 0 Init
PM_IDLE/PRESSURE_DROP/LOCKOUT/
PM_RECOVERING (mode MANUAL)      -> 1 Off      (mode AUTO -> 3 Auto)
PM_STARTING/PM_RUNNING           -> 2 On
PM_MAINTENANCE                   -> 4 Manual
PM_FAULT                         -> 5 Fault
```

2. **Add an operating mode** (missing in v1): `PM_MODE_MANUAL` (remote control: the pump
   runs only on `set_state On`/`turn_on_duration`) vs. `PM_MODE_AUTO` (the state machine
   controls on pressure by itself). `set_state Auto/Manual` switches the mode —
   exactly today's `fountain_mode_set` semantics. v1's `PM_STATE_MANUAL` is renamed to
   `PM_MAINTENANCE` (maintenance mode) to resolve the collision.
3. **Fault acknowledgement through the protocol** instead of GPIO: `EVT_MANUAL_RESET` of v1
   becomes a command point `Fon_Fault_Ack` (U8, RW, VOLATILE, interception like
   `Network_Save`) — operable from the web UI. The `restart` command is kept
   (restart of the pump cycle).

## 3. Configuration through datapoints (replaces v1 §7 `pump_config_t` defaults)

Already present and NOW finally wired up (RW/NVS):

```text
Fon_Min_Pressure        -> pressure_on_bar
Fon_Max_Pressure        -> pressure_off_bar
Fon_Min_On_Time         -> min_pump_on
Fon_Max_On_Time         -> max_pump_runtime
Fon_Dry_Run_Detect_Time -> dry-run detection (stays!)
Fon_Dry_Run_Min_Rise    -> dry-run detection (stays!)
Fon_Alert_High_Pressure -> overpressure alert (stays)
Fon_Alert_Low_Pressure  -> critical_pressure (so far UNUSED -> now wired up)
Fon_Check_Valve_Timeout -> recovery timeout   (so far UNUSED -> wired up)
Fon_Pressure_Drop_Rate  -> pressure_drop_confirm (so far UNUSED -> wired up)
Fon_Sensor_Offset/Scale -> sensor calibration (so far UNUSED -> in hal/measure)
Fon_Report_Interval     -> time-series log rate (so far UNUSED -> package 3)
```

New in `dp_list.def` (RW/NVS → `DP_CFG_VERSION` bump; values = start values, to be fixed
after the characteristics are clarified, §0):

```text
Fon_Min_Off_Time (U16, s)      Fon_Filter_Alpha (F32)
Fon_Max_Starts_Per_Hour (U8)   Fon_Stable_Slope (F32, bar/s)
Fon_Hand_Min/Max_Pressure, Fon_Tank_Min/Max_Pressure (F32)  /* demand bands */
Fon_Hand/Tank/Unknown_Max_Duration (U16, min)
Fon_Flow_K_Hand, Fon_Flow_K_Tank (F32)                      /* calibration */
```

New RO/VOLATILE (observation; appear in the dp_report, no version bump):

```text
Fon_Pressure_Filtered, Fon_Pressure_Slope, Fon_Demand_State,
Fon_Anomaly_Score, Fon_Event_Duration, Fon_Event_Min_Pressure,
Fon_Est_Flow_L_Min, Fon_Est_Volume_L_Total, Fon_Fault_Code,
Fon_Starts_Per_Hour
```

Web UI: new DPs appear automatically in the full table; add the `DP_META` units and
the `WRITABLE` list on the server side (plan for a small UI part).

## 4. State machine (taken over from v1, three adaptations)

The v1 states PRESSURE_DROP/STARTING/RUNNING/RECOVERING/LOCKOUT/FAULT + fault latch
are taken over — they generalise today's state machine cleanly. Adaptations:

1. `PM_STATE_MANUAL` → `PM_MAINTENANCE` (see §2); in addition mode AUTO/MANUAL
   orthogonal to the state (today's semantics: MANUAL starts only on command,
   but uses the same protection paths Min-On/Max-On/Dry-Run/Critical).
2. **Keep dry-run detection** (missing in v1!): no pressure rise of
   `Fon_Dry_Run_Min_Rise` within `Fon_Dry_Run_Detect_Time` after start → FAULT
   (`PM_FAULT_DRY_RUN`). This is the most important well protection of the existing
   code and already host-tested.
3. Make non-existent hardware optional: `emergency_stop`, `relay_feedback`,
   reset button → behind `#ifdef PM_HAVE_ESTOP` etc., disabled on the testbed;
   acknowledgement through `Fon_Fault_Ack` (§2.3).

Fault codes: v1 list + `PM_FAULT_DRY_RUN`; `PM_FAULT_RELAY_FEEDBACK_MISMATCH`
only under `#ifdef`.

## 5. Measurement/task architecture (adapted to the existing code)

- **Measurement rate prerequisite:** today `task_measure` measures every 5 s — the PumpManager
  needs 5 Hz pressure (200 ms cycle, 3 s drop confirmation). Implementation: pressure path
  (`hal_pressure_read` + EMA/slope) in the 200 ms `TM_TASK_PUMP` cycle; the
  chip temperature stays in the 5 s `TM_TASK_MEASURE`. ADS1115 single-shot (~10 ms) and
  I2C load are uncritical; **measure the power-LOW impact** (watch the chip temperature DP;
  expectation: negligible, modem sleep dominates).
- Ring buffer for statistics: v1 (5 Hz × 300 s ≈ 18 KB) is fine — static, the RAM budget fits
  (>180 KB free).
- The SSR stays behind `hal_relay_set()` (LEDC); the "RelayDriver" requirements of v1
  (defined off state at boot) are already met by `hal.c`.
- Watchdog: `WD_PUMP` heartbeat AFTER a complete cycle (inputs→state machine→
  output→queues); if it is missing → safety: SSR off through a central function, then reboot
  (channel configuration in package 4).

## 6. Logging (mapped to package 3, replaces v1 §17 CSV/SD)

- **Time series:** 1 Hz records (`LOG_EVT_PM_SAMPLE`, args: p_filt(mbar), slope,
  state|demand, score) into the RAM ring; rate through `Fon_Report_Interval`.
- **Event summary:** at the end of an event one INFO record (`LOG_EVT_PM_EVENT`: duration,
  min/plateau/end pressure, volume, max_score, classification).
- **Faults:** ERROR records → flash tier (persistent), incl. fault_code, state,
  pressure, runtime.
- `manual_label` of v1 → RW DP `Fon_Event_Label` (U8, VOLATILE): server/UI can classify
  the last event afterwards (0=unknown … 7=maintenance) — valuable
  for later evaluation; the label goes into the event record.

## 7. Volume/flow estimation (taken over from v1, made more precise)

Calibrated model `Q = k·sqrt(Δp)` as the primary path (`Fon_Flow_K_Hand/Tank`,
determined by bucket measurement, take over the procedure from v1 §19); orifice formula only
as a fallback. Without calibration (k=0) flow/volume are reported as 0 — no
false precision.

## 8. Host testability & migration (MANDATORY, replaces v1 §23)

`fountain_controlling.c` is host-tested (`test/host/`, mock HAL) — the
PumpManager MUST keep this property: `pump_manager_update()` stays free
of I/O (v1 already meets this).

```text
1. Clarify characteristics (§0) — BLOCKER.
2. Extend dp_list.def (DP_CFG_VERSION bump), update UI/DP_META.
3. Implement pump_manager.[ch] in src/device/pump_manager/ (pure state machine).
4. Port + extend the host test suite: all v1 test cases (normal + fault)
   PLUS dry run, AUTO/MANUAL mode, set_state/turn_on_duration mapping,
   fault ack — table v1 §22 as the basis.
5. Integration: TM_TASK_PUMP (200 ms), events, logging, WD_PUMP;
   fountain_controlling stays in parallel (compile flag PM_USE_LEGACY) until acceptance.
6. Rollout BUNDLED with the logstore USB milestone (package 3): one-time
   USB flash (new partition table + PumpManager), then OTA-only again.
7. Live acceptance on the unpressurised testbed: IDLE/sensor diagnostics/fault paths;
   pressure scenarios by host simulation; real demand calibration on the plant.
8. After acceptance: remove fountain_controlling, move the host tests.
```

## 9. Acceptance criteria

- All host tests green (old + new, incl. dry run and mode mapping).
- Web UI/server operable unchanged: `set_state` buttons, `Fon_Current_State`
  0–5, `turn_on_duration`, `restart`; new observation DPs in the full table.
- Faults latch, SSR off, `Fon_Fault_Ack` acknowledges only with a plausible sensor
  and sufficient pressure.
- Cycling protection (`Fon_Max_Starts_Per_Hour`) and event duration limits effective
  (LEAK_SUSPECT classification in the log).
- `WD_PUMP` verified (artificial cycle block → SSR off + reboot).
- No regression: Min-On/Min-Off/Max-Runtime/Dry-Run behave
  at least as today (reference: existing host tests).
