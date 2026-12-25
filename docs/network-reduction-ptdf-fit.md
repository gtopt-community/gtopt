# Reduction equivalents: PTDF fit and loop shifts

#1017.  `gtopt-net reduce` replaces each set of lines between two
bus groups by one equivalent line whose reactance is the parallel of its
members (`series-parallel`).  That keeps capacities and group KCL, but
not the full network's flow split: with injections `p` of the full
network and their group sums `A p`,

```
e(p) = (C · PTDF_full − PTDF_red · A) · p
```

is the corridor flow error (`C` sums the full lines of a corridor).  It
has no slack term and lies in the loop space of the reduced network, and
it depends on WHERE inside a group the power is injected.  On IEEE 39
reduced to 18 buses it reaches 130–195 MW on a ~6 GW system.  gtopt
then PLANS on the reduced network, so the error also moves congestion,
dispatch and LMPs.

Two options attack it; both are off by default (the default output is
byte-for-byte unchanged).

## 1. `--reactance-rule ptdf-fit`

Fit the reactances of the AC corridors to the full case's OWN corridor
flows at representative operating points: every (scenario, stage, block)
of a gtopt solution of the full case (`--fit-flows <output dir>`,
`Line/flow_sol.parquet`, else `flowp_sol − flown_sol`), optionally a
subset of blocks (`--fit-blocks 1-12`).

* targets `F_s`: full line flows summed per corridor, signed by the
  corridor's orientation; protected lines are their own corridor;
* injections `P_s = Kᵀ F_s` (group KCL of the same flows, so the fit
  sees exactly the full network's corridor transfers);
* model `f_s(x) = B(x) K Z(x) P_s` (lossless DC, `B = 100 MVA / x`);
* minimise over `u = ln x` of the corridors on a loop:

  ```
  Σ_s w_s ‖f_s(x) − F_s‖² + Σ_c (λ (u_c − u⁰_c) / ln 10)²
  ```

  `λ` = `--fit-regularization` [MW per decade] pulls toward the
  series-parallel `x⁰` (it also fixes reactances the samples do not
  identify: a DC network sees only reactance ratios);
  `|log10(x/x⁰)| <= --fit-max-decades`; `x >= 1e-3 p.u.` (10x the DC
  threshold, so a fitted corridor is never re-read as DC);
* weights `w_s`: block duration (`--fit-weight duration`, mean 1) or
  `uniform`;
* bounded trust-region least squares (SciPy `trf`) with the analytic
  Jacobian `∂f/∂u_k = −b_k Δθ_k (e_k − M_{:,k})`, `M = B K Z Kᵀ`.

Bridges (radial corridors) carry their group's net injection whatever
their reactance and keep `x⁰`.  The result is an ordinary reactance per
corridor: nothing new in the LP.  R keeps the series-parallel R/X.  The
report `<out>.ptdf_fit.json` lists per corridor `x⁰`, `x` and the max
flow error before / after [MW].  The network-map check A3 skips its
parallel-reactance comparison under this rule (capacities are still
checked).

Defaults `λ = 30 MW/decade`, 1 decade: on the bench below, wider bounds
or a weaker pull change the RMS error by < 0.2 MW in- and out-of-sample
and let ill-determined corridors run to their bound (3 decades put one
corridor at 5.5e-5 p.u., read back as DC).

## 2. Loop shifts (`gtopt-net loop-shifts`)

The fit is one reactance set for all points.  What it cannot capture is
the injection pattern INSIDE the groups at a given point.  A phase shift
on a reduced line adds `H φ` to the reduced flows (`H = B K Z Kᵀ B − B`,
loop space only, KCL untouched), and that is exactly the space where
`e(p)` lives.  So, given a dispatch:

1. map the reduced solution's generation and served load to their
   ORIGINAL buses (`Generator/generation_sol`, `Demand/load_sol`; the
   imbalance is spread pro rata over the loads);
2. full flows by the full network's DC PTDF; corridor targets as in §1;
3. per stage, `Δφ = lstsq(H, F − f_reduced(φ_current))`, weighted by block
   duration; `φ ← φ + α Δφ` (`--damping α`);
4. write `<input_directory>/Line/phase_shift_deg_<tag>.parquet`
   (stage, uid, value [deg]) and set each shifted line's
   `phase_shift_deg` to that stem.

Lines with their own `phase_shift_deg` or a controllable PST are left
alone.  `Line.phase_shift_deg` is a per-STAGE schedule
(`OptTRealFieldSched`), so the shift is per stage: exact with one block
per stage, a duration-weighted least-squares compromise otherwise.

The shifts depend on the dispatch they correct, which the shifts change,
so they are a fixed-point iteration: solve, calibrate, re-solve.
`gtopt-net cascade-run --loop-shift-iterations N [--loop-shift-damping α]`
runs it.  On the bench, three iterations take the projection error of the
reduced dispatch from 50.3 MW RMS (155.0 MW max) to 0.4 MW RMS (2.8 MW
max).

### In-solver hook (design, not implemented)

The Python iteration re-solves the whole reduced case.  Inside gtopt the
shift is only a right-hand side: the KVL row of line `l` is
`f_l − B_l (θ_a − θ_b) = −B_l φ_l` (`source/kirchhoff_node_angle.cpp`),
so a recalibration is an RHS update, no rebuild:

* **cascade**: a `CascadeLevel.loop_shift` block (`full_system_file`,
  `busmap_file`, `damping`, `iterations`).  After the level's solve, map
  the level's dispatch to the full buses (generator / demand uids are
  kept by the reducer, so this is a uid lookup plus the busmap), compute
  the full DC flows with a sparse factorisation of the full B matrix
  (builtin LU), solve the small per-stage least squares, update the KVL
  RHS of the reduced lines, re-solve (warm start from the saved basis).
  The next level inherits the final shifts with the cuts.
