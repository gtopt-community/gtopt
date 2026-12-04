# gtopt_opsim — operation simulator (1–15 min redispatch line)

`gtopt_opsim` is a closed-loop "SCADA emulator".  A power system runs
in time and drives a dispatch engine through the interface a real
SCADA/EMS would use: a measured snapshot goes in; set points,
regulation bands and prices come out.

It is the field side (layer B) of the sub-hourly dispatch line.  The
engine (layer A: look-ahead SCED at 1–15 min and the 1-min AGC) is
[`gtopt_sced`](gtopt_sced.md).

By default nothing in the package opens a network connection or
listens on a socket: snapshots, results and replays are in-memory
objects or local files.  With `scada.transport = iec104` or `dnp3`
(§9) the measurements and set points cross a real telecontrol protocol
over TCP; the in-process mock station then listens on localhost only.

## Contents

1. [Quick start](#1-quick-start)
2. [The loop](#2-the-loop)
3. [Physics and truth processes](#3-physics-and-truth-processes)
4. [Engine interface and adapters](#4-engine-interface-and-adapters)
5. [Scenario file](#5-scenario-file)
6. [Events DSL](#6-events-dsl)
7. [Replay mode](#7-replay-mode)
8. [Metrics and outputs](#8-metrics-and-outputs)
9. [SCADA telemetry transports: IEC 60870-5-104 and DNP3](#9-scada-telemetry-transports-iec-60870-5-104-and-dnp3)
10. [Design choice: own physics vs co-simulation tools](#10-design-choice-own-physics-vs-co-simulation-tools)
11. [Tests](#11-tests)
12. [Limitations and next steps](#12-limitations-and-next-steps)
13. [References](#13-references)

## 1. Quick start

```bash
gtopt_opsim example -o scenario.json       # 3-bus example (units of cases/sced_3b_solar)
gtopt_opsim run scenario.json -o out/      # 1 h, 4-s physics, 5-min stub engine
gtopt_opsim run scenario.json -o out1/ --set engine.period_s=60   # 1-min engine
gtopt_opsim run scenario.json -o out2/ --set agc.allocation=engine \
    --set 'events=["10m engine_outage duration=900"]' --set engine.fallback=participation
# real engine (needs gtopt_sced and the compiled gtopt); demands matched
# and commitment to the case's forecasts and upstream schedule
gtopt_opsim example --match-case -o scenario_case.json
gtopt_opsim run scenario_case.json -o out3/ --engine sced \
    --sced-case cases/sced_3b_solar/sced_3b_solar.json \
    --sced-upstream up/ --sced-solve-upstream \
    --set options.start_s=23400
```

`run` writes the Parquet logs, `summary.json`, and `report.md`
(also printed unless `-q`).  Exit codes: 0 done, 1 invalid scenario or
engine set-up, 2 usage.  Every scenario value can be overridden with
`--set section.key=value`; the value is parsed as JSON when it can be,
and list items are addressed by index (`units.0.pmax=210`).

`gtopt_opsim run SCENARIO -o OUT` options:

| Option | Meaning |
|--------|---------|
| `-o`, `--out DIR` | Output directory (required) |
| `--set KEY=VALUE` | Override a scenario value (repeatable) |
| `--seed N` | Override `options.seed` |
| `--engine {merit,participation,sced}` | Override `engine.kind` |
| `--sced-case JSON` | gtopt case of the `sced` engine |
| `--sced-upstream DIR` | Solved upstream output directory |
| `--sced-solve-upstream` | Solve the upstream case into `--sced-upstream` first |
| `--sced-interval MIN` | SCED interval [min] |
| `--sced-horizon N` | SCED intervals per window |
| `--sced-gen-mw {telemetry,consistent,none}` | Measured outputs sent as the window's initial power |
| `--gtopt BIN` | gtopt binary (default: `GTOPT_BIN` / `PATH`) |
| `-q`, `--quiet` | No report on stdout |

`gtopt_opsim example [-o FILE] [--match-case]` writes an example
scenario (to stdout by default); `--match-case` takes the demands and
initial commitment of `cases/sced_3b_solar` (for `--engine sced`).

## 2. The loop

Per simulation step `t` (`options.step_s`, default 4 s):

1. **Events** due at `t`: trips, restores, derates, line trips, load
   steps, engine outages, SCADA freezes.
2. **Truth**: the actual demand and the available renewable power.
3. **SCADA** records the truth.  Every measurement goes through the
   emulated chain (latency, noise, drop-outs) and then through the
   telemetry transport (`scada.transport`, §9: in memory by default,
   IEC 104 or DNP3 over TCP).
4. **Engine call** when due (every `engine.period_s`: 1, 5, or 15 min):
   - a snapshot of the *measured* state goes through the deadline
     adapter.  The values are aged by the SCADA latency and carry noise.
   - the result is applied `latency` later.
   - a miss (exception, non-optimal status, latency above `deadline_s`,
     engine outage) applies the fallback:
     - `hold`: keep the last set points;
     - `participation`: participation factors move the units by the
       forecast net-load change (the RTMD-like fallback in §7.2 of the
       design doc).
   - `call_on_trip` adds a contingency call once SCADA reports a trip.
5. **Base points**:
   - `base_profile = ramp`: ramp from the present base to the new set
     point over the period.  This is the ramping base point of RTD /
     SCED instructions.
   - `step`: jump to the new set point.
6. **AGC** every `agc.cycle_s` (default 4 s):
   - ACE from the measured frequency;
   - a PI controller on the low-pass filtered ACE, with anti-windup
     when the bands are exhausted;
   - the request is allocated inside the regulation bands by one of
     - `participation`: pro rata to the participation factors;
     - `economic`: merit order of the marginal cost net of the last
       price;
     - `engine`: the engine's 1-min AGC, called every
       `agc.engine_period_s` through the same adapter.  A miss falls
       back to the participation factors.
7. **Physics**: the step is logged, and the units, governors and
   frequency advance to `t + step`.

Runs are deterministic for a given `options.seed`.  Every random
stream (each truth series, the SCADA noise) is keyed by
`(seed, name)`, so adding a series leaves the others unchanged.
`engine.latency = measured` uses the wall clock instead of the fixed
`latency_s`; that run is then only as reproducible as the engine's
timing.

## 3. Physics and truth processes

Aggregated single-area load–frequency model (Kundur ch. 11 [2]; Bevrani
[3]); the centre-of-inertia frequency deviation `Δf` obeys

```
2 H S / f0 · dΔf/dt = P_gen − P_load · (1 + D · Δf / f0)
```

with `H` = `system.inertia_s` on `S` = `system.base_mva` (default: the
synchronous units' `pmax`; inverter-based units add no inertia) and
`D` = `system.load_damping`.

| Element | Model | Options |
|---|---|---|
| Primary control | droop governor per unit, `T_g dg/dt = −pmax/(R f0)·db(Δf) − g`, limited to the headroom | `droop`, `deadband_hz`, `governor_s` |
| Set-point following | transport delay → first-order lag → ramp limit [MW/min] | `delay_s`, `lag_s`, `ramp_up/down` |
| Variable renewables | output = min(available, curtailment cap); no governor | `profile` |
| AGC | PI on filtered ACE, bands from the engine | `agc.*` |
| UFLS | sheds `ufls_fraction` of load per stage (≥ 1 s apart, ≤ 50 %) below `ufls_hz` | `system.ufls_hz` (off by default) |
| Network check | DC power flow (PTDF, first bus = slack) on the actual injections; line trips change the topology; islanding is flagged | `network.check = dc` |

The frequency and the governors integrate on `options.substep_s`
(default 0.1 s; semi-implicit Euler).  The set points move once per
step.

The frequency bias `B` defaults to `−β/10` MW/0.1 Hz, with `β` the
natural frequency response at t = 0 (governors plus load damping);
`system.bias_mw_per_0p1hz` overrides it.  ACE is computed as
`−10 B Δf` (one isolated area, no interchange).  The sign is that of
the engine: > 0 means over-generation.

Truth of each demand and renewable:

```
truth(t) = max(0, forecast(t) · shock(t) + z(t) · (sigma_mw + sigma_rel · forecast(t)))
```

- `forecast(t)` is the profile the engine also sees: `constant`,
  `points` (linear or hold), `solar` (half-sine between sunrise and
  sunset) or `daily` (cosine around a mean);
- `shock(t)` holds truth-only multiplicative events, such as a cloud
  passage with 60-s edges;
- `z(t)` is a unit-variance AR(1) process on a 1-minute clock
  (`phi_per_min`), the usual first-order model of short-term forecast
  errors.

## 4. Engine interface and adapters

The engine boundary:

- **`EngineSnapshot`** (input) holds, at one time stamp:
  - `minute` (the engine's clock: `(options.start_s + t)/60`);
  - `demand`, `gen_avail`, `gen_mw`, `status`, `ace`, `frequency_hz`,
    `line_status`;
  - forecasts over `engine.horizon_s`;
  - for `regulate()`: `need_mw`, the base points and bands, and the
    last prices.

  `to_sced()` returns the engine's `gtopt_sced.snapshot.Snapshot`, or
  its JSON dict when `gtopt_sced` is absent.
- **`EngineResult`** (output) carries:
  - `setpoints` [MW] (for a renewable, the curtailment cap: `pmax`
    means not curtailed);
  - `reg_up` / `reg_down` [MW] and `prices` [$/MWh per bus];
  - `pf` (participation factors) and `regulation` (AGC moves);
  - `status`.
- **`DispatchEngine`** protocol: `dispatch(snapshot)` and
  `regulate(snapshot)`.
- **`EngineAdapter`** calls the engine under the deadline, never
  raises, and records every call (wall time, latency, miss, error).

Engines:

| `engine.kind` | What | Notes |
|---|---|---|
| `merit` (default) | stub look-ahead economic dispatch: lambda iteration on quadratic costs, ramp limits over the period, regulation headroom kept, net-load target biased by the measured ACE (`ace_correction`; optional `persist` forecast correction), renewables curtailed at minimum generation | no solver; deterministic |
| `participation` | stub: participation-factor redispatch of the forecast net-load change | also the `participation` fallback |
| `sced` | `gtopt_opsim.sced_engine.ScedEngine` → `gtopt_sced.sced.ScedEngine.dispatch(minute, Snapshot)` (rolling SCED, one gtopt LP per window) and `gtopt_sced.agc.units_from_dispatch` + `allocate` (1-min AGC) | unit / demand / bus names = case names; `band_source = engine / scenario / min`; `send_offers` passes marginal costs as offers; `gen_mw_mode` (CLI `--sced-gen-mw`) |

`gen_mw_mode` chooses the measured outputs sent as the window's initial
power: `telemetry` (every unit), `consistent` (default: renewables and
the units the previous optimal window had on) or `none`.  The engine
pins each unit's status to the upstream schedule; a unit pinned off but
still running in the simulation, sent with its telemetry, cannot reach
0 MW inside its ramp limit and the window LP is infeasible.  Likewise
the scenario's loads must be close to the case's forecasts (`example
--match-case`): the window has no over-generation slack, so a pinned-on
unit that cannot ramp down to a much lower forecast makes it
infeasible.  A unit the simulation runs but the engine's schedule has
off is invisible to the engine under `consistent`: its output becomes
a standing over-generation that only AGC can absorb, so the simulated
commitment must match the upstream one (`--match-case` starts with the
CCGT off, as the case's morning schedule).  A failed window is a miss
and the simulator's fallback applies.

Any object with `name`, `dispatch()` and `regulate()` can be passed to
`Simulator(scenario, engine)`.

## 5. Scenario file

JSON; unknown keys are errors.  `gtopt_opsim example` prints a complete
one.

| Section / key | Default | Meaning |
|---|---|---|
| `options.step_s` / `substep_s` | 4 / 0.1 | physics + logging step; frequency / governor integration step [s] |
| `options.duration_s` / `start_s` | 3600 / 0 | simulated time; time of day of t = 0 [s] |
| `options.seed` | 0 | random streams |
| `options.log_units` / `log_every` | true / 1 | per-unit rows; write every n-th step |
| `system.f0_hz`, `inertia_s`, `base_mva`, `load_damping` | 50, 5, Σ pmax (sync), 1 | swing equation |
| `system.bias_mw_per_0p1hz` | −β/10 | frequency bias B (< 0) |
| `system.epsilon1_hz` / `epsilon10_hz` | 0.02 / 0.0063 | CPS1/BAAL and CPS2-like bounds |
| `system.ufls_hz` / `ufls_fraction` / `voll` | off / 0.05 / 1000 | load shedding |
| `scada.latency_s` | 2 | age of the measured values |
| `scada.noise_mw` / `noise_rel` / `noise_hz` | 0 | Gaussian measurement noise |
| `scada.dropout` | 0 | probability a value is stale |
| `scada.transport` | emulated | `emulated` / `iec104` / `dnp3` (§9) |
| `scada.iec104` / `scada.dnp3` | {} | protocol options and point map (§9) |
| `agc.enabled`, `cycle_s`, `allocation` | true, 4, participation | AGC loop (`participation` / `economic` / `engine`) |
| `agc.kp` / `ki` / `filter_s` / `engine_period_s` | 0.3 / 0.01 / 8 / 60 | PI gains, ACE filter, engine AGC period |
| `engine.kind` / `period_s` / `deadline_s` | merit / 300 / 60 | engine and call cadence |
| `engine.latency` / `latency_s` | fixed / 1 | `fixed` (deterministic) or `measured` |
| `engine.fallback` / `base_profile` | hold / ramp | miss handling; base point trajectory |
| `engine.horizon_s` / `forecast_correction` | 3600 / none | forecast look-ahead; stub `persist` correction |
| `engine.ace_correction` | true | stub: subtract the measured ACE from the net-load target |
| `engine.reserve_headroom` / `call_on_trip` | true / true | stub keeps bands free; contingency call |
| `units[]` | — | `name`, `bus`, `pmin`, `pmax`, `ramp_up/down` [MW/min], `cost` `[a, b, c]` (\$/h, \$/MWh, \$/MW²h), `online`, `p0`, `droop`, `deadband_hz`, `governor_s`, `delay_s`, `lag_s`, `agc`, `pf`, `reg_up/down`, `profile` (renewables) |
| `demands[]` | — | `name`, `bus`, `profile` |
| `profiles{}` | — | `kind`, `value`, `points`, `interpolation`, `peak`, `sunrise_h`, `sunset_h`, `base`, `peak_h`, `error{sigma_mw, sigma_rel, phi_per_min}`, `shocks` |
| `network` | check none | `check` (`none` / `dc`), `buses`, `lines[]{name, bus_a, bus_b, reactance, rating}` |
| `events[]` | — | §6 |
| `replay` | — | §7 |

Initial state: units with `p0` keep it.  The others share the net load
in merit order, so the run starts balanced at `f0`.

## 6. Events DSL

`"<time> <action> [<target>] [key=value ...]"`.  Time is seconds
(`600`, `600s`), minutes (`10m`, `10min`), hours (`1h`), or `mm:ss` /
`hh:mm:ss`.  The equivalent dict form is
`{"t": 600, "action": "trip", "target": "ccgt"}`.

| Action | Effect |
|---|---|
| `trip <unit>` | output to zero at once (governors and AGC of the others respond; contingency engine call) |
| `restore <unit>` | back online at `pmin` |
| `derate <unit> pmax=<MW>` | new `pmax`, also declared to the engine |
| `line_trip <line>` / `line_restore <line>` | topology change (needs `network.check = dc`) |
| `load_step <demand> mw=<MW>` | truth step the forecast does not know |
| `engine_outage duration=<s>` | every engine call fails (fallback) |
| `scada_freeze duration=<s>` | every measurement is stale |

## 7. Replay mode

`"replay": {"path": "truth.csv", "interpolation": "linear", "time_unit": "s"}`
replaces the synthetic truth with recorded series.  The records are
long-form and time-sorted:

```
time_s,kind,name,value       (time_unit = min: minute,kind,name,value)
0,demand,d2,118.4
0,renewable,solar,35.0       (alias gen_avail: the gtopt_sced stream kind)
```

Supported inputs:

- `.csv` and `.csv.gz` are streamed: the source reads ahead only as
  far as the requested time needs.
- `.parquet` is read whole.
- `ReplaySource.from_lines()` takes any iterable of CSV lines, such as
  a pipe or `sys.stdin`.

Profiles stay the forecast.  A series without a profile is forecast by
persistence.  A relative path resolves next to the scenario file.

## 8. Metrics and outputs

| File | Rows |
|---|---|
| `system.parquet` | per step: frequency, `df_hz`, `df_min_hz`, ACE, filtered ACE, AGC need, regulation deployed and bands, governor MW, demand, shed, generation, base total, renewable available / output / curtailed, cost rate, imbalance, ramp-limited units, ramp shortfall |
| `units.parquet` | per step and unit: output, base point, regulation, governor, online, ramp-limited, shortfall |
| `engine.parquet` | per call: kind, status, wall time, latency, deadline, miss, fallback, apply time, mean price, error |
| `lines.parquet` | per step and line (DC check): flow, rating, in service, islanded, overload |
| `events.parquet` | applied events |
| `telemetry.parquet` | with a protocol transport, per failed read or not-applied set point: time, operation, status, units, reconnects, last error |
| `summary.json` / `report.md` | the metrics |

The metrics follow NERC BAL-001-2 / BAL-002-3 [1].  The single area is
the interconnection, so `B_S = B`.

- **CPS1** = `(2 − CF)·100 %`, where
  `CF = mean_minutes[(ACE_m/(−10B))·ΔF_m] / ε1²` over clock-minute
  averages.  A result ≥ 100 % passes.
- **CPS2-like**: the share of 10-min periods with
  `|ACE_10| ≤ L10 = 1.65 ε10 √((−10B)(−10B_S))`.  This is the CPS2 of
  the retired BAL-001-0, kept as a diagnostic.
- **BAAL**: per clock minute,
  `BAAL_high = −10B (FTL_high − FS)² / (FA − FS)` with
  `FTL = FS ± 3 ε1`, and the symmetric low limit.  The summary reports
  the exceedance minutes and the longest run; a run of more than 30
  minutes is a violation.
- **Disturbance recovery** (BAL-002 style), per unit trip: the time
  for ACE to return to `min(0, ACE_pre)`, against 15 minutes; the
  frequency nadir is reported too.
- **Other metrics**:
  - production cost, including shed load at VOLL;
  - energy balance and curtailment;
  - ramp shortfall: the MWh the ramp limits left between command and
    output;
  - regulation and governor deployment, and how often the bands
    saturated;
  - engine wall time (mean / p95 / max) against the deadline, misses
    and fallbacks;
  - DC overload MWh and islanded steps;
  - with a protocol transport, the link counters (`telemetry`: reads,
    failed reads, set points sent / rejected / failed, reconnects,
    protocol errors, last error).

Example (built-in scenario, 1 h, CCGT trip and cloud passage, ACE RMS
in MW; without events in brackets): 1-min engine 18.0 (1.7), 5-min 31.0
(1.9), 15-min 40.9 (2.9).  `persist` on top of `ace_correction`
double-counts the error at a 1-min cadence (1-min ACE RMS 10.4 without
events), which is why it is off by default.

The default `epsilon1_hz` (20 mHz) is an interconnection-scale target.
For small islands, set the target of the system studied.

## 9. SCADA telemetry transports: IEC 60870-5-104 and DNP3

`scada.transport` selects how the measured values reach the dispatch
side and how the set points reach the units:

| `scada.transport` | Link | Field side |
|---|---|---|
| `emulated` (default) | in memory, no socket; the plain simulator, unchanged | — |
| `iec104` | IEC 60870-5-104 [9] over TCP; gtopt_opsim is the controlling station | in-process controlled station, or an external one (`serve: false`) |
| `dnp3` | DNP3 (IEEE 1815) [11] over TCP; gtopt_opsim is the master | in-process outstation, or an external one (`serve: false`) |

The simulator only sees a transport-agnostic `TelemetryAdapter`
(`gtopt_opsim.telemetry`): `publish(t, values)` (field side),
`read_snapshot(t)`, `write_setpoints(t, setpoints)` and `health()`.
The emulated chain stays in front of the transport: the RTU values
carry the scenario's latency, noise and drop-outs, then cross the
protocol.  Values are float32 on the wire, so a protocol run differs
from the emulated one by rounding only.

### 9.1 The loop over a protocol

- **Measurements**: at every engine snapshot and AGC cycle the
  simulator publishes the measured values to the station, then the
  control-centre side reads them: an IEC 104 station interrogation
  (`C_IC_NA_1`, QOI 20; changed values also arrive spontaneously) or a
  DNP3 class 0 integrity poll (g60v1).
- **Set points**: every engine set point is sent to its unit's point
  (`C_SE_NC_1`, direct or select-before-operate; DNP3 g41v3 by
  SELECT / OPERATE or DIRECT_OPERATE).  The plant follows the value the
  field confirmed.  AGC regulation is applied locally (raise / lower
  pulses are not modelled).
- **Signals outside the point map**, and units without a set-point
  point, come from the emulated chain or are applied directly, as if
  another link carried them.

### 9.2 Failures and fallbacks

A timer expiry, a closed connection, or a malformed or out-of-sequence
frame closes the connection.  The adapter reconnects and retries up to
`retries` times.  Set points are absolute values, so a retry is
idempotent.  Then:

- a failed read keeps the **last delivered values** (stale telemetry,
  logged in `telemetry.parquet`);
- a refused set point (IEC 104 negative confirmation, DNP3 control
  status ≠ 0) is not retried; that unit **holds** its base point;
- when no set point could be delivered and
  `engine.fallback = participation`, the participation dispatch is
  sent instead; if that fails too, the units hold.  The engine log
  records the fallback.

The timers (`t0`–`t3`, `response_timeout_s`, ...) bound protocol
administration only: connection set-up, confirmations, keep-alive.
The dispatch engine never runs under them; its deadline is
`engine.deadline_s`.  If the link stays idle longer than t3 + t1 of
wall time (a long engine solve), the station's TESTFR goes unanswered
and it closes the connection; the next operation reconnects.

### 9.3 Options

`scada.iec104`:

| Key | Default | Meaning |
|---|---|---|
| `host` / `port` | 127.0.0.1 / 0 | station address; 0 = ephemeral port of the in-process station |
| `serve` | true | run the in-process station fed by the simulator (localhost only); `false` connects to an external station (`port` required) |
| `common_address` / `originator_address` | 1 / 0 | ASDU common address; originator of the cause of transmission |
| `k` / `w` | 12 / 8 | unacknowledged I-frames sent / received before an acknowledgement |
| `t0_s` / `t1_s` / `t2_s` / `t3_s` | 30 / 15 / 10 / 20 | connection, confirmation, acknowledgement and idle (TESTFR) timers |
| `retries` | 2 | reconnect + retry of a failed read or set point |
| `select_before_operate` | false | set point: select (S/E = 1), then execute |
| `command_termination` | true | wait for (station: send) ACTTERM after a set point |
| `spontaneous` / `time_tagged` | true / true | station sends changed values (COT 3) as `M_ME_TF_1` / `M_SP_TB_1` with CP56Time2a, or as `M_ME_NC_1` / `M_SP_NA_1` |
| `time_base` | 2026-01-01T00:00:00 | calendar time of the day origin (CP56Time2a; years 2000–2098) |
| `points` | automatic | point map, below |

`scada.dnp3`:

| Key | Default | Meaning |
|---|---|---|
| `host` / `port` / `serve` | 127.0.0.1 / 0 / true | as for IEC 104 |
| `master_address` / `outstation_address` | 1 / 10 | link addresses (0–65519, different) |
| `connect_timeout_s` / `response_timeout_s` | 30 / 5 | TCP connect; application response |
| `select_timeout_s` | 5 | outstation: SELECT → OPERATE window |
| `retries` | 2 | reconnect + retry |
| `control` | select_operate | `select_operate` or `direct_operate` |
| `points` | automatic | point map, below |

**Point map**: signal → protocol address.

```json
"scada": {
  "transport": "iec104",
  "iec104": {
    "points": {
      "measurements": {"freq": 1001, "demand:d2": 1002, "status:ccgt": 1003},
      "setpoints": {"coal": 2001, "ccgt": 2002}
    }
  }
}
```

- Measurement keys are the SCADA signals: `demand:<demand>`,
  `gen_avail:<renewable>`, `gen_mw:<unit>`, `status:<unit>`,
  `line:<line>` (with `network.check`) and `freq`.  Set-point keys are
  unit names.  Unknown keys and duplicate addresses are errors.
- `status:` and `line:` signals are binary (IEC 104 single point, DNP3
  binary input); the others are analog (short float, DNP3 g30v5).
- IEC 104: information object addresses 1–16 777 215, one space for
  measurements and set points.  DNP3: indices 0–65535, separate spaces
  for analog inputs, binary inputs and analog outputs.
- A missing `measurements` / `setpoints` part is automatic: IEC 104
  addresses 1, 2, ... in sorted signal order and 100001, ... in unit
  order; DNP3 indices 0, 1, ... per space in the same orders.

Example: `gtopt_opsim run scenario.json -o out/ --set
'scada.transport="dnp3"'`.

### 9.4 Protocol subset implemented

The code is pure Python without dependencies
(`gtopt_opsim/telemetry/`).  Every received length and field is
validated.  Malformed input raises a clean protocol error and closes
that connection; it never stops the station.

IEC 60870-5-104 (`iec104.py`, mock `iec104_station.py`):

- APCI: start octet 0x68, APDU length 4–253, I-format (N(S) / N(R)
  modulo 32 768), S-format, U-format STARTDT / STOPDT / TESTFR act /
  con.  N(S) and N(R) are checked (an out-of-sequence frame closes the
  connection); k / w windows; data only after STARTDT; t1 / t2 / t3.
- ASDU (IEC 60870-5-101 [10] clause 7): type, variable structure
  qualifier (SQ = 0 and 1 decoded), two-octet cause of transmission
  (cause, P/N, T, originator), two-octet common address, three-octet
  IOA.
- Types: `M_SP_NA_1` (1), `M_SP_TB_1` (30), `M_ME_NC_1` (13),
  `M_ME_TF_1` (36), `C_SE_NC_1` (50: QOS select / execute, ACTCON with
  P/N, ACTTERM, deactivation) and `C_IC_NA_1` (100: station
  interrogation with ACTCON / ACTTERM).
- The mock mirrors an unknown type, cause, common address or IOA
  negatively with COT 44 / 45 / 46 / 47.

DNP3 (`dnp3.py`, mock `dnp3_outstation.py`):

- Data link: 0x0564, LENGTH, CONTROL (DIR, PRM, FCB / FCV, function),
  16-bit addresses, CRC-16/DNP after the header and after every
  16-octet block.  Bad-CRC frames are discarded and the reader
  re-synchronises.  User data travel as UNCONFIRMED_USER_DATA; the
  outstation answers REQUEST_LINK_STATUS, RESET_LINK_STATES,
  TEST_LINK_STATES and CONFIRMED_USER_DATA.
- Transport: FIR / FIN / 6-bit sequence, 249-octet segments,
  reassembly with sequence checks and a 2048-octet fragment limit.
- Application: application control (FIR, FIN, CON, UNS, sequence),
  READ, WRITE, SELECT, OPERATE, DIRECT_OPERATE, CONFIRM, RESPONSE.
  IIN1 / IIN2: DEVICE_RESTART is set at start and cleared by the
  master with a g80v1 write; NO_FUNC_CODE_SUPPORT, OBJECT_UNKNOWN and
  PARAMETER_ERROR are reported.
- Objects: g60v1 (class 0), g60v2–4 (empty: no events), g1v1 / g1v2,
  g30v1–v6, g41v1–v4 with the control status, g80v1; qualifiers 0x00,
  0x01, 0x06, 0x07, 0x08, 0x17, 0x28.  An OPERATE must match its
  SELECT (same objects, sequence + 1, within `select_timeout_s`), else
  the status is NO_SELECT.

**Not implemented**:

- IEC 104: redundancy groups, clock synchronisation (`C_CS_NA_1`),
  counters, other command types, group interrogation (QOI 21–36),
  file transfer.
- DNP3: event classes 1–3 and unsolicited reporting, multi-fragment
  responses (an outstation database must fit one 2048-octet fragment,
  about 340 analog inputs), time synchronisation, counters, binary
  outputs (g12 CROB), file transfer, serial links.
- The external station (`serve: false`) is tested only against these
  mocks, not against vendor equipment.

The mocks inject faults for the tests (`Iec104Faults`, `Dnp3Faults`):
connection drops, delays, out-of-sequence N(S), wrong application
sequence numbers, bad CRCs, garbage, silence, and negative
confirmations / refused control statuses.

### 9.5 Security

As implemented here, neither protocol authenticates or encrypts
anything.  **IEC 62351** (TLS and authentication for IEC 104) [12] and
**DNP3 Secure Authentication** (IEEE 1815 clause 7) are not
implemented.  Use these transports on localhost or an isolated test
network only.  The in-process stations refuse any non-loopback bind
address.

Received data are treated as hostile: every length, count, range,
address and sequence number is checked before use.  Fuzz tests feed
random and bit-flipped frames to both codecs and both mock stations.

A mature library (`c104` for IEC 104, opendnp3 for DNP3) could back an
optional adapter behind the same `TelemetryAdapter` interface; none is
needed by default.

## 10. Design choice: own physics vs co-simulation tools

The time scale of the loop (4 s to 1 min, engine at 1 to 15 min) needs
aggregated load–frequency dynamics, not electromagnetic or transient
stability detail.  Kundur's LFC model [2] is the standard abstraction
for AGC studies.  The physics is therefore written here, in about 300
lines of NumPy behind small classes (`Plant`, `Frequency`,
`DcNetwork`).  A more detailed simulator can replace them later.

| Tool | Considered for | Decision |
|---|---|---|
| HELICS [4] (BSD-3) | co-simulation broker between federates (GridLAB-D, ANDES, the engine) | not used: it runs brokers and federates that talk over ZeroMQ / TCP / IPC, which conflicts with "nothing listening on a socket", and it only pays off when federating several simulators; the `DispatchEngine` boundary can later become a HELICS federate if needed |
| GridLAB-D [5] | distribution-level agent simulation | wrong scale for transmission redispatch |
| ANDES [6] (GPL-3.0) | phasor-domain dynamics with AGC (with the CURENT AMS dispatch simulator [7]) | not a dependency: the GPL-3.0 licence does not fit the project's dual AGPL / commercial licence for a hard dependency, and its millisecond time steps are far finer than needed; a future opt-in backend behind the `Plant` / `Frequency` boundary |
| Sienna PowerSimulations.jl [8] (BSD-3) | `EmulationModel` (real-time emulation of a dispatch model) | Julia, and it is itself the *dispatch* side (the role of `gtopt_sced`); the closest reference for the emulation loop design |

## 11. Tests

All tests are in `scripts/gtopt_opsim/tests`:

- unit tests for each process:
  - scenario validation and overrides;
  - profiles, shocks, and AR(1) statistics;
  - replay (CSV, gz, Parquet, stream, errors);
  - the events DSL;
  - DC PTDF flows and islanding;
  - ramp, delay and lag;
  - governor droop steady state, RoCoF, and the settling frequency
    `−ΔP/β`;
  - SCADA latency, noise, drop-outs and freezes;
  - economic dispatch against `scipy.optimize.linprog`;
  - allocations;
  - stub engines and the deadline adapter;
  - closed-form CPS1, CPS2 and BAAL.
- closed loop with the stub engine at 1-min and 5-min periods, with a
  solar ramp and a unit trip:
  - recovery within 15 min;
  - energy balance;
  - determinism;
  - 1-min tracking better than 15-min;
  - fallbacks (`hold` vs `participation`), measured-latency deadline
    misses, AGC allocation modes, engine-AGC outage;
  - load steps, derates, SCADA freezes, line trips and islanding,
    UFLS;
  - replay mode and output files.
- `test_sced_engine.py`:
  - the adapter's mapping against a fake package with the published
    `gtopt_sced` interface;
  - one closed loop with the real engine on `cases/sced_3b_solar`.
    It is skipped unless `gtopt_sced`, the case and the compiled gtopt
    (`GTOPT_BIN`) are available.
- `test_iec104.py` / `test_dnp3.py`: codec byte vectors derived from
  the standards (U / S / I frames, the station interrogation frame,
  CP56Time2a, `M_ME_NC_1` / `C_SE_NC_1`; the CRC-16/DNP check value,
  the RESET_LINK_STATES frame, block CRCs, transport segments, class 0
  read, g30 / g1 / g41 objects), round trips, every rejection path,
  fuzzing with random and bit-flipped frames, and client / master
  against the mocks over sockets (windows, timers, select before
  operate, negative confirmations, hostile input, fault injection and
  recovery).
- `test_telemetry.py`: the example scenario end to end over both
  protocols (metrics within float32 rounding of the emulated run),
  partial point maps, an external station, connection drops, bad CRCs
  and wrong sequences with recovery, refused set points (`hold`), a
  dead link (stale values, `hold` / `participation`), configuration
  errors and the CLI.

## 12. Limitations and next steps

- The model has one area: no tie lines and no interchange schedule
  (ACE without the `NI` terms).  A multi-area version needs one
  frequency per area, or one common frequency plus tie-line
  deviations.
- The AC check is an extension point (`NetworkCheck`); only the DC
  check is implemented.  The engine's AC corrections are the natural
  source.
- The engine bands are ramp-room proxies until the engine returns
  co-optimised regulation awards.
- There is no unit-commitment decision inside the simulator.  A
  `restore` brings a unit back at `pmin` at once; start-up times are
  not modelled.
- No storage dynamics: batteries of the case are seen only through the
  engine.
- Telemetry transports (§9.4): a subset of IEC 104 and DNP3, no
  security extensions, AGC regulation applied locally, one station
  per run.

## 13. References

1. NERC, *BAL-001-2 Real Power Balancing Control Performance* (CPS1,
   BAAL) and *BAL-002-3 Disturbance Control Standard*;
   *Balancing and Frequency Control Reference Document*.
   <https://www.nerc.com/pa/Stand/Reliability%20Standards/BAL-001-2.pdf>,
   <https://www.nerc.com/comm/RSTC_Reliability_Guidelines/Reference_Document_NERC_Balancing_and_Frequency_Control.pdf>
2. P. Kundur, *Power System Stability and Control*, McGraw-Hill, 1994,
   ch. 11 (control of active power and frequency, AGC).
3. H. Bevrani, *Robust Power System Frequency Control*, 2nd ed.,
   Springer, 2014.
4. HELICS — Hierarchical Engine for Large-scale Infrastructure
   Co-Simulation. <https://helics.org>
5. GridLAB-D. <https://www.gridlabd.org>
6. H. Cui, F. Li, K. Tomsovic, "Hybrid symbolic-numeric framework for
   power system modeling and analysis," *IEEE Trans. Power Syst.*
   36(2), 2021 (ANDES). <https://github.com/CURENT/andes>
7. CURENT Large-scale Testbed (ANDES, AMS dispatch simulator).
   <https://github.com/CURENT/ltb2>
8. NREL Sienna, PowerSimulations.jl (`EmulationModel`).
   <https://github.com/NREL-Sienna/PowerSimulations.jl>
9. IEC 60870-5-104:2006, *Telecontrol equipment and systems — Part
   5-104: Transmission protocols — Network access for IEC 60870-5-101
   using standard transport profiles* (clause 5: APCI, sequence
   numbers, STARTDT / STOPDT / TESTFR, k / w, t0–t3).
10. IEC 60870-5-101:2003, *Part 5-101: Companion standard for basic
    telecontrol tasks* (clause 7: ASDU, causes of transmission, SIQ,
    QDS, short float, CP56Time2a, QOI, QOS).
11. IEEE 1815-2012, *IEEE Standard for Electric Power Systems
    Communications — Distributed Network Protocol (DNP3)* (clauses 4
    application layer and IIN, 8 transport function, 9 data link
    layer, object library); CRC-16/DNP check value from the
    *Catalogue of parametrised CRC algorithms*.
    <https://reveng.sourceforge.io/crc-catalogue/16.htm>
12. IEC 62351-3 / -5, *Power systems management and associated
    information exchange — Data and communications security* (TLS and
    authentication for IEC 60870-5-104 / -101).
