# gtopt_opsim — operation simulator (1–15 min redispatch line)

`gtopt_opsim` is a closed-loop "SCADA emulator".  A power system runs
in time and drives a dispatch engine through the interface a real
SCADA/EMS would use: a measured snapshot goes in; set points,
regulation bands and prices come out.

It is the field side (layer B) of the sub-hourly dispatch line.  The
engine (layer A: look-ahead SCED at 1–15 min and the 1-min AGC) is
[`gtopt_sced`](gtopt_sced.md).

Nothing in the package opens a network connection or listens on a
socket.  Snapshots, results and replays are in-memory objects or local
files.

## Contents

1. [Quick start](#1-quick-start)
2. [The loop](#2-the-loop)
3. [Physics and truth processes](#3-physics-and-truth-processes)
4. [Engine interface and adapters](#4-engine-interface-and-adapters)
5. [Scenario file](#5-scenario-file)
6. [Events DSL](#6-events-dsl)
7. [Replay mode](#7-replay-mode)
8. [Metrics and outputs](#8-metrics-and-outputs)
9. [Design choice: own physics vs co-simulation tools](#9-design-choice-own-physics-vs-co-simulation-tools)
10. [Tests](#10-tests)
11. [Limitations and next steps](#11-limitations-and-next-steps)
12. [References](#12-references)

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
3. **SCADA** records the truth.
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
  - DC overload MWh and islanded steps.

Example (built-in scenario, 1 h, CCGT trip and cloud passage, ACE RMS
in MW; without events in brackets): 1-min engine 18.0 (1.7), 5-min 31.0
(1.9), 15-min 40.9 (2.9).  `persist` on top of `ace_correction`
double-counts the error at a 1-min cadence (1-min ACE RMS 10.4 without
events), which is why it is off by default.

The default `epsilon1_hz` (20 mHz) is an interconnection-scale target.
For small islands, set the target of the system studied.

## 9. Design choice: own physics vs co-simulation tools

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

## 10. Tests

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

## 11. Limitations and next steps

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

## 12. References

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