* **SDDP**: recalibrate per (scene, phase) from the forward pass of
  iteration k, applied to iteration k+1.  Benders cuts built with other
  shifts are then not exact for the new RHS (the future cost depends on
  it), so the shifts must FREEZE after a few iterations (option
  `loop_shift_iterations`, default 0), or be recalibrated only between
  cascade levels, where cuts are transferred as approximations anyway.
* **per-block shifts**: promote `phase_shift_deg` from a stage to a
  stage-block schedule (`OptTBRealFieldSched`) so a stage of many blocks
  gets one shift per block.  C++ change in `line.hpp` and the KVL emitter
  only, the LP structure is unchanged.

## 3. Measurements: IEEE 39 → 18 and 19 buses, 24 h

`tools/reduce_ptdf_bench/` (`run_bench.py OUT --host H --gtopt BIN
--remote-dir D [--split-bus3]`, `analyze.py`).  Case: MATPOWER /
pandapower `case39`, lossless DC, 24 stages of 1 h, load 0.66–1.08 ×
6254.23 MW, SYNTHETIC merit order 16–38 USD/MWh (MATPOWER's costs are
uniform).  Partition: gtopt-stability's 18-bus grouping (9 HV groups +
the 9 generator buses 30–38).  Train = blocks 1–12, test = blocks 13–24.
HiGHS; gtopt 1.4.0 (`73694b9ab1`).

### Equivalent error (lossless DC, same injections as the full case)

Corridor flow error [MW].  `shifts` out of sample = the shifts of the
train block with the nearest total load (a shift needs a dispatch; the
iterated hook recalibrates instead).

