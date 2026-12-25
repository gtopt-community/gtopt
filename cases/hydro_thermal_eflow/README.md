# `hydro_thermal_eflow` — inflow-linked environmental flow (`fmin_rule`)

Small end-to-end case for the hydrology-dependent minimum flow of a
`Waterway` (`fmin_rule` with `axis: "inflow"`):

```
fmin_t = clamp(constant + slope · Q_t, floor, cap)
```

where `Q_t` is the same-stage natural inflow.  The case compares a
**fixed** environmental flow with an **inflow-linked** one on the same
reservoir, under monolithic (one LP per hydrology) and SDDP
(hazard-decision tree, the rule evaluated per aperture).

## Sources

* **System**: the *Hydro_thermal* example of SDDP.jl
  (<https://sddp.dev/stable/examples/Hydro_thermal/>, MPL-2.0,
  O. Dowson), as a finite three-stage problem: reservoir
  `x ∈ [5, 15]`, `x0 = 10`, inflow `w ∈ {0, 3, 10}` (equiprobable,
  stagewise independent), thermal cost `t ∈ {1, 2, 3}` in stage `t`,
  hydro at zero cost with production factor 1.  The demand is kept at
  7.5 in every stage (SDDP.jl couples it to the inflow; the SDDP
  apertures of gtopt replace only the inflow).
* **Fixed environmental flow**: Tennant (1976), *Fisheries* 1(4):6-10,
  DOI 10.1577/1548-8446(1976)001<0006:IFRFFW>2.0.CO;2 — "good" habitat,
  April–September: 40 % of the mean annual flow,
  `F = 0.4 · 13/3 = 26/15 ≈ 1.7333`.
* **Inflow-linked environmental flow**: Richter, Davis, Apse & Konrad
  (2012), *River Res. Appl.* 28(8):1312-1321, DOI 10.1002/rra.1511 —
  presumptive standard, moderate protection: flow altered by at most
  20 % of the natural flow, i.e. release ≥ 0.8 · Q_t.
  * `rule`: `fmin = clamp(0.8 · Q_t, 0, 26/15)` — Richter's percentage
    capped at the Tennant value (the shape of the Chilean D.S. 71/2014
    rule, a clamp of a flow statistic, and of PLP's Maule
    `friego_corr = min(1, …QAflMaule…)`, but driven by the current
    inflow).
  * `richter`: `fmin = 0.8 · Q_t`, no cap.

No published case was found that gives a small reservoir, a
percent-of-inflow environmental flow *and* result tables (see
`~/data/fuentes/papers/caudal_ecologico/SOURCES.txt`); the e-flow
results are therefore checked against an independent extensive-form LP,
`reference_lp.py` (scipy/HiGHS), written from the equations below and
not from gtopt.

## Model and gtopt mapping

| Model                                   | gtopt                                                             |
|-----------------------------------------|-------------------------------------------------------------------|
| storage `x`, `[5, 15]`, `x0 = 10`       | `Reservoir rsv` `emin/emax/eini = 5/15/10`, `flow_conversion_rate = 1`, 1-h blocks |
| inflow `w_t`                            | `Flow inflow` → `j_top`, `discharge[scenario][stage][block]`      |
| turbine release `g_h` (≤ 50)            | `Waterway ww_turb` `j_top → j_mid` + `Turbine t` (pf 1) → `g_hydro` (gcost 0) |
| spill `s`                               | `Waterway ww_spill` `j_top → j_mid`                               |
| river reach below the dam `r = g_h + s` | `Waterway ww_river` from `j_mid`, no `junction_b` (outflow)       |
| environmental flow `r ≥ fmin`           | `ww_river.fmin` (fixed) or `ww_river.fmin_rule` (inflow-linked)   |
| thermal `g_t`, cost `t`                 | `Generator g_thermal` `gcost[scenario][stage][block] = 1, 2, 3`   |
| `g_h + g_t = 7.5`                       | `Demand d` 7.5, `demand_fail_cost = 1000`                         |

Rule JSON (`eflow_rule.json`):

```json
"fmin_rule": {"axis": "inflow", "flows": ["inflow"], "aggregate": "block",
              "segments": [{"volume": 0.0, "slope": 0.8, "constant": 0.0}],
              "floor": 0.0, "cap": 1.7333333333333334}
```

## Files

| File | Method | Hydrologies | e-flow |
|------|--------|-------------|--------|
| `eflow_none.json`        | monolithic | dry 0/0/0, mid 3/3/3, wet 10/10/10, p = 1/3 | none |
| `eflow_fixed.json`       | monolithic | same | hard `fmin = 26/15` → **infeasible** (dry) |
| `eflow_fixed_soft.json`  | monolithic | same | `fmin = 26/15`, `fmin_fcost = 1000` |
| `eflow_rule.json`        | monolithic | same | `clamp(0.8 Q, 0, 26/15)` |
| `eflow_richter.json`     | monolithic | same | `0.8 Q` |
| `eflow_<v>_sddp.json`    | SDDP | 3 scenes, first-stage inflow 0 / 3 / 10 (p = 1/3), apertures {0, 3, 10} on every phase | as above |

