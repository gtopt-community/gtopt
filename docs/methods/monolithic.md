# Monolithic Solver

The methods and their validation are described in the gtopt paper,
M. Matus et al., engrXiv 2026, DOI
[10.31224/8872](https://doi.org/10.31224/8872); see
[publications](../../PUBLICATIONS.md) for the related papers.

## 1. Introduction

The **monolithic solver** is the default solver in gtopt.  It assembles one
LP per scene and phase, with all the stages of the phase, and solves it in
a single call to the LP solver.  Different scenes are solved in parallel
using the adaptive work pool.

With **one phase** (the default when `phase_array` is empty) the monolithic
solver is the simplest and most robust approach: it produces the exact
optimal solution in one solve, without iterative decomposition.  With
several phases it solves them in sequence and does not find the optimum of
the whole horizon, see [§2.1](#21-monolithic-default).
For problems with many phases and state variables, the SDDP solver may be
more efficient (see [SDDP Method](sddp.md)).

### When to use the monolithic solver

| Criterion | Monolithic | SDDP |
|-----------|:----------:|:----:|
| Default solver | Yes | No (set `method: "sddp"`) |
| Number of phases | 1 (several: solved in sequence, not optimal if linked) | 2+ required |
| Solution quality | Exact with one phase | Iterative convergence |
| Memory | Full LP of the phase per scene | Per-phase LPs (smaller) |
| State variables | Implicit within a phase | Explicit Benders cuts |
| Boundary cuts | Supported (optional) | Supported (standard) |

### Objective: AC validation and AC formulations

The monolithic method is the reference for the AC work in progress (see
the [objectives](distribution-expansion.md#open-auditable-tools-for-a-vad-study) in the distribution-expansion notes):

- **AC validation inside the expansion loop.** After each LP/MIP solve,
  an AC power flow per block from gtopt's own dispatch runs in parallel
  on the solver work pool. A representative subset of blocks (peak net
  demand, solar peak, night) is checked while iterating, and every
  block for the final validation. Violations come back to the linear
  model as tightenings (line derates, AC-tangent loss corrections,
  reactive-support and fault-level requirements on the reserve zones),
  and the model is re-solved until the plan is AC-feasible.
- **Endogenous AC formulations.** Selectable network modes beside DC
  and LinDistFlow: sequential linear programming around the last AC
  solution, LPAC-style linearised AC with voltage and reactive power,
  and second-order-cone relaxations where the solver supports them.
  The full AC power flow on every block stays the acceptance test.
- **Linearised AC constraints with correct prices** (under study):
  loss, voltage, reactive and MVA-limit linearisations added to the DC
  model that support the iterative loop and price those constraints
  correctly (loss, voltage and reactive components of the nodal
  prices) without the LP solution being the AC solution.

---

## 2. Solver Modes

The monolithic solver supports two solve modes, configured via
`monolithic_options.solve_mode`:

### 2.1 `"monolithic"` (default)

Each phase of a scene is one LP.  Within it the state variables (reservoir
volumes, battery SoC, installed capacity) are columns shared by its stages,
so with one phase the solution is the global optimum of the scene.

With several phases the LPs are solved **in sequence**: phase $t+1$ starts
from the state phase $t$ left, and phase $t$ does not see what that state
costs or is worth later.  It empties the reservoirs and does not build
ahead.  When storage or capacity expansion links the phases, the result is
a feasible plan but **not the optimum of the whole horizon**, and the
solver logs one warning.  Put all the stages in one phase, or use
`method: "sddp"`.

### 2.2 `"sequential"` (planned)

Reserved: the same sequential solve as today's default, with one phase LP
in memory at a time (lazy phase construction).  The flag has no effect yet.

---

## 3. Equivalence with SDDP

Under specific conditions, the monolithic solver **with all the stages in
one phase** and the SDDP solver produce **identical optimal solutions**.
This equivalence is guaranteed when:

1. **No apertures** (`num_apertures` = number of scenarios, or
   aperture sampling disabled) --- SDDP backward pass sees the same
   scenarios as the forward pass.

2. **No cut sharing** (`cut_sharing: "none"`) --- cuts are not
   broadcast across scenes.

3. **SDDP has converged** --- the lower bound (from cuts) equals the
   upper bound (from forward simulation) within tolerance.

### When equivalence breaks

| Condition | Effect |
|-----------|--------|
| Aperture sampling (subset of scenarios) | SDDP backward pass uses a subset; monolithic uses all |
| Cut sharing (`"max"` or `"expected"`) | SDDP shares cuts across scenes; monolithic has implicit coupling |
| SDDP not converged | SDDP lower bound < true optimum |
| No state variables | Both are equivalent (no inter-phase coupling) |

### Formal equivalence

For a deterministic problem (single scenario) with $T$ phases, the
monolithic LP is:

```math
\min \sum_{t=1}^{T} c_t^T x_t \quad \text{s.t.} \quad
A_t x_t + B_t x_{t-1} \ge b_t \; \forall t
```

The SDDP decomposition solves this via iterative forward/backward
passes.  At convergence, the SDDP cuts exactly represent the
recourse function $Q_t(x_{t-1})$ for each phase, and the SDDP
solution matches the monolithic optimum [[1]](#monolithic-ref1).

For stochastic problems with multiple scenarios, equivalence holds
when the backward pass evaluates all scenarios (no aperture sampling)
and cuts are not shared across scenes.

---

## 4. Configuration

### 4.1 JSON Options

```json
{
  "options": {
    "method": "monolithic",
    "monolithic_options": {
      "solve_mode": "monolithic",
      "solver_options": {"time_limit": 18000}
    }
  },
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "mode": "separated",
        "iteration_limit": 0
      }
    ]
  }
}
```

### 4.2 Option Reference

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `solve_mode` | string | `"monolithic"` | `"monolithic"` or `"sequential"` |
| `solver_options` | object | — | Per-method LP solver overrides (merged over the global `solver_options`) |
| `mip_start` | object | — | Initial-MIP-solution (warm-start) pipeline; see [4.5](#45-mip-warm-start-pipeline-mip_start) |
| `boundary_cuts_file` | string | — | Deprecated alias → `future_cost_array[].cuts_file` |
| `boundary_cuts_mode` | string | — | Deprecated alias → `future_cost_array[].mode` |
| `boundary_cut_sharing_mode` | string | — | Deprecated alias → `future_cost_array[].sharing` |
| `boundary_max_iterations` | int | — | Deprecated alias → `future_cost_array[].iteration_limit` |

### 4.3 Solve Timeout

The former `monolithic_options.solve_timeout` key was removed (gtopt now
rejects it).  Bound the LP solve with the solver time limit instead:
`monolithic_options.solver_options.time_limit` (seconds), or the global
`options.solver_options.time_limit`.  Unset means no time limit.

`time_limit` is a wall-clock **budget for the whole solve** of the LP/MIP,
not a per-attempt limit: the MIP-start stages (LP relaxation, repair)
draw from it, the MIP gets what they leave, and the algorithm fallback
retries (`max_fallbacks`) only get the time that is still left — they
are skipped once less than 1 s remains, keeping the last status and
incumbent.  A `time_limit: 3600` run therefore ends after about one hour
(plus output writing and the fix-integers dual-recovery LP, which is not
charged against the budget).

### 4.4 Boundary Cuts

Boundary cuts approximate the expected future cost beyond the planning
horizon.  They are typically generated by a prior SDDP run or an
external model.

The boundary cuts are configured on the FutureCost element
(`system.future_cost_array`; full field list in
[Input Data — Future Cost](../input-data.md#326-future-cost)), the same
element SDDP and cascade read.  The monolithic solver reads **only** the
FutureCost element: it never reads `sddp_options`.  The
`monolithic_options.boundary_*` keys and `simulation.boundary_cuts_file` /
`boundary_cuts_valuation` are deprecated aliases translated into the
element at load time (with a warning); `sddp_options.boundary_*` keys are
ignored under `method = monolithic`.  A case converted for SDDP
(`plp2gtopt`, `plexos2gtopt`, `sddp2gtopt` and `igtopt` all write the
method-neutral FutureCost element) therefore keeps its boundary cuts when
re-run with `--set method=monolithic`; no fallback to `sddp_options` is
needed.  An older JSON that still carries `sddp_options.boundary_cuts_file`
logs an "ignored under method=monolithic" warning — migrate it with
`tools/migrate_future_cost.py` (or move the key to
`future_cost_array[].cuts_file`).  A relative `cuts_file` resolves
against `options.input_directory`, exactly as under SDDP.  The α scale is
`future_cost_array[].scale_alpha` (auto-derived when unset), and cuts are
loaded with the default `cut_coeff_eps = 1e-8`.

When `cuts_file` is set, the monolithic solver loads the cuts
into the last phase of each scene's LP **before** the parallel solve
dispatch.  This adds a future-cost variable ($\alpha$) to the objective
and constrains it via the loaded cuts:

$$\alpha \ge \text{rhs}_k + \sum_j \pi_{k,j} \cdot x_j
\quad \forall k \in \text{cuts}$$

A scene with several scenarios gets one $\alpha$ and one copy of the cuts
per scenario, on that scenario's end state and with its probability.

**Load modes** (`mode`):

| Mode | Description |
|------|-------------|
| `"noload"` | Skip loading even if a file is specified |
| `"separated"` (default) | Each cut assigned to its matching scene UID |
| `"combined"` | All cuts broadcast to all scenes |
| `"phi_expectation"` | PLP-literal NVarPhi plane-hydrology φ columns priced `p_s/NVarPhi` (raw CSV) |
| `"average"` | Per source iteration with one cut of every plane, one cut with the equal-weight (1/N) mean rhs and coefficients (NEWAVE/DECOMP average cut), on the single α like `"combined"` |

**Cut filter** (`cut_filter`): `"none"` (default) or `"dominated"` —
remove the cuts that the max of the other cuts of the same α bounds from
above on the box of the terminal state columns (after `"average"`
averaging).  The same option and code path serve SDDP (one loader).

Terminal-α sharing (`sharing`): `"per_scene"`, `"shared"` or
`"multicut"` (N `varphi_s` columns, one per scenario).

**Iteration filtering** (`iteration_limit`):

When set to a positive integer $N$, only cuts from the last $N$ distinct
SDDP iterations (by the `iteration` column) are loaded.  Set to `0` to
load all cuts (default).

The CSV format is identical to the SDDP boundary cuts format
(see [SDDP Method](sddp.md)).

### 4.5 MIP warm-start pipeline (`mip_start`)

For unit-commitment MIPs, `monolithic_options.mip_start` configures a
staged pipeline that computes an initial integer solution and injects it
into the backend before branch-and-cut:

| Stage | Sub-object | What it does |
|-------|------------|--------------|
| 0 | `relax` | Solve/diagnose the LP relaxation (`check`, `report_saturated`, `on_infeasible`: `stop` / `warn` / `feasopt`; own `solver_options` overlay) |
| 1 | `round` | Rounding threshold of the dive targets (`threshold`, default 0.5) |
| 1-3 | `dive` | **Default generator**: relaxation-guided propagation dive, fixed-integer LP verification, elastic / sub-MIP repair (see below) |
| 2 | `domain_rules` | Legacy power-system commitment repair (`min_up_down`, `commitment_logic`, `peak_injection`); used when `dive.enabled=false` or no flat LP is retained |
| 3b | `unserved_guard` | Keep the start from shedding load the relaxation serves (default on, see below) |
| post | `unserved_check` | After the MIP: re-solve at a tighter gap when the gap hides avoidable shedding (default on, see below) |
| 4 | `scip_repair` | Optional SCIP `completesol` feasibility repair of an UNVERIFIED candidate (requires the SCIP plugin; self-skips when absent or when the dive verified its start) |
| 5 | `inject` | Hand the start to the backend (`effort`: `solve_fixed` default for a verified dive start, `repair` otherwise; `check_feasibility` / …) |
| 6 | `skip_proven` | Skip the MIP when the verified start is within the gap of the relaxation bound (default on, see below) |

```json
{
  "monolithic_options": {
    "mip_start": {
      "enabled": true,
      "dive": { "repair_rounds": 3, "sub_mip_time_limit": 120 },
      "inject": { "effort": "solve_fixed" }
    }
  }
}
```

#### The dive generator (`mip_start.dive`)

Rounding the LP relaxation cell by cell ignores the rows that couple the
integer columns, so on real UC MIPs the rounded start is infeasible and the
backend discards it (CPLEX: `No solution found from 1 MIP starts`).  On the
PCP 2026-04-22 weekly UC the rounded start broke combined-cycle
configuration exclusivity (`u_A + u_B <= 1`), plant-config ⇒ unit rows
(`-cc + Σ u_unit >= 0`), operational `u <= 0` rows and min up/down windows.
The dive replaces the round + rules candidate with three generic stages:

1. **Propagation dive.**  The integer columns are fixed one at a time in
   relaxation-confidence order — integral cells first, then fractional cells
   by decreasing `|x - 1/2|` — to their rounded relaxation value.  After each
   fixing, activity-based bound propagation runs over every row of the flat
   LP (min/max row activity → implied column bounds; integer bounds rounded,
   continuous bounds tightened only by significant steps).  A fixing that
   propagates to a conflict is undone and the other value tried; a cell
   where both values conflict is deferred.  Every pure-integer row —
   exclusivity, config ⇒ unit, logic, min up/down, fixed status, `u <= 0` —
   is therefore satisfied by construction, with no element names or PAMPL
   knowledge.  Mixed rows (reserve gated by `u`, `Pmin·u <= p`) propagate
   through the continuous bounds.  Rows longer than 2000 entries (aggregate
   constraints) are not propagated, nor are columns appended to the live LP
   after the flat snapshot (e.g. future-cost / boundary-cut columns): they
   keep their bounds and are checked by the verify step.
2. **Verify.**  Fix all integers to the candidate and solve the continuous
   LP cold by barrier WITHOUT crossover (with the integers fixed, presolve
   removes most of the model, while a warm dual simplex cannot presolve;
   the verify reads only the status, the objective and the primal, so no
   basis is needed).  Optimal ⇒ the start is a feasible MIP solution; its
   objective is logged as the start's true cost (`start_obj`), next to the
   relaxation bound.  Proven infeasible ⇒ repair.  Any other status of the
   no-crossover solve (an interior point that missed its tolerances) is not
   taken as infeasibility: the LP is re-solved once with barrier + primal
   crossover.  `verify_crossover = true` forces that crossover on every
   verify (the behaviour before 2026-12-19; on the daily weekly UC, CPLEX,
   the crossover ended with primal infeasibility ~900 and a devex cleanup
   of more than 50 min after a fast barrier).
3. **Repair** (when the fixed LP is infeasible, up to `repair_rounds`).  An
   *elastic* LP keeps integrality relaxed and minimises `|x - candidate|`
   over the integer columns (cold barrier WITHOUT crossover by default:
   the repair reads only the column values; a non-optimal result is
   re-solved once with barrier + primal crossover, and
   `elastic_crossover = true` forces that crossover every round;
   `elastic_algorithm`: `primal` = warm primal simplex from the relaxation
   basis, which is feasible for it, cheap on small slices but > 30 min per
   round on a 1.5 M-column PCP week); each elastic solve runs under its own
   `elastic_time_limit` (unset: max(120 s, 2 × the relaxation solve time),
   capped by `time_limit`), so a stalled one ends the elastic rounds instead
   of eating the MIP's budget; the cells it moves are re-targeted in the
   direction of the move and re-dived first.  If the rounds run out, a
   bounded **sub-MIP** frees only the moved cells and the integer columns
   of the pure-integer rows the candidate still violates (so it also runs
   with `repair_rounds = 0`), plus the integer columns sharing a short row
   with them, keeps every other integer fixed, and runs
   for at most `sub_mip_time_limit` seconds (unset: max(120 s, 4 × the
   relaxation solve time) — its root LP is the relaxation with most
   integers fixed, which on a network UC costs about as much as the
   relaxation itself).  All solves go through the
   generic `LinearInterface`, so the stage works on every MIP backend.

| `dive` field | Default | Meaning |
|--------------|---------|---------|
| `enabled` | `true` | Use the dive; `false` restores the legacy round + domain-rules generator |
| `propagate` | `true` | Bound propagation (needs the retained flat LP; otherwise round + rules) |
| `verify` | `true` | Fixed-integer LP verification + repair |
| `repair_rounds` | `3` | Elastic repair rounds (`0` disables) |
| `sub_mip` | `true` | Bounded repair sub-MIP after the elastic rounds |
| `sub_mip_time_limit` | unset | Sub-MIP wall-clock limit [s]; unset = max(120, 4 × relaxation solve time) |
| `penalty` | unset | Elastic deviation penalty in raw objective units, added to the original objective; unset ⇒ pure feasibility elastic LP (deviation only), better conditioned and primal feasible from the relaxation basis |
| `elastic_algorithm` | `barrier` | Elastic LP algorithm: `barrier` (cold; crossover per `elastic_crossover`), `primal` / `dual` (warm from the relaxation basis; `primal` was the previous behaviour), `default` (backend choice) |
| `verify_crossover` | `false` | Crossover of the fixed-integer verify LP (also the `unserved_guard` verify and the sub-MIP's fixed-LP check): `false` = cold barrier without crossover (a non-optimal, not proven infeasible result is re-solved once with crossover); `true` = cold barrier + primal crossover on every verify (behaviour before 2026-12-19) |
| `verify_accept_tol` | `1e-8` | Unclear verify LP whose measured relative primal infeasibility is at or below this counts as a feasible start; `<= 0` = off |
| `verify_unclear_retry` | `false` | Verify LP neither optimal nor proven infeasible: `false` = repair the candidate (next elastic round); `true` = one re-solve with barrier + primal crossover decides (behaviour before 2026-12-20) |
| `repair_by_unit` | `true` | How the elastic LP's moves become integer targets: `true` = per commitment unit, the status u rounded (raised cells up, lowered cells down) and startup / shutdown derived from it, the unit fixed as a whole by the dive; `false` = each moved cell rounded on its own (behaviour before 2026-12-21).  Integer cells outside commitment units are always rounded per cell |
| `repair_move_tol` | `1e-4` | Smallest elastic-LP move of an integer cell that counts (absolute); smaller moves are the barrier's residual and keep the candidate. `1e-6` = behaviour before 2026-12-21 |
| `elastic_crossover` | `false` | Crossover of the elastic repair LP under `elastic_algorithm = barrier` (also the `unserved_guard` repair): `false` = cold barrier without crossover, the repair reads only the column values (a non-optimal result is re-solved once with crossover); `true` = cold barrier + primal crossover every round (behaviour before 2026-12-19).  The warm `primal` / `dual` choices are unaffected |
| `polish_vertex` | `false` | `true`: the verified (barrier, interior) start is re-solved ONCE by a warm dual simplex from the relaxation basis (fixing integer bounds keeps that basis dual feasible) and the optimal vertex is injected complete with `inject.effort = check_feasibility` (the default then), so the backend solves no fixed-integer LP itself.  A barrier point fails CPLEX's `check_feasibility` (primal infeasibility ~3e-2 on the daily weekly UC), and `solve_fixed` made CPLEX re-solve the fixed LP single-threaded for hours.  A polish that does not end optimal keeps the barrier start and `solve_fixed` |
| `polish_algorithm` | `dual` | LP of that polish: `dual` / `primal` warm simplex from the relaxation basis; `barrier` cold parallel barrier + forced crossover; `default` backend choice. |
| `elastic_time_limit` | unset | Wall-clock limit [s] of each elastic LP solve; unset = max(120, 2 × relaxation solve time), capped by `time_limit`; `<= 0` = the relaxation's `time_limit` (previous behaviour); a solve stopped by the limit is not re-solved with crossover |

The log reports the violated pure-integer rows of the plain rounding and of
the dive (grouped by `class:constraint` label), the propagation counters,
every repair round, and finally
`MIP-start[dive]: injected VERIFIED start (... start_obj=…, relax_obj=…,
relax_bound=…, gap=…%, repair_rounds=…, sub_mip=…)`.  `relax_obj` is the
primal objective of the relaxation, `relax_bound` the bound its solver
gives (`none` without one, `(approx)` when it is not a proof); the gap is to the bound.  A verified start is
injected with
`effort=solve_fixed` (the backend re-derives the dispatch from the integers,
immune to tolerance noise in the continuous part).  The time spent counts
against `solver_options.time_limit` like the other MIP-start stages.

#### Unserved-energy guard (`mip_start.unserved_guard`)

A rounded commitment that is short of capacity is still a *feasible* start:
the shortfall goes to the demand-failure variables.  When its failure cost
is small next to the objective (a few hours at VoLL in a weekly UC), the
start lies inside the MIP gap and the solver accepts it at the root, so the
run reports unserved energy and VoLL prices that a feasible commitment
avoids (SEM weeks at a 1 % gap, 400-900 MWh shed with 4.8 GW of
available thermal units off).

With the guard on, the start is built with every penalised served-load
column floored at its LP-relaxation value (`load ≥ load_relax − tolerance`):
the start may not shed more than the relaxation does.  The dive's verify /
repair then commits the units the load needs; the legacy `warmstart`
candidate gets its own fixed-integer LP check plus elastic repair rounds
(cells moved by the elastic LP are rounded away from the candidate, then the
domain rules re-run).  The floors are lifted before injection, so the MIP is
unchanged.  Battery-charge and pump demands (coupled loads) and demands with
no failure cost are never floored; a `from_file` replay is never guarded.

| `unserved_guard` field | Default | Meaning |
|------------------------|---------|---------|
| `enabled` | `true` | `false` restores the previous start (may shed load) |
| `drop_on_fail` | `false` | When no start serving the relaxation's load is found: `false` injects the unguarded start, `true` injects nothing |
| `tolerance` | `1e-6` | Shedding allowed above the relaxation's, per served-load column (raw LP units) |
| `repair_rounds` | `3` | Elastic repair rounds of the `warmstart` guard |
| `rerun_unguarded` | `false` | When the guard fails: `false` re-runs the pipeline without the floors only when they may be the cause — the guarded candidate feasible without the floors is injected as a verified (possibly shedding) start; an infeasible one is injected for backend repair, with no rerun, when a dive without the floors reproduces the guarded first dive.  `true` always re-runs it (the behaviour before 2026-12-18: on the CEN PCP day it repeated the same dive, repair rounds and sub-MIP, 268 s for the same candidate) |

The log line `MIP-start[guard]: …` reports the floored columns and, on
failure, the fallback.  The guard bounds the start only; the solver's own
heuristics can still find a shedding incumbent inside the gap (e.g. an
end-of-horizon effect).  The post-MIP check below handles that case.

#### Post-MIP unserved-energy check (`mip_start.unserved_check`)

A relative MIP gap stops the solver once the incumbent is within
`mip_gap × |objective|` of the bound, whatever that incumbent contains.  On
a weekly UC the objective is large next to the cost of a few hundred MWh at
VoLL: at `--mip-gap 0.01` the SEM weeks have a gap slack of ~0.5-1 MEUR,
while 400-1100 MWh at 500 EUR/MWh costs 0.2-0.55 MEUR.  The gap is computed
on the true cost (it is not an objective dominated by VoLL), so the solver
is right to stop.  The shedding is still avoidable, because committing more
units costs less.

The check runs after every MIP solve that ends optimal within its gap, with
or without an injected start (it is under `mip_start` but does not need
`mip_start.enabled`).  It measures the unserved energy of the result:

- the shortfall below the LP relaxation's served load, when the MIP-start
  pipeline solved a relaxation (`relax.check` or `enabled`);
- all unserved energy (`lmax − load`) otherwise.

Let `C` be its objective cost and `g` the gap the solver used (`mip_gap`,
or the backend default 1e-4).  When `gap_fraction × C / |objective| < g`,
the gap could be hiding the shedding.  The MIP is then re-solved from the
current incumbent (injected as the start) at relative gap
`max(min_gap, gap_fraction × C / |objective|)`, with `mip_gap_abs`, if set,
lowered to `gap_fraction × C`.  The result is then within
`gap_fraction × C` of the optimum, so shedding that a commitment avoids for
less is removed, and shedding that remains is economic at that tolerance.
This repeats while it applies, up to `max_rounds` times.  Shedding that
costs more than the gap slack divided by `gap_fraction` (genuine scarcity)
never triggers a re-solve.  The MIP's bounds and rows are never changed.
The re-solves draw from the remaining `time_limit` budget.  If one fails,
the previous incumbent is restored under the original options.

| `unserved_check` field | Default | Meaning |
|------------------------|---------|---------|
| `enabled` | `true` | `false` restores the pre-check behaviour: the MIP result is accepted as returned |
| `tighten` | `true` | `false` only reports: a warning gives the unserved MWh, its cost and the gap slack |
| `max_rounds` | `3` | Maximum tightened re-solves |
| `gap_fraction` | `0.5` | Target absolute gap as a fraction of the shedding cost `C` |
| `min_gap` | `1e-6` | Floor of the tightened relative gap |
| `min_unserved` | `1e-3` | Unserved energy below this (MWh) is ignored |
| `tolerance` | `1e-6` | Shortfall per served-load column ignored (raw LP units) |

#### Skipping a proven MIP and reusing the verify LP (`skip_proven`, `reuse_verify_basis`)

The bound the solver gives for the LP relaxation (its dual objective
`z_dual`; Stage 0, before the unserved-guard floors) is a lower bound of the
MIP.  A *verified* start (its fixed-integer LP solved to optimality) is an
upper bound `z_start`.  When

```
z_start − z_dual + e ≤ gap_factor · max(mip_gap · |z_start|, mip_gap_abs)
```

(`e` is the estimated error of an approximate bound, 0 for an exact one; see
[§5.5](#55-lower-bound-and-gap))

the MIP solve cannot prove anything its own gap test would not already
accept: it returns the start as its incumbent.  On a weekly PCP unit
commitment (relative gap 0.06 % < 0.5 %) HiGHS spent 1,050 s and CPLEX
361 s in the MIP, both ending at the start at the root.  With
`skip_proven.enabled` (default) the MIP is skipped.  Instead, the start's
fixed-integer LP is solved as the final LP, the same LP the post-MIP polish
/ dual recovery solves.  It gives the primal, the objective and the duals,
and the cell is reported optimal.  The log line `MIP solve SKIPPED — the
verified start is within the MIP gap … of the relaxation bound …` gives the
bound, the gap and the fixed-LP time.  The MIP is still solved when:

- the relaxation gave no bound: its solver reports none, or it ended at
  a relaxed tolerance (CPLEX "optimal with unscaled infeasibilities").  Its
  *primal* objective is not used instead: at a loose tolerance it can lie
  above the bound and make the start look proven,
- no explicit `solver_options.mip_gap` / `mip_gap_abs` is set (the gap of
  a solver default or a solver parameter file is unknown to gtopt),
- the start is not verified, or the LP has SOS2 sets,
- `root_basis_cache_file` or `dump_file` is set (they need the MIP),
- duals are written under a non-`fixed` `pricing_mode`,
- `unserved_check` is on and the start was not built under the
  unserved-energy guard,
- the fixed-integer LP fails (the start is re-injected).

The relaxation objective is the bound only if the relaxation solve ended
optimal; `gap_factor` (default 0.5) keeps a margin for its tolerances.

The dive's verify LP is the start's fixed-integer LP, solved under the
guard's floors.  With `reuse_verify_basis` (default on), its optimal basis
is kept.  When the final integer solution is the start, the final
fixed-integer LP is re-solved by dual simplex from that basis.  This holds
for every skipped MIP, and after a MIP whose incumbent carries the start's
integers.  Before the basis is installed, each nonbasic column is moved to
the bound its verify value sits at, so a served load floored at its upper
bound stays there once the floor is lifted.  The cold re-solve took 142 s
on HiGHS for a national weekly UC.  When the warm solve fails, the
LP is solved cold.  The default verify is a barrier without crossover
(`verify_crossover = false`), which leaves no basis: the reused basis is
then the one of the vertex polish (`polish_vertex = true`), or of a verify
with `verify_crossover = true`; without either the final LP is solved
cold.  `verify_crossover = true` crosses over even when the case's
relaxation options say `crossover = none` (the verify LP inherits them;
gtopt-daily writes that block): the verify then always leaves the vertex
basis the final LP starts from (PCP week, CPLEX: final LP ~0.6 s).

With `reuse_verify_solution` (default on) the final LP is not solved at
all when the verify already solved it.  Both LPs differ only by the guard's
floors on the served loads.  Lifting the floors keeps the verify point
primal feasible and its duals dual feasible, and it lowers the dual
objective by at most the sum of (floor multiplier) × (floor − original
bound).  The verify's primal and duals are published when that sum is
below 1e-6 of the objective and every single multiplier is within the dual
feasibility tolerance (1e-6 × (1 + largest cost coefficient)), so that no
small load keeps a price set by its floor.  Otherwise the final LP is
solved as described above.  The log line `served-load floor(s) priced by
the verify LP` gives the numbers.  The kind of duals does not change: a
verify without crossover gives interior duals and is reused only with
`solver_options.mip_polish_crossover = none`.
Where the optimal duals are not unique (water values, some user-constraint
and commitment duals) the reused point and a second solve may report
different, equally optimal values.  `reuse_verify_solution = false` solves
the final LP again.

A cold final LP is a true cold solve on every backend: the start resident
from the verify (its barrier point, or a basis) is dropped first
(`clear_basis`).  On CPLEX that solve runs with `CPXPARAM_Advance 0`: with
CPLEX's default `Advance 1` it crossed over directly from the verify's
barrier point on the unpresolved model (CEN weekly UC with losses: 402-410
s, against 94-100 s for a cold presolve + barrier + crossover).  On HiGHS a
resident basis made it skip presolve.  Only that one solve is cold; the
next solves of the LP see the parameters as before.

| Field | Default | Meaning |
|-------|---------|---------|
| `skip_proven.enabled` | `true` | Skip the MIP when the verified start is within the gap of the relaxation bound |
| `skip_proven.gap_factor` | `0.5` | Share of the MIP gap tolerance the start must be within, in (0, 1] |
| `reuse_verify_basis` | `true` | Warm-start the final fixed-integer LP from the verify LP's basis |
| `reuse_verify_solution` | `true` | Publish the verify LP's solution as the final one when it is optimal for it |

Every `mip_start` field with its default is also listed in the options
reference: [Planning Options — MipStartOptions](../planning-options.md#mipstartoptions-monolithic_optionsmip_start).

Log lines `MIP unserved-check: …` report each round (gap, objective,
remaining MWh).  `SystemLP::resolve … unserved check: X -> Y MWh` gives the
summary.  A warning remains when the final result still sheds load inside
the gap (`tighten=false`, `max_rounds` reached, or a failed re-solve).

Measured on three weeks of the SEM PLEXOS Forecast Model 2024-2032 (SEM
Committee, [SEM-25-010](https://www.semcommittee.com/publications/sem-25-010-sem-plexos-model-validation-2024-2032-and-backcast-report),
2025; converted with `plexos2gtopt`),
`--mip-gap 0.01`, unserved energy in MWh:

| Week (2025) | guard off, check off | guard off, check on | no start, check off | no start, check on | defaults |
|-------------|---------------------:|--------------------:|--------------------:|-------------------:|---------:|
| 04-14 | 401.5 | 0 (1 round) | 422.1 | 0 (2 rounds) | 0 |
| 07-14 | 1092.2 | 0 (3 rounds) | 406.6 | 0 (1 round) | 0 |
| 10-13 | 566.8 | 0 (2 rounds) | 1518.3 | 0 (1 round) | 0 |

Each removal also lowers the objective (by 0.2-0.7 %).  The "no start"
columns show the solver's own incumbents shedding inside the gap, which
the start-side guard cannot prevent.  With the defaults the guard
already gives a shed-free start and the check does not re-solve.

Three optional files extend the pipeline across runs and tools:

| Field | Direction | Purpose |
|-------|-----------|---------|
| `dump_file` | write | Dump this solve's integer solution after the MIP completes |
| `from_file` | read | **Replay** a previous `dump_file` instead of the round+rules candidate (enables cross-solver hand-off, e.g. HiGHS incumbent → cuOpt start) |
| `seed_solution_file` | read | External commitment **seed** CSV consumed by `SeedCommitmentRule`, which runs first in the domain pipeline; unmatched elements keep the rounded value. Any producer works: previous-day PLEXOS/gtopt, uninodal cascade, an ML predictor. Two key forms, mixable in one file (empty cell = the other key): `generator_uid,block_uid,u` (the commitment gating that generator) and `commitment_uid,block_uid,u` (that commitment's own integer status; for a configuration commitment its y, never the continuous member shares; wins over a generator row). See below |

**Seed semantics.**  A seed row names a status column by (key, block):
the block is the first block of the commitment period (a
`Block.commitment_cell` period is keyed by its first block, as in
`Commitment/status_sol`), so `status_sol` rows map 1:1 onto
`commitment_uid,block_uid,u` seed rows.  Member shares u_k of a
configuration are never seeded (neither by their generator nor by the
synthetic member uid): the configuration's y is the integer, and the
backend completes the shares.  Precedence: column bounds > seed >
rounded relaxation.  A seeded value is clamped to the status column's
bounds, so `fixed_status`, the `initial_hours` carry-over window and
must-run keep their value, exactly as the rounding stage clamps; the
min-up/down repair never extends a run across such a bound either.  The
log reports `MIP-start seed: loaded N statuses (G by generator, C by
commitment), overrode K targets`, and one warning counts the rows that
matched no unit/block, an unknown commitment uid, or a non-integer
(`relax`, member) commitment; they are ignored, never an error.

MIP starts are supported natively by CPLEX/Gurobi/HiGHS/SCIP/MindOpt;
cuOpt and CBC buffer the start and replay it at solve time.

### 4.6 AC validation of the DC dispatch (`ac_check`)

A transmission expansion plan from the DC (Kirchhoff) model is a
dispatch that ignores voltages, reactive power and the real losses.
`model_options.ac_check = "report"` checks it after the solve of each
(scene, phase): every (scenario, stage, block) is rebuilt as an AC
operating point from the same LP solution and solved by Newton–Raphson
([formulation §5.6 ter](../formulation/mathematical-formulation.md#56-ter-ac-validation-of-the-dc-dispatch)):

1. **P injections** are the LP's own: generation, served load, storage,
   DC links, read from the bus balance rows, so every element that
   books energy at a bus is covered without a per-element list;
2. **Q** from `Demand.qload` (or `power_factor`) scaled by the served
   share, PQ units at their `power_factor`, bus and line shunts,
   capacitor banks;
3. **network** of the block: lines in service and built in that stage
   (expansion candidates enter with their full impedance once built,
   as in the fixed-X DC Kirchhoff rows), taps and phase shifters;
4. **PV buses** from `Generator.vset`, with PV → PQ switching at
   `qmin`/`qmax` (or the `smax` circle), MATPOWER-style;
5. **slack**: the AC losses exceed the DC ones; the mismatch is spread
   over the island's dispatched units by headroom (`ac_check_slack =
   headroom`, default), by pmax, or left to the slack bus (`single`).
   Units pushed past their limits are flagged.

**Mixed DC + LinDistFlow networks** (`network_model = "lindistflow"`
with `ldf_voltage_max`, or all LinDistFlow).  `ac_check` used to skip
them, and `ldf_ac_check` checks only the LinDistFlow areas, each from a
reference bus: the DC backbone was never AC-checked.
`ac_check_lindistflow = "system"` runs the check above over the whole
network in one power flow per block.  The DC zone is read as in the DC
model; a LinDistFlow bus takes its P and Q from the LP's own active
and reactive balances (the line terms, the booked `ldf_*loss_*`
constants and the LP's shunt, charging and capacitor injections
removed, as `ldf_ac_check` does), so its PQ units stay at their LP Q
and its demands at their LP Q.  Boundary and feeder transformers with
an optimised tap (`tap_ratio_min`/`max`) are at the solved tap
√(w_a/y).  The Newton start is the LP's LinDistFlow magnitudes √w on
the DC angles (`ac_check_cold_start = ldf`, the default of this mode).
Units with `vset` are PV buses in both zones (`ac_check_voltage_control
= false` turns them all PQ, the no-control reference;
`ac_check_pv_dispatched` makes an undispatched unit PQ).  A PV bus at
the receiving end of a resistive line cannot hold its |V| and import
its P, whatever Q it injects (the received power of a line with both
magnitudes fixed is capped near V₁V₂/|Z| − V₂²R/|Z|²): when the Newton
with every PV bus at its set point fails, the PV buses beyond their Q
range at its best iterate are held at that limit as PQ buses and the
flow is re-solved (`ac_check_q_limits_retry`, on by default in this
mode; the usual switching after convergence follows).  The slack of
each island is the first bus of `ac_check_slack_buses` in it, else its
`reference_theta` bus (logged).  It is a report: `derate` and the
calibration act on the DC LP and run as `report` here.

**Which blocks.**  `ac_check_blocks = "selected"` (default) checks only
representative blocks, picked once from the DC dispatch of the first
solve by `ac_check_block_selectors` (default `peak_net_demand`,
`solar_peak`, `night` = lowest net demand, one each per (scenario,
stage); also `peak_demand`, `min_demand`, `max_flow`, `hours`, `uids`;
ties by block uid).  The log names each block and its reason, and
`ac_check_selected_blocks_s*_p*.csv` lists them.  A subset is faster,
but it can miss a binding block (a shoulder hour with a congested
corridor, a low-voltage hour that is not the net-demand minimum):
**iterate with the subset; run with `ac_check_blocks = "all"` once
before reporting results.**  Under `derate`, the derates found on the
checked blocks stay on them (`ac_check_subset_apply = "checked"`), or
the tightest Q/rating of each line is extended to every block of its
stage (`stage`) or of the horizon (`all`), a tightening only.

**Parallelism.**  The blocks run on the solver work pool
(`make_solver_work_pool`, the LP pools' CPU factor, memory limit and
CPU-load gate; `ac_check_threads`: 0 = that pool, 1 = sequential, N
threads), in groups (`ac_check_chunk_mode`, after the SDDP aperture
chunks): `chunked` (default, `ac_check_chunk_size` blocks; unset:
K = max(⌈n / (4·threads)⌉, min(8, n)), about four tasks per thread so
expensive blocks (peaks) balance out, and at least eight blocks so the
warm-start chain of a task pays off: on ACTIVSg2000 the Newton
iterations per block fall from 5.1 at K = 1 to 3.3 at K = 8 and 3.0 for
one chain), `per_scene` (one task per
(scenario, stage)) or `per_block`.  Tasks are submitted most expensive
first, by their blocks' Newton iterations in the previous check.
In a task the blocks go by net load (demand − VRE) on one solver
workspace, each written to its own result slot; derate updates,
overload lists, reactive candidates and CSVs are reduced serially in
block order afterwards.  With a fixed `ac_check_chunk_size` (or
`per_scene` / `per_block`) the groups are fixed by the case and the
results are bit-identical for any `ac_check_threads`; the automatic K
follows the thread count, so the warm-start chains and the results
then differ within the Newton tolerance.  The
derate iterations stay sequential around it.

**Newton linear algebra.**  Each task keeps one `acpf::NewtonWorkspace`
per island: the minimum-degree unknown order, the Jacobian's CSC pattern
with its assembly scatter map, and a sparse LU from the backend-neutral
layer `sparse_lu.hpp` (`ac_check_linear_solver`: builtin, KLU, Eigen,
SuperLU; the last three only in builds configured with
`-DGTOPT_SPARSE_LU_<NAME>=ON`).  While the structure holds (same buses, adjacency and PV set:
the blocks of a stage) the pattern is analysed once and every Newton
iteration refactors with the stored pivot sequence; a PV → PQ switch
re-analyses, a vanishing pivot re-pivots (or falls back to the dense
LU; the builtin's pivot test is `ac_check_lu_pivot_mode`, relative to the
row by default, plus the growth check `ac_check_lu_growth_limit`).  The backends agree to 1e-14 p.u. and give the same Newton
iterations; `auto` takes the builtin LU, which matched or beat KLU end
to end on IEEE 118 and ACTIVSg2000 with less memory per thread (numbers
in planning-options.md).  The report gives, per block, convergence,
the voltage range and breaches, MVA overloads against `Line.smax` (or
the MW limit as a flagged fallback), Q-limit hits, AC vs DC losses and
the slack share of each unit; a horizon summary with the worst blocks
goes to the log.

`ac_check = "derate"` closes the loop heuristically: the reactive flow
of each line takes its share of the MVA rating
($`\lvert f\rvert \le \sqrt{S^2 - Q_{AC}^2}`$), the AC-minus-DC loss is
booked as a fixed withdrawal at the receiving bus, and the LP is
re-solved until the limits move less than `ac_check_derate_tolerance`.
It is a sequential LP on the flow limits, not an AC-OPF: voltage
limits are reported, not enforced.  After the first re-solve the
limits move a damped share of the way (`ac_check_derate_damping`); an
iteration whose LP is infeasible is rolled back to the last solved
plan, and a loop that hits `ac_check_iterations` logs the remaining gap
and keeps the last solved plan.  A block where Newton fails is reported
AC-infeasible (CSV columns `mismatch`, `mismatch_bus`, and `vmin` /
`vmin_bus` of the best iterate) instead of being skipped silently.

**Derate with expansion.**  With free investment the derated limits
re-route the expansion every iteration and the loop can oscillate.
`ac_check_derate_strategy` (30 re-solves at most, damping 0.5):

| Case | `free` | `freeze` (after 2) | `monotone` (default) | `capacity_cuts` |
|------|--------|--------------------|----------------------|-----------------|
| `ac_check_garver` | stops, gap 8.6 MW | 10 re-solves | 11 re-solves | stops, gap 8.4 MW |
| `ac_check_ieee118_tep` | stops, gap 10.1 MW | 12 re-solves | 14 re-solves | stops, gap 1.0 MW |
| `ac_check_garver_smax` (fixed lines) | — | — | 8 re-solves | — |

`monotone` (a line's derating never shrinks, so its limits only
tighten) converges and keeps the investment free; `freeze` converges
by fixing it.

**AC vs DC losses.**  With the default `loss_segments = 1` the LP loss
of a line is the secant of $`R f^2 / V^2`$ over $`\pm`$`tmax`, so at
flows well below `tmax` it overstates the loss (≈ 3× on
`ac_check_garver`, 2× on `ac_check_ieee118_tep`); the AC check reports
both.  `derate` books the difference (negative then) at the receiving
bus, so the corrected balance carries the AC loss; it does not add to
the LP loss.  Use more `loss_segments` (or a `tmax` near the real
range) for LP losses close to AC.  AC / DC loss ratio:

| Case | 1 segment | 1 seg. + derate `constant` | 1 seg. + `tangent` | 8 segments | 8 seg. + derate |
|------|-----------|-----------------------------|--------------------|------------|-----------------|
| `ac_check_garver` | 0.28 | 0.30 (11 it.) | 0.30 (11 it.) | 1.03 | 1.03 (8 it.) |
| `ac_check_ieee118_tep` | 0.49 | 0.53 (14 it.) | 0.54 (no conv.) | 1.00 | 1.00 (13 it.) |

`ac_check_loss_update = "tangent"` (iterative loss factors, the
tangent of $`R f^2`$ at the LP flow) cannot correct a secant that is
steeper than the AC tangent: the factor is clamped at 0 there (a
negative one rewards flow), so it equals `constant`; with
`line_losses_mode = none` it does not converge (Garver gap 0.37 MW,
IEEE 118 8.9 MW in 30) while `constant` does.  Fixing the loss model of
the DC plan itself (`loss_segments`) is what closes the gap.

Why `tangent` oscillates: its slope (2 L_AC − L_DC)/|f0| is taken at
the LP flow f0.  With a piecewise LP loss model f0 jumps between LP
vertices (segment breakpoints) when the slope changes slightly, so the
target is discontinuous in the applied booking.  The damped step
(halved on growth, floor 0.05) does not help: on IEEE 300 the step
reaches 0.05 and the objective still swings by about 1000 \$/h, with a 3 MW
change after 10 iterations.  `ac_check_loss_update = "loss_factors"`
takes the slope from the AC point instead (2 r |P| t²/|V_send|² less the
LP's own slope 2 r |f0|).  That target moves smoothly with the
dispatch: the same run converges geometrically (max change 191.7 →
0.15 MW, halving every iteration at step 0.5) to an LMP MAPE of 1.32 %
against the AC-OPF, against 1.74 % for `tangent`, which has not settled
([`cases/ac_lmp_ieee300`](../../cases/ac_lmp_ieee300/README.md)).
Prefer `loss_factors`; `tangent` stays for comparison.

Without LP losses the booking is the whole loss of the line, linear in
the signed flow: any slope c > 0 makes c·s·f + (L_AC − c|f0|) negative
at small or reversed flows (phantom generation; on IEEE 300 an LMP of
−20.7 \$/MWh and an objective below the lossless DC optimum).  Such
lines book the constant only, and a warning says so when
`line_losses_mode = none`.

**Built candidates: fixed X.**  An expandable line enters the AC
network once its installed capacity is above 1e-6 MW, always with its
own `reactance` / `resistance` / `shunt_q`: modules raise the rating,
not the admittance, exactly as in the DC Kirchhoff rows.

*Proposal (not implemented): parallel-circuit modules.*  A per-line
option (e.g. `expansion_impedance = "parallel"`) would treat each
module as one more identical circuit, so with $n$ built circuits
$`x = x_1 / n`$, $`r = r_1 / n`$, $`b = n\,b_1`$ and the rating
$`n\,S_1`$.  In the AC check this is exact (the built $n$ is known).
In the DC LP the susceptance becomes $`n/x_1`$, which is bilinear in
($n$, $\theta$); it needs the disjunctive per-circuit form (one flow
variable and one big-M KVL pair per candidate circuit, integer
modules) — the candidate-line KVL of `fix/kvl-candidate-lines`
extended from one to $n$ circuits.  Continuous modules keep the
fixed-X model.

**Reactive and system-strength calibration** (`ac_check_calibrate`).
`derate` adjusts flow limits, not reactive support: a block whose
voltage collapses (no AC solution) or sags below `vmin_pu` stays so.
The calibration loop gives the LP the reactive and fault-level reserve
requirements of the reserve zones ([input §3.18](../input-data.md),
[formulation §5.9](../formulation/mathematical-formulation.md)) and
sizes them from the AC network; it runs before any derating:

1. solve the LP, run the AC check;
2. `voltage`: in every block that is AC-infeasible or has a zone bus
   below its `vmin_pu`, add a virtual SVC (|V| held at `vmin_pu`,
   unlimited Q) at each flagged zone's pilot bus (`pilot_bus`, else its
   worst PQ bus) and re-run Newton (if it still fails, SVCs at every
   breaching PQ bus of the zone).  The SVC output is the deficit
   $\Delta Q_{z,b}$; the requirement becomes
   $`\max(Q_{req}, Q_{provided} + \Delta Q + \text{margin})`$ for that
   block (`ac_check_calibrate_margin`).  $`Q_{provided}`$ counts a
   provision limited only by its own bound (an existing unit: $`S`$,
   times $`\min(1, p/p_{min})`$ under the online-share row) at that
   capability, since its LP value is arbitrary while the requirement is
   slack, and an investment- or commitment-linked one at its LP value;
   the result does not depend on the LP solver.  Absorption alike at `vmax_pu`
   for `reactive_absorb_req`.  A bus counts as breaching more than
   1e-3 p.u. beyond its limit (the fixed-weight increments approach the
   limit geometrically).  PV buses, the reference bus and units with
   nothing built are never pilots, and a source at the reference bus has
   weight 0.  With `ac_check_calibrate_slack_q` a block with every |V|
   in band but the slack unit's Q above its qmax is a deficit too: the
   injection at the zone's weakest bus that brings it back (secant on
   Newton), repeated only while the excess falls by at least 10 % per
   pass.  On the first pass the unset effectiveness
   factors become Q–V sensitivities relative to the pilot bus (B'');
3. `strength` (first pass): the fault-level contributions of the
   provisions and the base $S_0$ of the other online synchronous units
   from the Z-bus of the block (first-order superposition);
4. re-solve and repeat until no requirement rises, at most
   `ac_check_iterations` passes.  On a MIP each re-solve first releases
   the integer columns the post-MIP polish fixed (the previous plan is
   the MIP start): a raised requirement may need more investment.  Requirements never decrease, so the
   loop is monotone and cannot oscillate; every change is written to
   `ac_check_calibration_s*_p*` (Parquet, or CSV with `output_format =
   csv`; pass, zone, quantity, block, bus,
   before, after, deficit).

The calibration works on the blocks the check solves: every block under
`ac_check_blocks = all`, the representative blocks under `selected`
(the default; a requirement of an unchecked block is not raised).  Its
power flows run serially from a flat start (an AC-infeasible block is
sized from the best flat-start iterate), never from a warm or DC start,
so the result does not depend on `ac_check_cold_start`,
`ac_check_threads` or the block order.
While calibrating, an expandable unit holds voltage with the built share
of its reactive range only (nothing built: a PQ bus), and an expandable
capacitor bank without `q_step` counts as one step of its built size;
`ac_check` without `ac_check_calibrate` keeps the earlier treatment.
A continuous bank (`ac_check_shunt_dispatch = auto`) at a bus a virtual
SVC holds is used first: the deficit is the SVC's Q beyond the bank's
range at |V|².
The calibration solves always run the power flow, also under
`ac_check_validator = opf` (the virtual SVCs are read from its bus Q).

**Which zones.**  Explicit zones first: zones with a `reactive_req` /
`reactive_absorb_req` (or `fault_level_req` / `scr_min`) are calibrated
when they set `auto_calibrate`, and no zone is added.  Otherwise
`ac_check_calibrate_zones` decides: `reserve` (default) gives every
existing ReserveZone a calibrated reactive requirement (start 0), its
provisions reused (each linked generator brings its `qmax`), and
attaches every capacitor bank without a provision to the zones holding
its bus (all zones when none does); with no reserve zone in the case —
or with `system` — one system-wide zone `ac_system` gets a provision per
generator with reactive data (`vset`, `qmax` or `smax`) and per
capacitor bank; `explicit` adds nothing.  The added requirements are
priced at `reserve_shortage_cost`, else `demand_fail_cost`.

Calibration is the planning analogue of the reactive-reserve and
system-strength requirements system operators impose (see
[reactive and system-strength reserve](reactive-strength-reserve.md)).
A tighter alternative, not implemented, is to add AC-feasibility cuts
(Benders cuts of an AC-OPF subproblem on the investment) instead of
zonal requirements.

**Validation.**  `tools/ac_check_vs_pandapower.py` solves the
MATPOWER cases of `pandapower.networks` with pandapower 3.5 (Newton,
flat start, `tolerance_mva = 1e-11`, `trafo_model = "pi"`, the MATPOWER
branch model), rebuilds each as a one-block gtopt DC case with the AC
fields and pandapower's dispatch (slack unit free, `ac_check_slack =
single`, `ac_check_tolerance = 1e-11`), and compares the AC check:

| Case | Q limits | Buses | Branches | max \|ΔV\| [p.u.] | max \|Δθ\| [rad] | AC − DC slack P, gtopt / pandapower [MW] | Newton it. | Q-limit hits¹ | AC time [ms] |
|------|----------|-------|----------|------------------|-----------------|-------------------------------------------|------------|---------------|--------------|
| case14 | off | 14 | 20 | 4.9e-15 | 5.0e-15 | 13.393272 / 13.393272 | 5 | 1 | 0.7 |
| case14 | on | 14 | 20 | 4.9e-15 | 5.0e-15 | 13.393272 / 13.393272 | 5 | 1 | 0.7 |
| case57 | off | 57 | 80 | 9.9e-15 | 9.5e-15 | 30.290208 / 30.290208 | 6 | 1 | 4.0 |
| case57 | on | 57 | 80 | 9.9e-15 | 9.5e-15 | 30.290208 / 30.290208 | 6 | 1 | 4.1 |
| case118 | off | 118 | 186 | 5.1e-15 | 8.0e-15 | 133.125676 / 133.125676 | 6 | 1 | 6.0 |
| case118 | on | 118 | 186 | 5.2e-15 | 6.6e-15 | 132.743614 / 132.743614 | 10 | 7 | 10.1 |

¹ PV → PQ switches plus the slack bus's Q outside its unit range (the
one hit with the limits off).  pandapower's default `trafo_model = "t"`
adds a small shunt conductance to the off-nominal transformers of
case118 (0.044 MW of slack), which gtopt's π branch does not model.

---

## 5. Implementation

### 5.1 Architecture

```text
gtopt_main()
  |
  +-> validate_planning(planning)   ← JSON input validation
  |
  +-> PlanningLP::resolve()
        |
        +-> make_planning_method(options, num_phases)
        |     |
        |     +-> MonolithicMethod  (default, or SDDP fallback for 1 phase)
        |     +-> SDDPPlanningMethod (when method="sddp" and phases >= 2)
        |
        +-> solver->solve(planning_lp, lp_opts)
```

### 5.2 Input Validation

Before LP construction, `gtopt_main()` calls `validate_planning()` to
check the JSON input for structural correctness: missing required fields,
invalid UIDs, inconsistent array sizes, and other semantic errors.
Validation errors are reported with specific messages and the solver
exits before any LP is assembled.

### 5.3 MonolithicMethod::solve()

1. **Load boundary cuts** (if configured) --- before parallel dispatch
2. **Write LP debug files** (if `lp_debug` enabled)
3. **Parallel scene dispatch** --- each scene submitted to work pool
4. **Per-scene**: `resolve_scene_phases()` solves phases sequentially,
   propagating state variable values between phases
5. **Collect results** --- wait for all futures, report timing

### 5.4 Log Directory

By default, the `log_directory` resolves to `<output_directory>/logs`
(e.g., `output/logs`), consolidating all solver output under a single
root directory.  Both the monolithic and SDDP solvers use this directory
for error LP dumps and diagnostic files.  Set `log_directory` explicitly
in the JSON to override this default.

### 5.5 Lower bound and gap

After each solve gtopt reads the lower bound the solver gives, before any
fixed-integer pass (whose LP is a restriction of the MIP and bounds nothing).
It is published per (scene, phase) in `solution.csv` (`best_bound`,
`bound_gap_abs`, `bound_gap`, `bound_kind`, `relaxed_tolerance`; see
[usage](../usage.md)) and in `solver_status.json`:

```json
"solve_bounds": [
  { "scene": 1, "phase": 1, "objective": 1002000.0,
    "best_bound": 998500.0, "gap_abs": 3500.0, "gap": 0.003493,
    "approximate": true, "bound_error": 1002.0,
    "relaxed_tolerance": false, "mip_skipped": true }
]
```

With `"approximate": true` (`bound_kind` `approximate`) the bound holds only
within the solver's tolerances: it is not a proof.  `bound_error` estimates how
far below it the optimum may lie.  For an LP it is the distance between the
primal and dual objectives the solver ended with, at least 1e-6 of their size,
plus what was charged for the columns without a finite side (below).
`skip_proven` accepts such a bound only if the gap still holds with
`bound_error` added.  `mip_skipped` is written when the start was proven:
`true` if the MIP was not solved.  The gap is that of the *published* solution, so the polish of an
incumbent lowers it.  A member that is not known is not written.  When the MIP was
skipped, or ended without a bound, the bound is that of its LP relaxation.
A refinement that re-solves with the integers fixed (`ac_check`, contingency
rows) leaves no bound: that LP does not bound the MIP.  In confidential
market mode `solve_bounds` is not written and the two absolute columns are
empty.

| Solver | MIP bound | LP bound |
|--------|-----------|----------|
| CPLEX | `CPXgetbestobjval` | objective of an optimal basis; `CPX_DUAL_OBJ` without crossover (approximate) |
| HiGHS | `mip_dual_bound` | objective of an optimal basis; from the row duals without one (approximate) |
| Gurobi | `ObjBound` | objective of an optimal basis; from the row duals (`Pi`) without one (approximate) |
| MindOpt | `DualObjVal`, only with an incumbent | `DualObjVal` |
| CBC / CLP | `getBestPossibleObjValue` | from the row duals |
| SCIP | `SCIPgetDualbound` | `SCIPgetDualbound` |
| cuOpt | `cuOptGetSolutionBound` (approximate) | from the row duals; not cuOpt's own dual objective, which its simplex and barrier copy from the primal one; approximate when `relaxed_tolerance` is true |

The cuOpt barrier reports "Optimal" also for an LP that only meets its relaxed
tolerances.  `relaxed_tolerance` tells this for LPs with the gtopt fork of cuOpt
(26.10.1-plx.2 on); with the original cuOpt, and for every MIP, it is not
written.  The duals of such an end, and SDDP cuts built from them, are less
precise: gtopt logs one warning per process and accepts the solution as before.

From cuOpt 26.10 on, no MIP bound of cuOpt is reported when `cuopt.cfg` /
`cuopt.prm` turns `mip_knapsack_cuts` on, because the cuts can make that bound
invalid (seen on 26.10.1; no later release is confirmed fixed).

A bound "from the row duals" `y` is the weak-duality value with the reduced
costs recomputed as `c − A'y`, so it is valid for any `y`; the reduced costs
of the solver are not used.  Only a column without a finite bound on the side
its reduced cost `d_j` selects needs more.  There `d_j` is accepted up to the
solver's dual tolerance (at most 1e-6) times the scale of that column,
`1 + |c_j| + Σ_i |a_ij y_i|`, and `2 |d_j| max(|x_j|, 1)` is subtracted: an
estimate and not a proof, so the bound is `approximate` unless `d_j` is mere
round-off.  A larger `d_j` gives no bound.

### 5.6 Single-Phase SDDP Fallback

When `method: "sddp"` is requested but only 1 phase exists, the
factory automatically falls back to the monolithic solver with an
informational log message.  This prevents the SDDP "requires at least
2 phases" error.

---

## 6. References

<a id="monolithic-ref1"></a>
[1] J. F. Benders, "Partitioning procedures for solving mixed-variables
programming problems," *Numerische Mathematik*, vol. 4, pp. 238--252,
1962. DOI: [10.1007/BF01386316](https://doi.org/10.1007/BF01386316)

---

## See Also

- [SDDP Method](sddp.md) --- SDDP solver documentation
  (iterative decomposition, cut persistence, hot-start)
- [Usage Guide](../usage.md) --- CLI reference and output interpretation
- [Input Data Reference](../input-data.md) --- JSON input format specification
- [Mathematical Formulation](../formulation/mathematical-formulation.md)
  --- LP/MIP formulation details
- [Planning Guide](../planning-guide.md) --- worked examples and time
  structure concepts