| partition | option | in-sample RMS / max [MW] | out-of-sample RMS / max [MW] |
|---|---|---|---|
| 18 buses | current (series-parallel) | 39.8 / 86.6 | 45.6 / 137.4 |
| 18 buses | fit | 10.3 / 46.3 | 19.0 / 95.2 |
| 18 buses | shifts | 0.0 / 0.0 | 10.2 / 71.9 |
| 18 buses | fit + shifts | 0.0 / 0.0 | 15.2 / 87.3 |
| 19 buses | current (series-parallel) | 32.7 / 82.1 | 38.6 / 137.8 |
| 19 buses | fit | 8.3 / 45.7 | 17.3 / 105.5 |
| 19 buses | shifts | 0.0 / 0.0 | 9.8 / 71.9 |
| 19 buses | fit + shifts | 0.0 / 0.0 | 12.9 / 84.4 |

### Planning on the reduced network (gtopt LP, 24 h)

LMP error: each full bus's LMP against its group's reduced LMP
[USD/MWh], mean / max over buses × hours.  Redispatch: half the summed
absolute unit differences [MW], mean over hours.  Projection: the
reduced dispatch on the full DC network; corridor error against the
reduced LP's own flows, and full-line overloads.  Full case dispatch
cost 3 060 045 USD; LMP spread up to 48.4 USD/MWh.

| partition | run | LMP err mean / max [USD/MWh] | redispatch [MW] | cost [USD] | projection RMS / max [MW] | max overload [MW] |
|---|---|---|---|---|---|---|
| 18 | current | 5.27 / 35.62 | 324.4 | 3 037 064 | 50.3 / 155.0 | 177.6 |
| 18 | fit | 5.15 / 35.75 | 352.2 | 3 028 478 | 36.4 / 175.0 | 176.5 |
| 18 | shifts, 3 it. | 4.53 / 35.87 | 260.1 | 3 036 115 | 0.4 / 2.8 | 177.7 |
| 18 | fit + shifts, 3 it. | 4.88 / 35.75 | 413.4 | 3 049 027 | 0.3 / 2.2 | 177.6 |
| 19 | current | 3.45 / 35.62 | 248.6 | 3 058 341 | 35.9 / 108.5 | 66.6 |
| 19 | fit | 2.49 / 35.62 | 170.1 | 3 056 099 | 24.3 / 132.5 | 74.2 |
| 19 | shifts, 3 it. | 1.56 / 11.45 | 149.4 | 3 062 162 | 0.5 / 5.4 | 3.5 |
| 19 | fit + shifts, 3 it. | 1.60 / 13.01 | 172.4 | 3 061 220 | 7.8 / 46.1 | 23.7 |

Binding hours per corridor (of 24): full case 1–2: 14, 2–30: 24,
4–10: 20, and line 2–3 (500 MW) 24 h INSIDE group G2 of the 18-bus
partition.  18 buses: 1–2 binds 9 h (current), 19 h (fit), 21 h (shifts);
4–10 24 h (current, fit), 22 h (shifts).  19 buses: 2–3 is a corridor
and binds 23–24 h; 1–2 binds 14–17 h, 4–10 20 h with shifts (22–24 h
without).

Findings:

* The fit halves the out-of-sample corridor error (45.6 → 19.0 MW RMS)
  and is an ordinary reactance, but it is not exact anywhere.
* Shifts are exact where calibrated and still the best out of sample
  (10.2 MW RMS).  Fit + shifts is worse than shifts alone out of sample:
  the fit is tuned to the train blocks and adds its own bias.
* For PLANNING the partition dominates: line 2–3 binds every hour inside
  group G2, which no equivalent can represent, and it caps the 18-bus
  LMP error at 35.6 USD/MWh whatever the option.  With bus 3 split out
  (19 buses), iterated shifts bring the LMP error to 1.56 USD/MWh mean,
  11.45 USD/MWh max, redispatch 248.6 → 149.4 MW, full-line overloads
  66.6 → 3.5 MW, cost within 0.07 %.  A congestion-aware partition (keep
  lines that bind in the full case on corridors, e.g.
  `--protect-line`) comes first; the shifts then fix the loop flows.