SDDP layout: scenarios 1–3 are the constant hydrologies, used only as
aperture sources (probability 0, in no scene); scenarios 4–6
(`first_dry` 0/3/0 — 0/10/0 for `richter` —, `first_mid` 3/0/0,
`first_wet` 10/0/0) are the three scenes.  With the apertures, stages 2–3 are stagewise independent
and the problem is the 3 × 3 × 3 hazard-decision tree.  `cut_sharing`
is `none`, so each scene's lower bound is the tree value conditional on
its first-stage inflow; the scene continuations were chosen so that the
forward path visits the states where the cost-to-go bends, which makes
those bounds exact after a few iterations.  `min_iterations = 30` runs
every iteration: the forward vertices are tied, and the default
stationary stop (window of flat bounds) can end on a plateau before a
path visits the last kink (CPLEX: 7 iterations, LB 11.6111 instead of
11.7222 for `none`; both are valid lower bounds).  `alpha_min = 0` (all costs
are ≥ 0): without it the first steep cut (slope of `fmin_fcost`) drives
the master far below zero and the scene stalls there (master build of
2026-12-06: LB −1190 instead of 40.21; fixed by the alpha-floor branch).
`gen_case.py` regenerates every JSON.

## Expected results (`expected.json`, from `reference_lp.py`)

Monolithic objective (= mean over the three hydrologies):

| Variant | dry | mid | wet | **objective** |
|---------|-----|-----|-----|---------------|
| none       | 30      | 9.5     | 0 | **13.166667** |
| fixed      | infeasible | 11.2333 | 0 | **infeasible** |
| fixed_soft | 234.8   | 11.2333 | 0 | **82.011111** |
| rule       | 30      | 11.2333 | 0 | **13.744444** |
| richter    | 30      | 11.9    | 0 | **13.966667** |

Mid hydrology under `rule`: `fmin = min(2.4, 1.7333) = 1.7333`, river
release 1.7333 / 4.7667 / 7.5, volume 11.2667 / 9.5 / 5 (unique).  Dry
hydrology under `rule`: `fmin = 0`, release 0 / 0 / 5 (unique).  Wet
releases are degenerate (cost 0); compare only its cost.

SDDP lower bound (hazard-decision tree; per scene in brackets):

| Variant | LB (= tree value) | first_dry / first_mid / first_wet |
|---------|-------------------|-----------------------------------|
| none       | **11.722222** | 16.833333 / 12.833333 / 5.5 |
| fixed_soft | **19.707407** | 40.211111 / 13.411111 / 5.5 |
| rule       | **11.914815** | 16.833333 / 13.411111 / 5.5 |
| richter    | **12.433333** | 17.0 / 13.633333 / 6.666667 |

The SDDP upper bound of gtopt with `cut_sharing = none` is the cost of
each scene's own forward path, not the tree expectation; only the lower
bound is compared.  Tolerances: 1e-6 relative on the monolithic
objectives (`expected_values.json`); 1e-5 absolute on the SDDP lower
bounds after 30 iterations (`golden_sddp_<v>.json`, checked by
`tools/validate_sddp_output.py`).

Forward-path coverage matters: with `cut_sharing = none` a scene's
bound is exact only where its own forward path visits the states at
which the cost-to-go bends.  For the uncapped `richter` floor the dry
scene with continuation 0/3/0 stops at 16.833333 (a valid but loose
bound, total LB 12.377778); 0/10/0 reaches the tree value 17.  A
27-scene probe (all paths) confirmed it: every `first_dry` scene with a
wet second stage reaches 17.000, the others 16.833.

What the variants show:

* fixed vs rule: the fixed Tennant flow (5.2 units over three stages)
  exceeds the 5 units of usable storage in the dry hydrology → the
  hard LP is infeasible; the inflow-linked rule drops to 0 when the
  natural flow is 0 and keeps the reservoir feasible, at the same cost
  as the fixed flow in the mid hydrology (11.2333 vs 9.5 without e-flow:
  the e-flow forces water from stage 2, cost 2, into stage 1, cost 1).
* `rule` under SDDP: in each backward aperture the floor is recomputed
  from that aperture's inflow (0 → 0, 3 → 1.7333, 10 → 1.7333).  An
  implementation that kept the scene's own fmin in the apertures would
  not reproduce 11.914815.
* WS vs HD: the wait-and-see value over the 27 paths (`ws_27` in
  `expected.json`) is below the tree value for every variant.

## Running

```bash
cd cases/hydro_thermal_eflow
ulimit -c unlimited
gtopt eflow_rule.json --output-directory results --solver highs
gtopt eflow_rule_sddp.json --output-directory results_sddp --solver highs
python3 reference_lp.py > /tmp/expected.json   # independent reference
```
