# SDDP Solver — Stochastic Dual Dynamic Programming in GTOpt

The methods and their validation are described in the gtopt paper,
M. Matus et al., engrXiv 2026, DOI
[10.31224/8872](https://doi.org/10.31224/8872); see
[publications](../../PUBLICATIONS.md) for the related papers.

## 1. Introduction

The **SDDP solver** in GTOpt implements a **Nested Benders Decomposition**
(NBD) algorithm — also known as **Stochastic Dual Dynamic Programming**
(SDDP) — to decompose the multi-phase power system planning problem into
smaller, per-phase LP subproblems.  This enables the solver to handle
long-horizon problems (many phases/stages) that would be computationally
expensive or memory-intensive to solve monolithically.

The SDDP solver is an alternative to the default **monolithic solver**,
which assembles and solves the entire LP in one shot.  Both solvers produce
equivalent optimal solutions; the SDDP solver trades a single large LP for
multiple smaller LP solves connected by Benders optimality cuts.

### When to use SDDP

| Criterion | Monolithic | SDDP |
|-----------|-----------|------|
| Number of phases | 1–3 | ≥ 2 (designed for 5+) |
| Memory footprint | Large (full LP in memory) | Smaller (per-phase LPs) |
| State variables | Not required | Reservoir volumes, battery SoC, capacity expansion |
| Convergence guarantee | Exact (single solve) | Iterative convergence (exact at optimality) |
| Parallelism | Phases solved sequentially within one LP | Scenes solved in parallel |

---

## 2. Theoretical Background

### 2.1 Benders Decomposition

**Benders decomposition** [[1]](#ref1) is a divide-and-conquer technique for
structured linear programs.  Consider a two-stage LP:

```math
\min_{x, y} \quad c^T x + d^T y
\quad \text{s.t.} \quad Ax + By \ge b, \; x \ge 0, \; y \in Y
```

The key insight is that for fixed first-stage decisions $\bar{y}$, the
residual (second-stage) problem in $x$ can be solved independently:

```math
\min_x \; c^T x \quad \text{s.t.} \quad Ax \ge b - B\bar{y}, \; x \ge 0
```

The dual of this residual provides **sensitivity information** (dual
variables / reduced costs) that quantifies how changes in $\bar{y}$ affect
the second-stage cost.  This information is encoded as a **Benders
optimality cut**:

$$
\alpha \ge z^*_2 + \pi^T (y - \bar{y})
$$

where $z^*_2$ is the second-stage objective value, $\pi$ are the reduced
costs of the linking (state) variables, and $\alpha$ is an auxiliary variable
representing the second-stage cost approximation.

The master problem iteratively refines its decisions by accumulating cuts:

```math
\min_{y, \alpha} \; d^T y + \alpha \quad \text{s.t.} \; y \in Y, \;
\{\text{accumulated cuts}\}
```

**Convergence** is guaranteed when the gap between the master lower bound
(LB) and the actual second-stage cost upper bound (UB) falls below a
tolerance.

### 2.2 Nested Benders Decomposition (SDDP)

For multi-stage problems (more than two stages), **Nested Benders
Decomposition** [[2]](#ref2) applies the Benders technique recursively.
Each stage $t$ has:

- **State variables** $x_t$ (e.g., reservoir volume, battery SoC) that
  link to stage $t+1$
- **Operating variables** (generation dispatch, line flows, demand served)
- A **future cost function** $\alpha_t$ approximated by accumulated cuts

The algorithm iterates between:

1. **Forward pass**: solve stages 1 → T sequentially, fixing state variables
   from the previous stage's solution (trial values)
2. **Backward pass**: solve stages T → 1 in reverse, computing Benders cuts
   from the dual information of each stage and adding them to the previous
   stage's LP

This is the classic **SDDP algorithm** introduced by Pereira and Pinto
[[3]](#ref3) for hydrothermal scheduling, later generalized by Shapiro
[[4]](#ref4) and others.

### 2.3 Optimality Cut Formula

In GTOpt's SDDP solver, the optimality cut added to phase $t-1$ from phase
$t$ is:

$$
\alpha_{t-1} \ge z_t^* + \sum_{i \in S} \text{rc}_i \cdot (x_{t-1,i} - \hat{v}_i)
$$

where:
- $z_t^*$ is the optimal objective of phase $t$ (including its own $\alpha_t$)
- $S$ is the set of state-variable links between phases $t-1$ and $t$
- $\text{rc}_i$ is the reduced cost of the dependent column for state variable
  $i$ in phase $t$'s LP, in physical units: the LP reduced cost divided by
  the dependent column's **own** scale factor (times `scale_objective`).
  Under Ruiz equilibration the source and dependent columns get different
  scales, so using the source column's scale would skew every slope (see
  [SDDP cut validity](../formulation/sddp-cut-validity.md))
- $x_{t-1,i}$ is the source column in phase $t-1$
- $\hat{v}_i$ is the trial value used in the forward pass

This cut is a linear outer approximation of the true future cost function.
As iterations proceed, the piecewise-linear approximation converges to the
exact cost-to-go function [[3]](#ref3)[[4]](#ref4).

### 2.4 Elastic Filter for Feasibility

When a forward-pass subproblem is infeasible (the trial values from the
previous phase violate the current phase's constraints), the solver applies
an **elastic filter** — a technique from the PLP hydrothermal scheduler
[[5]](#ref5)[[6]](#ref6).

The elastic filter:
1. **Clones** the LP (using `LinearInterface::clone()`, which calls
   `OsiSolverInterface::clone()` — the same pattern as PLP's
   `osi_lp_get_feasible_cut`)
2. **Relaxes** fixed state-variable columns to their physical source bounds
3. Adds **penalized slack variables** (`s⁺`, `s⁻`) to allow violation:
   $x_i + s_i^+ - s_i^- = \hat{v}_i$
4. **Solves** the cloned LP with the elastic objective
5. **Extracts** dual information for cut generation
6. **Discards** the clone — the original LP is never modified

This approach follows the PLP pattern in `osicallsc.cpp` (`osi_lp_get_feasible_cut`),
where the LP is cloned before applying elastic modifications, ensuring the
underlying LP state remains clean for subsequent iterations.

**Slack price.**  Every elastic slack (forward filter, aperture
feasibility cuts, chinneck, the state-violation slacks and the elastic
value cut of `aperture_failure_value = elastic`) is priced as energy at
VOLL: `V × |energy_equivalent_factor| × probability × discount` per
physical state unit, with

$$V = \max(1,\ V_{sys})\ \text{USD/MWh},\qquad
V_{sys} = \begin{cases}\texttt{demand\_fail\_cost} & \text{if } > 0\\
\max_d \texttt{Demand.fcost}_d & \text{otherwise}\end{cases}$$

(`PlanningOptionsLP::elastic_voll`, `system_voll`).  $V_{sys}$ is the
system VOLL: the positive global `demand_fail_cost` (1000 USD/MWh when
unset), else the largest finite positive per-demand curtailment price
(inline `Demand.fcost`, `Demand.fail_segments` and global
`demand_fail_segments` costs; sheddable demands only).  Cases that carry
the VOLL on every demand with `demand_fail_cost: 0` (older `plp2gtopt`
output, multi-country cases) thus price the slacks at that VOLL, e.g.
467.2 USD/MWh.  The accepted elastic repair (`forward_accept_elastic`)
prices the state energy it invents at the same $V$ (each cascade level
at its own); it is the cheapest repair, found without the operating and
future cost of the phase, which is then solved at the repaired state.  The 1 USD/MWh is a fallback
price: the price floor used when VOLL is absent or below 1 USD/MWh, not
a default (`demand_fail_cost` keeps its own, 1000 USD/MWh when unset).
E.g. hard demand (`Demand.forced`) with `demand_fail_cost: 0`: the
elastic slacks still need a price, so the 1 USD/MWh fallback applies and
the elastic cuts never lose their cost.  Validation logs one warning
"elastic slack price base = 1 USD/MWh (no VOLL: hard demand)" naming
every place (global, cascade base, level overlay) where it applies, unless
a demand carries a price of at least 1 USD/MWh.  It
does not touch the demand: `demand_fail_cost: 0` still prices no
curtailment of a demand without `fcost`.  Examples: 0 or 0.5 USD/MWh, no
priced demand → 1 USD/MWh; 0 with every `Demand.fcost` = 467.2 USD/MWh →
467.2 USD/MWh; 492.4 USD/MWh → 492.4 USD/MWh (a dearer `fcost` does not
enter); unset (every demand forced or not) → 1000 USD/MWh.

Default weighting (`model_options.elastic_cost_model = penalty`): the
uniform price $b \times V$ (b = the mean factor of the phase's states)
on every state, per physical unit.  The opt-in
`elastic_cost_model = energy` (`sddp_options.elastic_energy_alpha = 1`)
puts each state at its own price $V \times |f_i|$ — an hm³ of a
reservoir, a MWh of a battery and a km³ of line pack are each valued by
the energy they carry.  `capainst` takes its investment cost under both
models (table below).

Energy factor $f_i$ of each state (or its direct money price), and
whether the elastic clones relax it:

| State | Unit | $f_i$ / price | Relaxed |
|---|---|---|---|
| Reservoir (hydro, gas tanks) | hm³ (volume unit) | downstream hydro chain / `flow_conversion_rate` | yes |
| Battery, Thermal / H2 / NH3 / Commodity storage | MWh (carrier unit) | mean `output_efficiency` | yes |
| LngTerminal, DieselTank, FuelOilTank | m³ | mean 1 / heat_rate | yes |
| CoalStockpile | t | mean heating_value / heat_rate | yes |
| GasPipe line pack | km³ | mean 1 / heat_rate of the gas turbines | yes |
| VolumeRight | hm³ | hydro chain of the source reservoir / `flow_conversion_rate` | yes |
| `capainst` of every capacity owner (generator, line, battery, converter, demand, ...) | MW (MWh) | no VOLL: its own investment cost per MW as the LP books it in the stage, `(annual_capcost + fixed_om_cost) / 8760` × probability × discount × stage duration | yes, when that cost is > 0 |
| `capainst` without investment cost | MW | — | **no**: fixed at the trial in the clone |
| DecisionVariable `block_state` (`UserReservoirState`, a user storage) | user unit | none: mean energy price of the phase | yes |
| `capacost`, coarse DecisionVariable `state`, AR inflow lag, `attr_prev`, EmissionZone, AllowancePool | — | — | **no**: fixed at the trial in the clone |

The `capainst` price is a direct money price (`StateVariable::
elastic_unit_cost`, `StateVarLink::direct_price`): it bypasses the
VOLL × factor formula and the α blend under both elastic cost models,
and enters the clone as price × col_scale / scale_objective like the
other absolute prices.  Capacity without expansion registers no
`capainst` state at all.

A state the clone keeps fixed at the trial has no slack, but the clone
optimum $w$ still depends on its trial value.  Every cut built from the
clone therefore carries it with the reduced cost $rc_i$ of its fixed
column, next to the fixing-row duals $\pi_i$ of the relaxed states:

```math
\sum_{i \in R} \pi_i x_i + \sum_{i \in F} (-rc_i) x_i \ge
\sum_{i \in R} \pi_i \hat v_i + \sum_{i \in F} (-rc_i) \hat v_i + w(\hat v)
```

(`pinned_link_terms`; $R$ relaxed, $F$ fixed states).  Example: for the
rule `vol + knob >= 50` with `knob` a coarse DecisionVariable at trial 0,
the cut is `vol + knob >= 50`, not `vol >= 50`.  This holds for
`single_cut`, `chinneck`, `multi_cut`, `state_repair` and
`elastic_recursive`, for the aperture feasibility cuts and for the elastic
value cuts.  A per-state bound (`multi_cut`, `state_repair`) is valid only
at the trial of a fixed state, so an event whose optimum depends on one
gets the aggregated cut instead.  Feasibility cuts saved by a version
before 1.5.0 final do not have the coefficient: do not reload them for a
case with such states.

A phase that is infeasible only through a non-relaxed state stays
infeasible in the elastic clone; the forward pass then takes the
existing "elastic filter could not produce a feasibility cut" path (the
scene is declared infeasible for the iteration, error LPs saved) and an
aperture the `aperture_failure_value` path.

### 2.5 Convergence

At each iteration, the algorithm computes:

- **Lower Bound (LB)**: the phase-0 objective value (includes $\alpha_0$,
  the accumulated future cost approximation)
- **Upper Bound (UB)**: the sum of actual phase operating costs from the
  forward pass (without $\alpha$ contributions)
- **Gap**: $(UB - LB) / \max(1, |UB|)$

The algorithm terminates when the gap falls below the convergence tolerance
(**primary criterion**).  For deterministic problems (single scenario),
SDDP converges finitely to the exact optimum [[3]](#ref3).  For stochastic
problems, statistical convergence criteria apply [[4]](#ref4).

#### Secondary criterion — stationary gap

Some problems converge to a **non-zero stationary gap** due to stochastic
noise, problem structure, or numerical conditioning.  The gap stops
improving but never reaches the primary tolerance $\varepsilon$.  The
**stationarity criterion** detects this plateau on the upper bound
(the policy-cost estimate) — see §4.5:

```
gap_change = |UB[k] − UB[k − window]| / max(1e-10, |UB[k − window]|)
if gap_change < stationary_tol → declare convergence
```

When triggered, the solver sets `converged = true` and
`stationary_converged = true`.  In gtopt this stationarity test is the
**default and sole** stopping criterion; the gap tolerance
$\varepsilon$ (`convergence_tol`) is used only when stationarity is
disabled (§4.5).

#### Example

![SDDP lower and upper bounds per iteration, and the relative gap on a log
scale, for a two-reservoir hydro cascade with 24 phases and 8 inflow
scenarios; the bounds meet after 8 iterations](../images/sddp_convergence.svg)

The figure shows a typical run: the upper bound (expected cost of the
forward-pass policy) falls and the lower bound (phase-0 objective with
the cuts collected so far) rises until they meet. The case is a 24-phase,
8-scenario variant of [`cases/hydro_valley_sddpjl`](../../cases/hydro_valley_sddpjl/),
built by [`tools/figures/make_sddp_demo_case.py`](../../tools/figures/make_sddp_demo_case.py)
and solved with HiGHS and all scenarios as backward-pass apertures
(`--sddp-num-apertures -1`). The bounds and gap come from the `history`
array of `solver_status.json`; `gtopt_monitor` plots the same data live,
and [`tools/figures/plot_sddp_convergence.py`](../../tools/figures/plot_sddp_convergence.py)
draws this figure.

---

## 3. Mapping to GTOpt's Time Structure

GTOpt's simulation has a hierarchical time structure:

```
Scenario (probability weight)
  └─ Phase (SDDP decomposition unit)
       └─ Stage (investment period, discount factor)
            └─ Block (operating hour, duration in hours)
```

### 3.1 Phases as SDDP Stages

The SDDP algorithm decomposes along **phases**.  Each phase contains one or
more stages and their blocks.  The phase is the natural decomposition unit
because:

- **State variables** (reservoir volumes, battery SoC, expansion capacity)
  link consecutive phases
- Within a phase, the monolithic LP handles all stages and blocks together
- Between phases, Benders cuts approximate the future cost function

| GTOpt concept | SDDP role |
|--------------|-----------|
| Phase | SDDP stage (decomposition unit) |
| Stage | Time period within a phase (handled monolithically) |
| Block | Operating hour within a stage |
| Scenario | Stochastic realization |
| Scene | Parallel SDDP instance (groups scenarios) |

### 3.2 State Variables

State variables are the coupling quantities between consecutive phases:

| Component | State variable | Source column | Dependent column |
|-----------|---------------|---------------|-----------------|
| Reservoir | Volume at end of phase | `efin` (last block) | `eini` (first block of next phase) |
| Battery | State of charge at end of phase | `efin` | `eini` |
| Capacity expansion | Installed capacity | `capainst` | `capainst_ini` |

Water travel times (`model_options.use_water_travel_time`, off by
default: unvalidated, own calculations only) add **no** state under SDDP / cascade: they are applied only on periodic stages
(`Stage.periodic`, typical day / week), where the delay wraps around
the period inside the stage (`model_options.periodic_water_travel = true`,
default off; [formulation](../formulation/mathematical-formulation.md#waterway-travel-time-routing)).
The links of load-duration (non-periodic) stages stay instantaneous,
said once by an INFO line.

These are registered via `SystemContext::add_state_variable()` during LP
construction.  The SDDP solver discovers them generically through the
`SimulationLP::state_variables()` interface.

### 3.3 Scenes and Parallel Solving

Each **scene** groups one or more scenarios and is solved independently in
the SDDP algorithm.  Scenes are processed in parallel using the adaptive
work pool (`AdaptiveWorkPool`).  Cut sharing between scenes is controlled
by the `cut_sharing_mode` option:

| Mode | Behaviour |
|------|----------|
| `none` (default) | Each scene uses only its own cuts; scenes are solved independently in parallel with no synchronization.  **Unconditionally valid** — each scene's α bounds its own persistent-path cost-to-go |
| `multicut` | PLP-faithful: every scene-LP carries N future-cost columns `varphi_0..N-1`, each priced at the M4 weight `w_r = p_s` (the owning scene's normalized probability; = 1/N under uniform probabilities); scene S's cuts land on `varphi_S` in every LP.  **Valid for the resampled process**: a true lower bound for the *stagewise-resampled* process with measure `q_r = p_r`, for any probability vector (M4 pricing fix, 2026-07-08).  See `docs/formulation/sddp-cut-validity.md` §8 |
| `markov` (opt-in, **experimental**) | Markov-chain SDDP: every scene-LP carries M future-cost columns (one per Markov state), priced `w_{s,m'} = p_s·P[m(s)][m']/pi_{m'}`; scene S's cuts land on `varphi_{m(S)}` in every LP.  Requires `markov_states` + `markov_transition` in `sddp_options`.  **Conditionally valid** for the *Markov-modulated resampled* process (theorem MK1): singleton states are exact; multi-scene states are valid-but-loose under non-negative stage costs.  Generalizes `multicut` (M = N singleton states, transition rows = normalized scene probabilities).  See `docs/formulation/sddp-markov.md` |
| `one_phi` | PLP's one-phi: every scene keeps one α and every cut of scene S is also installed on every other scene's α, rescaled by $p_D / p_S$.  **Exact only when every scene has the same future** (exchangeability check, §4.6).  Only the cheap checks run under `one_phi` (the input check, the volume-dependent elements), as WARNINGS; the costly LP comparison never runs (`exchangeability_check = full / sample / both` is ignored with a warning).  A failed check never refuses the run: the cuts are always shared across all scenes, an approximation when the futures differ (PLP does the same).  Refused only without backward apertures |
| `exchangeable` | The `one_phi` copy restricted to the groups of scenes the exchangeability check proves to have the same future; the others keep their own cuts.  Never refuses (volume-dependent coefficients put every scene in its own group, with a warning) |

> **Removed modes** (2026-07-08): `broadcast_mean` (formerly
> `expected`), `accumulate`, and `max` were deleted.  All three
> broadcast a cut from scene S onto every other scene's OWN α, which
> over-tightens whenever `Q_S ≠ Q_d` and produced `LB > UB` compounding
> across iterations on distinct-sample-path runs (settled by the
> 2026-04-30 audit,
> `docs/analysis/investigations/sddp/sddp_cut_sharing_fix_plan_2026-04-30.md`;
> verdicts in `docs/formulation/sddp-cut-validity.md` §7).  Their names
> now hard-error at JSON/CLI ingestion; the implementation survives
> only in git history.
>
> **`multicut` semantics** (2026-07 certification + M4 pricing fix):
> scene S's cuts bound a *dedicated* column `varphi_S` in every LP, so
> no cut ever over-tightens another scene's own bound.  Since the M4
> pricing fix (2026-07-08, `alpha_unit_cost`: every `varphi_r` in
> scene-s's LP priced at `w_r = p_s`) the resulting LB is provably the
> lower bound of the *stagewise-resampled* process with measure
> `q_r = p_r` (scene data redrawn at each phase boundary) for **any**
> probability vector — the former "unsound for non-uniform
> probabilities" caveat (theorem M3, pre-M4 uniform 1/N pricing) is
> retired.  The resampled process is still a different process from
> the persistent-path forward simulation, so a transient `LB > UB`
> against the sampled UB is a process mismatch, **not** a cut bug; an
> `INFO` noting this is emitted at SDDP setup
> (`source/sddp_method.cpp::initialize_solver`) for
> `cut_sharing=multicut` with non-uniform scene probabilities.  Full
> statements and proofs: `docs/formulation/sddp-cut-validity.md`
> §7–§8; extensive-form certification harness:
> `test/source/test_sddp_cut_oracle.cpp`.

**Feasibility cuts** are never shared between scenes by the cut sharing
mode — they remain local to the originating scene.  The one exception is
`aperture_fcut_sharing = true`, which copies an aperture feasibility cut
only inside a group of scenes the exchangeability check proves to share
the aperture LPs (§4.4, "Feasibility cuts for infeasible apertures").

#### Capacity expansion is wait-and-see per scene

Expansion columns (`expmod`, `capainst`, `capacost` of generators,
demands, lines, batteries, …) are built in each scene's own phase LPs: a
multi-scene SDDP run has **no non-anticipativity constraint** tying the
build of one scene to another.  Each hydrology therefore chooses its own
plan (wait-and-see), and the phase-0 builds of two scenes can differ —
under `cut_sharing_mode = none` the dry scene builds what the dry future
needs, the wet one builds nothing
(`test/source/test_sddp_expansion_sharing.cpp`, "wait-and-see (none)
splits the build").  `multicut` makes scenes with identical phase-0 data
see the same future and therefore build the same capacity, but nothing
enforces it.  A single here-and-now plan common to every scene is the
investment master's job (`solve_investment_master`,
[expansion.md](expansion.md)), which fixes one build in every stage.

With `integer_expmod = true` (or unit-commitment binaries in a phase)
the backward cells carry integer columns.  A cut read from the MIP
re-solve is a flat `α ≥ z_MIP(v̂)` that can overshoot the MIP value
function away from the trial state and lift the LB over the UB, so such
cells always get the strengthened cut (LP-relaxation cut with a
Lagrangian intercept, valid by weak duality), also under the default
`integer_cuts_mode = "none"` (one WARNING per run).  Aperture backward
passes build LP-relaxation cuts, also valid.

When cut sharing is **disabled** (`none`), each scene's backward pass runs
its full phase sweep independently in parallel, with no waiting or coupling
between scenes.

When cut sharing is **enabled** (`multicut`), the backward pass is
**synchronized per-phase**: all scenes complete the backward step for a
given phase, then optimality cuts are broadcast across scenes for that
phase before proceeding to the previous phase.  This allows shared cuts to
inform earlier phases within the same iteration.

---

## 4. Algorithm Details

### 4.1 Initialization

1. **Bootstrap solve**: the monolithic solver runs once to establish a
   baseline solution and warm-start the LP basis
2. **Add α variables**: a future-cost variable $\alpha$ is added to every
   phase except the last, bounded below by the cut-derived floor (or `alpha_min`
   when set) and with
   objective coefficient 1.0.  Under `alpha_floor_mode = auto` (default)
   the setup also scans the objective of every phase after the first; when
   the future cost is provably $\ge 0$ the floor is
   $\max(0, \text{cut box minimum})$ (see "α floor and reported lower
   bound" below).  Until its first optimality cut, α of a non-terminal
   phase is pinned at $[0, 0]$.  Without the proof that pin is no lower
   bound: a phase whose α is still pinned values its future at 0 where
   it may be negative (rewards, negative prices), so the backward pass
   builds **no** cut from it (the cell after it got no optimality cut,
   e.g. all its apertures infeasible); the iteration line counts them
   (`optimality cut(s) not built: ... pinned at 0`) and
   `SDDPIterationResult::pinned_alpha_cuts_skipped` holds the number.
   Feasibility cuts are still built.  A first-phase value solved with a
   pinned α never enters the reported (best) lower bound
3. **Discover state links**: for each phase, the solver enumerates all
   state variables and their dependent columns in the next phase
4. **Load hot-start cuts** (optional): previously saved cuts are loaded
   from a file to accelerate convergence
5. **Load boundary cuts** (optional): external future-cost cuts for the
   last phase are loaded from a CSV file (see §4.11)

### 4.2 Forward Pass

For each scene (in parallel):

```
for phase = 0 to T-1:
    if phase > 0:
        propagate trial values from phase-1 solution
        (fix dependent columns to source column values)

    update LP coefficients (see §4.6)
    solve phase LP

    if infeasible:
        clone LP → apply elastic filter → solve clone
        use clone's solution for cost/cut data
        (original LP remains unmodified)

    cache: forward_full_obj; mirror reduced costs onto each StateVariable

    opex += objective - α value
```

**Forward sampling** (`forward_sampling_mode`, 2026-07-08): by default
(`persistent`) each scene-driver simulates its OWN scenario data at
every phase — the historical behaviour, byte-identical.  Under
`resampled`, at every phase boundary (`phase > 0`) the driver re-draws
a scene realization with probability `p_r` (deterministic in
`(iteration, scene, phase)` — stable across backtracking re-entries and
thread scheduling) and overwrites the phase LP's stochastic bounds with
the drawn scene's data via the same bound-only `update_aperture`
machinery the aperture backward pass uses (flow discharges + profile
bounds; replay-recorded, so low-memory reconstructs preserve it).  The
forward UB then estimates the **stagewise-resampled** process — the
same measure `q_r = p_r` the `cut_sharing_mode = multicut` lower bound
certifies (Theorems M1/M4, `docs/formulation/sddp-cut-validity.md` §8)
— removing the Corollary-M2 UB/LB process mismatch.  v1 draws ONE
sampled path per scene-driver per iteration; the drawn id is cached on
the phase state so the backward pass re-solves the SAME realization,
and the simulation pass restores each scene's own (persistent) data so
final outputs keep per-scene semantics.  Warm-start seeding (forward
basis chain, `basis_cross_mode`) is unaffected — realizations differ
only in column bounds.

### 4.3 Backward Pass

For each scene (in parallel):

```
for phase = T-1 down to 1:
    build Benders cut from cached reduced costs:
        α_{phase-1} ≥ z_phase + Σ rc_i · (x_{phase-1,i} - v̂_i)

    add cut to phase-1 LP
    store cut for persistence

    if phase > 1:
        re-solve phase-1 LP
        if infeasible:
            iterative feasibility backpropagation
            (clone + elastic + cut to phase-2, etc.)
```

### 4.4 Backward Pass with Apertures

Unless apertures are switched off (`num_apertures = 0` or
`apertures = []`), the backward pass uses **apertures** (also called
hydrological openings in PLP) to compute the expected future-cost cut.
Instead of using the cached forward-pass solution to build a single Benders
cut, the solver solves the phase LP once per aperture, each time with
different stochastic parameters (flow/inflow values), and averages the
resulting cuts:

```
for phase = T-1 down to 1:
    for ap = 0 to num_apertures-1:
        clone the phase LP
        update scenario-dependent bounds for aperture ap
        solve clone via work pool
        if optimal:
            build Benders cut from clone's reduced costs
            store cut with probability weight

    if no apertures produced a valid cut:
        skip this phase

    compute expected cut = probability-weighted average of aperture cuts
    add expected cut to phase-1 LP
    store cut for persistence

    if phase > 1:
        re-solve phase-1 LP via work pool
```

**Aperture data updates**: When switching to an aperture scenario, the solver
updates all scenario-dependent LP elements via a unified `update_aperture()`
method.  Each element that satisfies the `HasUpdateAperture` concept receives
an `ApertureValueFn` — a `std::function<std::optional<double>(StageUid, BlockUid)>`
— that provides the new values.  The value function abstracts over two data
sources:

- **LP scenario data** (when the aperture's source scenario is in the forward
  set): reads directly from the element's schedule data via `aperture_value()`.
- **Aperture data cache** (when the source scenario is external): looks up
  pre-loaded parquet data via `ApertureDataCache::lookup()`.

| Element | What is updated | Mechanism |
|---------|----------------|-----------|
| `FlowLP` | Discharge column bounds (m³/s) | `set_col_low` / `set_col_upp` |
| `GeneratorProfileLP` | Profile constraint (capacity factor) | Row coefficient or RHS |
| `DemandProfileLP` | Profile constraint (demand factor) | Row coefficient or RHS |

This ensures that hydro inflows, solar/wind capacity factors, and demand
forecast uncertainty are all varied across aperture scenarios during the
backward pass.  State variable bounds remain fixed at the forward-pass
trial values.

**Aperture data cache**: The `ApertureDataCache` loads all `*.parquet` files
from the `sddp_aperture_directory` at construction time into a `flat_map`
keyed by `(class_name, element_name, scenario_uid, stage_uid, block_uid)`.
The directory structure is `aperture_dir/ClassName/ElementName.parquet`,
with each parquet file containing `stage`, `block`, and `uid:N` columns
(one per scenario UID).  Loading is O(n log n) via vectorized bulk insert.

**Configuration** (`sddp_options.num_apertures`, CLI
`--sddp-num-apertures`):
- unset (default) — every aperture in the phase's `Phase.apertures` list
  (when a phase has no list, every active entry of `aperture_array`)
- `num_apertures = 0` — no apertures: the deterministic Benders backward
  pass (same as `apertures: []`)
- `num_apertures = N > 0` — `N` entries of each phase's wetness order
  (below), chosen by `aperture_selection_mode`:
  - `strata` (default since 1.5.0, plain SDDP and every
    [cascade](cascade.md) level): quantile points of the wetness order
    at cumulative water `Σ p·E = j/(N−1)` of the list's water (the
    cumulative probability when the phase has no positive water; two
    quantiles that fall in one wet aperture count once, so a skewed
    phase may get fewer than `N`) split the list into `N` consecutive
    ranges on the cumulative probability (each from midway to the
    previous point to midway to the next one; the ends reach 0 and 1).
    - **Weights**: each range keeps its natural weight, the probability
      of the range (`Σ w = 1`). Weights are never moved or rescaled.
    - **Representative**: the median aperture of the range (the one
      holding its probability midpoint; on a boundary the drier one),
      not the quantile point. An end range's probability therefore
      does not sit on the extreme hydrology: with 18 equal apertures
      and 5 water points the dry range weighs about 3.5/18, and putting
      that weight on the single driest aperture made the subset
      effectively drier than a 9-point subset (the cost is convex in
      water).
    - **Never drier**: when the medians hold less expected inflow
      energy than the whole list (`Σ w·E(rep) < Σ p·E`), representatives
      move to wetter apertures inside their own ranges (an aperture cut
      by a boundary belongs to both), choosing the combination that
      reaches the list's energy with the least excess (exact branch and
      bound from a greedy start). The wettest aperture of a range holds
      at least the range's mean energy, so the target is always
      reached. When the medians are already not drier they stay. A
      drier subset would make its cuts overestimate the future cost of
      a level that solves more apertures (LB overshoot across cascade
      levels).

    The wettest and the driest apertures are not forced in, and the
    subsets of 3, 5, 9, 17 are not nested in general. Two ranges that
    settle on one aperture share it (their weights add up).
    `num_apertures = 1` keeps the wettest aperture with the whole
    probability. A phase without energies (`aperture_order = "given"`,
    or a phase gtopt cannot rank) selects like `stride`.
  - `strata_probability`: as `strata`, with the quantile points at
    cumulative probability `j/(N−1)`; the same weights, median
    representatives and never-drier rule.
  - `head`: the `N` wettest; `tail`: the `N` driest.
  - `stride` (alias `spread`): the `M` ordered apertures at positions
    `round(i·(M−1)/(N−1))`, `i = 0..N−1`, the wettest and the driest
    always included, `N = 1` the middle entry, with their own weights.

  `N ≥ M` keeps all of them. The weights are renormalised over the
  picks (below).

<a id="aperture-wetness-order"></a>
**Wetness order** (`sddp_options.aperture_order`): the selection, the
solve order and `aperture_failure_value = wettest` read each phase's
apertures wettest → driest.  With `aperture_order = "auto"` (default since
1.5.0) gtopt ranks every phase that has its own `Phase.apertures` list
(2+ entries) by the per-phase inflow energy of each aperture — Σ block
duration × `Flow.discharge` of the aperture's source scenario over the
phase's blocks (inline arrays, `scenario`-column tables, `aperture_directory`
data: the measure of `aperture_order_check`) — wettest first, equal
energies by ascending aperture uid.  The ranking is a per-phase
**permutation index** over the list (`PhaseLP::aperture_wet_order`, built
once when the LP is built): `Phase.apertures`, its weights and the
aperture data are never reordered or copied, the consumers read the list
through the index.  A phase that cannot be ranked (no scenario-varying
inflow, unreadable data, no spread) or that has no list of its own keeps
its order; one INFO line per LP build says how many phases were
re-ranked.  `auto` is the default for every case, converted or
hand-written (the converters do not write the option).  Set
`aperture_order = "given"` by hand to keep a list's order as written
(identity index), e.g. a converter's own wetness ranking.

**Per-phase weights** (`Phase.aperture_probabilities`): an optional
array parallel to `Phase.apertures` (same length) that gives each listed
entry its weight in that phase.  The weight of an aperture is the sum of
its entries, normalised over the entries the phase keeps, so
`num_apertures = N` keeps the first `N` entries with their weights and
renormalises; an entry with weight 0 is not solved.  Without the list the
weight is `probability_factor` × the number of times the uid is listed.
One aperture can thus weigh differently in different phases (e.g. the
collapsed snowmelt hydrologies of `gtopt_daily`) without per-phase copies
in `aperture_array`:

```json
"phase_array": [
  {"uid": 2, "first_stage": 1, "count_stage": 1,
   "apertures": [1, 2], "aperture_probabilities": [0.25, 0.75]},
  {"uid": 3, "first_stage": 2, "count_stage": 1,
   "apertures": [1, 2], "aperture_probabilities": [0.9, 0.1]}
]
```

See [formulation](../formulation/mathematical-formulation.md#per-phase-aperture-weights).

`aperture_solve_order` then sets the order in which the picked apertures
of a (scene, phase) are solved: `reverse` (default, the wetness order
backwards: driest first), `given` (the wetness order, wettest first), or
`uid` (ascending uid, the order PLP uses).  The apertures of a cell are a
warm chain on one LP clone: the first aperture of a chunk is solved from
the seed / cold anchor, every later one re-solves with dual simplex from
the previous aperture's basis (only the inflow bounds change, so the
basis stays dual feasible).  `given` and `reverse` walk the wetness order
monotonically, so consecutive apertures are neighbouring hydrologies and
each re-solve should need fewer pivots than in an arbitrary order; with
`aperture_chunk_mode = chunked` the chunks are contiguous slices of the
ordered list, each its own warm chain.  The sweep starts at one end of
the order (the driest under `reverse`); starting it at the scene's own
hydrology is not done.  The aperture set, the weights and the expected
cut are the same whatever the order.  On a degenerate LP two orders may end an
aperture on different optimal vertices, so cut coefficients (not their
validity) can differ in the last digits.

<a id="identical-apertures"></a>

#### Identical apertures (`aperture_dedup`)

Two apertures of a (scene, phase) are *identical* when they write the
same values into the aperture LP: every inflow / profile value they
provide for every stage and block of the phase, after the
[dependent-hydrology rule](#dependent-hydrology-stages) (a flow that
keeps the scene's own inflow does not count).  The comparison is exact
(bit patterns, full compare; no tolerance).

Identical apertures give identical LPs and so identical cuts.  With
`sddp_options.aperture_dedup = true` (default) gtopt solves each distinct
aperture once and puts its term into the expected cut with the summed
weight of the copies:

```math
\hat\alpha \;\ge\; \sum_{g} \Bigl(\sum_{a \in g} n_a \rho_a\Bigr)\,
  \bigl[z_g + \bar\pi_g^\top (x - \hat x)\bigr]
  \Big/ \sum_{a} n_a \rho_a
```

($g$ the groups of identical apertures, $n_a$ the times aperture $a$ is
listed, $\rho_a$ its `probability_factor`).  This is the same cut as
solving every copy, so bounds and policy are unchanged up to solver
tolerance.  There is one expected cut per (scene, phase) under every
`cut_sharing_mode`, so a group never yields more than its one term.

Order of operations: `num_apertures` picks from the phase list first,
`aperture_solve_order` orders the picked list, then identical apertures
are merged into the first of each group in that order (which represents
the group in logs, drop tracking and feasibility cuts); the chunk modes
work on the distinct list.  A distinct aperture that is dropped as
infeasible loses the weight of all its copies, exactly as when every
copy is solved and dropped.

**Repeated hydrologies are a modelling problem.**  Apertures exist to
represent uncertainty.  A list that repeats one hydrology (to
"reinforce" a condition, or because a snowmelt stage lists the
simulation's own hydrology for every aperture) carries less uncertainty
than its length suggests, and a phase whose apertures are all the same
hydrology carries none.  gtopt does not change the model: it solves the
distinct LPs, and warns once per phase with the number of apertures, the
number of distinct ones, the largest group and the repeated uids, with a
stronger wording when only one distinct hydrology is left.  The end of
the run summarises the phases affected.  The fix belongs in the case:
distinct hydrologies, or explicit probabilities instead of repeats.

The merge is computational only.  A hydrology the modeller lists
several times on purpose (for example an extra dry year added by hand to
the aperture list, as CEN's PLP cases do) keeps its full weight: the
converter keeps every entry, and gtopt solves the LP once and multiplies
by the number of copies.  Nothing is dropped from the model.

`aperture_dedup = false` solves every listed aperture and reports
nothing (the behaviour before the option).

<a id="dependent-hydrology-stages"></a>

#### Dependent-hydrology stages

By default an aperture replaces **every** inflow of the phase by the
value of its `source_scenario`: all `Flow` elements are re-drawn together
at every phase.  PLP uses a different inflow model in its snowmelt
season, and gtopt can follow it:

- a stage may carry `dependent_hydrology = true` (PLP `plpeta.dat`
  `FDesh = T`); `Phase.hydro_dependent = true` is the phase-level
  spelling: it flags the phase's last active stage (an explicit flag on
  that stage wins);
- a flow may carry `independent_hydrology = true` (PLP `plpcnfce.dat`
  `Hid_Indep = T`, a rain-fed series).

In a stage with the flag, an aperture $a$ of scene $s$ uses

```math
q_{f}^{a,s} =
\begin{cases}
q_{f}^{\,\text{src}(a)} & f \in F^{\text{ind}} \\[2pt]
q_{f}^{\,s} & \text{otherwise}
\end{cases}
```

where $F^{\text{ind}}$ is the set of flows marked
`independent_hydrology`, $q_f^{\text{src}(a)}$ the inflow of the
aperture's source scenario and $q_f^{s}$ the inflow of the scene being
solved (the value its forward LP holds).  In a stage without the flag
every flow takes $q_f^{\text{src}(a)}$, flagged or not.  The reading is
that the snowmelt of a basin is known once its hydrological year is
known, so inside the melt season only the rain-fed series stay
uncertain.  PLP implements the same rule in `plp-fasedual.f`
(`ApertInd2` for `EstocFIndep` rows, `ApertInd(IApert, ISimul, IEta)`
otherwise) with `plpidape.dat` listing the simulation's own hydrology for
every aperture of a `FDesh` stage.

Consequences:

- The expected cut of a dependent stage is the expectation over the
  rain-fed series **given** the scene's own snowmelt series.  It is still
  written on the scene's own future-cost column (`multicut`) or its single
  α (`none`).
- The aperture LPs of such a stage differ in far fewer column bounds, so
  the warm chain needs fewer simplex iterations.  On the CEN 2-year case
  (18 scenes, 18 apertures, 164 flows of which 71 independent, 21 of 52
  stages dependent) one phase-26 chain took 53–87 dual iterations per
  aperture instead of 223–256 (CPLEX, 20–34 instead of 82–89
  deterministic ticks per solve).
- The model is a different stochastic process from the all-flows
  re-draw, so lower and upper bounds change; they are not comparable
  number by number with a run that ignores the flags.

`sddp_options.dependent_hydrology_mode` selects the treatment:

| Value | Apertures of a dependent stage | Future cost of a dependent phase |
|---|---|---|
| `off` | every flow re-drawn (stage flag ignored) | `cut_sharing_mode` pricing |
| `apertures` (default) | only `independent_hydrology` flows re-drawn | `cut_sharing_mode` pricing |
| `persistent` | only `independent_hydrology` flows re-drawn | the scene's own column only |

A case without flagged stages is unaffected by any value.  `plp2gtopt`
writes nothing by default (every aperture re-draws every inflow, the
clean model; there is no plain option).  Under `--legacy-profile cen`
it writes the two flags and `dependent_hydrology_mode = persistent`, so
the case follows PLP; a hand-written case with flags and no option gets
`apertures`.  Repeating one hydrology across the apertures of a stage is
a modelling flaw of the source model, reproduced only for parity: the
converter and gtopt both warn about it.

`persistent` is PLP's rule (`FijaVar` in `plp-fijasimu.f`).  Under
`cut_sharing_mode = multicut` the phase LP of scene $s$ normally prices
every column $\varphi_r$ at $p_s$, i.e. the future cost is
$p_s \sum_r p_r Q_r$: the scene index is re-drawn at the phase boundary.
On a dependent phase (its last stage carries the flag) `persistent`
prices only $\varphi_s$, with weight 1 — the cut on $\varphi_s$ is already
$p_s$-folded, so the future cost is $p_s Q_s$: the hydrological year of
the scene carries over the boundary.  The year is therefore drawn when
the melt season starts and kept until it ends, which is the process the
forward pass simulates.  With `apertures` the year of the snowmelt series
is re-drawn at every boundary, independently of the rain-fed series.
Only the multicut layout is affected; a single α (`cut_sharing_mode =
none`) is already the scene's own, and the terminal phase keeps its
boundary-cut pricing.

Notes:

- **Which stage decides the pricing.**  The pricing of phase $k$ reads the
  flag of phase $k$'s own (last) stage, as PLP does (`FijaVar` and
  `AgrResPD` test `FDepHidEta` of the stage whose LP they modify), while
  the apertures that build the cut on that column belong to phase $k+1$
  and follow phase $k+1$'s flag.  At the two ends of a melt season the
  two flags differ for one boundary: entering the season the year is
  still re-drawn, leaving it the own column is priced although the next
  phase re-draws every flow.  Both are valid; they only shift the
  boundary of the persistent block by one phase.
- **Bounds and gap.**  The forward pass simulates each scene with its
  own hydrology in every phase (under `forward_sampling = resampled`, in
  every phase of a melt season, see below).  Under `apertures` (and under plain
  `multicut`) the lower bound belongs to the process that re-draws the
  year at every phase boundary, so the reported gap compares two
  different processes and need not close or even be positive.  Under
  `persistent` the two agree inside the dependent blocks.
- **Cut pool.**  Under `persistent` the cuts other scenes broadcast onto
  the columns $\varphi_r$, $r \ne s$, of a dependent phase are unpriced
  (weight 0) in scene $s$'s LP: valid but inert rows.
- **Only `Flow` elements follow the rule.**  Profile elements
  (generator / demand / capacity profiles) are still re-drawn by every
  aperture in every stage.  `plp2gtopt --legacy-profile cen` models every
  pasada central as a flow turbine, so all PLP inflow series are `Flow`s
  there; with `--pasada-mode auto` some become generator profiles and
  escape the rule.
- **Feasibility cuts.**  `aperture_fcut_sharing` is switched off (with a
  warning) when a stage is flagged: such a cut depends on the solving
  scene's own inflows.
- **Resampled forward.**  Under `forward_sampling = resampled` a phase
  that holds a flagged stage, and under `persistent` also the phase right
  after a dependent phase, is not re-drawn: the forward pass keeps the
  scene's own hydrology there (`phase_keeps_scene_hydrology`).  The cut
  of a flagged phase keeps the forward inflow of the non-independent
  flows and lands on the solving scene's own column, so that inflow must
  be the scene's own; and the identity transition out of a dependent
  phase carries the class into the next one.  The other phases are
  re-drawn as before.  The class of a melt season is therefore the
  driving scene's own (each scene drives with weight $p_s$, so the
  class has the right marginal law), while the phases before the season
  are still re-drawn.
- **Not supported.**  gtopt logs a warning and runs with
  `dependent_hydrology_mode = off` in three set-ups: with an
  `aperture_system_file` the aperture LP does not inherit the solving
  scene's own inflows; with
  `cut_sharing = markov` a cut that depends on one scene's inflows would
  land on the column shared by the scenes of its Markov state (only
  `none` and `multicut` keep it with its scene); with a
  `Flow.inflow_model` the AR(1) lag of an aperture and the inflow kept
  from the scene do not combine.

<a id="aperture-task-grouping"></a>
**Aperture task grouping** (`aperture_chunk_mode`): how the apertures
of one (scene, phase) are split into work-pool tasks.  Each task clones
the phase LP once and solves its apertures in series on that clone, so
under the default `warm` solve mode every aperture after the first
re-optimizes the previous one's basis with a few dual-simplex pivots.

| Mode | Tasks per (scene, phase) | Trade-off |
|------|--------------------------|-----------|
| `per_scene` (**default**) | 1 (all apertures) | maximum warm-start reuse, one clone per cell; parallelism capped at the number of scenes |
| `per_aperture` | one per aperture | maximum fan-out; every aperture is a fresh clone + cold solve |
| `chunked` | ⌈A / K⌉ with K = `aperture_chunk_size` | in between; K unset → `⌈A·S / (2·cores)⌉` rounded down to a power of two |

Measured on a 16-scene × 16-aperture hydrothermal case, the backward
pass is several times faster under `per_scene` than under
`per_aperture`, with the same bounds and the same peak memory.  The grouping changes only the scheduling
and the simplex path, never the cuts, so bounds agree up to solver
tolerance.  The resolved grouping is logged at setup as
`SDDP Aperture: chunk_mode=<name> chunk_size=<K> ...`.

The integer `aperture_chunk_size` used to encode the mode (`1` = one
task per aperture, `-1` = per scene, `K > 1` = K per task, `0` = auto,
which resolved to 1).  It is still accepted when `aperture_chunk_mode`
is unset — with a deprecation warning — but `0`/unset now means the new
default `per_scene`.  A size that contradicts an explicit mode (e.g.
`per_scene` with `aperture_chunk_size = 4`) is ignored with a warning.

**Aperture solve modes** (`aperture_solve_mode`): how each aperture
subproblem is solved and how its cut's coefficients are recovered.
Apertures of one (scene, phase) share the LP matrix and differ only in
flow column bounds, which is what the warm and dual-shared modes
exploit.

| Mode | Per-aperture work | Cut source | Notes |
|------|-------------------|------------|-------|
| `cold` | cold barrier + crossover solve | vertex reduced costs | legacy byte-for-byte behaviour |
| `warm` | warm dual simplex off the resident chunk basis | vertex reduced costs | **effective default** (unset resolves to `warm`); the within-chunk chain engages whenever a task holds several apertures — `aperture_chunk_mode = per_scene` (the default) or `chunked` with K > 1 |
| `reduced_cost` | cold barrier, no crossover | interior-point reduced costs | ~35% faster on big LPs; ε-optimal duals filtered by `cut_coeff_eps` |
| `dual_shared` | **no solve** (representative only) | representative's vertex duals + bound-delta intercept correction | opt-in Infanger–Morton sharing (Lemma AP2, [cut-validity §6](../formulation/sddp-cut-validity.md)); forces a single chunk; falls back to exact solves on row-touching profile updates, sentinel deltas, or an infeasible representative |
| `screened` | `dual_shared` + `aperture_screen_count` exact re-solves | mixed | the synthesized cuts with the largest \|correction\| are re-solved exactly on the resident basis |

`cold` and `reduced_cost` clear the clone's basis before every aperture
after the first of a chunk, so each solve is independent on every
backend (HiGHS would otherwise re-optimize off the resident basis; since
1.4 bounds and paths on HiGHS can differ from earlier releases).  Under
`warm` the cut of an aperture depends on the basis it starts from: at a
dual-degenerate trial state (e.g. a storage bound) another start can give
another dual vertex, with the same value at the trial state.  Changing
the chain (`aperture_dedup` removes solves, `aperture_solve_order`
reorders them) can therefore change the SDDP path; every cut stays a
valid support.

The dual-shared modes target backends with **no warm-start path**
(cuOpt/PDLP: `set_basis` is a no-op and every resolve is a cold run) —
on CPU simplex backends the warm re-solves they skip are already only a
few pivots, so expect little wall-clock win there.
`aperture_screen_count` (default 2) sets the screened re-solve budget;
per-cascade-level overrides are available via
`cascade_options.level_array.N.sddp_options.aperture_screen_count`.
There is deliberately no dedicated `plp2gtopt` CLI flag for it — set it
via the JSON field or `--set sddp_options.aperture_screen_count=N`.

**AR(1) inflow models** (`Flow.inflow_model`) are incompatible with the
dual-shared synthesis: the aperture hydrology enters through the AR
equality-row RHS, which the column-bound intercept correction cannot
price (Lemma AP2's `yᵀΔb` term — ledger F12).  SDDP setup WARNs and
downgrades `dual_shared`/`screened` to `warm` (exact per-aperture
solves) whenever any `Flow.inflow_model` is present.

**PLP correspondence**: In PLP, apertures are
called "aberturas hidrologicas" (hydrological openings).  PLP iterates over
all hydrological realizations for each stage, solves each one, and computes
the expected cut weighted by scenario probabilities.  The GTOpt implementation
follows the same pattern: clone the LP, update scenario-dependent bounds,
solve, collect cuts, and compute the probability-weighted average.

#### Infeasible apertures (drop-and-rescale)

By default a proven-infeasible aperture yields a feasibility cut (next
section); this section describes `aperture_infeasibility = "drop"` (the
1.2.0 behaviour) and the drop fallback, which still applies to timed-out
or abandoned apertures and to infeasible apertures whose feasibility cut
cannot be built.  A dropped aperture LP that is infeasible (or times
out / is abandoned, see §4.11) is **dropped**, and the expected cut of
that (scene, phase) is built as `aperture_drop_weighting` says (next
subsection; by default the dropped probability mass is kept at the
proven per-aperture floor 0, or the cell installs no optimality cut).
Before 2026-12 it was the probability-weighted average over the
remaining feasible apertures, with their weights renormalised to sum to
one — **not a valid lower bound** (see below).  The dropped aperture is
solved again at the next iteration.

This is only safe when the model has **relatively complete recourse**:
every aperture LP must be feasible at every trial state the forward
pass can produce.  A **hard terminal target** (`efin` without
`efin_cost`, on a reservoir or battery) usually breaks it: the forward
pass sees only its own hydrology, and a dry aperture cannot reach
`efin` from a low-storage trial state.  The cut then carries no
feasibility signal, the policy never moves off that trajectory, and the
same aperture is dropped on every iteration.  The LB freezes at a
tie-break-dependent level: the cells with drops install no cut or a
weaker one (`aperture_drop_weighting`), and under `renormalise` the LB
describes a **rescaled (typically wetter) distribution** rather than the
declared one.

The high-storage side needs the same care.  A reservoir has no spill
column unless `spillway_cost` is set (`0` is allowed), so its only
outlets are the turbines and any other waterways.  If the forward pass
fills it to `emax` and a wetter aperture brings more water than the
system can turbine (generation is capped by the demand), that aperture
LP is infeasible and is dropped as well.  Give such reservoirs a
spillway (a small `spillway_cost` is enough) when the apertures can be
wetter than the forward hydrology.

gtopt makes this visible and refuses to call it convergence:

- every (scene, phase, aperture) dropped in 3 consecutive iterations
  gets **one** `persistent aperture infeasibility` warning (scene, phase
  and aperture uids, consecutive count), or `persistent aperture solve
  failure` when no solve of the streak proved infeasibility (time limit,
  numerical or non-optimal status); afterwards the per-cell
  "apertures dropped" line for that cell drops to DEBUG, and each
  iteration logs one INFO summary with its drop count;
- `apertures_dropped` (per iteration, summed over every cell) is
  reported in the iteration log line and in the solver-status `history`;
- an iteration whose backward pass dropped any aperture is **never**
  `converged` — neither by the gap test, ΔUB stationarity, the
  statistical CI test, nor (async mode) the per-scene gap test (unless
  `aperture_drop_tolerance` accepts it, below); the
  run continues and the stop line reads
  `not converged: D dropped, F aperture fcut(s); expected cuts: K skipped
  (no cut for those cells) in the last backward pass` (the clause names
  what happened to the expected cuts: skipped, completed with the
  per-aperture lower bound, or renormalised; cascade levels likewise).
  Aperture *feasibility cuts*
  alone do not block the stationary stop (`stationary_stop_with_fcuts`,
  §4.4);
- **stalled**: when the stationary criterion (§4.4) is met in
  `stationary_window` consecutive iterations and dropped apertures are the
  only thing that refuses the stop, the training ends as `stalled`, not
  `converged`.  The same cells would lose their cut in every later
  iteration (e.g. apertures that reach `aperture_timeout` each time).  A
  WARNING names the (scene, phase) cells, the drop kinds and the
  `aperture_timeout` in force; the simulation pass runs, cuts and outputs
  are saved, `solver_status.json` ends as `"stalled"`, and a cascade goes on
  with its next level.  The count is in iterations, never in wall time, and
  no time limit is changed automatically.  The cuts before those phases
  come from earlier iterations or levels only, so check the named phases
  before using the water values;
- every SDDP solve ends with an aperture summary block (INFO, next to the
  stop-reason line): aperture LPs solved, how many were dropped as
  **infeasible** vs **failed** (time limit / numerical / non-optimal),
  the dropped fraction, first / last iteration counts, distinct (scene,
  phase, aperture) triples ever dropped, how many are still dropped in
  the last iteration, how many were escalated as persistent, and the
  phases / apertures with the most drops.  A cascade prints one line per
  level and a `Cascade [total]` block; `cascade_levels.csv` gains
  `aperture_solves`, `aperture_infeasible`, `aperture_failed`,
  `aperture_dropped_last_iteration` and `aperture_fcuts_last_iteration`
  columns, and the solver-status JSON an
  `aperture_summary` object.

**Recommendation for aperture runs**: give terminal targets
relatively complete recourse with a soft `efin` — set `efin_cost` on
the reservoir / battery so the LP can miss `efin` at a price instead of
going infeasible.  Two caveats:

- a **meaningful `efin_cost` may not be available**.  It has to be well
  above the marginal value of the stored energy for the target to bind
  in practice (e.g. above the thermal cost it displaces), yet it also
  enters the objective, the cuts and the duals; there is often no
  defensible number for it;
- with a soft target **the solution may never actually reach `efin`**:
  the LP simply pays the penalty whenever that is cheaper, so the
  constraint can be silently unmet.  Check the `efin` slack in the
  output (and its cost in the objective) before reading the policy as
  one that honours the terminal target.

#### Expected cut with dropped apertures (`aperture_drop_weighting`)

Let the apertures of a (scene, phase) cell have probabilities $`p_k`$
(normalised over every aperture attempted, $`\sum_k p_k = 1`$), cuts
$`c_k(x) \le Q_k(x)`$, feasible set $`F`$, dropped set $`D`$,
$`P_F = \sum_{k \in F} p_k`$ and
$`Q_F(x) = P_F^{-1}\sum_{k \in F} p_k Q_k(x)`$.  The cell must install a
lower bound of $`Q(x) = \sum_k p_k Q_k(x)`$.

- **Renormalised cut (before 2026-12).**
  $`\alpha \ge P_F^{-1}\sum_{k\in F} p_k c_k(x)`$ is valid only if
  $`(1 - P_F)\,Q_F(x) \le \sum_{k \in D} p_k Q_k(x)`$, and nothing
  guarantees it.  A hard storage cap with no spillway makes the **wet**
  (cheap) apertures the infeasible ones, so the cut overestimates $`Q`$
  and the LB is inflated.  Counterexample (two apertures, $`p = 0.5`$,
  cap 10, turbine cap 12, demand 12, thermal 100 USD/MWh): A wet
  (inflow 14, feasible iff $`x \le 8`$, cost 0 USD), B dry
  ($`Q_B = 100\max(0, 12 - x)`$ USD).  At $`\hat{x} = 9`$ the
  renormalised cut $`\alpha \ge 1200 - 100x`$ is twice the true
  $`Q = 50(12 - x)`$ on $`[0, 8]`$; the probability-preserving
  $`\alpha \ge 600 - 50x`$ is valid (and exact).  Such cuts stay in the
  cut pool for the rest of the run.
- **`lower_bound` (default).**  Keep the mass:
  $`\alpha \ge \sum_{k\in F} p_k c_k(x) + \sum_{k \in D} p_k L`$, valid
  whenever $`L \le Q_k(x)`$ for **every aperture** and state — a
  per-aperture bound, not a bound on the expectation.  $`L = 0`$ when
  `alpha_floor_mode = "auto"` proved the future cost after the source
  phase non-negative (every objective term of every later phase and
  aperture LP $`\ge 0`$ over its column box, no terminal FutureCost, no
  user α), which gives $`Q_k \ge 0`$ for each $`k`$.
  `alpha_min` is **not** used by default: it bounds α, the expected
  cost-to-go $`\sum_k p_k Q_k`$, not each $`Q_k`$ (two apertures at
  0.5 with $`Q = 0`$ and $`100`$ satisfy $`\alpha \ge 50`$; charging
  the dropped cheap one 50 gives $`75 > Q = 50`$), and it is not folded
  by the scene probability.  `aperture_drop_floor_alpha_min = true`
  takes it as $`L`$ anyway (the larger of the floors that hold) — set it
  only when `alpha_min` $`\le Q_k(x)`$ for every aperture, in the α
  column's units.  When no floor holds the cell falls back to
  `skip_cut` (one DEBUG line per cell, counted as skipped; one INFO
  line at solve start says so).  Apertures whose `source_scenario` is
  neither a forward scenario nor in the aperture cache cannot be solved:
  their mass counts as dropped (in $`D`$), never silently left out of the
  denominator.  A call without a drop policy installs no cut for a cell
  with dropped mass (the renormalised cut is never a silent default).
  The opt-in logs a WARNING at solve start.
- **`skip_cut`.**  No optimality cut for that cell in that iteration (no
  Benders fallback cut either).  Always valid; the cell learns again
  once its apertures are feasible.
- **`renormalise`** (alias `renormalize`).  The old cut, kept reachable
  for comparisons.  Every such row is tagged `rcut` (instead of `ecut`)
  and counted (`renormalised` in the end-of-run aperture summary,
  `aperture_summary.renormalised_cuts` in `solver_status.json`,
  `SddpSummary::aperture_renormalised_cuts`), and one WARNING per run
  says that possibly invalid cuts were installed.  A run that installed
  one is never reported converged (the flag is cleared at the end of
  training, with a WARNING).  A cell whose apertures all failed has
  nothing to renormalise over: no cut, counted as skipped.

The option applies wherever an optimality cut is still built with
dropped apertures: `aperture_infeasibility = "drop"`, the soft window of
`aperture_fcut_after_drops > 0`, and every fallback (feasibility cut not
buildable, time-out, abandoned / non-optimal solve, `fact_max_cycles`
cap).  A cell without dropped apertures always gets the full expected
cut, unchanged.  The summary also counts lower-bound completed and
skipped cells (`lb_cuts`, `skipped_cuts`).

#### Failed apertures valued by probability transfer (`aperture_failure_value`)

A failed aperture (proven infeasible, timed out, abandoned, non-optimal)
need not be dropped: `aperture_failure_value` gives it a value term at
its own probability before the `aperture_drop_weighting` fallback.

- **`wettest` (default since 1.4, alias `cheapest`).**  Owner rule
  (2026-12-12): *a proven-infeasible aperture transfers its probability
  to the next feasible aperture in the ordered wetness list.*  The
  failed aperture $`k`$ TRANSFERS its whole probability $`p_k`$ to the
  per-aperture optimality cut of the nearest FEASIBLE aperture on the
  wet side of its cell's ordered wetness list — the feasible aperture
  $`t`$ with the greatest rank strictly smaller than $`k`$'s in the
  wettest → driest `Phase.apertures` list — by ADDING $`p_k`$ to that
  cut's weight in the cell's expected optimality cut:
  ```math
  \alpha \ge \sum_{j \in F} p_j c_j(x) + p_k c_t(x)
  \quad\text{with } p_t' = p_t + p_k
  ```
  i.e. the target's original probability absorbs the failed mass.  No
  new cut row is pushed, no renormalisation happens and the cell keeps
  its full mass: several failed apertures collapsing on the same target
  accumulate there, and a memo-hit duplicate uid (same aperture solved
  once, copied per listing) transfers exactly once.  `Phase.apertures`
  is sorted wettest → driest by `plp2gtopt`; the wetness rank is the
  position in `Phase.apertures` as written, never in the order the cell
  is solved in: `aperture_solve_order` (default `reverse`, driest first
  for the warm chain) does not change the target.  Only a **proven
  infeasibility** transfers: a timed-out, abandoned or non-optimal solve
  stays a dropped solver failure, as under `drop_weighting`.  A
  proven-infeasible $`k`$ still gets its feasibility cut in the **same**
  iteration (`aperture_infeasibility = feasibility_cut`), and with every
  failure transferred the cell installs its optimality cut next to the
  feasibility cuts (no failed mass left for the floor of
  `aperture_fcut_cell_cut`; `aperture_fcut_cell_cut = skip` still
  installs feasibility cuts only).

  *Why a transfer.*  The infeasibility is the feasibility cut's job; the
  optimality cut must keep the low feasible values, never a value
  inflated by elastic penalties or a pessimistic guess.  The transfer
  carries the failed aperture's mass with the nearest feasible value in
  the ordered wetness list instead of dropping it to the floor or
  duplicating a global filler row per failure.

  *Validity (conditional).*  The argument assumes free disposal of
  water: the cost-to-go is non-increasing in the inflow when more water
  can always be spilled or stored at no cost.  gtopt does not guarantee
  it — a spill O&M cost, a capped spillway or a spill allowed only at
  `vmax` can make extra water costly (forced turbining at a negative
  CMg) — so the transfer is a modelling proxy that may overstate the
  cell value by up to that disposal cost.  Under free disposal, for
  every target $`t`$
  **wetter** than $`k`$: $`c_t(x) \le Q_t(x) \le Q_k(x)`$ wherever
  $`Q_k`$ is finite ($`Q_k = +\infty`$ where $`k`$ is infeasible), and
  the transferred expectation is still an under-estimator of
  $`Q(x) = \sum_k p_k Q_k(x)`$.  The argument needs $`t`$ wetter than
  $`k`$: a drier target would not follow, so the transfer never uses
  one.  The monotonicity needs free disposal of water: a reservoir with
  neither spillway nor `efin_cost` may make a wetter aperture costlier,
  and then a failure of the wet apertures themselves keeps the
  conservative `stale` / `drop_weighting` fallback (below).  Compared
  with the 1.4.0 wet fill — which valued every failure with the cut of
  the wettest feasible aperture of the cell — the nearest wetter target
  carries a higher valid cut, so the cell's lower bound is at least as
  good (never looser, possibly tighter).

  *No target.*  When no feasible aperture is wetter than $`k`$ ($`k`$ is
  the cell's wettest, or no aperture solved at all) the transfer has no
  target and $`k`$ falls back to **`stale`**, then **`drop_weighting`**
  (an aperture with a feasibility cut keeps its mass at the floor of
  `aperture_fcut_cell_cut`, as before); no elastic solve is made.
  Logging: one INFO line per target and iteration, `aperture(s) a3
  infeasible → probability transferred to the next wetter feasible
  aperture a1 ...`, and one WARNING line for the fallbacks (`...
  failed with no feasible aperture wetter than them ... falling back to
  stale, then drop_weighting`).  The run summary counts the transferred
  apertures (`valued_wettest`).
- **`elastic`.**  The aperture LP with its state links relaxed by
  penalised slacks (objective kept) gives a valid value cut; else
  `stale`, else `drop_weighting`.  An aperture that got a feasibility
  cut is not valued.
- **`stale`.**  The last optimality cut of the same (scene, phase,
  aperture); else `drop_weighting`.
- **`drop_weighting`** (the behaviour before 1.4).  The aperture is
  dropped and the cell's cut follows `aperture_drop_weighting`.

A valued aperture keeps its full probability and is not counted as
dropped.  Apertures without a source (not solvable) are never filled:
their mass stays dropped.

#### Feasibility cuts for infeasible apertures (`aperture_infeasibility`)

The principled fix keeps a hard target enforceable: with
`aperture_infeasibility = "feasibility_cut"` (alias `"fcut"`; the
**default** — `"drop"` selects the behaviour above) an aperture LP
**proven** infeasible at the trial state produces a Benders feasibility
cut instead of being dropped, from its first proven infeasibility (the
L-shaped rule) by default:

- **Optional soft window (`aperture_fcut_after_drops`, default 0).**
  With N > 0 each (scene, phase, aperture) keeps a counter of the
  times its LP was proven infeasible and handled soft (dropped, with the
  usual drop logging; the cell's cut follows `aperture_drop_weighting`).
  When the counter reaches N the triple
  switches to **hard** — one INFO line `aperture aK switches to
  feasibility cuts after N infeasible drop(s) (scene, phase, aperture)`
  — and from its next infeasibility on it gets a feasibility cut.  The
  first N infeasibilities of an aperture are therefore dropped and the
  (N+1)-th is cut; the default `0` cuts from the first.  Before 2026-12
  the default was 2, and the two soft drops installed renormalised,
  possibly invalid cuts.  An aperture that is infeasible only
  occasionally (fewer than N times) is never cut.  The counters persist across the iterations
  of a solve and restart with every solve: each cascade level starts
  from zero.  The end-of-run aperture summary reports how many triples
  switched.

- **Where.**  The cut is computed at phase *s*, the phase whose aperture
  LP is infeasible: an elastic clone of that aperture LP (aperture data
  applied, incoming state pinned at the trial, every pinned state column
  relaxed with a penalised slack pair, original objective zeroed) is
  solved with crossover, and the fixing-row duals π and the slack
  activations Δ give the α-free row
  `Σᵢ πᵢ xᵢ ≥ Σᵢ πᵢ clamp(v̂ᵢ + Δᵢ)` on the state columns of phase *s-1*,
  over **every** link with a nonzero dual (unlike the forward elastic
  path, a link whose slack stayed at zero is kept: dropping it is only
  valid for single-reservoir repairs).
  It is installed on phase *s-1* (`CutType::Feasibility`, row tag
  `afcut`), in the cut store and in saved cut files like every other cut.
- **When.**  The cut is **staged** during the backward pass and
  **committed at the iteration boundary**: it is absent from every LP of
  the backward pass that built it and active from the next forward pass
  on.  The backward cut set therefore stays deterministic (no order
  dependence between scenes / phases, no race with parallel backward
  passes).  On the async path (`max_async_spread > 0`) each scene commits
  its own cuts when its backward pass finishes, before its next forward
  pass.
- **Optimality cut of the cell** (`aperture_fcut_cell_cut`).  At the
  trial state the expected cost-to-go is +∞, and a cut renormalised over
  the feasible apertures, although tight at the trial, is not a valid
  under-estimator of the full expectation away from it.  With
  `aperture_fcut_cell_cut = "lower_bound"` (default) and
  `aperture_drop_weighting = "lower_bound"`, the cell installs, next to
  its feasibility cuts, the same probability-preserving cut as a cell
  with drops:

  ```math
  \alpha \ge \sum_{k \in F} p_k\, c_k(x) + \sum_{k \in D} p_k\, L
  ```

  The weights $`p_k`$ are the ORIGINAL aperture probabilities,
  normalised over every aperture attempted (feasible + failed) and
  never renormalised over $`F`$.  $`D`$ is every failed aperture:
  infeasible with a feasibility cut, infeasible without one, timed out,
  abandoned, non-optimal.  $`L`$ is the floor of
  `aperture_drop_weighting` (0 under the `alpha_floor_mode = "auto"`
  proof; `alpha_min` only with `aperture_drop_floor_alpha_min`).
  **Validity** under the expected-value measure:
  $`Q(x) = \sum_k p_k Q_k(x)`$ with $`c_k \le Q_k`$ for $`k \in F`$
  (Benders cuts) and $`L \le Q_k(x)`$ for $`k \in D`$ wherever
  $`Q_k`$ is finite; where an
  aperture is infeasible $`Q_k = +\infty`$ and every finite row is
  below it.  So the cut is $`\le Q(x)`$ at every state, and the LB never
  exceeds the value of the declared distribution.  The feasibility cuts
  carry the infeasibility; the optimality cut keeps the cell learning in
  the feasible region.  **CVaR**: the argument is for the expectation,
  the only measure of gtopt's SDDP (`model_options.risk_measure = "cvar"`
  is monolithic-only).  A nested CVaR backward pass would reweight the
  apertures by their costs; the failed apertures' costs are unknown, so
  neither their risk-adjusted weights nor a tail-valid stand-in for them
  is available, and this cut would have to be revisited there (the
  floor L still bounds each Qₖ, but the CVaR weights of the feasible
  apertures depend on the missing ones).  `"skip"` keeps the
  classical L-shaped rule (feasibility cuts only for that cell in that
  iteration); so do the other weightings, the PLP re-forward mode and a
  missing floor.

  Evidence (CL-BO L0, 60 iterations, before this option): about 152 of
  the 176 (scene, phase) backward tasks per iteration skipped their
  optimality cut, 42 % of the aperture solves were infeasible, and the LB
  stayed flat at a 40.7 % gap.
- **What still drops.**  A timed-out or abandoned aperture (not proven
  infeasible) keeps the drop-and-rescale handling.  So does a proven
  infeasible aperture whose cut **cannot be built** — the elastic clone
  is not optimal (the infeasibility is not rooted in the state), no
  fixing-row dual is nonzero, or the row is numerically degenerate
  (non-finite duals, or it does not cut off the trial state).  Each such
  **fallback** logs one WARNING naming the scene, phase, aperture uid and
  reason, and is counted separately from the built cuts: the end-of-run
  aperture summary prints `N infeasible aperture(s) replaced by a cut,
  M fell back to drop`, the solver-status `aperture_summary` carries
  `fcuts` / `fcut_fallbacks` / `fcut_switched`, and each `history` entry
  `aperture_fcuts`.  A replaced aperture is not a drop (it does not count
  in `apertures_dropped` or in the persistent-drop streaks).
- **Sharing.**  `aperture_fcut_sharing = true` installs every aperture
  feasibility cut on phase *s-1* of **every** scene.  This is valid when
  the aperture LP of phase *s* has the same state-feasible set in every
  scene — the aperture data comes from the aperture's source scenario,
  so it holds when scenes differ only in data the apertures overwrite
  (inflows).  This is checked at start-up: a cut is copied only to the
  scenes of its source scene's exchange group (the `exchangeable`
  groups, the input check under `one_phi` / `exchangeable`, else the
  start-up LP check), and the option is switched off with a WARNING
  when no two scenes share a group, with `exchangeability_check = off`,
  or with coefficients re-linearised at each scene's trial state
  (volume-dependent production factor, multi-segment seepage /
  discharge limit).  Under `cut_sharing_mode = one_phi` the feasibility
  cuts follow the optimality cuts to every scene instead, with a WARNING
  when the scenes are not proven to share the aperture LPs (an
  approximation, as for the shared optimality cuts).  Default `false`
  (scene-local, always valid).
  Ignored on the async path.
- **Convergence.**  An iteration that dropped an aperture is not
  `converged`: the drop takes probability mass out of the expected cut.
  A *cut* aperture blocks the gap test, the statistical CI test and the
  stateless `LB = UB` stop, but not the **stationary** stop
  (`stationary_stop_with_fcuts = true`, default since 2026-12-21): once
  UB and LB have stalled, a few remaining feasibility cuts are no reason
  to iterate on.  The cuts of the stop iteration are installed before
  the simulation pass.  Such a stop logs `stationary stop with F
  aperture feasibility cut(s) of S aperture solve(s) (x%) ...` (WARNING
  when x > 5), the end-of-training and cascade level lines repeat the
  count, and `aperture_summary.fcuts_last_iteration` (solver status) and
  `aperture_fcuts_last_iteration` (`cascade_levels.csv`) hold the count
  of the last iteration.  `false` restores the previous rule.
  Synchronous, asynchronous, sampled-forward and cascade runs share it.  On the forced-infeasibility test fixture (hard
  `efin`, no `efin_cost`) the run converges with LB = UB.
  `aperture_drop_tolerance = f` (default 0 = strict) lets a
  stop (gap, stationary, statistical) through while the iteration's
  infeasible aperture solves, dropped plus cut (dropped only for the
  stationary stop, see above), are at most
  `f × aperture solves` (boundary included; 0.001 = 0.1 %).  The
  accepted stop logs `convergence accepted with N infeasible aperture
  solve(s) (D dropped, C replaced by feasibility cuts) of S = x% <=
  aperture_drop_tolerance y%`, and the end-of-training line says
  `accepted by aperture_drop_tolerance ...` instead of `not converged`.
  The per-scene async gate applies the same tolerance to the scene's own
  aperture solves.
- **Repeated cuts (`aperture_fcut_eps`, PLP `FactEPS`).**  With
  `aperture_fcut_eps = eps > 0` every new feasibility cut of a (scene,
  phase, aperture) is compared with the previous cut of the same
  aperture: each row is divided by its largest |coefficient| and the
  distance is the max of the coefficient differences and the relative
  rhs difference.  At most `aperture_fcut_repeat_tol` (default 1e-4,
  above the solvers' 1e-6 feasibility tolerance; to be tuned) the cut
  is a **repeat**; its k-th consecutive repeat, `Σ πᵢ xᵢ ≥ r`, becomes
  `Σ πᵢ xᵢ ≥ r + k·eps·max(1, |r|)` (r already contains the elastic
  repair of the trial state, `Σ πᵢ Δᵢ`, so the repair is not charged a
  second time; a margin > 0 is a heuristic that can remove states
  feasible by less than the margin).  A cut that changed is a new cut:
  no margin, and k restarts at 0.  The margin moves the cut
  **outward** (as PLP's `rhs + FactEPS·|rhs|`, `plp-agrespd.f`): the
  next trial state lands strictly inside the aperture's feasible set,
  so an aperture the solver keeps declaring infeasible at the cut's
  boundary becomes numerically feasible.  A cut whose separation alone
  is ~0 (otherwise the `numerically degenerate cut` fallback) is kept
  once a repeat's margin separates it.  `aperture_fcut_max_repeats`
  caps the cuts per aperture: it counts every proven infeasibility of
  the triple, changed cut or not (`-1` = auto = 2N, N = state variables
  coupling into the phase, the PLP `FactMXC` analogue per aperture);
  past the cap nothing more is added for the aperture (no cut, no
  margin, no dump) and it is dropped (fallback reason `repetition cap
  ...`).  `aperture_fcut_dump_after` saves the aperture LP and its trial
  state (sidecar `infeasible_repeats` = the occurrence count) to
  `log_directory/aperture_failures` on every proven infeasibility from
  that count up to the cap (`-1` = auto = floor(N/2) + 1, `0` = off;
  independent of `aperture_failure_dump` except `"timed_out"`, which
  turns them off; same `aperture_failure_dump_max` caps).  The run
  summary prints `N cut(s) with a repetition margin, M infeasible
  aperture(s) dropped at aperture_fcut_max_repeats`.  `eps = 0`
  (default) leaves the cut and every count unchanged.

Cascade levels override the three options per level
(`cascade_options.level_array.N.sddp_options.aperture_infeasibility`,
`... .aperture_fcut_after_drops`, `... .aperture_fcut_sharing`; also
through `--set`).  The formulation is in
[mathematical formulation, *Aperture feasibility cuts*](../formulation/mathematical-formulation.md#aperture-feasibility-cuts).

#### PLP re-forward mode (`aperture_infeasibility = "feasibility_cut_reforward"`)

`"feasibility_cut_reforward"` (alias `"reforward"`) reproduces PLP's
handling of infeasible backward openings (CEN65 `plp-fasedual.f`,
the `AgrFact` / "Fase dual reducida" logic).  Opt-in; the default stays
`"feasibility_cut"`.  Per (scene, phase *s*) of the backward pass:

1. The apertures of *s* are solved.  Every proven-infeasible aperture is
   flagged, logged and gets the same elastic feasibility cut as above
   (`Σᵢ πᵢ xᵢ ≥ Σᵢ πᵢ clamp(v̂ᵢ + Δᵢ)` on phase *s-1*; the formulation is
   unchanged).  There is no soft-first phase:
   `aperture_fcut_after_drops` is ignored and every proven infeasibility
   is cut.
2. The cut(s) are installed **at once** on phase *s-1* of the **same
   scene** (PLP adds the cut to stage t-1 of the same simulation), not
   staged to the iteration boundary.  Context extra
   `sddp_afcut_extra_base + 2¹⁹ + seq` tells them apart in the cut store.
3. After all apertures of *s*, when a cut was added, the scene's forward
   pass is re-run with the new cut(s):
   - **reduced window** — phases *s-1..s* — while the iteration (counted
     from the first iteration of the solve, 0-based like PLP's
     `PDNumIte`) is below `aperture_fcut_reduced_iterations` (default
     10, PLP `DualFactIter`);
   - **full window** — phases *s-1..T* — from then on, and the scene's
     backward then restarts at phase *T* (the trial states of *s..T*
     changed; the later phases get their optimality cuts again, on the
     own scene).
   The re-forward solves with the forward-pass solver options and the
   normal forward elastic handling; it changes trial states only, not
   the iteration's upper bound (which stays the original forward pass's).
4. The apertures of *s* are solved again from the new trial state and
   the optimality cut is built when they are all feasible.  Otherwise
   steps 1-3 repeat.
5. **Cycle cap.**  The number of cut cycles per (scene, phase) and
   iteration is capped by `fact_max_cycles` (PLP `FactMXC`, the same
   option as the forward pass, default 500; PLP's compiled default is
   5000, CEN runs use 500 via `PLP_FACTMXC_VALUE`).  Cycle *k* may cut
   while *k* < cap.  At the cap (WARNING, counted) and when no cut can
   be built (fallback WARNING) or the re-forward fails, the remaining
   infeasible apertures are dropped and the expected cut renormalised
   over the feasible ones (PLP: skip the opening, renormalise).

**Counters.**  Every iteration logs one line comparable with
`plpfact.log`:

```text
SDDP Backward [i3]: aperture infeasibility (PLP fasedual): 12 infeasible
  aperture solve(s), 12 feasibility cut(s), 5 re-forward(s) (5 reduced,
  0 full, 0 failed), 0 skipped (dropped + renormalised), 0 cell(s) capped
  by fact_max_cycles
```

`infeasible aperture solves` ↔ "Apert Infac", `feasibility cuts` ↔ "Se
agrego corte" (PLP also counts forward-pass cuts there), `reduced
re-forwards` ↔ "Fase dual reducida", `capped` ↔ "supera limite".  The
end-of-run aperture summary prints the totals; `fcut_log = true` writes
`APERTURE_FCUT`, `APERTURE_REFORWARD` and `APERTURE_CAPPED` records to
`gtopt_fcut.log`.  `history[].aperture_reforwards` carries the
per-iteration re-forward count.

**Cut sharing.**  The feasibility cut is always installed at once on its
own scene only.  With `aperture_fcut_sharing = true` (synchronous path)
copies are staged for every **other** scene and committed at the
iteration boundary, as in `"feasibility_cut"` — installing on another
scene mid-backward would race with that scene's own backward pass.
Optimality cuts are shared by `cut_sharing` exactly as before; the
optimality cuts recomputed after a full-window restart (phases *s+1..T*)
stay on the own scene, because sharing for those phases has already run
in that iteration.  Feasibility cuts are never part of `cut_sharing`.

**Convergence.**  Unchanged: an iteration with an aperture feasibility
cut or drop is not `converged`.  Cascade levels override the mode and
`aperture_fcut_reduced_iterations` per level.

#### Why the raw LB can fall when scenes go infeasible

Two mechanisms lower the master value (`lower_bound_raw`) when a scene's
forward pass is infeasible; a renormalised aperture cut cannot (it can
only push the LB up):

- `forward_infeas_rollback` (default on) deletes the scene's cuts, so its
  master restarts from the α floor.  `forward_infeas_rollback_scope =
  "fcuts_only"` deletes only the feasibility cuts: the optimality cuts
  come from valid subproblem duals and stay valid lower bounds whatever
  the trajectory.  Default `"all"` (unchanged).
- the LB sums only the scenes feasible this iteration
  (`scene_probability_lost`).  The reported LB covers this already:
  under `lower_bound_mode = "best"` (default) it is the running
  maximum of the master values, each a valid bound.

#### Aperture failures, rescue and dumps

An aperture solve that does not end optimal is classified, possibly
rescued, and possibly saved for debugging:

| Kind | Meaning | Cut? | Rescue? | Dumped under |
|------|---------|------|---------|--------------|
| `infeasible` | status 2, proven infeasible | feasibility cut (or soft drop before `aperture_fcut_after_drops`) | no (a proof) | `all` |
| `infeasible_no_fcut` | proven infeasible, the elastic feasibility cut could not be built | none: dropped, renormalised | no | `no_cut`, `all` |
| `timed_out` | stopped at `aperture_timeout` (any status but 2 once the solve reached the window less max(5 %, 2 s), at most half of it: the fallback cycle of `resolve` stops up to 1 s short of the limit with the last attempt's status) | the elastic retry's (value cut or feasibility-cut path); dropped under `aperture_timeout_retry = "none"` | elastic filter (`aperture_timeout_retry`) | `all`; also `no_cut` when the retry left no valid cut (`infeasible_no_fcut`, or `none`) |
| `timed_out_after_elastic` | the elastic retry of a time-out failed / timed out too | none: dropped | done | `no_cut`, `all` (as `timed_out`) |
| `abandoned` | status 1 below the timeout (numerical abort, iteration limit) | the rescue's, if it solves | yes (`aperture_rescue`) | -- |
| `non_optimal` | status 3 below the timeout (infeasible-or-unbounded, unscaled infeasibilities) | the rescue's, if it solves | yes | -- |
| `abandoned_after_rescue` / `non_optimal_after_rescue` | the rescue failed too | none: dropped | done | `no_cut`, `all` |
| `timed_out_after_rescue` | the rescue (or cold retry) hit its own time limit or used up the aperture's window | the elastic retry's, as `timed_out` | elastic filter | as `timed_out` |

**Time-outs: elastic retry** (`aperture_timeout_retry = "elastic"`,
default).  An aperture whose solve hits `aperture_timeout` is not
dropped: it goes straight to the elastic filter.  Its real-cost elastic
clone — the aperture LP with the original objective kept and each fixed
state link `dep = v̂` relaxed to `dep + sup − sdn = v̂` with both slacks
priced at the elastic energy value (`elastic_penalty`,
`elastic_energy_alpha`, `elastic_base_cost`) — is solved cold with
barrier + primal crossover (forced over a `.prm` LPMethod), presolve
on, in a fresh `aperture_timeout` window (the default 30 s gives the
aperture up to 2 x 30 s; owner decision 2026-12-20: neither window is
raised — barrier + crossover solved a saved CEN time-out LP in 3.2 s
cold where the warm dual simplex needed 22 s).  It is ONE solve: barrier
+ crossover already ends on a vertex, so `elastic_second_pass` does not
apply to this retry (the sidecar's `elastic_retry_solves` is 1).  This
is the general rule of the elastic filter, not a special case of the
retry: every elastic clone whose pass 1 is a cold barrier + crossover
(`algorithm = barrier` with `crossover` not `none`, or
`force_barrier_crossover`; never with `advanced_basis`, which turns the
solve into a warm simplex) gets no second pass
(`elastic_first_pass_is_barrier_crossover`, owner decision
2026-12-20).  The second pass inherited `force_barrier_crossover` from
pass 1, so its "dual" re-solve was another full cold barrier +
crossover of the same clone.  A simplex, `auto` or barrier-without-
crossover pass 1 keeps its second pass.  A
rescue / cold retry of an `abandoned` / `non_optimal` aperture that ran
out of its own window or of the aperture's (first solve + rescue >=
the window less `aperture_timeout_slack_s`) is a time-out too and goes
to the same elastic retry.  The outcome always decides the aperture:

- **zero slack** (every relaxed link's `sup + sdn` within
  `forward_tolerance_factor x feasible_eps`): with the slacks at 0 the
  clone is the aperture LP and its objective is the original one, so
  the elastic optimum is the aperture's optimum V(v̂).  The optimality
  cut from its value and fixing-row duals, `α − Σ gᵢ xᵢ ≥ V − Σ gᵢ v̂ᵢ`
  with `gᵢ = yᵢ / col_scale(depᵢ)`, is the aperture's cut (logged
  "timeout rescued by elastic (value cut)", counted as resolved by the
  elastic retry);
- **positive slack**: the clone is a relaxation of the aperture LP
  (original costs + priced slacks), so the same value cut is a valid
  under-estimate of the aperture's value; it is the aperture's cut, at
  its full probability (logged "under-estimating value cut", sidecar
  `elastic_retry = relaxed_value_cut`).  Interaction with feasibility
  cuts: when the aperture is already on the staged feasibility-cut route
  (`aperture_infeasibility = feasibility_cut`, past
  `aperture_fcut_after_drops`), it follows that route instead, as every
  infeasible aperture there: the Phase-1 feasibility cut (same barrier
  options) moves the trial state; a Phase-1 repair that comes out 0
  ends it feasible, valued by its elastic cut, and an aperture left
  without a feasibility cut is valued by the retry's value cut (never
  solved twice).  A time-out is never counted as an infeasible drop
  toward `aperture_fcut_after_drops`;
- **the elastic solve fails or times out**: dropped as before, kind
  `timed_out_after_elastic`, counted separately.

The elastic value is a valid lower bound in every case: the clone is a
relaxation of the aperture LP, so `V_el(x) ≤ Q(x)` wherever Q is
finite, and `V_el` is convex in the trial state.  Saving the LP of a
time-out stays under `aperture_failure_dump`: the default `"no_cut"`
saves it only when the aperture is left without a valid cut (elastic
retry failed, or `infeasible_no_fcut`); `"all"` also saves the time-outs
the retry resolved; `"timed_out"` saves every time-out (resolved or not)
and nothing else — no feasibility-cut, abandoned or non-optimal
aperture, no `aperture_fcut_dump_after` repeat dump — so the
`aperture_failure_dump_max` budget goes to the hard LPs only.  The LP is written as
solved at the time-out, kind `timed_out`, with the retry's outcome in
the sidecar (`elastic_retry`: `value_cut`, `feasibility_cut`,
`infeasible_no_fcut` or `failed`, `elastic_retry_s` and
`elastic_retry_solves`), up to
`aperture_failure_dump_max`; confidential mode refuses every dump.  `aperture_timeout_retry = "none"` keeps the
previous handling: the time-out is dropped (valued by the real-cost
elastic value cut only when it is unrecoverable under feasibility cuts).

**Chain after a failure.**  In a `warm` chunk (`aperture_chunk_mode =
per_scene` chains all apertures of a cell on one clone) a solve that
stops without a proof (time-out, abandon, non-optimal) no longer leaves
its aborted solver state as the next aperture's warm start: the clone
gets the chain's last optimal basis back (else a clean cold start)
before the next solve.  Before, the apertures after a time-out
warm-started from the stalled point and often failed in turn, reported
as `abandoned`.

**Rescue** (`aperture_rescue = "numerics"`, default).  One solve on the
same clone, cold (basis discarded), presolve off (it disambiguates
infeasible-or-unbounded), the backend's robust mode (CPLEX: numerical
emphasis, aggressive scaling `SCAIND = 1`, Markowitz tolerance 0.9,
tolerances x10, perturbation; restored after the solve; other backends
only change algorithm and presolve) and the other algorithm family:
barrier + crossover after a simplex solve, dual simplex after a barrier
solve.  Budget: min(`aperture_timeout` - elapsed, `aperture_timeout` / 2).
An optimal rescue gives the cut and counts as `rescued` (INFO); a proven
infeasible rescue follows the feasibility-cut path; otherwise the
aperture is dropped.  The aperture summary ("N of M apertures dropped
(... timed out, ... abandoned, ... non-optimal, ... infeasible; ...
rescued)") and the iteration's backward line carry the counts.
`aperture_rescue = "none"` keeps the previous handling exactly: one cold
barrier + crossover retry with presolve on.

**Failure dumps** (`aperture_failure_dump`).  The clone is written as
solved (aperture bounds / RHS, fixed trial state, installed cuts) to
`<log_directory>/aperture_failures/i<it>_s<scene>_p<phase>_a<ap>.lp.zst`
with a JSON sidecar (kind, solver, status, solve time, limit, rescue,
fcut failure, elastic retry outcome and time, solver options, the trial state `trial_state` — name,
uid, value and source bounds of every state link — and the repetition
counter `infeasible_repeats`); at most `aperture_failure_dump_max` (20)
per run for the apertures that left no valid cut, and separately as
many for the cut infeasible ones under `all` (so the cut apertures of
the first iterations no longer use up the budget of the dropped
ones).

**Infeasibility loops** (`infeasibility_dump_after`).  A forward elastic
event of (scene, phase) installs a feasibility cut on phase p-1; with M
state variables coupling into p, a correct loop needs at most about M of
them to remove the trial state.  When a (scene, phase) keeps coming
back infeasible — or a (scene, phase, aperture) keeps being proven
infeasible — T = ceil(k x M) times (`infeasibility_dump_factor` k,
default 1; or an explicit T), gtopt logs

    SDDP Forward [i12 s15 p3]: 31 infeasibilities >= threshold 30 (M=30
    state variables); feasibility cuts are not removing the state; dump
    in <log_directory>/infeasibility_loops/forward_s15_p3/n30_i12

and saves the LP with the trial state fixed, the trial state (names,
physical values, bounds), the feasibility cuts installed on phase p-1
for the scene with their activity at the trial state and whether each is
violated, and the CPLEX conflict refiner rows (`infeasibility_dump_iis`).
Dumps repeat at 2T, 3T, ...; per key only the first and the latest
K-1 are kept (`infeasibility_dump_keep`, K = 3), and a run writes at
most `aperture_failure_dump_max` loop dumps and
`infeasibility_dump_max_mb` (2 GiB) of them.  Counters restart per solve
/ cascade level.

All dumps go through the file layer: compressed (`lp_compression`,
zstd), atomic, never fatal (a failure is a WARNING), skipped when the
volume has less than max(5 GiB, 5 %) free, and never written in
confidential mode.

### 4.5 Convergence Check

Convergence is evaluated at the end of each **training iteration** (a
paired forward + backward pass that generates cuts).  The simulation
pass (see S4.5.1) does **not** determine convergence on its own — it
inherits the convergence status from the last training iteration.  When
`max_iterations = 0` (e.g. `simulation_mode`), no training iterations
run, so `converged` is always `false`.

**No state variables** (`stateless_mode = auto`, default).  When no
(scene, phase) has a state link (no storage, no expansion, nothing
carried between phases), no cut was loaded (hot start, boundary cuts,
cuts inherited from an earlier cascade level, an intra-level
checkpoint), no iteration is resumed and `max_iterations > 0`, the
phases are independent: every cut would be a constant and the optimum
is the sum of the phase optima.  The training is skipped (`SDDP: no
state variables — the phases are independent; solved once in
simulation mode (training skipped)`), every (scene, phase) LP is solved
once in the simulation pass — the phases in parallel, on a bounded set
of driver threads whose solves go through the solver pool and its CPU /
memory throttles.  Then every phase with a successor gets the constant
cut a trained run would reach, `α_p ≥ Σ_{q>p} z_q` (installed, not
stored), and is solved once more, so the phase solutions and objectives
(each phase's `obj_value` carries its future cost) are those of a
trained run: `2N − 1` solves per scene.  The run reports LB = UB = the
sum of the phase costs, gap 0, converged.  A non-optimal phase is not repaired (there is
no state to relax): its scene is infeasible and not written out
(`lp_error` / `lp_debug` still save its LP).  The outputs are those of
a normal run; no cuts are produced.

The single pass prices every phase on the scene's own data, while a
training's lower bound prices the later phases on the backward
distribution.  It is therefore taken only when the two agree: no
explicit aperture set or selection (`Phase.apertures`,
`aperture_array`, `sddp_options.apertures` / `num_apertures`; the
synthetic per-scenario apertures carry the scene probabilities), no
dependent hydrology, `forward_sampling = persistent`, no cut sharing
across scenes and no user future-cost column.  A level without its
simulation pass (`skip_simulation_pass`, a cascade intermediate level)
also trains, so the next level gets its bounds and cuts.  In all these
cases the run trains as under `stateless_mode = train`.
`stateless_mode = train` always trains; `stateless_mode = stationary`
also trains, without the exact-zero-gap stop below (the behaviour before
the option).

Exactly **one** stopping criterion is live per run, chosen by whether
bound stationarity is enabled:

| Stationarity | Condition | Stop criterion |
|--------------|-----------|----------------|
| enabled (default) | `convergence_mode` ≠ `gap_only` **and** `stationary_tol > 0` **and** `stationary_window > 0` **and** `stationary_bound` ≠ `off` | bound stationarity (the bounds named by `stationary_bound`, default `ub_lb`) only; `convergence_tol` does **not** stop the run |
| disabled | `stationary_tol <= 0` **or** `stationary_window <= 0` **or** `convergence_mode = gap_only` **or** `stationary_bound = off` | gap test with `convergence_tol` |

Both require `iter >= min_iterations`.  `convergence_mode = statistical`
additionally runs the statistical CI test on top of whichever
criterion is live.

**Why the stationary stop needs `stationary_window + first_cut_iteration`
iterations.**  The stationary test reads the change of the bounds over
the last `stationary_window` iterations (default 4), so it can only
fire once that many iterations with cuts exist: one iteration says
nothing about whether the bounds have stopped moving.  A run that
starts with no cut at all (no hot start, no boundary or inherited
cuts) has `first_cut_iteration = 1`: its first iteration solves every
phase with α at the bootstrap pin 0, so its lower bound is only the
first phase's cost and is not an iterate of the policy, and it is not
counted.  A run with states therefore stops at the earliest after
`stationary_window + 1` iterations, even when the gap is already 0
earlier: with stationarity enabled the gap does not stop the run.
Without state variables this wait has no purpose: every cut is a
constant (`α ≥ z`), so once LB = UB no later iteration can move the
bounds.  When no (scene, phase) has a state link and no cut was loaded
at the start, a signed gap of 0 (|gap| <= 1e-9) stops the run in every
convergence mode (`SDDP Iter [iN]: no state variables and LB = UB ...
[CONVERGED]`); with `stateless_mode = train` a stateless run stops at
iteration 2.  It never fires with a loaded cut (hot start, boundary,
inherited cascade cuts, checkpoint), on a resumed level, or under
`stateless_mode = stationary`.  The rule for runs with states is
unchanged.  With `stateless_mode = auto` (default) such a problem is
usually not trained at all (above).

**Repeated cuts** (`cut_dedup`).  A backward optimality cut equal,
within c·eps (c = 1e3) relative to its magnitude, to one the scene
already installed on that phase is a parallel copy of a row and is
skipped.  `cut_dedup = stateless` (default) applies it only in a problem
without state variables, whose constant cuts repeat every iteration;
`all` in every problem (an iteration whose cuts were all skipped leaves
none in its checkpoint, so a resumed level counts fewer iterations
done); `off` installs every cut.  It never applies under cut sharing
across scenes: the shared and averaged cuts of an iteration are built
from the cuts each scene stored in it.

```
LB = sum of phase-0 objectives across feasible scenes
UB = sum of total forward-pass costs across feasible scenes
gap = (UB - LB) / max(1, |UB|)
```

Both bounds are plain **sums**, not averages: every LP cost
coefficient already carries its scenario's probability via
`cost_factor = probability × discount × duration`
(`CostHelper::block_ecost`), so each per-scene value is
`≈ p_s × physical_cost(s)` and the sum is the expectation.
Multiplying by per-scene weights again would double-count
probability (pre-2026-05-02 bug; see
`SDDPMethod::compute_iteration_bounds`).  Infeasible scenes
contribute 0 to both bounds; the missing probability mass is
reported separately as `scene_probability_lost`.

#### Bound stationarity (default)

The rule (owner, 2026-12-18): **the UB stops improving and the LB is
moderately stationary; the goal is to minimise the UB.  The distance
between UB and LB is not a convergence criterion**: a stationary run
with a 5 % gap stops, and LB above UB never makes a run "not converged"
(a warning at most).  The UB that counts is the **last** iteration's:
its policy, cuts and outputs are what the run saves, so the default
watches the current UB, not the best UB of a past iteration.

The solver checks whether the **upper bound** (the Monte-Carlo
estimate of the policy cost) or the **lower bound** has stopped moving
over the look-back window.  `stationary_bound` selects the signal
watched: `ub_lb` (default), `ub_best_lb`, `ub_best`, `ub`, `lb`,
`either`, `both` or `off`:

```
best_ub[k]     = min over j <= k of UB[j]       # this solve's own iterations
                 # (eligible j only under stationary_ub_best_filter = clean)
ub_best_change = (best_ub[iter - window] - best_ub[iter])
                 / max(1e-10, |best_ub[iter - window]|)
gap_change = |UB[iter] - UB[iter - window]| / max(1e-10, |UB[iter - window]|)
lb_change  = |LB[iter] - LB[iter - window]| / max(1e-10, |LB[iter - window]|)
ub_stalled = gap_change < stationary_tol
lb_stalled = lb_change  < stationary_tol
           # ub_lb: lb_change < max(stationary_tol, stationary_lb_tol)
stalled    = ub_stalled AND lb_stalled         # ub_lb (default)
           | ub_best_change < stationary_tol   # ub_best
           | ub_stalled OR lb_stalled          # either
           | ub_stalled                        # ub  (pre-2026-12 rule)
           | lb_stalled                        # lb
           | ub_stalled AND lb_stalled         # both
           | ub_best_change < stationary_tol
               AND lb_stalled                  # ub_best_lb
if stalled
   AND iters_with_cuts >= stationary_window    # + seeded previous-level
                                               # iterations (cumulative)
   AND NOT (LB == 0 AND UB != 0)               # LB frozen at zero
   AND signed_gap > stationary_gap_floor       # opt-in; default -1e30 (off)
   AND iter >= min_iterations:
    converged = true
    stationary_converged = true
```

The guards of a stationary stop (none of them reads the gap, except the
opt-in floor):

- **Window.** At least `stationary_window` (default 4) prior iterations
  with cuts.  A solve that starts without any cut (no hot start, no
  inherited or boundary cuts) does not count its first, cut-less
  iteration.  At a cascade level, `stationary_window_scope` decides
  whether the (UB, LB) pairs seeded from the previous levels
  (`seed_prior_bounds`, the last 8 iterations, oldest first) count; see
  "Window scope at cascade levels" below.
- **LB off zero.** An LB frozen at exactly 0 under a non-zero UB means
  no cut has ever bound the future cost (the frozen-LB pathology: LB = 0
  and ΔLB = 0 every iteration); the stop is refused and the log says
  `LB frozen at 0 (no cut has bound the future cost yet)`.  Any non-zero
  LB passes, above or below the UB.
- **Gap floor** (`stationary_gap_floor`, default `-1e30`, i.e. off:
  any negative gap passes).  A gap ≠ 0, even negative, is expected
  whenever the loaded cuts are not coherent with the solved system:
  foreign boundary cuts (§4.5), or hot-start cuts from a base before a
  unit was added (§5.9).  A stationary stop with the gap at or below −5 %
  logs an INFO note (`LB above UB by X%: expected when the loaded cuts
  come from a different system …`).  Opt-in, e.g. `-0.05`, such a gap
  blocks the stationary stop and the run keeps iterating.  With boundary
  cuts the test reads the corrected gap.
- `min_iterations`, as before.

`stationary_bound = ub_lb` (the default since 2026-12-18) needs the
current UB stalled (`|ΔUB| < stationary_tol` over the window: neither
improving nor drifting up) and the LB only **moderately** stationary:
`lb_change < max(stationary_tol, stationary_lb_tol)`, `stationary_lb_tol`
default `0.02` (four times the default `stationary_tol`).  A flat UB with
an LB still creeping up slowly therefore stops; an LB still rising fast
keeps the run going.  It reads the current UB, not the best UB of a past
iteration: the saved data are the last iteration's, so a flat historical
best with a current UB drifting away is not a converged point.

Why the best UB (`ub_best`, `ub_best_lb`): we minimise, so the UB — the
cost of a feasible policy — is what matters, and the run should stop
once it is no longer getting lower.  The `|ΔUB|` rule misses a noisy UB that
oscillates without improving: a daily cascade level of a large
hydrothermal case whose LB froze from iteration 14 (LB above UB, foreign
boundary cuts) while the UB still moved ~0.4 % per window never tripped
it and ran for hours.  The best UB of that run stopped decreasing, so `ub_best` stops
it.  `ub_best` ignores the LB and the sign of the gap: with foreign or
hot-start cuts the LB can sit above the UB and is not trustworthy.  The
best UB only uses this solve's own iterations (a seeded previous-level
UB comes from another model).  The gap plays no part; a negative gap
passes unless the opt-in `stationary_gap_floor` is set.
`stationary_bound = ub` restores the
`|ΔUB|` rule, `either` stops on a stalled UB or LB; `off` disables the
stationary stop, so `convergence_tol` decides (as with
`stationary_tol = 0`).

`stationary_bound = ub_best_lb` (alias `ub_best_and_lb`, the default
2026-12-07 .. 2026-12-18) is the strict
variant of `ub_best`: it stops only when the best UB has stopped
improving **and** the LB has stalled over the same window.  Use it when
the LB is trustworthy (no foreign or hot-start cuts) and the best UB
can plateau for a few iterations while the cuts are still improving the
policy.  Example: on a two-country hydrothermal case `ub_best`
(`stationary_tol = 0.005`, `stationary_window = 4`) stopped at iteration 6
(UB 2.5888 G USD, LB 1.4340 G USD), although the best UB still improved
2.3 % at iteration 9 and the LB kept rising until iteration 12;
`ub_best_lb` keeps iterating while the LB moves.  Unlike `both`, which
reads the raw `|ΔUB|`, it uses the best UB, so a noisy UB does not keep
it from stopping.  The window, the opt-in floor and `min_iterations`
gate it like every other mode.  `stationary_bound =
ub_best` (the default until 2026-12-07) stops on the best UB alone.

##### Best-UB filter (`stationary_ub_best_filter`)

The best UB is a raw minimum, so one outlier iteration can freeze it:
on a national cascade warm-up the second iteration reported UB 26.384 G
USD with LB −132.5 G USD (gap ≈ 600 %), later iterations settled near
27.44 G USD, and from then on `ub_best_change = 0`, so the best-UB
signal was stalled from the start.  `stationary_ub_best_filter`:

- `none` (default): the raw minimum over every iteration, as above.
- `clean`: the minimum over eligible iterations only, ranked on the
  effective UB (`boundary.corrected_upper_bound` with boundary cuts, so
  a draining policy does not look cheap).  Iteration `k` is eligible
  when UB and LB are finite, `scene_probability_lost == 0` (the UB of an
  iteration that lost a scene sums a sub-problem), `effective_gap <=
  stationary_ub_best_max_gap` (default `0.10`; `<= 0` disables the
  clause) and `UB[k] >= LB_now − 1e-6·|LB_now|` (LB-consistent
  eviction).  The eviction is skipped when the current signed gap is
  `<= stationary_gap_floor`, or when the current UB is itself below the
  current LB: with foreign boundary or hot-start cuts the LB is not a
  valid bound and must not block the stop.  When no iteration up to
  `iter − window` is eligible the signal is "not checked" (`1.0`) and
  the log says `ub_best: no eligible iteration (...)`.  On a healthy run
  `clean` gives the same value as `none`.

The filter feeds `ub_best` and the best-UB half of `ub_best_lb`.

##### Sampled forward pass (gtopt 1.5.0)

When the training forward pass draws its inflows
(`forward_sampling_mode = apertures` with at least two drawable
apertures in some phase after the first, or `resampled` with at least
two scenes), each iteration's UB is one sample of the policy cost, not
a bound.  A single lucky sample must not stop the run:

- **Best-UB filter.**  Unless the user set `stationary_ub_best_filter`
  (in `sddp_options`, `cascade_options.sddp_options` or the level's
  own options), the solve uses `clean`: a sample below the current LB
  is evicted instead of freezing the best UB.  A value from a
  `gtopt-defaults.conf` file counts as a default.
- **Own samples.**  Until the level has `stationary_window` own
  iterations with cuts (seeded cascade bounds are not samples of this
  level's policy) the stationary stop is refused.  The opt-in gap floor
  and the log read the gap of the mean effective UB of the last
  `stationary_window` own iterations against the current LB (the
  window-mean gap); it is reported, never a criterion.
- **Statistical CI as a veto.**  Under `convergence_mode = statistical`
  (with `convergence_confidence > 0` and at least two feasible scenes)
  the stationary stop also needs the CI test `UB − LB <= z·σ̂/√N`.  The
  CI test on its own still stops the run, as before.

A persistent forward pass (the default) and a representative-scene level
with one aperture are unchanged.  Motivating trace: PSR Brazil GEP south
2036, cascade L1 with `forward_sampling_mode = apertures`.  One draw put
the UB at 71.34 G below the LB (72.01 G), `none` kept it as the best UB,
and the run stopped on a 0.89 % sample gap while the window ran
0.9–12.8 % (mean ≈ 7 %) and the simulation landed 38 % above the
training UB.  The `clean` filter (sampled-pass default) and the default
`ub_lb` rule (the current sample still moved 1.2 % over the window)
refuse that stop without any gap test.

##### Window scope at cascade levels (`stationary_window_scope`)

Every cascade level after the first is seeded with the last 8 (UB, LB)
pairs of the previous levels (oldest first).  The look-back of
iteration `i` with window `w` is entry `i − w` of `[seed ⧺ own
iterations]`.

- `cumulative` (default since 2026-12-07, owner decision): the seeded
  pairs count toward the `stationary_window` minimum, so a level that
  inherits a stable policy can stop before it has done
  `stationary_window` iterations of its own.  `gap_change` / `lb_change`
  compare the current bound with entry `i − w`.  While `i − w` lies in
  the seed, the best-UB signal is two-sided:
  `|best_own[i] − best_seed[i−w]| / max(|best_seed[i−w]|, 1e-10)`, with
  `best_own` the minimum UB of the level's own iterations (current
  included) and `best_seed` the minimum seeded UB up to `i − w`.  A
  cheaper previous model (a relaxed level) therefore neither pins the
  minimum nor looks stalled; the level must reproduce the previous
  level's best UB within `stationary_tol`.  Once the level has `w`
  iterations of its own the usual one-sided own-iteration signal
  applies.  Under `stationary_ub_best_filter = clean` a seeded pair
  needs finite bounds and a raw gap `<= stationary_ub_best_max_gap`.
- `level`: only the level's own iterations with cuts count (the rule
  before 2026-12-07); the seed feeds `gap_change` / `lb_change` only and
  a stop needs `stationary_window` own iterations.

`min_iterations` gates both scopes.  A level whose model differs from
the previous one starts away from the seeded bounds, so ΔUB / ΔLB and
the two-sided best-UB signal are not stalled until it settles.
`cumulative` is kept for a persistent forward pass (an
inherited, already stable policy may stop early by design); a sampled
forward pass needs `stationary_window` own samples for its window mean
whatever the scope.  Plain SDDP and the first cascade level have no seed:
both scopes are identical there.

The gap test itself (`convergence_tol`) does not stop the run while
stationarity is enabled, because under multi-cut / aperture overshoot the
signed gap zero-crosses (LB can settle above UB) before the policy has
stabilised. A run whose gap already reached zero therefore keeps
iterating until UB is stable over the window. The per-iteration log
prints `gap_change` as `Δgap`, `lb_change` as `ΔLB` and
`ub_best_change` as `Δbest_UB`; an iteration
where a watched bound is stationary but the stop is refused logs why
(`only N own iteration(s) with cuts`, `LB frozen at 0`, the CI veto, or
`<= stationary_gap_floor`).  Every solve ends with one line naming the
reason: `SDDP: training stopped after N iteration(s) — converged: UB not
improving and LB moderately stationary` (or `UB best not improving`,
`UB stationary`, `LB stationary`, `UB and LB stationary`, `UB best not
improving and LB stationary` under the other modes) /
`converged by convergence_tol` / `converged by the statistical CI test` /
`max_iterations reached (not converged)` / `stop requested`.

> **History.** The 2026-06-16 rewrite removed the gap ceiling (then a
> symmetric `|gap|` gate that refused stationary overshoot states) and
> the window-fill wait. In 2026-11 both came back (a one-sided
> `stationary_gap_ceiling`, default 2 %, and the own-iteration window).
> On 2026-12-18 the ceiling was removed for good (owner rule: the UB-LB
> distance is not a convergence criterion): a daily case sat at a flat
> 5.4 % window-mean gap with the UB and LB stationary and would have
> iterated to `max_iterations` (about 12 hours).  The window, the LB
> stall signal and the LB-off-zero guard prevent the early stops the
> ceiling was meant to catch.

#### Gap test (stationarity disabled)

```
gap_ok    = (-1e-9 < gap) AND (gap < convergence_tol)
converged = gap_ok AND (iter >= min_iterations)
```

The band is **one-sided**: a gap below `-1e-9` (`kSddpGapFpEpsilon`)
means `LB > UB` beyond rounding noise — the cuts overshoot the optimum —
and is never read as converged.  A gap printed as `-0.0000%` is usually
pure rounding (e.g. `-2e-16`) and lies inside the band.  Set
`convergence_tol` to a negative value to disable the test.  To stop on
`convergence_tol`, disable stationarity, e.g.
`--set sddp_options.stationary_tol=0`.

> **History.** The 2026-05-14 rewrite made ΔUB stationarity the only
> trigger and dropped the gap exit everywhere, so a run with
> stationarity disabled had no exit at all: bounds met exactly
> (`gap = ±0.0000%` from iteration 2) yet it iterated to
> `max_iterations`.  Since 2026-11-18 the gap test applies when (and
> only when) stationarity is disabled.

**Asynchronous path (`max_async_spread > 0`, experimental).**  The mode
is off by default and logs one WARNING at the start.  Known limits: a
graceful stop (SIGTERM, stop file) sends the scenes to the end without
their simulation pass, so most of the output is lost (the synchronous
path writes all of it); runs are not reproducible, because the cuts a
scene sees and the iteration the run ends at depend on the task timing;
the cut file saved after each iteration is written while other scenes may
be adding cuts (a data race, so it can crash or be incomplete); a solver
exception in one scene can abort the run; and a scene whose simulation
fails only logs a warning, its cells keep the last training solution.
Use the synchronous path for production runs.

The same rule decides
the stop (one shared predicate, `decide_iteration_stop` /
`convergence_stop` in `sddp_convergence_check.hpp`): each aggregated
iteration (the per-scene bounds of that iteration) is tested exactly as
the synchronous path tests it — bound stationarity, the gap test when
stationarity is disabled, the stateless `LB = UB` stop, the statistical
CI test, `min_iterations`, `aperture_drop_tolerance` and
`stationary_stop_with_fcuts`.  On top of it,
and only where the gap is a stop signal (stationarity disabled and risk
neutral), a scene whose own gap lies in the band stops training on its
own (same gates, `aperture_drop_tolerance` over the scene's aperture
solves); the run is converged once every scene has.  With stationarity
on, or under the nested mean-CVaR, no gap ever stops a scene or the run.
Until 2026-12-18 the async path stopped scenes on their gap in every
configuration, ran the aggregate stationary / stateless check only when
`stationary_tol > 0` and `stationary_window > 0`, had no statistical CI
test, and its all-scenes gate ignored `aperture_drop_tolerance`.

If no criterion fires, the run ends with a warning naming the live
criterion and its value, e.g.
`SDDP: max_iterations reached without convergence (ΔUB=… not <
stationary_tol=… over stationary_window=…; gap=… is not a stop criterion
while stationarity is enabled …)` or `(gap=… not in (-1e-09,
convergence_tol=…); ΔUB stationarity disabled)`.

With boundary cuts loaded the raw gap is replaced, in both tests, by
the **corrected gap** `gap*` (see
[§4.14.1](#4141-gap-accounting-with-boundary-cuts)); without boundary
cuts `gap* = gap` and the behaviour is unchanged.

#### Iteration result fields

| Field | Description |
|-------|-------------|
| `gap` | Relative optimality gap: $(UB - LB) / \max(1, \lvert UB \rvert)$ |
| `boundary.*` | Boundary-cut gap accounting (only with boundary cuts) — see §4.14.1 |
| `gap_change` | Relative change in UB over the look-back window (1.0 if not yet checked) |
| `converged` | `true` if the live criterion (or the statistical CI test) was met **and** no aperture was dropped in that iteration's backward pass |
| `apertures_dropped` | Backward-pass aperture solves dropped (infeasible / timed out) in the iteration, summed over every (scene, phase); `> 0` blocks `converged` (see §4.4, *Infeasible apertures*) |
| `stationary_converged` | `true` if convergence was declared by the stationary criterion |

### 4.5.1 Simulation Pass

After all training iterations complete (or when `max_iterations = 0`),
the solver runs a **simulation pass** — a forward-only policy
evaluation with no backward pass and no cut generation.  The simulation
pass solves all phases sequentially using the accumulated cuts from
training and records the resulting operating costs and state-variable
trajectories.

The simulation pass always runs, regardless of whether training
converged.  Its purpose is to evaluate the final policy under the full
set of Benders cuts without modifying the LP.

**Feasibility cuts during simulation**: if the simulation pass
encounters an infeasible trial point, the elastic filter is activated
and may produce a feasibility cut.  By default these cuts are
**discarded** to ensure that hot-start reproducibility is not affected
by the evaluation pass (the C++ `SDDPOptions::save_simulation_cuts`
flag keeps them; it is not exposed in the JSON options).

**`simulation_mode`**: set `"simulation_mode": true` in `sddp_options`
to skip all training iterations (`max_iterations` is forced to 0) and
disable cut saving entirely.  Only the simulation pass runs, evaluating
the policy from previously loaded cuts (typically via `cut_recovery_mode`).
This is useful for policy evaluation without modifying any cut state.

### 4.6 Cut Sharing (Optional)

After each backward phase step, cuts from all scenes are optionally
redistributed by `share_cuts_for_phase`
(`source/sddp_cut_sharing.cpp`), per the `cut_sharing_mode` table in
§3.3:

- `none` — no redistribution; each scene's cuts stay on its own α.
- `multicut` — every cut from scene S is added to the dedicated
  column `varphi_S` in every scene-LP.  Broadcast copies are never
  persisted — on cut-file reload the broadcast is reconstructed from
  the origin-only file (`sddp_cut_parquet.cpp`, `multicut_broadcast`).
- `one_phi` — PLP's one-phi mode (`PLP_ONEPHI_MODE=si`;
  `plp-agrespd.f`: `IColx = NCol` and the cut row added to the LP of
  every simulation).  Each scene keeps its single α, and every cut of
  scene S is also installed on the α of every other scene D, with its
  right-hand side and state coefficients multiplied by $p_D / p_S$ (the
  LP costs are folded by the scene probability, so $V_D = (p_D/p_S) V_S$
  when the futures coincide).  Every scene then holds the upper envelope
  of all scenes' cuts: with $N$ scenes each LP gains $N$ cuts per
  iteration instead of one.

  **Validity.**  A cut of S is a cut of D only if the two scenes have the
  same cost-to-go from the next phase on: the same backward apertures
  (gtopt's `Phase.apertures` are common to all scenes) and the same
  stage data once an aperture is applied.  The solver checks this before
  the LP is built (`exchangeability_check = input`, the default): the
  scene-indexed input of phases $t \ge 1$ that the apertures do not
  overwrite must coincide, and the groups are written to
  `Scene.exchange_group`.  `full` / `sample` compare the LPs instead
  (each backward aperture applied to each scene's LP: bounds,
  right-hand sides, coefficients and costs up to the probability ratio)
  and `both` runs the input check and then the LP audit.  Volume-dependent
  coefficients (`update_lp`: a `ReservoirProductionFactor` with
  `production_factor_mode` not `fixed`, a hydro `OperatingMap` not
  `fixed`, `ReservoirSeepage` / `ReservoirDischargeLimit` curves of two
  or more segments) make each scene's LP drift with its own trajectory,
  so equal input is not enough.

  **Under `one_phi` only the cheap checks run, and they never refuse.**
  Using `one_phi` is the user's decision ("the user must know what they
  do"): the LP comparison (`full` / `sample`, and the LP part of `both`)
  is costly and never runs under `one_phi` — a requested `full`,
  `sample` or `both` is ignored with one WARNING (`both` keeps its input
  check).  When the scenes form more than one group (input check) or
  volume-dependent coefficients are present, the validation and the
  start-up log a WARNING that names the failing check (groups of each
  scene, the field / scene / phase that differs, or the elements) and
  says the shared cuts are an approximation; the run then shares every
  cut across **all** scenes, as PLP does (PLP makes the same
  approximation).  `exchangeable` keeps every check unchanged.  The converters keep a
  requested `one_phi` too (warning only).  Such a cut is exact for the
  scene that built it and may over- or under-estimate another scene's
  cost-to-go; `exchangeable` or `multicut` keep the cuts exact.  The
  typical use: the daily CEN case, 18 scenes with the same aperture set
  in every phase (`forward_sampling_mode = apertures`), whose cost-to-go
  is scene-independent up to the volume-dependent coefficients.
  `one_phi` is still refused when no backward apertures are active (each
  scene's cuts then describe its own sample path).  The broadcast copies
  are not persisted; a cut file holds the origin cuts only.

- `exchangeable` — the same copy as `one_phi`, restricted to the groups
  of scenes the start-up check proves to have the same future.  The check
  compares every scene with the first scene of each group; scenes with a
  future of their own form singleton groups and keep their own cuts (as
  under `none`).  It never refuses, and needs no apertures: two scenes
  with identical data share even on persistent paths.

  `cut_sharing_sync` (for `one_phi` / `exchangeable`): `barrier`
  (default) synchronises the backward pass per phase; `lagged` lets each
  scene run its backward pass without waiting and copies the iteration's
  cuts when the pass ends, in a fixed order (phase, source scene), so a
  run is reproducible; the other scenes see a cut one iteration late.
  Analysis, proofs and the measurements so far:
  [`docs/formulation/sddp-cut-sharing.md`](../formulation/sddp-cut-sharing.md).

  PLP restricts the sharing to hydrologically independent stages: in
  stages flagged `FDepHidEta` (and under `FSeparaFCF`) a cut stays in its
  own simulation's LP (`FSeparaCortes`, `plp-agrespd.f`).  gtopt does the
  same under `one_phi` with `dependent_hydrology_mode = persistent`: the
  cuts installed on a phase whose last stage is `dependent_hydrology` are
  not copied to the other scenes.  With `apertures` or `off` every phase
  shares its cuts.

The legacy `broadcast_mean`/`expected`, `accumulate`, and `max`
redistribution branches were **REMOVED 2026-07-08** (invalid — see
§3.3; history in git and the 2026-04-30 plan
`docs/analysis/investigations/sddp/sddp_cut_sharing_fix_plan_2026-04-30.md`).

Validity of each mode is analyzed in
`docs/formulation/sddp-cut-validity.md` §7 (mode-by-mode verdicts) and
§8 (the multicut theorem).  Feasibility cuts are never shared — they
are scene-local statements.

### 4.6.1 Shared Root Phase (`shared_root_phase`)

A first phase that is deterministic — the same data and the same initial
state in every scene, the tree opening to the hydrologies only from phase
1 on — is solved by every scene in every training forward pass, although
all the scenes solve the same LP.  With `sddp_options.shared_root_phase
= "auto"` it is solved once:

- **Start-up check.**  After the hot-start and boundary cuts are
  installed, the phase-0 LPs of the scenes are compared on their own data
  with the comparator of the `one_phi` check (§4.6, `Validity`): column
  and row bounds, right-hand sides and coefficients in physical units,
  costs up to the probability ratio `p_s / p_0`, the initial state (it is
  data of phase 0); under `multicut` the future-cost columns `varphi_r`
  too (scene s prices every `varphi_r` at the M4 weight `p_s` and every
  scene carries the same cut rows, so they agree up to the probability
  ratio for any scene probabilities).  It also requires `cut_sharing_mode = multicut |
  one_phi` (the only modes that keep the phase-0 cuts the same in every
  scene), `cut_audit_oracle = off` and no cut pruning / filtering.  Any
  `forward_sampling_mode` is accepted: `resampled` and `apertures` never
  re-draw phase 0 (`forward_sampling_draws_phase`; the scene's own data is
  the initial draw), so the forward phase-0 LP is each scene's own, the
  one compared here; the draws of phases 1..T-1 are made by each scene's
  own tail.  Per cascade level:
  `cascade_options.level_array.N.sddp_options.shared_root_phase` (or
  `cascade_options.sddp_options.shared_root_phase` for every level).  Phase-0 LPs too large for an entry by
  entry comparison are compared on bounds, right-hand sides and costs,
  with a warning (the `one_phi` rule).  Anything else: a warning naming
  the reason (first differences) and the run continues as `off`.
- **Training forward pass.**  Scene 0 (the leader) solves phase 0 in the
  dispatching thread before any scene driver starts.  Every other scene
  adopts the leader's result: the outgoing state values (what
  `propagate_trial_values` hands to phase 1), the source reduced costs,
  the phase opex, full objective and future cost (objective terms scaled
  by `p_s / p_0`, each scene keeping its own objective constant; the
  `one_phi` α value scales by `p_s / p_0` too, the `multicut` `varphi_r`
  values are the leader's), the
  agreement rewards and the interior flag; the lower bound of the scene
  is the adopted objective.  All scenes then run phases 1..T-1 in
  parallel.  No thread waits for another, so the work pools are
  untouched.  The leader keeps its basis; the followers solve no phase-0
  LP (no basis capture, no kappa, no convergence indicators for them).
- **Fallbacks.**  If the leader's phase 0 is not solved, every scene runs
  its full pass that iteration.  A follower whose backward step falls
  back to its own phase 0 (elastic backtrack, aperture feasibility cut)
  solves it and reports its own LP.  Before each training pass a guard
  checks that no feasibility cut sits on phase 0 and that the phase-0 row
  counts agree; a failed guard switches the feature off for the rest of
  the solve, with a warning.
- **Backward pass.**  Phase 0 only receives cuts.  The pure-Benders
  backward step re-solves the source phase after installing its cut; for
  phase 0 of a follower that re-solve is skipped (nothing reads it).  The
  aperture backward pass never re-solves phase 0.
- **Simulation pass and outputs.**  Every scene solves every phase; the
  outputs are those of `off`.

`log`: `SDDP Forward [iN]: phase 0 solved once (scene 1), adopted by K
scene(s)`.

### 4.7 LP Coefficient Updates

The `update_lp` mechanism updates LP matrix coefficients, bounds, and RHS
values that depend on the current state of the system (e.g., reservoir
volumes).  It uses a **two-layer architecture**:

**Layer 1 — `SystemLP::update_lp()`**: Unconditional dispatch.  Iterates
over all (scenario, stage) pairs in this system's scene/phase and calls
`element.update_lp(sys, scenario, stage)` on every element that satisfies
the `HasUpdateLP` concept.  Returns the total number of LP modifications.

**Layer 2 — `SDDPMethod::dispatch_update_lp(scene, iteration)`**:
Conditional wrapper called at the start of each forward pass (per scene,
in the per-scene thread).  Applies three-way iteration logic before
delegating to `SystemLP::update_lp()` for each phase:

- `iteration.update_lp == false` → skip (explicitly disabled)
- `iteration.update_lp == true` → force (bypass skip count)
- not specified → apply global `update_lp_skip` count

**Call sites**:

- **After LP assembly** (`planning_lp.cpp`): `sys.update_lp()` is called
  unconditionally for every system, setting volume-dependent coefficients
  from reservoir `eini` values before any solver runs.
- **SDDP forward pass** (`sddp_forward_pass.cpp`):
  `dispatch_update_lp(scene, iteration)` runs before the phase solve loop.

**Currently implemented element updates**:

1. **Turbine efficiency** (`ReservoirProductionFactorLP`) — evaluates the
   piecewise-linear efficiency curve at the current reservoir volume and
   sets the turbine's conversion-rate LP coefficient via `set_coeff()`.
2. **Seepage** (`ReservoirSeepageLP`) — updates slope and RHS of seepage
   constraints based on volume-dependent piecewise-linear segments.
3. **Discharge limits** (`ReservoirDischargeLimitLP`) — updates slope and
   RHS of volume-dependent discharge limit constraints.

**Volume source** (`include/gtopt/update_context.hpp`).  Rule axes read
the stage's initial volume `vini` and final volume `vfin` (bound rules use
`(vini + vfin) / 2`):

| Quantity | Resolution order |
|----------|------------------|
| `vini` | horizon start: `eini`; eini column pinned by trial propagation: that value; else the predecessor stage's solved `efin` (same phase, or the previous phase's last stage); else this LP's optimal eini column |
| `vfin` | the stage's own solved `efin`; else this LP's optimal efin column |
| neither | `eini` — correct only before the first solve |

"Solved `efin`" is the `efin` StateVariable written after every forward
solve (`StateVariable::has_col_sol()`), so it is the same value under
every `low_memory` mode: a compress reconstruct, a cut row or the trial
pin clears the LP's optimal flag but not the state variable.  Falling
back to `eini` after the LP has been solved means the value was lost; it
logs a one-time warning with the element, scenario, stage and mode.

**Skip count**: the `update_lp_skip` option in `sddp_options` controls
how often the update is applied.  A skip of $N$ means "update every
$N{+}1$ iterations".  Per-iteration overrides via the `iteration_array`
take precedence over the global skip count.

**Solver fallback**: if the LP solver does not support in-place matrix
coefficient modification (`supports_set_coeff()` returns `false`), the
update is skipped entirely and static coefficients are used unchanged.

### 4.8 Sentinel File Stop and SIGTERM

The solver checks for a **sentinel file** (configurable via
`sentinel_file` in `SDDPOptions`) at the beginning of each iteration.  If
the file exists, the solver stops gracefully after saving all accumulated
cuts.  This is analogous to PLP's `userstop` mechanism.

The same cooperative stop is reachable with a **signal**: `kill <pid>`
(SIGTERM), Ctrl-C (SIGINT) or a closed terminal (SIGHUP).  The standalone
binary's signal manager (option `signal_handling`, default `graceful`)
turns the first one into a stop request that SDDP checks at the same
points as the sentinel file (top of each iteration, between forward-pass
phases, between apertures): the current pass is abandoned or finished,
the simulation pass runs, the cuts are saved to the normal cut files
(loadable by a `--hot-start` rerun), the outputs are written,
`solver_status.json` says `"stopped"` and the process exits with code 4.
An iteration whose backward pass the stop cut short is never judged for
convergence (its aperture counts cover only the cells that ran), so the run
ends as `"stopped"` and a cascade level stays `in_progress` for
`--hot-start`.
A second SIGTERM additionally skips the simulation pass and the solution
files (exit 5; cuts and status are still saved); a third exits at once
(exit 6).  The simulation pass ignores the first (graceful) stop, since
it is the output that stop saves, but a second SIGTERM that arrives while
it is running ends it at the next phase solve: no retry, the cancelled
scenes are not written out.  Before 2026-12-06 the simulation pass
ignored every stop, so a scene stuck in a long forward backtrack needed
SIGKILL.  With `stop_simulation_mode = no_backtrack` (default) the first
stop is bounded too: when no training iteration of a cut-free solve
completed there is no simulation pass (the policy is cut-free, as for a
stop during the setup), and in a simulation pass that runs after the stop
every forward backtrack attempt checks it first, so a scene that needs a
backtrack is cancelled (not written out) instead of backtracking for
minutes.  The forward backtrack of a training pass checks the stop
before every attempt in every mode.  `full` restores the previous
behaviour, `skip` runs no simulation pass after any stop.  SIGUSR1 saves the cuts at the end of the current iteration
without stopping (a checkpoint) and SIGUSR2 logs one progress line.  A
cascade stops after the running level (its cuts saved) and does not start
the next level.  See [Signals and graceful stop](../usage.md#signals-and-graceful-stop).

A stop that arrives **before the first iteration** — during the α /
state-link setup, which under `compress` restores every (scene, phase)
cell from its snapshot, or between the setup and iteration 1 — has no
cut to save and nothing to simulate: the setup polls the stop per cell,
skips the remaining cells and the run ends as stopped before the solve
(exit 5, no simulation pass, no solution files).
`sddp_options.setup_honours_stop = false` restores the previous behaviour
(the whole setup, then the simulation pass of the cut-free policy and the
outputs).

### 4.9 Incremental Cut Saving

By default (`save_per_iteration: true`), cuts are saved to the output file
after **every iteration** (not just at the end).  This ensures that if the
solver is interrupted --- whether by the sentinel file, a time limit, or an
external signal --- the accumulated cuts are available for a subsequent
hot-start run.

Set `save_per_iteration: false` to defer all cut saving until the solve
completes or is stopped.  This reduces I/O overhead when saving is not
needed between iterations.

### 4.10 Cut Types

The SDDP solver generates two types of Benders cuts:

**Optimality cuts** (`CutType::Optimality`, CSV marker `o`) are the
standard Benders cuts that approximate the future cost function.  They
are generated during the backward pass from the reduced costs of the
solved phase LPs (see S2.3).

**Feasibility cuts** (`CutType::Feasibility`, CSV marker `f`) are
generated when the elastic filter is activated due to an infeasible
forward-pass trial point.  The dual information from the elastic-clone LP
produces a cut that tightens the previous phase's feasible region,
preventing the same infeasible trial point from reappearing.

Both cut types are now **stored and saved** to the cut CSV files.
Previously, feasibility cuts were transient (applied to the LP but not
persisted).  Saving them ensures that hot-start runs can benefit from
previously discovered feasibility information.

In the cut CSV files, the `type` column distinguishes the two kinds:

| Marker | CutType | Description |
|--------|---------|-------------|
| `o` | Optimality | Standard Benders optimality cut |
| `f` | Feasibility | Feasibility cut from elastic filter |

### 4.11 Solve Timeouts

Two timeout settings protect against runaway LP solves:

**`forward_solver_options.time_limit`** (seconds; the former
`sddp_options.solve_timeout` key was removed and is now rejected) is the
solver time limit applied to each forward-pass LP solve.

**`aperture_timeout`** (default: 30 seconds) applies to individual
aperture LP solves in the backward pass.  When an aperture LP exceeds
this time, it is treated as infeasible (skipped), a WARNING is logged,
and the solver continues with the remaining apertures for that phase.

Set either timeout to `0` to disable the corresponding time limit.

#### Adaptive warm aperture time-out

The warm aperture solves (dual simplex off the resident or seed basis)
are normally much faster than a cold barrier + crossover of the same
LP, but now and then the dual simplex stalls: on a saved CEN aperture
LP (93 458 rows x 73 366 columns, cold) the dual simplex was about seven
times slower than barrier + crossover.
Under the fixed 30 s `aperture_timeout` such a solve wastes up to 30 s
before its rescue.  **`aperture_timeout_barrier_factor`** k ties the
warm limit to the cold barrier time of the cell instead:

    limit = min(aperture_timeout, max(aperture_timeout_floor, k * T_ref))

- **T_ref** is kept per (scene, phase) cell: wall seconds of a cold
  barrier + crossover solve of the cell's aperture LP.  A cell without
  one solves its next chain start cold with barrier + crossover (not
  from its seed) and times it; every later optimal barrier + crossover
  aperture solve of the cell (cold anchors, barrier rescues, the
  elastic retry) moves it halfway, T_ref = (T_ref + t) / 2: the barrier
  time drifts up as cuts accumulate, and one measurement shares the
  cores with the other cells' chains, so a weight of 1/2 follows a step
  within two to three solves and halves an outlier.  Until a cell has
  T_ref its warm solves keep `aperture_timeout`.  The chunks of a cell
  share it lock-free (CAS on an atomic); it goes back to the cell after
  they all joined.
- **`aperture_timeout_floor`** (default 2 s, 2 x
  `min_retry_time_slice_s`): far below it the
  `resolve` fallback cycle has no slice left and the time-out slack is
  half the window, so small LPs would be stopped by scheduling noise.
- A warm solve stopped by the adaptive limit is classified against
  that limit (`timed_out`, not `abandoned`) and takes the time-out
  rescue: the elastic retry (barrier + crossover, fresh
  `aperture_timeout` window) under `aperture_timeout_retry = "elastic"`,
  else one cold barrier + crossover re-solve in what is left of
  `aperture_timeout`.  Cold solves keep `aperture_timeout`.
- One INFO line per backward pass: `adaptive aperture time-out (k = ...,
  cap ...): effective warm limit min / median / max over N cell(s)
  (M without a barrier reference yet), S warm solve(s) stopped by it,
  R rescued with a cut, B barrier reference solve(s)`.  The failure
  sidecars carry `limit_s` (`aperture_timeout`) and
  `effective_limit_s` (the limit the first solve ran with).

Default `0` = off.  Candidates k = 0.5 or 1; per level:
`--set cascade_options.level_array.N.sddp_options.aperture_timeout_barrier_factor=0.5`.

**`aperture_barrier_after_timeouts`** N (default `0` = off) stops
paying for the stalled dual solve in the cells that keep stalling.
Each (scene, phase) cell counts its warm aperture solves stopped by
their limit (fixed or adaptive); from the N-th on, already within the
same backward pass, all its apertures are solved cold with barrier +
crossover for the rest of the run (of the cascade level).  On a CEN
case with 12-block months, 88 % of the cells with 3 time-outs stalled
again in the next iteration, and 12 % did not: with
`aperture_barrier_reset` (default) the cell tries one warm dual solve at
the start of each pass and returns to the simplex when it is optimal.
Replaying that log (an estimate) N = 2 with the reset saves 8 to 10 % of
the aperture time with a 1.2 s floor, also if the concurrent barriers are
20 % slower; without the reset N = 2 saves 2 to 9 %.  One INFO line per backward pass
reports the switched cells and their direct barrier solves.

```json
{
  "options": {
    "sddp_options": {
      "forward_solver_options": {"time_limit": 300},
      "aperture_timeout": 30
    }
  }
}
```

### Mixed algorithm schedule

Barrier is the faster method while the cuts still move the solution a
lot; once SDDP converges, consecutive iterations solve almost the same
LP and a dual simplex started from the previous iteration's basis needs
few pivots.  `sddp_options.algorithm_switch_iteration = N` combines
both:

- iterations `0 .. N-1` of the run use the configured
  `forward_solver_options` / `backward_solver_options` algorithms;
- from iteration `N` on both passes solve with
  `algorithm_after_switch` (default `dual`) and `advanced_basis` on.
  The bases come from the per-(scene, phase) cache of
  `basis_cross_mode` (the LP is reloaded and its saved basis installed,
  not kept alive); with the configured mode `off` the run uses
  `full_cross` from iteration `N - 1` (the seed iteration) on;
- the seed iteration crosses over when its solve would stay interior
  (barrier without crossover), so the saved bases are vertex bases.  A
  basis that cannot be installed only costs pivots: a seed basis never
  changes an optimum or a cut.

The count is per run: under the cascade it restarts at every level (a
resumed level keeps its count), so a per-level
`cascade_options.level_array.N.sddp_options.algorithm_switch_iteration`
means "the first N iterations of that level".  The plp2gtopt cascades
use 2 on every level (10 on the warm-up level until 2026-12-18).  One INFO line
marks the switch:

```
SDDP: iteration 11 → switching forward/backward algorithm barrier/barrier → dual (warm basis, basis_cross_mode full_cross)
```

and every `SDDP Effort [iN] fwd (dual): ...` line names the algorithm of
the pass, so the time per solve before and after the switch can be
compared.  `0` (default) keeps the configured algorithms all run long.

```json
{"sddp_options": {"algorithm_switch_iteration": 10,
                  "algorithm_after_switch": "dual"}}
```

CLI: `--set sddp_options.algorithm_switch_iteration=10`.

### Warm forward pass

Between iterations the forward LP of a (scene, phase) only changes its
right-hand side (incoming state, sampled inflows) and gains cut rows, so
the optimal basis of the previous solve is a good start.  With a basis
reuse mode that seeds the forward pass (`basis_cross_mode` `warm` /
`backward_to_forward` / `full_cross`; HiGHS defaults to `full_cross`)
and the default `forward_param_profile = warm`:

- the first forward solve of each cell has no seed: it solves with the
  pass method (barrier + crossover by default — the crossover is kept
  because the basis is captured);
- every later forward solve installs the cell's saved basis (the
  backward basis under `full_cross`, which already prices the newest
  cuts, else the previous forward basis), extended with a basic slack
  for every cut row appended since, and solves with dual simplex,
  presolve off and the warm-start sibling;
- the bases are held per cell in memory (`PhaseStateInfo`), not on the
  LP, so the seed survives a `low_memory_mode = compress` release and
  reload;
- a failed warm solve walks the usual fallback cycle (dual → primal →
  barrier, cold);
- the warm forward guard (`forward_warm_fallback_ratio`, off by
  default) times every warm solve of a cell against its last cold solve;
  two warm solves in a row slower than that factor make the next forward
  solve of the cell cold (no seed), which re-captures a fresh basis and
  reference.  One slow warm solve — typically iteration 2, where the
  trial states still move a lot — never trips it.  It decides on wall
  seconds, so with it on two runs of one case can trip it in different
  iterations, take another vertex of a degenerate phase and end with
  other cuts and bounds; the default (0, since 2026-12-19; it was 2.0)
  keeps every run reproducible bit for bit.

Measured on Guatemala `sddp_plp_2025-2026` (36 monthly phases, one
scene, 4 iterations, one solver thread per LP, HiGHS 1.16.1-dse.3),
forward solver seconds per iteration, cold barrier + crossover vs warm
dual:

| Forward | iter 2 | iter 3 | iter 4 | simplex it/solve | lower bound |
|---------|--------|--------|--------|------------------|-------------|
| cold (`main`) | 250.5 | 140.4 | 178.4 | crossover | 1.275969 G |
| warm (default) | 83.0 | 73.5 | 45.1 | 703 / 208 / 236 | 1.275969 G |

The lower bounds are identical; the upper bounds differ in the fifth
digit (another optimal vertex of a degenerate phase).  CPLEX under
`full_cross` gains from iteration 3 on; its iteration 2 warm forward was
slower than the cold one (the trial states still move a lot), which is
what the guard's patience of two tolerates.
`solver_options.dse_carry_over = true` (HiGHS fork) left the warm
simplex iteration counts unchanged on this path, and devex pricing
(`dual_pricing = devex`) was not consistently faster.
Since then the HiGHS plugin prices warm solves from a set basis without
the exact initial dual steepest edge weights by default (one BTRAN per
row, measured at ~85 % of a seeded backward solve: 0.80 s -> 0.09 s per
solve, forward warm pass -73 %, identical bounds); `dual_pricing = auto`
restores them (see `dual_pricing` in planning-options.md).

```json
{"sddp_options": {"forward_param_profile": "warm",
                  "forward_warm_fallback_ratio": 0.0}}
```

`forward_param_profile = main` restores the cold forward pass.

### Warm backward chain start

The backward pass solves the apertures of a (scene, phase) in series on
one LP clone (`aperture_chunk_mode = per_scene`; `chunked` and
`per_aperture` cut the list into several chains).  Apertures differ only
in their stochastic data — inflow column bounds and equality-row
right-hand sides (`update_aperture`) — which keeps the resident basis
dual feasible, so every aperture after the first of a chain is a dual
simplex re-solve with no presolve.  The FIRST solve of a chain has no
resident basis; `backward_seed_source` picks the saved basis it starts
from:

| `backward_seed_source` | Seed of the chain's first solve | Iteration 1 |
|------------------------|---------------------------------|-------------|
| `auto` (default) | the previous first-aperture basis under `aperture_seed_basis` (unless `basis_cross_mode` is `forward_to_backward` / `full_cross`); else the cell's forward basis of this iteration when the forward solve is a vertex (the default: crossover for the simulation pass, then the warm dual simplex; `auto` never turns the forward crossover on itself) — since 2026-12-19; before, `basis_cross_mode = off` — the CPLEX default — left it unseeded | as the source |
| `forward` | the cell's forward basis of this iteration, whatever `basis_cross_mode` is (the forward pass captures it and crosses over; the forward solve itself is not seeded unless the mode says so) | seeded |
| `previous` | the cell's first-aperture basis of the previous iteration (captured every iteration) | barrier + primal crossover (the cold anchor) |
| `none` | none: the backward pass method (barrier by default) | barrier |

A seeded first solve is a dual simplex with the warm-start sibling
(`cplex_warmstart.prm`, `highs_warmstart.opts`); the cut rows appended
since the basis was captured enter it slack basic.  The bases are held
per cell in memory (`PhaseStateInfo`), so they survive a
`low_memory_mode = compress` release and reload.  Every chain of a cell
(`chunked`, `per_aperture`) is seeded from the same basis; the first
chain captures it.  Backends without basis save/restore (cuOpt) and
`aperture_solve_mode = reduced_cost` solve every chain start cold.

Measured on Guatemala `sddp_plp_2025-2026` (36 monthly phases, one
scene, one aperture per phase, 4 iterations): with `basis_cross_mode =
off` the forward-basis seed made the backward pass several times faster
from iteration 2 on, with identical bounds, and beat the previous
first-aperture basis (whose iteration 2 start was about as slow as the
cold barrier).  Under HiGHS (`full_cross`, already seeded from the
forward basis) `previous` was slower too.

The backward warm guard (`backward_warm_fallback_ratio`, default 0 =
off) applies the forward guard's rule to the chain starts: each seeded
first solve of a cell is timed against the cell's last cold first solve
(or, while there is none — a cell seeded from iteration 1 by the
forward basis — the cell's cold forward solve); two seeded starts in a
row slower than that factor make the cell's next chain start cold.
The `SDDP Backward [iN]: aperture chains ...` summary reports, per
iteration, the seeded / unseeded chain starts, their method and their
wall seconds (`first solve time seeded ... / cold ...`).

```json
{"sddp_options": {"backward_seed_source": "previous",
                  "backward_warm_fallback_ratio": 2.0}}
```

### 4.12 Single-Phase Fallback

When `method: "sddp"` is requested but only **1 phase** exists in
the planning model, the solver factory automatically falls back to the
monolithic solver with an informational log message.  This prevents the
SDDP "requires at least 2 phases" error and allows the same JSON
configuration to work for both single-phase and multi-phase models.

### 4.13 Solver API for Monitoring and Control

The `SDDPMethod` exposes a thread-safe API designed for GUI integration,
external monitoring tools, and programmatic control of the solve process:

**Iteration callback** — register an `SDDPIterationCallback` via
`set_iteration_callback()`.  It is invoked after every iteration with the
full `SDDPIterationResult` (iteration number, lower/upper bound, gap,
cuts added, feasibility flags).  Return `true` from the callback to
request an immediate stop.

```cpp
sddp.set_iteration_callback([](const SDDPIterationResult& r) {
    fmt::print("iter {} gap={:.6f}\n", r.iteration, r.gap);
    return r.gap < 1e-6;  // true → stop
});
```

**Programmatic stop** — call `request_stop()` from any thread; the solver
checks this atomic flag at the start of each iteration and exits
gracefully, saving all accumulated cuts.

```cpp
// From a UI thread or signal handler:
sddp.request_stop();
```

**Live query** — poll the solver's convergence state at any time via
atomic accessors.  These are safe to call from any thread during solve:

| Method | Returns |
|--------|---------|
| `current_iteration()` | Current iteration number (0 before start) |
| `current_gap()` | Current relative convergence gap |
| `current_lower_bound()` | Current LB (phase-0 obj including α) |
| `current_upper_bound()` | Current UB (sum of forward-pass costs) |
| `has_converged()` | Whether convergence tolerance has been met |
| `num_stored_cuts()` | Number of accumulated Benders cuts |
| `is_stop_requested()` | Whether a stop has been requested |

**Data access** — after solving (or mid-solve via callback), the full
per-phase state is available via `phase_states(scene)`, and all stored
cuts via `stored_cuts()`.

### 4.14 Boundary Cuts (Future-Cost Approximation)

Boundary cuts approximate the expected future cost beyond the planning
horizon.  They are the SDDP analogue of PLP's "planos de embalse"
(reservoir future-cost function).  Each cut is of the form:

```math
\alpha \;\ge\; \beta_0 \;+\; \sum_{i} \rho_i \cdot x_i
```

where $\alpha$ is the future-cost variable added to the last phase,
$x_i$ are the state variables (reservoir volumes, battery SoC), $\rho_i$
are gradient coefficients, and $\beta_0$ is the intercept (RHS).

A scene with several scenarios gets one $\alpha$ and one copy of the cuts
per scenario.  Such scenes work with the deterministic backward pass only:
apertures redraw the first scenario of a scene, so apertures with boundary
cuts are an error (a warning without boundary cuts), and SDDP cut files
do not name the scenario of a state: they are not written (a warning), and
a hot start or a cascade level that would load them is an error (see
[Section 5.8](#58-hot-start-and-error-file-filtering)).  Use one scene per
scenario for those.

The boundary cuts are configured on the FutureCost element
(`system.future_cost_array`; full field list in
[Input Data — Future Cost](../input-data.md#326-future-cost)), the single
source read by every method (monolithic, SDDP, cascade).  A relative
`cuts_file` resolves against `options.input_directory`.  The keys
`sddp_options.boundary_*` / `missing_cut_var_mode` are deprecated aliases
honoured only under `method = sddp` or `cascade`;
`monolithic_options.boundary_*` keys are ignored by SDDP.

Cut files can carry a signed manifest (provenance, units, state identity)
that gtopt verifies (`integrity_options.cut_verify`).  When the cuts come
from a run with another horizon or discount, gtopt adapts them
automatically: present-value shift, phase selection, unit and state
mapping (`cut_splice = auto`).  See [Cut auditing](../cut-auditing.md).
The present-value shift is `df_target / df_source` at the cut time, where
both factors are the ones each run's LP applies: the annual factor times
the stage `discount_factor` override (the manifest's `discount_factor_end`
on the source side, or `discount_factor_last` when the target is the
source truncated at a phase boundary; the last stage's override on the
target side, `cut_target_discount = stage`).  The two only differ for foreign cuts (a
different case, horizon or discount); cuts of the same case, such as the
plp2gtopt boundary cuts (PLP keeps its discount in the stage
`discount_factor = 1/FactTasa` at rate 0), get a factor of exactly 1
(since 1.4.0; `cut_target_discount = annual` restores the earlier
annual-only target factor).
`sddp_options.scale_alpha` and `cut_coeff_eps` remain SDDP settings
(`future_cost_array[].scale_alpha`, when set, overrides the α scale).

**CSV format** (`future_cost_array[].cuts_file`):

```
iteration,scene,rhs,Reservoir1,Reservoir2,...
1,1,-5000.0,0.25,0.75,...
1,2,-4800.0,0.30,0.60,...
2,1,-5100.0,0.26,0.74,...
```

The metadata columns come first, in this order, each optional except
`rhs`: `[phase,][iteration,][scene,][type,]rhs`.  A leading `name`
column (cut identifier, from older files) is still accepted and ignored.

| Column | Description |
|--------|-------------|
| `iteration` | SDDP iteration number (PLP: `IPDNumIte`) |
| `scene` | Scene UID (matches `uid` in `scene_array`; PLP: `ISimul`) |
| `rhs` | Intercept $\beta_0$ (PLP: $-$`LDPhiPrv`) |
| *State columns* | Gradient coefficients $\rho_i$ per state variable |

**Load modes** (`future_cost_array[].mode`):

| Mode | Description |
|------|-------------|
| `"noload"` | Skip loading even if a file is specified |
| `"separated"` (default) | Each cut is assigned to the scene matching its `scene` UID |
| `"combined"` | All cuts are broadcast to all scenes |
| `"phi_expectation"` | PLP-literal terminal FCF: the `scene` column is read as PLP's `ISimul` **plane hydrology**; every scene's terminal LP carries NVarPhi φ_j columns priced `p_s/NVarPhi`, each bounded by its hydrology's cuts at FULL magnitude (raw CSV — no `1/NVarPhi` pre-division).  The forward UB carries the terminal `E_j[FCF_j]` at realized volumes (PLP `ZSPFAdd`).  See `docs/formulation/sddp-cut-validity.md` §9 |
| `"average"` | The NEWAVE/DECOMP average (single) cut: the `scene` column is a plane index (N planes); every source `iteration` that has exactly one cut of every plane gives ONE cut with `rhs = (1/N) Σ_j rhs_j` and coefficients `(1/N) Σ_j coeff_j` (iterations missing a plane or holding one twice are skipped and logged).  Installed like `"combined"`: one α per scene weighted by `p_s`.  A valid lower bound of `(1/N) Σ_j FCF_j`, looser than `"phi_expectation"` (max of the averages ≤ average of the maxima), with one α instead of NVarPhi |

**Cut filter** (`future_cost_array[].cut_filter`): `"none"` (default)
keeps every cut; `"dominated"` first merges copies (equal within
`c·eps·M`, `c = 1e3`) and then removes each cut k with

```math
t^* = \max_{x \in B,\, t} \; t \quad \text{s.t.} \quad
t \le (a_k - a_o)^\top x + (b_k - b_o) \;\; \forall o \ne k,
\qquad t^* < -\mathrm{tol},
```

where $B$ is the box of the terminal state columns (their LP bounds,
union over scenes) and `tol = c·eps·max_k(|b_k| + Σ_i |a_{k,i}|·max(|lo_i|,|hi_i|))`.
The test runs within each α target group (per plane under
`phi_expectation`, per source scene under multicut sharing, per scene
under `separated`, the whole set under `combined` / `average`), so the
max-envelope each α sees — and the LP optimum — is unchanged on $B$.
An LP that is not solved to optimality (e.g. unbounded on an infinite
bound) keeps the cut.  The auxiliary LPs are solved with the run's
solver (single thread, no presolve); a midpoint screen and a pairwise
box test settle most cuts without an LP.  Every group logs its cuts
before, duplicates merged, dominated removed and kept.  Both methods
use the one loader, so SDDP's terminal phase and a monolithic case
(e.g. the UC week importing SDDP cuts) install the same cut set.

**Iteration filtering** (`future_cost_array[].iteration_limit`):

When set to a positive integer $N$, only cuts from the last $N$ distinct
SDDP iterations (by the `iteration` column) are loaded.  This is useful
for PLP cases where many iterations of cuts are available but only the
most recent ones are relevant.  Set to `0` to load all cuts (default).

**Example** --- load the last 3 iterations of cuts, per-scene:

```json
{
  "options": {
    "method": "sddp"
  },
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "mode": "separated",
        "iteration_limit": 3,
        "valuation": "end_of_horizon"
      }
    ]
  }
}
```

#### 4.14.1 Gap accounting with boundary cuts

The forward-pass UB strips every future-cost column, including the
terminal α that carries the boundary FCF Φ, while the LB carries Φ
through the master's α.  With the mean shift
(`boundary_cuts_mean_shift`) the constant c̄ = mean(Φ) is moved out of
the cuts (Φ' = Φ − c̄) into the first-phase objective, where both
bounds see it.  Hence, even with perfectly valid cuts,

```math
LB - UB \;\to\; \mathbb{E}[\Phi'(v_T)] \;+\; \text{(cut over-estimation)}
```

and **LB > UB is expected** whenever Φ' is positive at the terminal
volumes (`docs/formulation/sddp-cut-validity.md` §9).  gtopt therefore
evaluates, every iteration and only when boundary cuts were loaded:

| Quantity | Definition |
|----------|-----------|
| `E[Φ']` | Σ over feasible scenes of the last phase's weighted α / φ_j value at the forward pass's final states (physical cost units, scene probability folded in) |
| `c̄` | Σ over scenes of the c̄ actually folded into the objective (`c̄`, or `p_s·c̄` under `phi_expectation`) |
| `opex` | expected stage cost excluding c̄ and the terminal term (may be negative in net-reward cases) |
| `E\|opex\|` | Σ_s \|opex_s\| — a scale that stays meaningful when positive and negative scene opex cancel |
| `ub*` | `UB + E[Φ']` = E[stage costs + Φ(v_T)] (`= UB` under `phi_expectation`, whose UB already keeps the terminal φ, PLP `ZSPFAdd`) |
| `gap*` | `(ub* − LB) / max(1, \|ub*\|)` — the gap the convergence tests read |
| `over` | `LB − ub*` — the residual **cut over-estimation** |

`over ≈ 0` (or negative while the policy still improves) means the
negative raw gap is pure terminal accounting — including a *foreign*
FCF, which is simply a different terminal condition.  `over > 0` means
some cut claims more future cost than the forward pass realises: cuts
invalid for this system's intermediate phases (foreign or hot-start
cuts), cut sharing across non-identical scenes, or numerical overshoot.
A WARN is emitted when `over > tol · max(|ub*|, E|opex|, 1)` with
`tol = max(1e-9, 5·convergence_tol)`:

```
    iter 9  obj   ub=8.562500M  lb=30.812500M  gap=-259.8540%  Δgap=+100.0000%
    iter 9  bcut  E[Φ']=21.250000M  c̄=0.000000  opex=8.562500M  E|opex|=8.562500M  ub*=29.812500M  gap*= -3.3543%  over=1000.000000K ( +3.3543% of |ub*|, +11.6788% of E|opex|)
[warning] SDDP Iter [i9]: cut OVER-ESTIMATION beyond the terminal FCF accounting: LB − (UB + E[Φ'(v_T)]) = 1000.000000K = 0.0335 of |ub*| and 0.1168 of E|opex| (threshold 5.00e-09) — …
```

(from the unit test "Boundary gap diagnostics - over-estimating cuts":
a foreign FCF plus first-phase cuts lifted by a known Δ = 1e6; the raw
gap of −260 % is almost entirely terminal accounting, `over` isolates Δ.)

The same fields are written per iteration to `solver_status.json`
(`history[i].boundary = {terminal_future_cost, alpha_offset,
expected_opex, expected_abs_opex, corrected_upper_bound, corrected_gap,
overestimation, terminal_in_ub}`).  With boundary cuts the
"SIGNIFICANT negative gap" WARN is replaced by the over-estimation
WARN above, and the gap-only and
statistical-CI convergence tests use `gap*` / `ub*` instead of the raw
gap / UB, so a run whose LB > UB is explained by E[Φ'] can converge.
Both WARNs block the gap test; ΔUB stationarity
(`stationary_tol > 0`) still stops a run whose (corrected) signed gap is
negative but above `stationary_gap_floor` (default `-1e30`, off; the
stop then WARNs when the gap is at or below −5 %).  A large
residual `over` usually means the forward scenes and the backward
apertures sample different distributions (the LB is the aperture
expectation); align them before reading the bounds.
Without boundary cuts nothing changes.  The asynchronous path
(`max_async_spread > 0`) computes the same fields on its aggregate
snapshot (`iter N  bcut ...` line, each scene contributing its latest
forward pass) and its per-scene gap test uses the scene's corrected
gap; the over-estimation WARN is emitted by the synchronous path only.

#### 4.14.2 LP-scaling invariance check

Equilibration (`lp_matrix_options.equilibration_method`) and
`scale_objective` are LP-numerics knobs only: LB, UB, the objective and
every cut in physical units must not depend on them.
`tools/check_equilibration_invariance.sh` runs a case under several of
them with one solver and compares the results:

```bash
tools/check_equilibration_invariance.sh -s highs -n 5 -o 1,1000 \
    cases/sddp_hydro_3phase                         # SDDP, 3 eq × 2 so
tools/check_equilibration_invariance.sh -m monolithic cases/ieee_9b/ieee_9b.json
```

Per variant it runs `gtopt` with `--set
lp_matrix_options.equilibration_method=<eq>` (default list
`none,row_max,ruiz`, `-e` to change), optionally `--set
model_options.scale_objective=<so>` (`-o`), and for SDDP
`min = max = N` iterations (`-n`, default 3) with per-iteration cut
saving.  `tools/check_equilibration_invariance.py` then compares, against
the first variant: LB / UB of every iteration (`solver_status.json`), the
objective (`solution.csv`; SDDP: first phase only, since later phases'
obj_value also carries α), and the first-iteration optimality cuts from
`cuts/sddp_cuts.parquet`, normalised by the α coefficient into a physical
intercept `a = rhs/w` and slopes `β = c/w`.  A pair passes when
`|x − y| ≤ rtol · max(|x|, |y|, 1)` (`--rtol`, `--cut-rtol`, default
1e-6).  Output is one `[ok]` / `[FAIL]` line per check and a
`PASS: k/n checks` / `FAIL: …` summary; exit 0 = pass, 1 = fail,
2 = run error, 77 = skipped (no gtopt binary or no pyarrow).  Extra
`--set K=V` options are forwarded; `-w DIR -k` keeps the run directories.
The CTest smoke test `tool_check_equilibration_invariance`
(integration build) runs it on `sddp_hydro_3phase`.

### 4.15 Named Cuts (Multi-Phase Hot-Start)

Named cuts extend boundary cuts to **all phases** (not just the last).
Each row includes a `phase` column indicating which phase the cut belongs
to.  The solver resolves named state-variable headers (reservoir, battery,
junction) to LP column indices in the specified phase, then adds each cut
as a lower-bound constraint on the corresponding future-cost variable:

```math
\alpha_{\text{phase}} \;\ge\; \text{rhs} \;+\; \sum_{i} \rho_i \cdot x_i[\text{phase}]
```

> **Retired (2026-05):** the CSV `named_cuts_file` option no longer exists;
> hot-start cuts are loaded from `sddp_options.cuts_input_file` (Parquet),
> and end-of-horizon boundary cuts from the FutureCost element
> (`system.future_cost_array[].cuts_file`).  The format below is kept for
> reference only.

**CSV format** (former `named_cuts_file`):

```
name,iteration,scene,phase,rhs,Reservoir1,Reservoir2,...
hs_1_1_3,1,1,3,-5000.0,0.25,0.75,...
hs_2_1_4,2,1,4,-4800.0,0.30,0.60,...
```

| Column | Description |
|--------|-------------|
| `name` | Cut identifier |
| `iteration` | SDDP iteration number |
| `scene` | Scene UID |
| `phase` | Phase UID (determines which phase LP receives the cut) |
| `rhs` | Intercept $\beta_0$ |
| *State columns* | Gradient coefficients per state variable (by name) |

**Example** (current equivalent — Parquet hot-start cuts):

```json
{
  "options": {
    "sddp_options": {
      "cuts_input_file": "cuts/sddp_cuts.parquet",
      "cut_recovery_mode": "keep"
    }
  }
}
```

---

### 4.16 Cut-Validity Oracle (`cut_audit_oracle`)

A cut installed on phase $t$ is **valid** iff
$\text{cut}(x) \le Q_{t+1}(x)$ for every feasible outgoing state $x$,
where $Q_{t+1}$ is the true expected cost-to-go of the remaining phases.
The oracle (`gtopt/sddp_cut_oracle.hpp`, class `SddpCutOracle`) checks
this without the SDDP cut code: it reads the phase LPs from the solver
(coefficient by coefficient), the state links from the state-variable
registry and the aperture data through the elements' `update_aperture`.

`sddp_options.cut_audit_oracle` (default `off`) runs it after every
backward pass.  It is a diagnostic: it never changes a cut, a bound or
the solution.

| Mode | Check | Cost |
|------|-------|------|
| `off` | none | none |
| `sample` | each new cut against the expected value of the phase $t{+}1$ LPs (their cuts installed, **all** apertures) at the forward trial state, the two extreme corners of the state box and 4 random states | about one backward pass per sampled state |
| `full` | each cut against the exact deterministic equivalent of the backward tree, one adversarial LP per cut ($\min_x Q(x) - \text{cut}(x)$), on the reachable states and on the state box; the lower bound against the tree optimum | tree = product of the aperture counts; small cases only |

**Truth model (`full`).**  For a scene the phase LPs are stitched into the
deterministic equivalent of the tree the backward pass samples: the chain
of the scene's own phases without apertures; with apertures every phase
$t \ge 1$ branches into its effective apertures with weights
`count × probability_factor` normalised over **all** of them (an
infeasible aperture makes $Q = +\infty$ at that state; it is never
renormalised away).  Non-terminal nodes keep their structural rows only
and lose their future-cost columns; the terminal phase is kept as it is,
so boundary cuts are model data.  Under `cut_sharing = multicut` a
column `varphi_r` stands for the next-phase value of scene $r$ and its
price is the weight of that subtree (the stagewise-resampled process).

Because $Q$ is convex and a cut is affine, $\min_x Q(x) - \text{cut}(x)$
is one LP with $x$ free: the search over states is exact, not sampled.
Two domains are searched: the states the scene can reach through its own
phases (`reachable`), and the state-variable bounds (`box`).

**What is checked.**  Optimality rows (any origin: backward, aperture,
elastic, shared, reloaded, inherited), feasibility rows (they must keep
every state whose future is feasible both on the backward tree and on
the scene's own forward path), the lower bound of every
future-cost column, and exact repeats of a row within one
iteration (a double install).  Each iteration result carries
`cut_oracle_checked`, `cut_oracle_violations`,
`cut_oracle_max_violation` [USD] and, under `full`,
`cut_oracle_optimum` [USD]; violations are logged at WARNING with phase,
scene, origin tag, iteration and the state where the cut exceeds $Q$.

**Limits.**  `full` reads every matrix entry and refuses a tree above
20 000 nodes or a cell above $5 \times 10^7$ entries (the oracle is then
switched off for the solve, with an error line).  Not modelled:
`cut_sharing = markov`, phase LPs with integer columns (the oracle
compares with LP value functions),
`aperture_system_file` (a reduced backward model is a different model),
`forward_sampling = resampled`, the asynchronous loop
(`max_async_spread > 0`) and scenes with several scenarios.  `sample`
uses the LPs as they are when the backward pass ends, so it does not see
a coefficient that changed between the forward and the backward pass
(`full` does: it captures each LP right after its forward solve).  With
volume-dependent coefficients (`update_lp`) the model changes between
iterations: a cut is checked against the LPs of its own iteration.

The same oracle drives the regression tests of the suite
`sddp_validity` (`test/source/test_cut_oracle_*.cpp`).

### 4.16.1 Cut Sign Check (`cut_sign_check`)

A cheap companion of the oracle, **on by default**
(`sddp_options.cut_sign_check = true`; `false` turns it off).  After
each backward pass it reads the coefficients of the optimality cuts that
pass just stored (O(nnz) per cut, no solve, no LP access) and checks the
sign of the future-cost slope on every **volume-like** state: the
end-of-phase stock `efin` of the StorageLP elements (Reservoir,
VolumeRight, Battery, LngTerminal, the fuel / carrier storages,
AllowancePool, EmissionZone, GasPipe line pack).  More stored volume
should mean a lower or equal future cost.

**Sign convention.**  The cut of §2.3 is stored as the physical row

```math
1 \cdot \alpha_{t-1} + \sum_i (-\text{rc}_i)\, x_{t-1,i} \;\ge\;
z_t^* - \sum_i \text{rc}_i \hat{v}_i ,
```

so the slope is $`d\alpha/dx_i = \text{rc}_i = -a_i / a_\alpha`$ ($a$ the
stored coefficients, the same arithmetic as the text cut export
`α ≥ rhs + Σ coef·x`).  Expected: $`d\alpha/dx_i \le 0`$, i.e. a
non-negative stored coefficient.  A slope counts as positive only above
the roundoff floor $c \cdot \varepsilon \cdot M$, $c = 10^3$ and $M$ the
largest |slope| over the volume-like coefficients of the same cut (never
a bare $\varepsilon$).

**Report.**  Per iteration one line `SDDP cut sign check [iN]: ...`:
INFO with the counts when every slope is ≤ 0, WARNING otherwise, with the
top 10 offending states aggregated over the cuts (class, name, purpose,
number of cuts, largest positive slope).  Slopes are in USD per physical
state unit at unit scene probability, present value (USD/hm3 for water,
USD/MWh for energy, USD/m3 for LNG and fuel tanks, USD/t, USD/tCO2).  At
the end of the solve (each cascade level, or the run) the line
`SDDP cut sign check [solve]: ...` gives the totals.  Each iteration
result carries `cut_sign_checked` and `cut_sign_flagged`.

**Spill-cost bound (expected).**  A positive slope no larger than the
state's own physical spill / forfeit cost per unit is classified
`spill-cost bound (expected)` and logged on a separate INFO line, not in
the WARNING list: one more unit of a full stock is spilled at that price.
Reservoir bound: (`spillway_cost` + spill O&M per spilled flow) /
`flow_conversion_rate`, in USD per state unit; VolumeRight: 0 (the
`forfeit` column is free).  The test allows a relative tolerance of
1e-6 (the slope is a reduced cost, exact only to the solver's dual
tolerance).  Anything above the bound stays a WARNING.

**Legitimate positive slopes.**  Up-counters are reported anyway, since
finding them is the point of the check, but they are labelled so the
reader can tell them from a stock: a VolumeRight with `reset_value`
shows `[up-counter (reset_value)]`, an EmissionZone cumulative stock
`[cumulative emissions (up-counter)]`.  A reservoir that must spill at a
cost through a path that is not its own spillway (a priced bypass
waterway) has a positive slope above its bound and is reported as a
WARNING.  Any other positive slope points at degenerate duals or a wrong
sign in an element's balance row.

Under the asynchronous loop (`max_async_spread > 0`) the scenes keep
appending cuts while an iteration is aggregated, so the check runs once
at the end of the solve over the whole cut store, not per iteration; the
log line says so (`[solve, async: once at the end over the whole cut
store, not per iteration]`).

### 4.17 Risk-averse SDDP (nested mean-CVaR)

**Experimental (1.5.0).**  `model_options.risk_measure = "cvar"` under
`method = "sddp"` or `"cascade"` makes the policy risk-averse with the
nested (stage-wise, time-consistent) mean-CVaR of Shapiro (2011) and
Philpott & de Matos (2012).  The monolithic method keeps its
end-of-horizon form (formulation §4.5); the option name is the same, the
meaning follows the method.

**What changes.**  At each backward cell (scene, phase) the cost-to-go is
the conditional risk measure of the cell's aperture values,

```math
\rho(Q) = (1-\lambda)\,\mathbb{E}_p[Q] + \lambda\,\mathrm{CVaR}_\alpha[Q],
```

with $`\lambda`$ = `cvar_weight` (default 0.5), $`\alpha`$ = `cvar_alpha`
(default 0.95) and $`p`$ the aperture probabilities normalised over the
cell.  The per-cell LPs are not changed; only the weights that combine
the aperture cuts are:

1. evaluate every aperture cut at the trial state $`\hat x`$ (its value
   $`Q_a(\hat x)`$);
2. $`q`$: give $`p_a/(1-\alpha)`$ to the apertures with the largest
   $`Q_a(\hat x)`$ until a mass of 1 is reached, splitting the boundary
   aperture; ties keep the cell's aperture order;
3. $`w_a = (1-\lambda)p_a + \lambda q_a`$ (so $`\sum_a w_a = 1`$);
4. the cell's cut is $`\alpha \ge \sum_a w_a\,(Q_a(\hat x) + g_a^\top(x - \hat x))`$.

This is a valid supporting cut of the risk-adjusted cost-to-go: $`\rho`$
is the maximum of $`\sum_a w_a Q_a`$ over the CVaR dual set, $`w`$ is in that
set and attains the maximum at $`\hat x`$, and $`w \ge 0`$ with
$`c_a \le Q_a`$ keeps the cut below $`\rho(Q(x))`$ everywhere (the proof is
in formulation §4.5).  `cvar_weight = 0` (or `risk_measure =
"expected"`, the default) gives exactly the risk-neutral cut, byte for
byte.  `cvar_alpha = 0` makes CVaR the expectation; `cvar_alpha` → 1 the
worst aperture.

**Which cells.**  Only a cell whose apertures all solved gets the
risk-adjusted weights.  Cells with failed apertures — feasibility cuts
(`aperture_infeasibility`), the probability-preserving floor
(`aperture_drop_weighting`), `aperture_failure_value` transfers, elastic
or stale value cuts — keep the risk-neutral cut of §4.4: an expected cut
is valid for $`\rho`$ too ($`\mathbb{E} \le \rho`$), only looser.
Feasibility cuts cut infeasible states and are the same under any
measure.  A cut with a column outside the state links cannot be
evaluated at $`\hat x`$; the cell then keeps the expected cut (one WARN per
process).

**Scenes and cut sharing.**  The measure is applied over the apertures of
each backward cell.  The scenes keep their probability weights: the LB
is $`\sum_s p_s\,\underline{z}_s`$ as before.  Under `multicut` / `markov`
the objective's $`\sum_r w_r\varphi_r`$ stays an expectation over the source
scenes, each $`\varphi_r`$ bounded by scene $`r`$'s risk-adjusted cuts
(composite measure $`\mathbb{E}_{\text{scene}}\circ\rho_{\text{apertures}}`$).
Re-weighting that row with risk-adjusted weights was rejected: the
maximiser depends on the state, so fixed weights would not give valid
cuts (it would need Rockafellar–Uryasev rows in every phase LP).
`one_phi` / `exchangeable` copy cuts only between scenes with the same
future, for which the risk-adjusted cost-to-go is the same function.
**Without apertures** (pure Benders backward pass) each cell has one
realization and the measure has no effect: the solver warns at start.

**Bounds and stopping.**  The lower bound is the risk-adjusted value of
the policy.  The forward pass still simulates its *expected* cost; that
is not an upper bound of the nested objective and may lie below the LB,
so the gap means nothing here:

| Signal | Risk-neutral | `risk_measure = "cvar"` |
|--------|--------------|--------------------------|
| LB | expected cost-to-go | risk-adjusted value |
| "UB" | simulated expected cost (bound) | simulated expected cost (not a bound) |
| gap test, statistical CI test | stop criteria | never stop the run |
| stationarity | per `stationary_bound` | per `stationary_bound` (default `ub_lb`: the simulated cost and the risk-adjusted LB), no gap floor |
| negative-gap WARN | yes | no; an INFO line reports both values each iteration |

The simulated cost is not a bound, but it is the policy's own stability
signal: until 2026-12 the LB alone was watched, and a run whose LB had not
yet left its first value (the PSR Brazil GEP case: LB flat for five
iterations while the simulated cost fell 56 % over the window) stopped
at iteration 6.  `stationary_bound = "lb"` restores that rule.
With stationarity disabled the run stops at `max_iterations` only.  One
WARN at start states all this.  `solver_status.json` carries a
`"risk_measure"` block (`measure`, `alpha`, `weight`, `lower_bound =
"risk_adjusted"`, `upper_bound = "expected_cost"`, `stop_rule =
"stationary_or_max_iterations"`) and writes `gap` as `null` (top level
and history).

**Interactions.**

| Combination | Result |
|-------------|--------|
| `risk_measure = "trim"`, `risk_rank_by = "index"` | validation error (monolithic only) |
| `cascade_options[.level_array[]].model_options.risk_measure` | validation error: set it once at the top level; every level uses it |
| `FutureCost.use_user_alpha` | validation error (the user future cost is cut by the plain Benders pass) |
| boundary cuts from a file | warning: the post-horizon value they carry is the source run's, usually risk-neutral |
| `boundary_cuts_mean_shift` | allowed: the shift is a constant common to the cell's apertures, and $`\rho(Z + c) = \rho(Z) + c`$ |
| `forward_sampling_mode` | any: the trial points do not affect cut validity |
| hot-start cuts of a risk-neutral run | valid (looser); cuts of a risk-averse run are NOT valid in a risk-neutral run |
| aperture solve modes (`reduced_cost`, `dual_shared`, `screened`) | valid; apertures ranked by their cut values at $`\hat x`$ |

**Limitations.**  No inner approximation (Philpott, de Matos and
Finardi 2013), so there is no deterministic upper bound of the
risk-adjusted objective; the measure is per cell, not over whole
scenario paths; the single-phase fallback (one phase, solved by the
monolithic method) and runs without apertures are risk-neutral.

**Tests.**  `test/source/test_sddp_nested_cvar.cpp`: hand-computed
weights, cut validity against $`\rho`$, and a 2-phase / 4-aperture hydro toy
(risk-neutral optimum 165 storing 9, mean-CVaR $`\alpha = \lambda = 0.5`$
optimum 195 storing 10; $`\alpha = 0`$ gives 165, $`\alpha = 0.99`$ with
$`\lambda = 1`$ the worst case 320).

## 5. Configuration

### 5.1 SDDPOptions

Defaults below are the values gtopt uses when the JSON leaves a field
unset; the complete list is in
[Planning Options → SddpOptions](../planning-options.md#sddpoptions-fields).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `max_iterations` | int | 100 | Maximum SDDP iterations |
| `min_iterations` | int | 1 | Minimum iterations before declaring convergence |
| `convergence_tol` | double | 0.01 | Relative gap tolerance; stops the run only when ΔUB stationarity is disabled (§4.5) |
| `elastic_penalty` | double | 1.0 | Legacy price unit of the elastic slacks: every SDDP elastic clone prices its slacks in money at VOLL (`max(1 USD/MWh, system VOLL)` × energy factor × cost_factor, `model_options.elastic_cost_model`); the Phase-1 cut builders divide the duals by κ = uniform money price / (`elastic_penalty` × discount), so the feasibility-cut rows keep this unit.  Prices only test fixtures without an absolute reference.  Formulation doc §6.13 |
| `elastic_mode` | ElasticFilterMode | farkas_recursive | Elastic filter strategy (see S5.4) |
| `elastic_penalty` | double | 1.0 | Base penalty of the elastic slacks; with `model_options.elastic_cost_model = energy` (opt-in; default `penalty` = this flat price) energy states are priced `state_violation_cost × energy_equivalent_factor × cost_factor × col_scale / scale_objective`, normalised by the global cost in Phase-1 clones (where this base still multiplies).  Formulation doc §6.13 |
| `elastic_mode` | ElasticFilterMode | elastic_recursive | Elastic filter strategy (see S5.4) |
| `multi_cut_threshold` | int | 100 | Infeasibility count before auto-switching to multi_cut (0 = always multi_cut, <0 = disabled) |
| `feasibility_cut_links` | FeasibilityCutLinks | all | Links kept in the aggregated forward-pass feasibility cut: `all` (valid) or `plp` (PLP parity, single reservoir only); see S5.4 |
| `alpha_min` | double | unset | Universal lower bound for α.  Unset: α is floored only by the cut-derived box floor (from the first installed cut on).  Set `0` when every stage cost is non-negative (the SDDP.jl `lower_bound = 0` analogue); not valid with negative-cost elements or `boundary_cuts_mean_shift` |
| `alpha_floor_mode` | AlphaFloorMode | auto | α floor after a cut: `auto` = $\max(0,$ cut box minimum$)$ when the future cost is provably $\ge 0$ (build-time objective scan, see below), else the box minimum; `box_min` = the cut box minimum only (the former default).  `alpha_min` still raises either floor |
| `lower_bound_mode` | LowerBoundMode | best | Reported LB: `best` = running maximum of the master values of the solve (monotone), `last` = the current master value (the former default).  The raw value is always kept as `lower_bound_raw` |
| `cut_sharing_mode` | CutSharingMode | none | Cut sharing strategy between scenes |
| `save_per_iteration` | bool | true | Save cuts to CSV after each iteration |
| `cut_recovery_mode` | string | `"none"` | Hot-start from saved cuts: `none`, `keep`, `append`, `replace` (replaces the removed `hot_start` flag; CLI `--hot-start`) |
| `aperture_timeout` | double | 30.0 | Aperture LP solve timeout in seconds (0 = no timeout) |
| `sentinel_file` | string | "" | Path to sentinel file for graceful stop |
| `cuts_output_file` | string | "" | Path for saving cuts (CSV format) |
| `cuts_input_file` | string | "" | Path for loading cuts (hot-start) |
| `log_directory` | string | "logs" | Directory for log and error LP files |
| `lp_debug` | bool | false | Save debug LP file for every (iter, scene, phase) |
| `lp_only` | bool | false | Build LP matrices and exit without solving (CLI: `--lp-only` / `-c`) |
| `lp_debug_compression` | string | "" | Compression for LP debug files (`"gzip"` / `""`) |
| `enable_api` | bool | true | Enable monitoring API (JSON status file) |
| `api_status_file` | string | "" | Path for the JSON status file |
| `api_stop_request_file` | string | "" | Path for monitoring API stop-request file |
| `api_update_interval` | ms | 500 | Interval between monitoring samples |
| `num_apertures` | int | unset | Apertures per backward-pass phase: unset = the phase's full list, 0 = none (Benders), N = first N |
| `boundary_cuts_mode` | string | — | Deprecated alias → `future_cost_array[].mode` |
| `boundary_max_iterations` | int | — | Deprecated alias → `future_cost_array[].iteration_limit` |
| `max_cuts_per_phase` | int | 0 | Max retained cuts per (scene, phase) LP (0 = unlimited) |
| `cut_prune_interval` | int | 10 | Iterations between cut pruning passes |
| `prune_dual_threshold` | double | 1e-8 | Dual threshold for inactive cut detection |
| `single_cut_storage` | bool | false | Store cuts per-scene only (halves memory) |
| `max_stored_cuts` | int | 0 | Max stored cuts per scene (0 = unlimited) |
| `simulation_mode` | bool | false | Skip training (force `max_iterations=0`), run simulation pass only, disable cut saving |
| `stationary_tol` | double | 0.005 | ΔUB stationarity tolerance — the sole stop criterion while > 0; `0` disables it and makes `convergence_tol` the stop criterion (§4.5) |
| `stationary_window` | int | 4 | Look-back window (iterations) for ΔUB stationarity; also the minimum number of the solve's own iterations with cuts before a stationary stop; `<= 0` disables stationarity |
| `stationary_lb_tol` | double | 0.02 | LB tolerance of the default `ub_lb` stop: the LB need only be moderately stationary, `lb_change < max(stationary_tol, stationary_lb_tol)`; the UB-LB gap is not a stop criterion (§4.5) |
| `stationary_stop_with_fcuts` | bool | true | Accept a stationary stop on an iteration that built aperture feasibility cuts (count logged); `false` = they block it like dropped apertures. The gap, statistical and stateless tests always count them |
| `stationary_gap_floor` | double | -1e30 (off) | Opt-in: a stationary stop is refused while the signed gap is at or below this value, e.g. `-0.05`. LB above UB is expected when the loaded cuts come from a different system (§4.5, §5.9) |
| `stationary_bound` | string | `"ub_lb"` | Signal the stationary stop watches: `ub_lb` (default since 2026-12-18: current UB stalled AND LB moderately stationary, `stationary_lb_tol`), `ub_best_lb` (best UB not improving AND LB stalled), `ub_best` (best UB not improving), `ub` (pre-2026-12 \|ΔUB\| rule), `lb`, `either` (UB or LB stalled), `both`, `off` (no stationary stop; `convergence_tol` decides) (§4.5) |
| `stationary_ub_best_filter` | string | `"none"` | Iterations the best-UB signal ranks: `none` (raw minimum over every iteration) or `clean` (no lost scene, effective gap `<= stationary_ub_best_max_gap`, UB not below the current LB; ranks the effective UB).  Unset with a sampled forward pass: `clean` (§4.5) |
| `stationary_ub_best_max_gap` | number | `0.10` | Largest effective gap of a best-UB eligible iteration under `stationary_ub_best_filter = clean`; `<= 0` disables the clause (§4.5) |
| `stationary_window_scope` | string | `"cumulative"` | Cascade levels: `cumulative` counts the (UB, LB) pairs seeded from the previous levels toward the `stationary_window` minimum and look-back; `level` counts the level's own iterations only (pre-2026-12-07) (§4.5) |

### 5.2 Options (JSON)

The SDDP solver and all key tuning parameters are fully configurable from
the JSON planning file.

```json
{
  "options": {
    "method": "sddp",
    "log_directory": "logs",
    "sddp_options": {
      "cut_sharing_mode": "multicut",
      "cut_directory": "cuts",
      "max_iterations": 200,
      "convergence_tol": 1e-5,
      "elastic_penalty": 1e7,
      "elastic_mode": "chinneck",
      "cut_recovery_mode": "replace",
      "forward_solver_options": {"time_limit": 300},
      "aperture_timeout": 30,
      "stationary_tol": 0.01,
      "stationary_window": 10
    }
  }
}
```

The top-level `method` field selects the planning solver.  SDDP-specific
options live in the nested `sddp_options` sub-object (without the `sddp_`
prefix, since the section name already provides the namespace).

**Top-level `options` fields:**

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `method` | string | `"monolithic"` | Solver: `"monolithic"` or `"sddp"` (recommended shorthand) |
| `log_directory` | string | `"<output_directory>/logs"` | Directory for log and trace files |

**`sddp_options` sub-object fields:**

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `cut_sharing_mode` | string | `"none"` | Cut sharing: `"none"`, `"multicut"`, or `"markov"` (experimental; the removed `"expected"`/`"broadcast_mean"`/`"accumulate"`/`"max"` names hard-error) |
| `shared_root_phase` | string | `"off"` | `"auto"`: solve a deterministic phase 0 once per training forward pass (scene 0) and let the other scenes adopt it, after a start-up check that the phase-0 LPs are identical (`multicut` / `one_phi` only; otherwise a warning and `off`).  The simulation pass solves every scene.  See §4.6.1 |
| `forward_sampling_mode` | string | `"persistent"` | Forward-pass sampling: `"persistent"` (each scene-driver on its own path), `"resampled"` (per-phase-boundary probability-weighted re-draw, deterministic seed; matches the multicut LB's resampled process — see §4.2) or `"apertures"` (one aperture of the phase's backward list drawn per phase boundary — the aperture-process forward pass, see §4.2) |
| `integer_cuts_mode` | string | `"none"` | Backward cuts on integer-bearing cells: `"none"` (an integer-bearing pure-Benders cell still gets the strengthened cut, with one WARNING: the flat cut of the MIP re-solve is not valid) or `"strengthened"` (LP-relaxation cut + one-MIP Lagrangian intercept, valid by weak duality and never looser; requires a MIP-capable solver — see an internal design note) |
| `strengthened_mip_time_limit` | real (s) | `30` | Time limit of the auxiliary Lagrangian MIP that tightens each strengthened cut's intercept.  Administrative limit on that sub-solve only (on expiry the valid LP-relaxation cut is kept); unset: 30 s or the backward `time_limit` when set; `0`/negative: no limit |
| `markov_states` | array of int | unset | `markov` only: scene → Markov-state assignment, one entry per scene, each in `[0, M)` (`docs/formulation/sddp-markov.md`) |
| `markov_transition` | array of double | unset | `markov` only: row-major M×M row-stochastic transition matrix (rows sum to 1) |
| `cut_directory` | string | `"cuts"` | Directory for Benders cut files |
| `max_iterations` | int | 100 | Maximum SDDP iterations |
| `min_iterations` | int | 1 | Minimum iterations before declaring convergence |
| `convergence_tol` | double | 0.01 | Relative gap tolerance; stops the run only when ΔUB stationarity is disabled (§4.5) |
| `elastic_penalty` | double | 1.0 | Legacy price unit of the elastic slacks: every SDDP elastic clone prices its slacks in money at VOLL (`max(1 USD/MWh, system VOLL)` × energy factor × cost_factor, `model_options.elastic_cost_model`); the Phase-1 cut builders divide the duals by κ = uniform money price / (`elastic_penalty` × discount), so the feasibility-cut rows keep this unit.  Prices only test fixtures without an absolute reference.  Formulation doc §6.13 |
| `elastic_mode` | string | `"farkas_recursive"` | Elastic filter mode: `"farkas_recursive"`, `"state_repair"` (alias `"plp"`), `"chinneck"` (alias `"iis"`), `"single_cut"` (alias `"cut"`) or `"multi_cut"` |
| `fact_eps` | double | 1e-8 | PLP FactEPS tolerance (`state_repair` / `farkas_recursive` only) |
| `fact_max_cycles` | int | 500 | PLP FactMXC per-phase solve-cycle cap (`state_repair` / `farkas_recursive` only); also caps the aperture cut cycles per (scene, phase) and iteration of `aperture_infeasibility = "feasibility_cut_reforward"` |
| `elastic_penalty` | double | 1.0 | Penalty for elastic slack variables |
| `elastic_mode` | string | `"elastic_recursive"` | Elastic filter mode: `"elastic_recursive"`, `"state_repair"` (alias `"plp"`), `"chinneck"` (alias `"iis"`), `"single_cut"` (alias `"cut"`) or `"multi_cut"` |
| `fact_eps` | double | 1e-8 | PLP FactEPS tolerance (`state_repair` / `elastic_recursive` only) |
| `fact_max_cycles` | int | 500 | PLP FactMXC per-phase solve-cycle cap (`state_repair` / `elastic_recursive` only); also caps the aperture cut cycles per (scene, phase) and iteration of `aperture_infeasibility = "feasibility_cut_reforward"` |
| `fcut_log` | bool | false | Write the PLP-style feasibility-cut debug log `gtopt_fcut.log` to `log_directory` (`plpfact.log` analogue; every elastic mode). CLI: `--fcut-log` |
| `multi_cut_threshold` | int | 100 | Auto-switch to multi_cut after N cumulative infeasibilities at a (scene, phase) (counter is persistent) |
| `feasibility_cut_links` | string | `"all"` | State links in the aggregated forward-pass feasibility cut (`single_cut`, and the aggregated fallback of `multi_cut` / `chinneck`): `"all"` = every link with a nonzero fixing-row dual (valid with coupled reservoirs); `"plp"` = PLP parity, also drops links whose slack barely moved (single reservoir only). See §5.4 |
| `cut_recovery_mode` | string | `"none"` | Hot-start from saved cuts (`none`, `keep`, `append`, `replace`); replaces the removed `hot_start` flag |
| `save_per_iteration` | bool | true | Save cuts to CSV after each iteration |
| `forward_solver_options` | object | — | Solver options for forward-pass solves; `time_limit` replaces the removed `solve_timeout` |
| `aperture_timeout` | double | 30.0 | Aperture LP solve timeout in seconds (0 = no timeout) |
| `aperture_timeout_barrier_factor` | double | 0 | Adaptive warm aperture time-out: k x the cell's cold barrier + crossover time, at least 2 s, at most `aperture_timeout` (0 = off). See [Adaptive warm aperture time-out](#adaptive-warm-aperture-time-out) |
| `aperture_barrier_after_timeouts` | int | 0 | Warm aperture time-outs of a (scene, phase) cell after which all its apertures are solved directly with barrier + crossover (0 = off) |
| `aperture_timeout_floor` | float | 2 | Shortest adaptive warm aperture time-out in s: the limit is max(floor, k x T_ref) |
| `aperture_barrier_reset` | bool | true | A cell on barrier (`aperture_barrier_after_timeouts`) tries one warm dual solve per backward pass and returns to the simplex when it is optimal |
| `num_apertures` | int | unset | Apertures per backward-pass phase: unset = the phase's full list, 0 = none (Benders), N = first N |
| `aperture_chunk_mode` | string | `"per_scene"` | How backward apertures are grouped into pool tasks (each task clones the phase LP once and solves its apertures in series): `"per_scene"` (all apertures of a (scene, phase) in one task — warm-start chain, one clone per cell; parallelism capped at the scene count), `"per_aperture"` (one task per aperture, fresh clone, cold solve), `"chunked"` (`aperture_chunk_size` = K per task). See [Aperture task grouping](#aperture-task-grouping). CLI: `--aperture-chunk-mode` |
| `aperture_chunk_size` | int | unset | K apertures per task for `aperture_chunk_mode = "chunked"` (unset = auto formula). Deprecated as a mode selector when `aperture_chunk_mode` is unset: `-1` → `per_scene`, `1` → `per_aperture`, `K > 1` → `chunked`, `0` → default (warning logged). CLI: `--aperture-chunk-size` |
| `aperture_solve_mode` | string | `"warm"` | Per-aperture solve / cut recovery: `"cold"` (barrier + crossover, exact vertex duals), `"warm"` (chunk-resident basis re-optimize; engages under `per_scene` / `chunked` K > 1), `"reduced_cost"` (barrier without crossover, ~35% faster per aperture on big LPs), `"dual_shared"` (representative solve + Lemma AP2 synthesis; see §4.4), `"screened"` (`dual_shared` + top-\|corr\| exact re-solves) |
| `aperture_screen_count` | int | 2 | Synthesized cuts re-solved exactly under `aperture_solve_mode = "screened"` (picked by largest \|intercept correction\|); ignored by every other mode |
| `aperture_cut_resolve` | bool | false | Re-solve the source phase LP after installing each aperture-built cut, as an optimality check (non-optimal → revert and install the forward-data cut). Off by default: nothing reads the post-cut solution and the check costs one extra LP solve per backward step (PLP has no such step) |
| `aperture_seed_basis` | bool | false | Seed each iteration's first backward aperture from the previous iteration's basis (dual warm start; acts only under `cold`/`warm` modes; read by `backward_seed_source = auto`) |
| `backward_seed_source` | string | `auto` | Seed basis of the first solve of each backward aperture chain: `auto`, `forward`, `previous`, `none` ([Warm backward chain start](#warm-backward-chain-start)) |
| `backward_warm_fallback_ratio` | real | 0 | Backward warm guard: two seeded chain starts in a row slower than this factor times the cell's cold one make the next one cold (0 = off) |
| `aperture_warm_presolve` | bool | false | Keep presolve on for the warm aperture re-solves (CPLEX keeps the advanced basis through presolve, as PLP does; leave off on HiGHS) |
| `aperture_infeasibility` | string | `"feasibility_cut"` | Proven-infeasible aperture: `"feasibility_cut"` (alias `"fcut"`: elastic feasibility cut on phase s-1, active from the next forward pass; the cell's optimality cut follows `aperture_fcut_cell_cut`: default `lower_bound` installs the probability-preserving cut with the cut apertures at the floor, `skip` skips it that iteration; falls back to drop with a WARNING when the cut cannot be built) `"feasibility_cut_reforward"` (alias `"reforward"`: PLP fasedual — the cut is installed at once on the own scene, the forward is re-run and the apertures re-solved in the same iteration; see [PLP re-forward mode](#plp-re-forward-mode-aperture_infeasibility--feasibility_cut_reforward)) or `"drop"` (drop the aperture; the expected cut follows `aperture_drop_weighting`; the 1.2.0 behaviour renormalised it). See §4.4 |
| `aperture_fcut_reduced_iterations` | int | 10 | With `feasibility_cut_reforward`: iterations (0-based, from the solve's first) whose re-forward covers phases s-1..s only (PLP DualFactIter); later iterations re-forward s-1..T and restart the backward at T; `0` = always full |
| `aperture_fcut_after_drops` | int | 0 | With `feasibility_cut`: proven-infeasible drops per (scene, phase, aperture) before that aperture switches to feasibility cuts (the first N infeasibilities are dropped, the (N+1)-th is cut; `0` = cut from the first infeasibility, the default since 2026-12, was 2). Counters restart per solve / cascade level. See §4.4 |
| `algorithm_switch_iteration` | int | 0 | Mixed LP algorithm schedule: the first N iterations (of the run / cascade level) use the configured algorithms, then both passes use `algorithm_after_switch` with a warm basis; 0 = off (see [Mixed algorithm schedule](#mixed-algorithm-schedule)) |
| `algorithm_after_switch` | string | `"dual"` | LP algorithm of both passes from `algorithm_switch_iteration` on |
| `aperture_failure_value` | string | `"wettest"` | Value of an aperture that stays failed: `"wettest"` (default since 1.4, alias `"cheapest"`: a proven-infeasible aperture transfers its whole probability onto the per-aperture cut of the nearest feasible aperture on the wet side of the ordered wetness list — the feasible aperture with the greatest rank strictly smaller than the failed one's in the wettest → driest `Phase.apertures` list — adding it to that cut's weight, no new row, next to its feasibility cut; valid under-estimator (cost-to-go non-increasing in the inflow), tighter than the 1.4.0 global wet fill; when no feasible aperture is wetter: stale, else drop), `"drop_weighting"` (dropped, cut per `aperture_drop_weighting`), `"elastic"` (every failure without a feasibility cut — past the `aperture_fcut_max_repeats` cap, unbuildable cut, soft window, timeout, abandoned — gets an elastic value cut — slacks priced in money at VOLL = `max(1 USD/MWh, system VOLL)` × energy factor, objective kept — else stale, else drop) or `"stale"` (last per-aperture cut, else drop); a valued aperture keeps its probability and is not a drop |
| `aperture_drop_weighting` | string | `"lower_bound"` | Expected cut of a cell with dropped apertures: `"lower_bound"` (keep the probability mass, dropped apertures at the per-aperture floor: 0 under the `alpha_floor_mode = "auto"` proof, `alpha_min` only with `aperture_drop_floor_alpha_min`; no cut without a floor), `"skip_cut"` (no optimality cut) or `"renormalise"` (the pre-2026-12 cut, possibly invalid; tagged `rcut`, counted, WARNING once per run). See [Expected cut with dropped apertures](#expected-cut-with-dropped-apertures-aperture_drop_weighting) |
| `aperture_fcut_cell_cut` | string | `"lower_bound"` | Optimality cut of a cell whose infeasible apertures produced feasibility cuts: `"lower_bound"` (with `aperture_drop_weighting = "lower_bound"`: the probability-preserving cut next to the feasibility cuts, failed apertures at the floor) or `"skip"` (feasibility cuts only, the L-shaped rule) |
| `aperture_fcut_eps` | real | 0 | Outward margin of a repeated aperture feasibility cut: the k-th consecutive repeat of the same cut (`aperture_fcut_repeat_tol`) raises the rhs by k·eps·max(1, \|rhs\|) (PLP `FactEPS` style; the rhs already holds the repair); a changed cut gets none; 0 = off |
| `aperture_fcut_repeat_tol` | real | 1e-4 | Normalised distance (coefficients and rhs, each row scaled by its largest \|coefficient\|) under which a new aperture feasibility cut repeats the previous one |
| `aperture_fcut_dump_after` | int | -1 | Proven infeasibilities of an aperture from which its LP + trial state are dumped, up to the cap; -1 = auto = floor(state variables / 2) + 1, 0 = off |
| `aperture_fcut_max_repeats` | int | -1 | Feasibility cuts per (scene, phase, aperture) under `aperture_fcut_eps > 0`, then drop; -1 = auto = 2·(state variables) |
| `aperture_drop_tolerance` | real | 0 | Largest share of an iteration's aperture solves that may be infeasible (dropped or cut) and still let a convergence stop through; 0 = strict |
| `aperture_drop_floor_alpha_min` | bool | false | Use `alpha_min` as the per-aperture floor L of the probability-preserving cut.  Off by default: `alpha_min` bounds the expected cost-to-go, not each aperture's; set it only when `alpha_min` ≤ Qₖ(x) for every aperture and state |
| `aperture_fcut_sharing` | bool | false | Install each aperture feasibility cut on the scenes of its exchange group (sync path only; groups from the exchangeability check, switched off with a warning when no two scenes share one) |
| `aperture_rescue` | string | `"numerics"` | Retry of an abandoned / non-optimal aperture (see *Aperture failures, rescue and dumps*); `"none"` = legacy cold barrier retry |
| `aperture_timeout_retry` | string | `"elastic"` | A timed-out aperture goes to the elastic filter (barrier + crossover, fresh `aperture_timeout` window): zero slack = value cut, positive slack = under-estimating value cut (feasibility-cut path on the staged fcut route), failure = dropped (`timed_out_after_elastic`); `"none"` = dropped (legacy).  CLI `--aperture-timeout-retry` |
| `aperture_failure_dump` | string | `"no_cut"` | Save the clone LP of failed apertures (`"no_cut"`, `"all"`, `"timed_out"` = only time-outs, `"none"`) to `log_directory/aperture_failures/` |
| `aperture_failure_dump_max` | int | 20 | Aperture-failure dumps per run (also the loop-dump count cap) |
| `infeasibility_dump_after` | int | -1 (auto) | Infeasibility-loop dump threshold T (auto = ceil(k x M); 0 = off) |
| `infeasibility_dump_factor` | float | 1.0 | k of the auto threshold |
| `infeasibility_dump_keep` | int | 3 | Loop dumps kept per key (first + latest K-1) |
| `infeasibility_dump_max_mb` | int | 2048 | Size cap of all loop dumps, MiB |
| `infeasibility_dump_iis` | bool | true | Conflict refiner rows in loop dumps (CPLEX) |
| `basis_cross_mode` | string | `"off"` (unset: `"full_cross"` on HiGHS and CPLEX) | Cross-pass basis reuse between forward and backward solves of the same (scene, phase); correctness-neutral, CPLEX/HiGHS only |
| `aperture_directory` | string | `""` | Directory for aperture-specific scenario data |
| `api_enabled` | bool | true | Enable SDDP monitoring API (JSON status file) |
| `update_lp_skip` | int | 0 | Iterations to skip between LP coefficient updates (0 = every iteration) |
| `boundary_cuts_file` | string | — | Deprecated alias → `future_cost_array[].cuts_file` |
| `boundary_cuts_mode` | string | — | Deprecated alias → `future_cost_array[].mode` |
| `boundary_cut_sharing_mode` | string | — | Deprecated alias → `future_cost_array[].sharing` |
| `boundary_cuts_mean_shift` | bool | — | Deprecated alias → `future_cost_array[].mean_shift` |
| `boundary_max_iterations` | int | — | Deprecated alias → `future_cost_array[].iteration_limit` |
| `missing_cut_var_mode` | string | — | Deprecated alias → `future_cost_array[].missing_cut_var_mode` |
| `simulation_mode` | bool | `false` | Skip training, run simulation pass only (S4.5.1) |
| `stationary_tol` | double | 0.005 | ΔUB stationarity tolerance — the sole stop criterion while > 0; `0` disables it and makes `convergence_tol` the stop criterion (§4.5) |
| `stationary_window` | int | 4 | Look-back window (iterations) for ΔUB stationarity; also the minimum number of the solve's own iterations with cuts before a stationary stop; `<= 0` disables stationarity |
| `stationary_lb_tol` | double | 0.02 | LB tolerance of the default `ub_lb` stop: the LB need only be moderately stationary, `lb_change < max(stationary_tol, stationary_lb_tol)`; the UB-LB gap is not a stop criterion (§4.5) |
| `stationary_stop_with_fcuts` | bool | true | Accept a stationary stop on an iteration that built aperture feasibility cuts (count logged); `false` = they block it like dropped apertures. The gap, statistical and stateless tests always count them |
| `stationary_gap_floor` | double | -1e30 (off) | Opt-in: a stationary stop is refused while the signed gap is at or below this value, e.g. `-0.05`. LB above UB is expected when the loaded cuts come from a different system (§4.5, §5.9) |
| `stationary_bound` | string | `"ub_lb"` | Signal the stationary stop watches: `ub_lb` (default since 2026-12-18: current UB stalled AND LB moderately stationary, `stationary_lb_tol`), `ub_best_lb` (best UB not improving AND LB stalled), `ub_best` (best UB not improving), `ub` (pre-2026-12 \|ΔUB\| rule), `lb`, `either` (UB or LB stalled), `both`, `off` (no stationary stop; `convergence_tol` decides) (§4.5) |
| `stationary_ub_best_filter` | string | `"none"` | Iterations the best-UB signal ranks: `none` (raw minimum over every iteration) or `clean` (no lost scene, effective gap `<= stationary_ub_best_max_gap`, UB not below the current LB; ranks the effective UB).  Unset with a sampled forward pass: `clean` (§4.5) |
| `stationary_ub_best_max_gap` | number | `0.10` | Largest effective gap of a best-UB eligible iteration under `stationary_ub_best_filter = clean`; `<= 0` disables the clause (§4.5) |
| `stationary_window_scope` | string | `"cumulative"` | Cascade levels: `cumulative` counts the (UB, LB) pairs seeded from the previous levels toward the `stationary_window` minimum and look-back; `level` counts the level's own iterations only (pre-2026-12-07) (§4.5) |

> **Note**: the boundary cuts live on the FutureCost element
> (`system.future_cost_array`).  The `boundary_*` / `missing_cut_var_mode`
> keys above are deprecated aliases honoured only for `method = sddp` /
> `cascade` (translated with a warning; conflicting values are an error).
> Migrate cases with `python tools/migrate_future_cost.py FILE...`.

### 5.3 CLI

```bash
# Run with SDDP solver, custom cut directory, and tight convergence
gtopt my_case.json \
  --set sddp_options.cut_directory=cuts \
  --set log_directory=logs \
  --set sddp_options.max_iterations=300 \
  --set sddp_options.convergence_tol=1e-5 \
  --set sddp_options.elastic_mode=chinneck \
  --trace-log sddp_trace.log
```

| Flag | Description |
|------|-------------|
| `--trace-log <file>` | Capture all `SPDLOG_TRACE` messages to a file |
| `--set sddp_options.cut_directory=<dir>` | Directory for Benders cut files (default: `cuts`) |
| `--set log_directory=<dir>` | Directory for log and trace files (default: `logs`) |
| `--set sddp_options.max_iterations=<n>` | Maximum SDDP iterations (default: 100) |
| `--set sddp_options.convergence_tol=<tol>` | Relative gap tolerance (default: 0.01); stops the run only with stationarity disabled (`stationary_tol=0`) |
| `--set sddp_options.elastic_penalty=<p>` | Elastic slack penalty coefficient (default: 1e2) |
| `--set sddp_options.elastic_mode=<mode>` | Elastic filter mode: `chinneck` (default), `single_cut`, `multi_cut`, `state_repair` (alias `plp`), `elastic_recursive` |

The `--trace-log` option captures all `SPDLOG_TRACE` messages to a file,
providing detailed iteration-by-iteration data including:
- Forward pass phase objectives and α values
- Backward pass cut coefficients and RHS values
- Elastic filter activations
- Convergence metrics

### 5.4 Elastic Filter Modes

When a backward-pass phase is infeasible due to the fixed trial values of
state variables from the forward pass, the elastic filter handles the
infeasibility by temporarily relaxing the state-variable bounds using
penalised slack variables.  Five modes are available:

#### Mode taxonomy

| Mode | Origin | Cut shape | When to use |
|------|--------|-----------|-------------|
| `single_cut` (alias `cut`) | classical NBD / Birge–Louveaux | 1 aggregated π-weighted fcut | small problems, classical behaviour |
| `multi_cut` | GTOpt (PLP-inspired) | 1 signed bound cut per activated slack | persistent per-reservoir infeasibility |
| `chinneck` (alias `iis`) | Chinneck 1991/2008 §3.5 | multi_cut restricted to the IIS | general default; never worse than multi_cut |
| `state_repair` (alias `plp`) | PLP-CEN (`plp-agrespd.f::AgrElastici`) | N single-variable minimal-repair cuts | PLP parity runs; bound-consistent by construction |
| `elastic_recursive` | Füllner & Rebennack, SIAM Review 67(3):415–539, 2025, doi:10.1137/23M1575093, §17.1 eqs. (17.1)–(17.3) | 1 aggregated recursive cut (installed fcut rows relaxed with `+z`) | runs where installed fcuts themselves become infeasible (the "relaxed clone infeasible" kill chain) |

**Solver-independence principle** (design directive, 2026-07-11):
every feasibility-cut mode derives its cut from the ORDINARY optimal
duals of the elastic Phase-1 clone — σ on the state-fixing rows, ω on
elasticized cut rows — which every LP backend exposes portably.  No
mode may consume a solver-specific infeasibility-ray API
(CPLEX / Gurobi infeasibility-ray calls): those are
backend-dependent, non-comparable across solvers, and would make runs
non-reproducible when the backend changes.  This matches PLP itself
(`osicallsc.cpp` reads `getRowPrice()` off the elastic LP, never the
ray API).

#### Feasibility-cut debug log (`fcut_log`)

Setting `sddp_options.fcut_log = true` (CLI shorthand `--fcut-log`)
writes a dedicated feasibility-cut debug file, `gtopt_fcut.log`, to
the resolved `log_directory` (sibling of `gtopt_<N>.log`) — the GTOpt
analogue of PLP's `plpfact.log` (gated there by `FactDBL ≥ 1`), so
cuts can be diffed across the two tools line-by-line.  Every mode in
the taxonomy above is covered: each forward-pass infeasibility event
appends an `INFEASIBLE iter=… scene=… phase=… cycle=… status=…`
detection line, then one atomic record with a `mode:` header
(`aggregated` / `multi_cut` / `state_repair` / `elastic_recursive`),
one `cut: <Class>:<uid>[:<name>] <var> col=<c> coef=<v>` line per
coefficient of every emitted row (physical units, printed `{:.17g}` —
mirroring PLP's `cf:` lines), a `rhs: <sense> <v>` line per row
(PLP's `rhsi:`), and the `INSTALLED … dest=<p−1> rows=<n>`
confirmation naming the destination phase.  The no-cut outcomes land
as `HOLGURAS …` (PLP `IStat = −1`) and `FAIL … reason=…` lines, and
`forward_infeas_rollback` deletions as `ROLLBACK iter=… scene=…
rows=…`.  Records are mutex-serialised and flushed per event, so the
file is safe to `tail -f` under the scene-parallel forward pass and
survives a killed run; the file is opened in append mode so cascade
levels extend it rather than truncate.  See `FcutLogWriter` in
`include/gtopt/fcut_log.hpp`.

#### Mode 1: `"single_cut"` (default, alias `"cut"`)

This is the standard Nested Benders Decomposition approach.  When the
elastic clone is solved, its dual information is used to build a single
**feasibility cut** for the previous phase.  The feasibility cut is added
to the previous phase's LP and the phase is re-solved.  This tightens the
previous phase's feasible region and prevents the same infeasible trial
point from reappearing.

**When to use:** when you want the classical NBD guarantee that all phases
remain strictly feasible after each iteration and cuts accurately capture
the future cost.

##### Link selection (`feasibility_cut_links`)

The aggregated cut built by `build_feasibility_cut_physical` (Mode 1, and
the fallback of Modes 2 and 3 when they produce no per-link cut) is

```math
\sum_i \pi_i\, x_i \;\ge\; \sum_i \pi_i\,(\hat{v}_i + \Delta_i),
```

with $\pi_i$ the sign-flipped dual of the fixing row
$x_i + s_i^+ - s_i^- = \hat{v}_i$ in the elastic clone and
$\Delta_i = s_i^- - s_i^+$ its slack activation.  The Phase-1 value
$w(v)$ is convex in $v$, $-\pi$ is a subgradient of it at $\hat{v}$ and
$\sum_i \pi_i \Delta_i = w(\hat{v})$ by complementary slackness, so every
state with $w(v) = 0$ satisfies the row: this is the classical L-shaped
feasibility cut [[19]](#ref19)[[16]](#ref16) (Birge & Louveaux §5.1), and
it is valid only when **every** priced link stays in the sum.

| Value | Links kept | Validity |
|-------|------------|----------|
| `all` (default) | every link with $\lvert\pi_i\rvert \ge$ `cut_coeff_eps` | valid for any number of coupled reservoirs |
| `plp` | additionally drops links with $\lvert\Delta_i\rvert < (\lvert\hat{v}_i\rvert + 10^{-8})\cdot$`cut_coeff_eps` (PLP `osicallsc.cpp`) | exact with one reservoir; can remove feasible states with several coupled ones |

Why `plp` fails with several reservoirs: take two
reservoirs feeding one demand, feasible iff $x_i \ge 40$ and
$2(x_1 - 40) + (x_2 - 40) \ge 60$.  The trial $(40, 40)$ has a unique
Phase-1 repair: lift $x_1$ to 70.  The dual still prices reservoir 2
($\pi_2 \ge \pi_1/2 > 0$), but its slack is zero, so the PLP rule drops it
and installs $x_1 \ge 70$, which removes the feasible state $(40, 100)$.
The full row $x_1 + \pi_2 x_2 \ge 70 + 40\pi_2$ keeps it.  The aperture
feasibility cut (§4.4) has always used the full row.

The coefficients are per **physical** unit of each state: the fixing row
is LP-raw, so the solver dual (per LP unit) is divided by the dependent
column's effective scale $s_i$ (`variable_scales`, the reservoir /
storage auto energy scale, equilibration).  Previously the forward and
aperture feasibility cuts used the raw dual; with one reservoir that
cancels, but with reservoirs on different energy scales it weighted each
link by its own $s_i$ and the row could remove feasible states (the
example above on scales $(10, 1)$ gives $10x_1 + \tfrac12 x_2 \ge 675$
instead of $x_1 + \tfrac12 x_2 \ge 90$).  `elastic_recursive` already
divided by $s_i$.

The default is `all` because the reproducer above
(`test_sddp_feasibility_cut_links.cpp`) proves the PLP row invalid.
With a single reservoir, or whenever every priced link moved, both
rules give the same row, so single-reservoir runs are unchanged.
`plp` stays available for PLP-parity comparisons.  Other tools:
SDDP.jl generates no feasibility cuts at all; it requires relatively
complete recourse [[15]](#ref15).  The `state_repair` and
`elastic_recursive` modes build their own rows and are not affected by
this option, and the per-link bound cuts of `multi_cut` / `chinneck`
are a separate, PLP-style heuristic.

#### Mode 2: `"multi_cut"`

Like `single_cut`, this mode adds a feasibility cut, but also adds one
additional bound-constraint cut per activated slack variable.  This
provides stronger information to the previous phase's LP, potentially
reducing the number of iterations needed to achieve feasibility.

The solver can **auto-switch** from `single_cut` to `multi_cut` when a
specific (scene, phase) pair has been infeasible for more than
`multi_cut_threshold` consecutive forward passes (default: 10).  Set the
threshold to `0` to always use `multi_cut` for any infeasibility, or to
a negative value to disable auto-switching entirely.

#### Mode 3: `"chinneck"` (Chinneck IIS --- default)

Runs a Chinneck-style elastic IIS filter pass on top of the elastic
clone.  After the standard elastic relaxation solves, the algorithm
inspects the slack variables to identify which relaxed state-variable
bounds are *truly* essential to the infeasibility (slack > tolerance) vs
which were activated only due to penalty competition (slack ≈ 0).  Non-
essential bounds are re-pinned to their trial values and the LP is
re-solved.  If the re-fix maintains feasibility, those bounds are
classified as non-essential and dropped from the cut set; if not, the
algorithm falls back to the full elastic result.

The result feeds `build_multi_cuts()` with only the IIS subset, so the
emitted per-bound cuts forbid only the genuine infeasibility-causing
region rather than the convex hull of all relaxed bounds.

**When to use:** the default for SDDP runs.  In the worst case (when
the LP has degenerate primal optimum and chinneck cannot identify a
smaller IIS) it falls through to behaviour identical to `multi_cut`,
so it is never strictly worse.  When the IIS is genuinely smaller it
produces fewer per-bound cuts → smaller LP basis growth, fewer
`rescale_benders_cut` warnings, lower per-iteration kappa.

**Cost:** one extra LP solve per fcut event (the IIS re-fix solve).

**Reference:** Chinneck, *Feasibility and Infeasibility in
Optimization*, 2008, §3.5; PLP `osi_lp_get_feasible_cut`.

#### Mode 4: `"state_repair"` (alias `"plp"`)

Exact reproduction of PLP's feasibility-cut formulation
(`plp-agrespd.f::AgrElastici` + `osicallsc.cpp::
osi_lp_get_feasible_cut`, default `FOneFeasRay=FALSE`).  The elastic
Phase-1 clone prices the slack pair at **unit-per-physical-unit** cost
(`(1 ± tilt) × col_scale(dep)` — PLP's LP is unscaled, so its flat
unit costs are physical prices; the `col_scale` fold keeps parity
under GTOpt's auto `scale_reservoir`) tilted by
`0.01 × rc(source col, previous basis)` toward the cheapest reservoir,
with slack caps equal to the previous phase's state box — the repaired
state is therefore bound-consistent BY CONSTRUCTION.  One
single-variable cut

```text
ray_i · x_i ≥ ray_i · nx_i · (1 + fact_eps),   nx_i = v̂_i + dx_i
```

is emitted per link whose `|ray|` survives the PLP emission tolerance.
NO box clamp, NO saturation / degenerate-family drops, NO aggregated
fallback.  Cuts persist across iterations (exempt from
`forward_infeas_rollback`).  Tolerances: `fact_eps` (PLP FactEPS);
cycle cap: `fact_max_cycles` (PLP FactMXC).

**CANUTILLAR case study (CEN65, 2-year case, stage 25, sim 16):** the
maintenance floor `emin = 596.152` (‰, = 635.13 hm³) was unreachable
from the trial `vini = 528.705` (‰).  PLP's elastic clone found the
minimal repair `+3.842` and emitted the mid-box single-variable cut
`vf64(t−1) ≥ 532.547` — NOT a clamp to the box top (sim 17's
coefficient 1.292 shows the `0.01·rc` tilt).  GTOpt's legacy
`multi_cut` path on the same family of events instead produced
all-at-`source_upp` degenerate families that the drop guard cleared,
then the aggregated fallback re-installed the degenerate cut — the
`state_repair` mode reproduces PLP's per-reservoir mid-box cuts
verbatim (pinned by `test_plp_feasibility_cuts.cpp`).

#### Mode 5: `"elastic_recursive"` (Füllner–Rebennack §17.2–17.3)

The published SDDP-correct RECURSIVE feasibility cut (Füllner &
Rebennack, *SIAM Review* 67(3):415–539, 2025, doi:10.1137/23M1575093, §17.1 eqs. (17.1)–(17.3)).  Two pieces on top of the
standard elastic clone (flat unit slack costs per PHYSICAL unit —
`eᵀy⁺ + eᵀy⁻` with the `col_scale(dep)` fold, no rc tilt):

1. **`+ I z` relaxation of installed cuts (§17.2):** every
   feasibility-cut row already installed in the stage LP (any family:
   `fcut` / `mcut` / `plpcut` / `frcut`, enumerated from the cut
   store) receives a slack `z_r ≥ 0` with coefficient +1
   (`a_rᵀx + z_r ≥ b_r`) and cost = `row_scale(r)` (one raw z unit =
   `row_scale` physical units of violation).  The clone can therefore
   ALWAYS relax a poisoned cut — the empirically-photographed kill
   chain (2-year case, i1 s10/s12/s13/s17 p51/p52: the fallback fcut
   `sddp_fcut_51_12_52_1_1` sat HARD in the clone with 0 slacks →
   "relaxed clone infeasible" → scene declared infeasible every
   iteration) is structurally impossible.
2. **Recursive aggregated cut (§17.3):** from the clone's ordinary
   optimal duals, one cut on the previous phase per event:

   ```text
   Σ_i σ_i·x_i ≥ Σ_i σ_i·v̂_i + V,    σ_i = −dual(fixing_row_i)
   ```

   where `V` is the clone optimum (the minimum total PHYSICAL
   violation) **minus the LP's objective constant** — the
   Phase-1 reset zeroes both the column costs and the solver-native
   objective offset (demand-fail Option-A baseline, boundary c̄),
   which is NOT part of the feasibility gap.  (Pre-2026-07-11 the
   offset leaked into `V`, inflating every intercept by ~1.7e8/phase
   on the 2-yr case and compounding through the z-fold into a 6.2e9
   RHS at p1 — the p52→p0 cascade.)  By strong duality
   `V = σᵀh_t + ωᵀb + (box folds)`, so the intercept
   folds the relaxed downstream cut intercepts `ω_r·b_r` exactly —
   eq. (17.3)'s `α^f` term — without ever calling a solver ray API.
   The emitted cut is a valid subgradient cut even at degenerate
   vertices; the `fact_eps` outward margin is clamped at the box-top
   LHS whenever the unmargined intercept was box-satisfiable, so the
   margin alone can never make the master presolve-infeasible.  If
   the previous phase genuinely cannot satisfy it, the recursion
   continues: the new `frcut` row is itself elasticized at the next
   event one phase upstream.

Shares `fact_eps` (σ/ω zero-guard + outward RHS margin),
`fact_max_cycles`, and the rollback exemption with `state_repair`.
See `build_elastic_recursive_cut` in `benders_cut.cpp`.

**Note on the retired `"backpropagate"` mode:** an earlier version of
this file documented a mode that updated source state-variable
bounds directly instead of installing cuts (PLP-style).  The
implementation was deleted during the forward-pass-installs-fcuts
refactor and the enum value removed.  Legacy `elastic_mode:
"backpropagate"` JSON / CLI strings now silently fall back to the
default mode (chinneck).

**Comparison:**

| Aspect | `single_cut` | `multi_cut` | `chinneck` | `state_repair` | `elastic_recursive` |
|--------|-------------|-------------|-----------|----------------|--------------------|
| Adds cut rows | 1 | 1 + per-slack | 1 + per-IIS-slack | 1 per moved reservoir | 1 aggregated |
| Extra LP solves per fcut | 0 | 0 | 1 (IIS re-fix) | 0 | 0 |
| Relaxes installed fcut rows | no | no | no | no | **yes** (`+z`) |
| Convergence guarantee | Standard NBD | Standard NBD | Standard NBD (cut-based) | PLP empirical | §17.3 exact recursive |
| Best for | Small problems | Persistent infeasibility | General use (default) | PLP parity | poisoned-fcut kill chains |

### 5.5 Cut CSV Format

Cut files use a CSV format with a header line and one row per cut.  The
format includes a `type` column and uses **name-based coefficients** for
portability across LP structure changes:

```
# scale_objective=1000
type,phase,scene,name,rhs,coefficients
o,1,1,sddp_scut_1_1_3_0,-5000.0,Res1_efin=0.25,Res2_efin=0.75
f,1,1,sddp_fcut_1_1_3_1,-4800.0,Res1_efin=0.30
o,2,1,sddp_scut_1_2_4_0,-5100.0,Res1_efin=0.26
```

| Column | Description |
|--------|-------------|
| `type` | Cut type: `o` = optimality, `f` = feasibility |
| `phase` | Phase UID this cut was added to |
| `scene` | Scene UID that generated this cut |
| `name` | Cut identifier (encodes scene, phase, iteration, offset) |
| `rhs` | Right-hand side in physical objective units |
| `coefficients` | Variable-coefficient pairs (see below) |

**Coefficient format**: coefficients are written as comma-separated
`col_name=coeff` pairs using LP column names (e.g.,
`Reservoir1_efin=0.25`).  This name-based format is portable across runs
where the LP column order may change.  Values are stored in fully physical
space (scaled by `scale_objective` and inverse column scales).

**Backward-compatible loading**: the loader also accepts the legacy
`col_index:coeff` format (e.g., `42:0.25`), where `col_index` is a
0-based LP column index.  If a named column is not found in the current
LP (due to structural changes), the coefficient is skipped with a warning.

### 5.6 Per-Scene Cut Files

When `cuts_output_file` is set, the solver saves both a combined cut file
and per-scene files to avoid write contention during parallel backward
passes.  File names use **scene UIDs** (not 0-based indices):

```
cuts/
├── sddp_cuts.csv      # Combined cuts from all scenes
├── scene_1.csv         # Cuts generated by scene with UID 1
├── scene_2.csv         # Cuts generated by scene with UID 2
└── ...
```

No cut file is written when a scene holds several scenarios with their own
states (a warning says so): the file could not tell the scenarios apart.

Each per-scene file has the same CSV format as the combined file.  This
allows concurrent scene processing to write independently without
locking.  Cut files for infeasible scenes are automatically renamed
with an `error_` prefix (e.g. `error_scene_2.csv`).

The `phase` and `scene` columns in cut CSV files contain **UIDs**
(matching the `uid` field in `phase_array` and `scene_array`), not
0-based C++ indices.

### 5.7 Infeasible Scene Handling

When one or more scenes are infeasible during the forward pass:

1. **Skip**: the infeasible scene is excluded from lower/upper bound
   computation and from the backward pass.
2. **Save error LP**: the infeasible LP is written to `log_directory` as
   `error_scene_<UID>_phase_<UID>.lp` for debugging (using scene and
   phase UIDs).
3. **Rename cut files**: per-scene cut files for infeasible scenes are
   renamed with an `error_` prefix (e.g. `error_scene_0.csv`) instead of
   being removed, preserving diagnostic data.
4. **Continue**: the solver continues with remaining feasible scenes.
5. **No-progress backtrack** (`forward_no_progress_stop`, default
   `true`): with PLP-style backtracking (`forward_fail_stop = false`),
   the feasibility cut of an infeasible phase p is installed on p-1 and
   p-1 is re-solved.  When the elastic repair of p needs a state outside
   the source box (e.g. a hard rule that no reachable reservoir level can
   meet), the cut builders clamp the cut to the box edge; if p-1's trial
   already sits there, no installed row cuts the trial off, the re-solve
   returns the same trial and p is infeasible again — the 2026-12-06
   CL-PE run repeated this 16 500 times (`forward_max_attempts = 5000`
   per pass, 20 min per iteration).  The same happens when p is
   infeasible only through feasibility-cut rows already installed on
   it: the `multi_cut` / `single_cut` clone keeps those rows hard, the
   state duals come out ~0 ("multi_cut produced 0 cuts") and the
   aggregated fallback is empty.  The forward pass now checks every
   fcut event at p-1's trial state (`fcut_trial_violation`, relative
   tolerance 1e-7):
   - if no `multi_cut` / `single_cut` row cuts the trial off, a second
     elastic clone relaxes p's installed fcut rows (`elastic_recursive`,
     §5.4 Mode 5) and its recursive certificate is installed on p-1
     (log `escalated to a elastic_recursive certificate`); an intercept
     beyond the box carries the infeasibility one phase further back,
     down to a clone that is itself infeasible (`elastic filter
     produced no feasibility cut`), which proves the scene infeasible;
   - if still no installed row is violated, or p-1 returns a trial
     state it already returned in this pass (cycle), the scene is
     declared infeasible for the iteration.  The warning `backtrack made no progress` names the
   phase, the reason and the state links the elastic repair moved with
   their trial value, required value and box, e.g.
   `Reservoir:rsv1.efin trial=100 required=120 box=[0, 100]`; with
   `--lp-error` the phase LP and its elastic clone are saved as
   `error_s<S>_p<P>_i<I>.lp` / `..._elastic.lp`.  The failure counts
   as structural for `terminal_failure_threshold`.
   `forward_no_progress_stop = false` restores the loop bounded only by
   `forward_max_attempts`.

   **Tolerance snap** (`forward_snap_tol`, default `1e-6`): before the
   no-progress stop fires on an ineffective cut, the forward pass checks
   how far the elastic repair moved the state.  When every link moved by
   at most `forward_snap_tol × max(1, box width)` (the 2026-12-06 CL-PE
   s4/s14 p7 events: Junín `efin` moved by < 5e-4 hm³ on a 430 hm³
   box), p is infeasible only by a solver-tolerance margin: no cut can
   move p-1 that little.  p is then re-solved once, cold (presolve, no
   seeded basis), with its incoming state pinned at the repaired values
   (log `re-solving p<P> cold at the repaired state`).  An optimal
   re-solve continues the pass and re-arms the snap of that phase; a
   failed one falls through to the no-progress stop.  `0` disables it.

   **Numerical accept** (`forward_tolerance_factor` k, default `10`;
   `forward_roundoff_factor` c, default `1000`; the `forward_` names are
   kept although the same factors govern the backward apertures): right
   after the elastic clone solves, its repair V is measured in the units
   of the feasibility cut it would emit, V_unit = (clone objective −
   objective constant) ÷ κ, against the floor
   `max(c · eps · |rhs|, k · feasible_eps)`, |rhs| = |σ·v̂ + V| of that
   cut, eps the machine epsilon and feasible_eps the solver option
   (1e-6 when unset).  Below it the infeasibility is roundoff of the cut
   itself (the cut cannot separate its own trial) or the solver's
   feasibility tolerance, not a missing state: the LP is feasible and
   was only flagged numerically (NUMERICAL_ACCEPT).  No feasibility cut,
   no backtrack, no re-solve and no other algorithm: the real-cost
   elastic clone (`elastic_value_solve`: the original objective plus the
   state slacks priced at the elastic energy value) is solved once and
   its solution is installed as p's solution — primal, the LP's row
   duals, the reduced costs c − Aᵀy of the LP (the fixing row's dual
   moves onto the fixed state column) and the objective without the
   priced repair.  Each state may move from its trial by what the
   elastic repair needed plus the solver tolerance,
   not more: a state worth more than its slack price, through the future
   cost for instance, would otherwise be moved by whole hm³ for a repair
   of 1e-4 hm³.  p then finishes like an optimal solve (state capture,
   UB, output), including the forward basis the backward pass seeds
   from: the clone's vertex basis projected onto the LP (each fixing row
   dropped with one basic variable, its slack or logical when basic,
   else the fixed state column; `elastic_accept_basis`), not the
   backend's basis of the solve declared infeasible.  Without it the
   backward re-solve of p ran unseeded and, on a degenerate LP, could
   reach another optimal vertex than after a normal solve.  The same
   solve values a NUMERICAL_ACCEPT aperture in the
   backward pass (its value cut, no feasibility cut), without the move
   limit: the cut is then lower, still valid.  Logged as
   `NUMERICAL_ACCEPT` (V_unit, floor, |rhs|; fcut log: V, raw clone
   objective, |rhs|, floor, state move, repair cost), counted as
   `numerical_accepted=<forward> (forward) <apertures> (apertures)` in the
   iteration line.  When the real-cost solve fails the phase takes the
   regular fcut path.  Colombia s3 (CPLEX, 248 events): p34 had
   V = 2.6e-13 at |rhs| = 2569 (relative 1e-16, roundoff), two events
   V ≈ 1e-8 (tolerance), the smallest real one V = 4.9e-3, five decades
   above the k = 10 floor of 1e-5.  Both factors `0` disable the accept.
   The former TOLERANCE_ACCEPT re-solved p cold at the elastic state
   instead; a re-solve declared infeasible again fell into the fcut /
   no-progress path and the scene was declared infeasible although it
   was feasible.

   **Valid multi_cut bounds** (`multi_cut_projection`, default `true`):
   a `multi_cut` row bounds ONE state at the value the elastic repair
   picked for it.  When several states can supply the same shortfall
   (two upstream reservoirs feeding one downstream floor; the
   2026-12-06 CL-PE CIPRESES chain, where COLBUN's floor shortfall was
   split into bounds on LMAULE, CIPRESES and COLBUN) that bound cuts off
   feasible states, and the chain of invalid bounds can reach the first
   phase.  Each bound is now replaced by the projection of p's feasible
   region on that state — min (or max) of the state over a copy of the
   elastic clone with every incoming state free in its source box — and
   dropped when the projection no longer cuts off the trial state; when
   every bound drops, the aggregated cut (a valid Benders feasibility
   cut) is installed instead.  Cost: one LP re-solve per emitted bound.

   **Implied rows** (`fcut_skip_implied`, default `true`): a row that an
   installed feasibility cut on p-1 already implies — same columns,
   positively proportional coefficients, a right-hand side no tighter
   than `fcut_no_progress_tol` (1e-7 relative) — is neither installed
   nor counted as backtrack progress.  p-1 solved by barrier without
   crossover (the forward default) keeps an installed row only to its
   feasibility tolerance, so the elastic repair of p moves that state by
   the residual and re-emits the SAME row with a noise-sized trial
   violation.  Counted as progress it suppressed the aggregated
   fallback (which carries the substitutable requirement dropped by
   `multi_cut_projection`) and the no-progress escalation: on the
   2026-12-08 CL-PE run (hard Atarjea rule, July 1993) scene s4
   installed the same two rows (Yuracmayo >= 9.7943 hm3, Cullicoch
   >= 0.1875 hm3) 514 times while p7 needed 17.2 hm3 more in Eulalia2
   or Eulalia14, and the forward pass never completed.  `false`
   restores the legacy behaviour.

   **First-phase guard**: when the first phase is infeasible and carries
   installed feasibility cuts, a clone with those rows freed is
   re-solved; if it is optimal the scene's fixed initial state is cut
   off by the cuts alone, and one ERROR (`is cut off only by`) names
   the cut rows (row, iteration, state count, rhs).  With valid cuts
   this proves the scene infeasible from its initial state.

   **Deepest aggregated cut** (`fcut_deepen`, default `true`): the
   right-hand side of an aggregated feasibility cut $\pi \cdot x \ge r$
   comes from the elastic repair at the trial state, so the cut removes
   only the current vertex.  With many substitutable states (2026-12-06
   CL-BO: 16 reservoirs, one phase reached infeas_count 789 and three
   scenes hit `forward_max_attempts`) the backtrack then enumerates
   vertices; each cut is effective, so neither the no-progress stop nor
   the snap applies.  The right-hand side is raised to
   $r^* = \min \pi \cdot x$ over p's feasible region with every
   incoming state free in its source box (a copy of the elastic clone,
   slack costs zeroed, one re-solve per cut), less a tolerance-sized
   safety.  Validity: let $P$ be the set of incoming states (each free in
   its source box) for which p is feasible;
   $r^* = \min_{x \in P} \pi \cdot x$,
   so $\pi \cdot x \ge r^*$ holds for every $x \in P$ and the
   deepened cut never removes a state from which p is feasible, while it
   supports $P$ (touches it) instead of shaving one elastic vertex.
   The argument needs the minimum to run over all of $P$ (Fable
   cut-oracle review, 2026-12-06), so the projection LP frees every
   elastic fixing row (the Chinneck filter, the default
   `elastic_filter_mode`, re-pins its non-essential states at the trial
   through them: with $x_1 \ge 5$ over $[0, 8]^2$ and trial $(0, 5)$ a
   minimum over the pinned clone gives 10 and removes the feasible
   $(5, 0)$; the true support is 5), takes each source column's LIVE box
   from the LP the cut goes on (not the box captured at link time),
   forces crossover and accepts only a proven-optimal vertex (otherwise
   the cut keeps its elastic right-hand side), skips MIP phases, and a
   deepened cut gets no `fcut_inward_margin`.  Soft (penalised) bounds
   keep their slack columns in the clone; with the objective replaced
   they are free, which only enlarges $P$.  Forward feasibility cuts are
   scene-local (never shared nor inherited across cascade levels), so
   the region is always the one the cut was computed on.  The same
   projection LP gives the per-state bounds of `multi_cut_projection`.

   **Box-edge duals** (`fcut_strip_edge_duals`, default `true`): a
   state whose trial sits exactly on an edge of its source box (a
   reservoir left at emin) has a degenerate fixing-row dual in the
   elastic clone.  Moving it out of the box costs the slack price $c_i$,
   moving it in is free, so the Phase-1 value $V$ has a kink there and
   every $\sigma_i \in [0, c_i]$ is optimal; CPLEX and HiGHS both return
   $\sigma_i = c_i$.  The aggregated cut then reads
   $\sum_{i \in S} \sigma_i x_i \ge \dots$ over every state parked at its
   edge, and the previous phase satisfies it by moving one of those
   states, which is free there and repairs nothing (2026-12-07 XM weekly
   case, p11/p12: 8 of the 9 cut coefficients sat on reservoirs at emin,
   the one reservoir short of water was never raised, and 500 fcut
   cycles ended in `fact_max_cycles`; a 20-scene run failed the same way
   at several phases).  With the option on, the clone moves such a
   trial inside its box by $\delta = 10^{-5}\max(1, \text{width})$
   (LP units) and caps the outward slack at $\delta$
   (`ElasticCostPolicy::edge_nudge`).  Just inside the box $V$ is flat
   in a state that repairs nothing, so its dual is 0; a state that does
   need the repair keeps $\sigma_i = c_i$.  The cut is built at the
   nudged trial $\hat v' = \hat v \pm \delta$
   (`RelaxedVarInfo::trial_nudge`), where the duals and $V(\hat v')$
   belong, so it is an ordinary L-shaped feasibility cut of that point:
   the clone's dual solution is feasible for every trial (dual
   feasibility does not depend on the right-hand side), and a state
   that needs the repair gets exactly the same right-hand side
   ($\sigma_i(\hat v_i + \delta) + c_i(d_i - \delta) = c_i d_i$).
   Applied to every mode except `state_repair` (PLP parity) and the
   Chinneck re-pin pass.  The nudge hands each edge state $\delta$ of
   free water; when the clone's whole repair costs no more than that
   ($V(\hat v') \le \sum_i c_i \delta_i$), $\hat v'$ may itself be
   feasible, the cut is empty or does not cut off $\hat v$, and the
   clone is solved again at $\hat v$ without the nudge (a deficit of
   that size is a tolerance-level residual after a backtrack met the
   previous cut at equality; 20-scene XM case).
   **Box-edge free bound** (`fcut_edge_dual_mode = free_bound`,
   ) replaces the nudge with an exact, solve-free fix.
   At a lower-edge trial the outward slack is capped at 0, so
   $x'_i = \hat v_i + s^-_i \ge l_i$ already holds and the clone's
   bound $x'_i \ge l_i$ is redundant.  Its multiplier $\mu_i \ge 0$
   is the degenerate part of the dual: stationarity in $x'_i$ gives
   $\sigma_i = a_i^\top\lambda + \mu_i \in [a_i^\top\lambda, c_i]$,
   and solvers return $c_i$.  Freeing the bound leaves the primal set
   and $V(\hat v)$ unchanged and forces $\mu_i = 0$, so
   $\sigma_i = a_i^\top\lambda$: a state enters the cut only when
   the phase rows depend on it, and the cut cuts $\hat v$ off by
   exactly $V(\hat v)$.  The dense cut is the clean one plus
   $\mu_i(x_i \ge l_i)$, which the previous phase already has as a
   column bound.  Mirror for an upper edge.  Colombia s3 p43: support
   5 Bogotá reservoirs instead of 24, $V$ unchanged.
   The free bound removes only $\mu$: when the phase rows themselves
   are degenerate, $\lambda$ is not unique either.  The bus-balance
   rows of an electrically coupled system are: a deficit in one basin
   can be met by any generator of the grid at the same slack price, so
   every $\lambda$ on the face prices every coupled state.  CPLEX dual
   simplex and any barrier (the analytic centre of the dual face) land
   there; HiGHS dual simplex happened to pick the sparse vertex on the
   small case.  Small case, 5 phases, κ = 0.05: HiGHS dual 5 cuts of
   support 1 in every mode; CPLEX dual `free_bound` / `rc_strip`
   23 cuts of support 4, `nudge` 5 cuts of support 1; barrier dense in
   both exact modes.  Inside the box the edge states are strictly
   interior and the interior sensitivities price only the states that
   can repair, so **`nudge` is the default** (one extra clone solve,
   about $10^{-4}$ s per fcut on the small case; separation
   $\ge (1-2\kappa)V = 0.9 V$ at κ = 0.05).  `free_bound` and
   `rc_strip` stay available (no extra solve, exact $V$).  A
   min-support pass (minimise $\Vert\sigma\Vert_1$ over the optimal dual
   face, one more LP) is the documented fallback if a case still shows
   dense nudged cuts; it is not implemented.
   `rc_strip` gets the same cut by post-processing the at-trial duals:
   $\sigma'_i = \sigma_i - r_i$ with $r_i = \mu^l_i - \mu^u_i$ the
   clone's reduced cost of $x'_i$, and the intercept raised by
   $\mu^l_i(\hat v_i - l_i) + \mu^u_i(u_i - \hat v_i)$ (zero on an
   edge).  The stripped cut is valid on the phase rows alone and the
   dense one is it plus $\mu \cdot$ (box rows), so it is never weaker;
   it also cleans near-edge states and states the repair drives to a
   bound.  `nudge` = the nudge below (default), `both` = nudge + `rc_strip`,
   `off` = legacy.  Every mode but `off` leaves the elastic slacks
   uncapped (the dependent column's box already bounds the state): a
   trial-dependent cap such as $s^+_i \le \hat v_i - l_i$ that binds
   prices the cap instead of the state, $|\sigma_i| > c_i$, and the
   cut can miss its own trial (toy $x_2 - 50 x_1 \ge 5$ with a nudged
   $x_1$: $\sigma_1 = -50$, separation $-3.9\cdot10^{-3}$).
   Small reproducible case: `test/fixtures/elastic_fcut_edge`
   (`test_elastic_fcut_edge_case.cpp`).

   At $\hat v$ itself the duals are the degenerate edge duals again,
   so with `fcut_edge_nudge_shrink` $= \kappa > 0$ (default `0.05`,
   ) that solve only measures the true repair
   $V(\hat v)$, and the clone is solved a third time inside the box
   with ONE uniform nudge (LP units, capped by the relative one)
   $\delta = \max(\kappa V(\hat v) / \sum_k c_k, 10 \varepsilon_p)$
   on every edge state ($c_k$ its slack price, $\varepsilon_p$ the
   solver's primal feasibility tolerance `feasible_eps`, 1e-6 when
   unset).  A nudge near $\varepsilon_p$ is invisible to the solver
   and the edge duals return; a width-relative nudge falls below it on
   narrow boxes.  Only the states coupled to the deficit can use the
   free water, so the repair stays near $V(\hat v)$ even when
   $\sum_k c_k \delta > V(\hat v)$; the inside clone is kept when it
   repairs at least half of $V(\hat v)$, and the cut built at
   $\hat v + \delta$ cuts $\hat v$ off by
   $V(\hat v+\delta) + \sigma^\top\delta$, between
   $(1-2\kappa) V(\hat v)$ and $V(\hat v)$ by the Lipschitz bound
   $|V(x) - V(\tilde x)| \le \sum_k c_k |x_k - \tilde x_k|$
   ($\kappa$ is clamped to $[0, 0.45]$).
   Colombia s3 p43 (El Niño, 23 of 25 reservoirs at emin, a
   $1.2\cdot10^{-5}$ hm³ Bogotá residual, offline with HiGHS,
   $\varepsilon_p = 10^{-7}$): the at-trial cut summed 24 reservoirs
   $\ge 2604$ hm³ and was met by raising unrelated ones; uniform
   $\delta \in [3\cdot10^{-7}, 5\cdot10^{-5}]$ prices only Sisga,
   Tominé, Neusa, Chuza and Muña ($V/V(\hat v)$ = 0.996 … 0.37), while
   $\delta = 10^{-7}$ prices 16 reservoirs and $\le 3\cdot10^{-8}$ all
   24.  $\kappa = 0$ = legacy.

   **Installed-fcut slack price** (`fcut_slack_cost_factor`, default
   `2`, applied with `fcut_strip_edge_duals`): the §17.2 slacks $z_r$
   on the phase's own installed feasibility-cut rows cost
   $f \cdot s_r$ ($s_r$ = row scale, the price of a state slack per
   physical unit).  At $f = 1$ a cut row the incoming state relieves
   one-for-one ties with that state's slack: the fixing-row dual is
   degenerate in $[-c, 0]$, solvers return $0$ and the cut has no
   coefficient (HOLGURAS).  Any $f > 1$ makes moving the state strictly
   cheaper; the cut stays valid for every $f > 0$ ($V(x) = 0$ iff $x$
   is feasible).  $f = 1$ = legacy.

   **Inward fcut margin** (`fcut_inward_margin`, default `0` = off): the solver
   satisfies a feasibility cut on p-1 only to its feasibility tolerance
   ε, so a cut that holds a state exactly on its boundary lets the next
   trial land up to a tolerance short, and p is infeasible again by a
   tolerance-sized amount (the 2026-12-06 CL-BO GWh reservoirs with
   `flow_conversion_rate` 0.001 and scale 1 cycled this way).  Every
   forward feasibility cut whose columns are all state sources has its
   bound moved inward by `fcut_inward_margin × ε × max(1,
   scale_objective, max_i |π_i| col_scale_i)` (ε = the forward solver's
   `feasible_eps`, default 1e-6), never past the row's maximum over the
   source box.  It removes only states within that margin of the
   boundary, which is why it is opt-in: when the ONLY feasible state
   lies exactly on the boundary (a hard outflow that drains a reservoir
   to emin), the tightened cut makes p-1 infeasible.  By default the
   cycle is broken by the tolerance snap instead.  The tolerance snap above also fires on a repeated trial
   state (a cycle), not only on an ineffective cut.

   **Tiny cut coefficients** (`cut_coeff_eps`, `cut_coeff_rel_eps`,
   `cut_coeff_safe_drop`): a negligible term $a_i x_i$ of a cut is
   dropped and the row bound moved by its worst case over the column box
   $[l_i, u_i]$ (`lowb -= max(a l, a u)`, `uppb -= min(a l, a u)`), so the
   cleaned cut accepts every box point the original accepts.  **Invariant**:
   the box is the column's LP box at install time, and the relaxed cut is
   valid only while the column's box stays inside it.  Hence a fixed column
   ($l_i = u_i$: the $\alpha$ bootstrap pin $[0, 0]$, a state pinned at the
   trial value) is never dropped and never enters the relative reference,
   and an unbounded column is never dropped.  A later bound write that
   widens a column past the box of one of its dropped terms is logged once
   per column (WARN `cut coefficient filter: column ... widens`).

   **After scaling** (`lp_matrix_options.cut_coeff_raw_rel_eps`, default
   `1e-9`, `0` = off): the same safe drop for a term whose scaled
   coefficient $|a_i s_i|$ ($s_i$ the column scale) is below that fraction
   of the row's largest scaled coefficient.  The installed row is
   $(a_j s_j)/c$ with one row factor $c$, so this is the coefficient range
   the solver sees.  The box-weighted relative rule cannot catch it: it is
   invariant under column scaling.  On the CEN daily UC week the loaded
   boundary cuts' gas-tank terms (1e-7..1e-4 USD/unit) landed at
   7e-15..7e-11 of the row maximum under the 1e6 $\alpha$ scale (row ratio
   1.4e14); the rule removes them for a worst-case relaxation of at most a
   few USD.  It runs in `filter_cut_row` on the physical row, so the
   recorded replay row is the installed row, and covers every cut install
   (loaded boundary / hot-start, generated, shared), SDDP and monolithic.
   After the boundary cuts are installed the log carries `LP coefficient
   analysis with boundary cuts` (cut rows' LP-raw range and the global range
   with them; the flatten-time analysis never sees cut rows) and `cut
   coefficient filter (boundary cuts)` (terms dropped by rule, worst rhs
   relaxation in USD).
6. **Error**: if **all** scenes are infeasible, the solver returns an error
   and `gtopt_main` exits with a non-zero exit code.

### 5.8 Hot-Start and Error File Filtering

Hot-start is requested with `cut_recovery_mode` (`keep`, `append` or
`replace`) in `sddp_options`, and cut loading is gated by recovery: the
CLI forces `recovery_mode = none` unless the run says it wants cuts.

| Command line | Cuts loaded? |
|---|---|
| `--hot-start` | yes: `cut_recovery_mode` from the JSON / `--set` (else `replace`), `recovery_mode = cuts` (cuts only, no state variables) |
| `--hot-start --recover` | yes, with the JSON `recovery_mode` (default `full`: cuts + state) |
| `--recover` with `cut_recovery_mode` set in the JSON / `--set` | yes |
| `cut_recovery_mode` in the JSON / `--set` only | **no** — a WARNING names the missing flag (JSON alone never triggers recovery) |
| `--hot-start --recover=false` | no (explicit opt-out, warned) |

When loading, the solver reads `cuts_input_file` if set (e.g. the
`cuts/sddp_cuts.parquet` of a *base* run), else the run's own cut
directory.  Hot start from another case's cuts (a base without the new
unit, see [the new-unit how-to](../examples/new-unit-hot-start.md)):

```bash
gtopt case_with_unit.json -d out_hot --hot-start \
  --set sddp_options.cuts_input_file=$BASE/out/cuts/sddp_cuts.parquet \
  --set sddp_options.cut_recovery_mode=keep
```

A scene with several scenarios cannot take cuts from a file: the file does
not name the scenario of a state.  A requested hot start is then an error
that names the scene (a `cuts_input_file`, or a cut directory that holds cut
files; without files the run starts cold as usual).  Use one scene per
scenario.

The modes differ only in what happens to the output cut file at the end
(`keep` leaves it, `append` adds the new cuts, `replace` rewrites it with
all cuts); none of them re-validates or drops the loaded cuts.  Cuts of a
*different* system are not valid lower bounds in general — see §5.9.

Files with the `error_` prefix (from infeasible scenes in previous runs)
are automatically **skipped** to prevent loading invalid cuts:

```
cuts/
├── sddp_cuts.csv        ← loaded (combined cuts)
├── scene_0.csv           ← loaded (valid scene)
├── scene_1.csv           ← loaded (valid scene)
├── error_scene_2.csv     ← SKIPPED (infeasible in previous run)
└── error_scene_3.csv     ← SKIPPED (infeasible in previous run)
```

The `load_scene_cuts_from_directory()` method handles this filtering.
Only files matching `scene_<N>.csv` or `sddp_cuts.csv` are loaded.

### 5.9 Validity of Hot-Start Cuts From Another System

A cut saved by a run is a valid lower bound of **that run's** expected
cost-to-go $Q^{\text{base}}_t(x)$.  Loading it into a *different*
system (a base case plus a new unit, a different demand, ...) is valid
only when the new system is a **restriction** of the base:

| Change to the base | Effect on $Q_t$ | Base cuts in the new run |
|---|---|---|
| more demand, a retired unit, a higher cost, a tighter limit | $Q^{\text{new}}_t \ge Q^{\text{base}}_t$ | valid (loose) lower bounds: LB stays a bound, the gap closes from below |
| a **new unit** (any technology), a new line, a cheaper fuel | $Q^{\text{new}}_t \le Q^{\text{base}}_t$ | **not valid**: they may overestimate the new future cost |

With a new unit the overestimate shows up as:

* **LB > UB** (negative gap) that never closes — gtopt warns `SIGNIFICANT
  negative gap` and the gap test never converges.  By default the
  ΔUB-stationary test still stops it (the gap is not a stop criterion;
  the demo below "converges" at −15 %)
  and notes `LB above UB by 15%: expected when the loaded cuts come
  from a different system`; the opt-in `stationary_gap_floor = -0.05`
  refuses such a stop.  This is expected, not a solver fault: read the
  UB, not the LB.
* **Biased water values and prices.**  The overestimated cost-to-go
  raises the value of stored water, so the hot-started policy holds more
  water and its marginal prices (`Bus/balance_dual`) are higher.  The
  total cost barely moves (the UB of a policy is a valid estimate of its
  own cost) but the **prices, and every revenue statistic built on
  them, are biased upwards**.  On the public demo case
  (`cases/unit_study_demo`, 80 MW solar) the hot-started run has an UB
  only 0.1 % above the cold run, but a bus average LMP 22 % and a
  captured price 11 % higher (§ of
  [the new-unit how-to](../examples/new-unit-hot-start.md)).
* **Contamination.**  Every cut generated while a foreign cut is in the
  LP is computed against an overestimated $\alpha_{t+1}$, so it can
  overestimate too.  Forgetting only the loaded cuts after $N$
  iterations (what cascade `inherit_optimality_cuts: N` does for
  inherited cuts) leaves those derived cuts in place.

`cut_recovery_mode` does not change any of this: `keep`, `append` and
`replace` load the same cuts and differ only in how the output cut file
is written at the end (`keep` leaves the base file untouched, the right
choice when several variants hot-start from one base).

**Rule.** Base cuts are a valid warm start only when the change can
only *raise* the future cost (more demand, removed or derated capacity,
higher costs, tighter limits), or when they come from an envelope base
(below).  For added capacity — a new unit, line or storage — use a cold
start (or an envelope base); `gtopt_unit_study` runs cold by default and
the hot start only on request (`--hot`), with a warning.

Valid ways to reuse a base when adding units:

1. **Cold start** of the modified system (the reference, and the run
   `gtopt_unit_study` reports by default).
2. **Envelope base**: solve the base once with *all* candidate units
   present (zero-cost availability is a relaxation of every single
   candidate).  Its cuts are valid lower bounds for each candidate case;
   a candidate's missing battery state reads as state 0, still a
   relaxation for `emin = 0`.  One extra base run, then valid hot starts
   for a whole candidate list (e.g. a BESS siting screen).
3. **Hot start for screening only**: use the hot-started UB and dispatch
   for a quick look, never its LB, gap or prices.

Implemented: the LB > UB note on a stationary stop and the opt-in
`stationary_gap_floor` (§4.5) that refuses such a stop.  Proposed (not implemented): a hot-start cut-trust option,
`sddp_options.hot_start_cut_validity = valid | restriction | unknown`,
where `unknown` uses the loaded cuts for the first $N$ iterations only to
produce trial states and then drops the loaded cuts **and every cut
generated while they were active** (a transitive forget, via
`forget_first_cuts` over the hot-start iteration range).  The same
transitive forget would make cascade `inherit_optimality_cuts: N`
exact.

---

## 6. Integration Tests

Three integration tests validate that the SDDP solver produces the same
optimal solution as the monolithic solver.  Each test exercises a different
type of state-variable coupling between phases: reservoir volume, reservoir
depletion dynamics, and capacity expansion.  A fourth test validates
scalability with a year-long 12-phase hydro simulation.

### 6.1 Reservoir Test (`make_5phase_reservoir_planning`)

**System configuration:**
- 1 bus (single-bus / copper-plate mode)
- 1 hydro generator: 50 MW, $5/MWh
- 1 thermal generator: 200 MW, $80/MWh
- 1 demand: 100 MW constant
- 1 reservoir: 500 dam³ capacity, starts at 300 dam³
- Natural inflow: 8 dam³/h via junction topology (2 junctions, 1 waterway,
  1 turbine)

**Time structure:**
- 5 phases × 1 stage each × 8 blocks of 3 hours = 120 hours total
- 1 scenario, 1 scene

**Expected behaviour:** the reservoir carries water value across phases.
The hydro generator displaces expensive thermal generation when water is
available.

**Results:**
| Solver | Total cost | Phase-0 obj | Iterations | Gap |
|--------|-----------|-------------|------------|-----|
| Monolithic | 865,500 | 155,100 | 1 (single LP) | — |
| SDDP | 865,500 | 155,100 | 5 | 0.000000 |

The SDDP solver converges to the exact monolithic solution in 5 iterations
with zero gap.

### 6.2 Small Reservoir Test (`make_5phase_small_reservoir_planning`)

**System configuration:**
- 1 bus (single-bus / copper-plate mode)
- 1 hydro generator: 80 MW, $3/MWh
- 1 thermal generator: 200 MW, $80/MWh
- 1 demand: 100 MW constant
- 1 small reservoir: 200 dam³ capacity, starts at 180 dam³
- Low natural inflow: 5 dam³/h (reservoir depletes over time)

**Time structure:**
- 5 phases × 1 stage each × 8 blocks of 3 hours = 120 hours total
- 1 scenario, 1 scene

**Expected behaviour:** the reservoir is small relative to demand, so
it depletes across phases.  This creates non-trivial state-variable
values at phase boundaries, forcing the SDDP cuts to properly capture
the marginal water value.

**Results:**
| Solver | Total cost | Iterations | Gap |
|--------|-----------|------------|-----|
| Monolithic | 899,940 | 1 (single LP) | — |
| SDDP | 899,940 | 5 | 0.000000 |

### 6.3 Expansion Test (`make_5phase_expansion_planning`)

**System configuration:**
- 1 bus (single-bus / copper-plate mode)
- 1 expandable generator: 0 MW initial capacity, 50 MW/module,
  max 10 modules, $80/MWh operating cost, $500/module-year investment
- 1 backup generator: 200 MW, $200/MWh (expensive "peaker")
- 1 demand: 100 MW constant

**Time structure:**
- 5 phases × 1 stage each × 8 blocks of 3 hours = 120 hours total
- 1 scenario, 1 scene

**Expected behaviour:** the expandable generator starts at 0 MW and
must invest in capacity modules to displace the expensive backup.
The `capainst` (installed-capacity) state variable links across phases,
ensuring that capacity built in phase $t$ is available in phase $t+1$.
The solver finds the optimal expansion plan that minimizes total
discounted CAPEX + OPEX.

**Results:**
| Solver | Total cost | Iterations | Gap |
|--------|-----------|------------|-----|
| Monolithic | 960,685 | 1 (single LP) | — |
| SDDP | 960,685 | 5 | 0.000000 |

### 6.4 Yearly Hydro Test (`make_12phase_yearly_hydro_planning`)

**System configuration:**
- 1 bus (single-bus / copper-plate mode)
- 1 hydro generator: 25 MW, $5/MWh
- 1 thermal generator: 200 MW, $80/MWh
- 1 demand: 50 MW constant
- 1 reservoir: 150 dam³ capacity, starts at 100 dam³
- Inflow: 10 dam³/h (constant; seasonal patterns can be added)
- 12 phases × 1 stage × 24 hourly blocks = 288 blocks total

**What it tests:**
- Scalability to a full year (12 monthly phases, each with a
  representative 24-hour day)
- Reservoir state coupling across 12 consecutive phases
- Convergence behaviour with a longer planning horizon

**Expected behaviour:**
With the 12 stages in one phase the monolithic solver solves them jointly in
one LP (with 12 phases it solves them in sequence, see
[Monolithic Solver](monolithic.md#21-monolithic-default)).  The SDDP
solver decomposes the problem into 12 monthly subproblems, building
Benders cuts to approximate the future cost of water.  Both should produce
the same total cost (within 5% tolerance due to cut approximation).

### 6.5 Why the Results Match Exactly

For deterministic problems (single scenario, no stochastic uncertainty),
the SDDP algorithm is equivalent to Benders decomposition on a
deterministic multi-stage LP.  With linear cost-to-go functions (no
integer variables), the piecewise-linear approximation built by the Benders
cuts converges to the exact cost-to-go function in a finite number of
iterations [[1]](#ref1)[[3]](#ref3).  The 5-phase test cases are small
enough that convergence is achieved quickly.

---

## 7. Implementation Architecture

### 7.1 Key Classes

| Class | File | Role |
|-------|------|------|
| `SDDPMethod` | `sddp_method.hpp/cpp` | Core SDDP algorithm |
| `SDDPPlanningMethod` | `sddp_method.hpp/cpp` | `PlanningMethod` interface adapter |
| `MonolithicMethod` | `planning_method.hpp/cpp` | Default full-LP solver |
| `SolverMonitor` | `solver_monitor.hpp` | Background CPU/worker monitoring (SDDP + Monolithic) |
| `PlanningLP` | `planning_lp.hpp/cpp` | LP assembly and phase management |
| `LinearInterface` | `linear_interface.hpp/cpp` | LP solver abstraction (COIN-OR) |
| `AdaptiveWorkPool` | `work_pool.hpp` | Parallel scene processing |
| `ApertureDataCache` | `aperture_data_cache.hpp/cpp` | Pre-loaded aperture parquet data |
| `build_effective_apertures()` | `sddp_aperture.hpp/cpp` | Deduplicate aperture UIDs |
| `build_synthetic_apertures()` | `sddp_aperture.hpp/cpp` | Generate apertures from scenarios |
| `solve_apertures_for_phase()` | `sddp_aperture.hpp/cpp` | Clone + update + solve per aperture |

### 7.2 SolverMonitor

`SolverMonitor` is a reusable class that samples `AdaptiveWorkPool`
statistics (CPU load, active worker count) in a background `std::jthread`
and writes them to a JSON status file for external monitoring tools such as
`scripts/gtopt_monitor/gtopt_monitor.py`.

Both `SDDPMethod` and `MonolithicMethod` create a local `SolverMonitor`
during their `solve()` call.

**α floor and reported lower bound**.  Each optimality
cut $\alpha + \sum_j c_j x_j \ge r$ gives the state-independent floor
$r - \sum_j \max(c_j x_j)$ over the state box; α's lower bound is the
minimum of these floors.  The first cut is built at a drained trial state
(iteration 1 has no future value), where the water value is high, so its
box minimum $r - c \cdot e_{max}$ can be far below 0.  The next master may
fill the reservoirs (storing costs nothing in the first phase) and take
that floor: on CEN cases the LB fell from 42 M to −2.87 G USD at
iteration 2 before it recovered.  The bound is valid but useless.

- `alpha_floor_mode = auto` (default): during the SDDP setup every LP of
  phases 2..T (forward and aperture) is scanned once.  If every objective
  term $c_j x_j$ is $\ge 0$ over the column box ($c_j > 0$ with
  $x_j \ge 0$, or $c_j < 0$ with $x_j \le 0$), the objective constant is
  $\ge 0$, no terminal FutureCost / boundary-cut file is configured and
  no user α is active, the cost-to-go is $\ge 0$ and α's floor is
  $\max(0, \text{box minimum})$ on every phase whose later phases all
  pass.  Negative-cost generation, rewards (positive `uvalue`) or priced
  columns with a negative bound fail the scan; one INFO line names the
  phase and the floor stays the box minimum before it.  The terminal α
  is never clamped.  `box_min` keeps the box minimum everywhere.
  The scan reads the live LP, else the decompressed snapshot, else
  reconstructs the cell and releases it again (low memory).
- `lower_bound_mode = best` (default): every master value is a valid lower
  bound while the cuts and the α floor are valid, so the reported LB is
  the running maximum of this solve (a cascade level starts afresh).  The
  gap, the boundary-cut accounting and the ΔLB stationarity signal
  (`stationary_bound = lb`) read the reported value; the raw master value
  is `lower_bound_raw` in the history, `solver_status.json` and the
  iteration log (`iter N  obj  ub=… lb=… lb_raw=…`, shown when it differs).
  Hot-start / foreign cuts can make the gap negative by design; the
  default `stationary_gap_floor` (−1e30) never blocks convergence on it.
  `last` reports the current master value.

**Solver status file** (`solver_status.json`) contains:
- `"version"` (of the file layout), `"timestamp"`, `"elapsed_s"`,
  `"status"`, `"iteration"`
- `"gtopt_version"`, `"gtopt_revision"`: the gtopt build that wrote the
  file (version and `git describe --always --dirty` of its source tree,
  `unknown` outside a git checkout); also in `solution.csv`
- `"lower_bound"`, `"upper_bound"`, `"gap"`, `"converged"`, `"max_iterations"`
- `"agreement_rewards"`, `"upper_bound_net"` (SDDP, latest iteration): the
  objective contribution of water-right rewards (FlowRight / VolumeRight
  columns priced with a positive `uvalue`, e.g. irrigation-agreement
  delivery values; always <= 0) and `upper_bound − agreement_rewards`, the
  UB as a pure cost.  A uvalue-only kink counts only the flow beyond its
  target; fcost shortfall penalties and usage costs are not rewards.
  When non-zero, each iteration also logs
  `SDDP Iter [iN]: ub=… agreement_rewards=… ub_net=…`.
- `"solver"`, `"method"`: runtime solver identity and planning method
- `"lower_bound_raw"` (SDDP, latest iteration): the master value before the
  `lower_bound_mode = best` running maximum (equal to `"lower_bound"` under
  `last`, or when the current master value is the best one)
- `"history"`: per-iteration array with `lower_bound`, `lower_bound_raw`,
  `upper_bound`,
  `agreement_rewards`, `upper_bound_net`, `gap`, `converged`,
  `cuts_added`, `scene_upper_bounds`, `scene_lower_bounds`
- `"phase_grid"`: per-(iteration, scene, phase) activity grid for TUI display
- `"async"`: async scene execution state (when `max_async_spread > 0`)
- `"realtime"`: rolling arrays of `timestamps`, `cpu_loads`, `active_workers`

Both SDDP and monolithic methods write to the same `solver_status.json` file.

`"status"` is `initializing` / `running` / `converged` while the solve is
live.  When an SDDP solve ends, one last write records the terminal state:
`converged`, `max_iterations` (iteration budget exhausted without
converging), `stalled` (stationary, but dropped apertures refused the stop,
§4.4), `stopped` (stop request, sentinel file or callback) or
`error` (a forward pass failed).  The periodic monitor refresh never
overwrites that final document.  A simulation-only run
(`max_iterations = 0`) writes no status file.  Monolithic solves end
with `done`.

The status file is written **atomically** (write to `.tmp`, then rename) to
allow external tools to read it without seeing a partial write.

### 7.3 Free Functions

| Function | Purpose |
|----------|---------|
| `propagate_trial_values()` | Fix dependent columns to source values |
| `build_benders_cut()` | Construct optimality cut from reduced costs |
| `relax_fixed_state_variable()` | Apply elastic relaxation to one column |
| `share_cuts_for_phase()` | Broadcast multicut rows across scenes for a phase (`sddp_cut_sharing.hpp`) |
| `parse_cut_sharing_mode()` | Parse `"none"` / `"multicut"` / `"markov"` to `CutSharingMode` (removed/unknown names throw) |
| `parse_elastic_filter_mode()` | Parse `"single_cut"` / `"multi_cut"` / `"chinneck"` (and aliases) to `ElasticFilterMode` |
| `weighted_average_benders_cut()` | Probability-weighted average of aperture cuts |

### 7.4 LP Clone Pattern

The `LinearInterface::clone()` method (added for the SDDP elastic filter)
uses `OsiSolverInterface::clone(true)` to create a deep copy of the LP
state.  This follows the PLP pattern in `osicallsc.cpp` where the elastic
filter operates on a clone to avoid permanently modifying the original LP:

```cpp
auto cloned = li.clone();          // Deep copy via OsiSolverInterface::clone()
relax_fixed_state_variable(cloned, link, phase, penalty);  // Modify clone
auto result = cloned.resolve(opts);  // Solve clone
auto rc = cloned.get_col_cost();     // Extract dual information
// Clone is destroyed when it goes out of scope.
// Original LP `li` is untouched.
```

For aperture backward-pass solves, each aperture task creates its own
clone of the source LP inline via `LinearInterface::clone()` (see
`source/sddp_aperture.cpp`).  Clones live only inside the parallel
worker task that consumes them and are destroyed when the task scope
exits, so concurrent aperture solves never share LP state and there is
no need for a cross-task clone cache.

### 7.5 Thread Safety

The SDDP solver uses two levels of cut storage:

1. **Per-scene storage** (`m_scene_cuts_`): each scene writes its own
   vector without any mutex, preventing lock contention during parallel
   backward passes.  Per-scene cut files (`scene_N.csv`) are written from
   this storage.

2. **Shared storage** (`m_stored_cuts_`): protected by `m_cuts_mutex_`,
   used for cut sharing between scenes and the combined cut file.

Each scene has its own per-phase LP subproblems, so forward/backward
passes for different scenes can proceed in parallel without LP-level
locking.

When `single_cut_storage` is enabled, cuts are stored only in the
per-scene vectors.  The combined cut list for persistence is built on
demand from the per-scene vectors, halving the memory cost of cut
metadata.

### 7.6 Memory Management

Long SDDP runs accumulate Benders cuts as LP constraint rows that are
never automatically deleted.  The CLP solver's internal matrix grows
monotonically, which can cause memory exhaustion.  Several mechanisms
mitigate this:

1. **Cut pruning** (`max_cuts_per_phase`, `cut_prune_interval`,
   `prune_dual_threshold`): periodically removes inactive cuts (those
   with |dual| below the threshold) from each (scene, phase) LP via
   `OsiSolverInterface::deleteRows()`.  A "base row count" is saved
   during initialization so structural constraints are never pruned.

2. **Stored cut capping** (`max_stored_cuts`): limits the in-memory cut
   metadata per scene, dropping the oldest cuts when the cap is exceeded.

3. **Single cut storage** (`single_cut_storage`): avoids duplicating cut
   metadata across per-scene and shared storage.

4. **Low-memory mode** (`low_memory_mode`): controls how aggressively the
   per-(scene, phase) LP backend is released between solves.

   - `off`: an uncompressed FlatLinearProblem is kept per cell
     (aperture clones are built from it).  Under SDDP / cascade the
     element LP wrappers that `update_lp` does not need are dropped after
     the build and rebuilt only for write-out, exactly as under
     `compress` (`lp_matrix_options.drop_element_collections`, default
     `true`; `false` keeps them resident).  By default
     (`sddp_options.release_backends = true`) the backends are released
     after every solve as under `compress`, but the snapshot stays
     uncompressed (equivalent to `compress` + `memory_codec =
     uncompressed`).  On CEN 2y this cuts the peak from
     22.3 GiB to 3.7 GiB at the same wall time (within run-to-run
     noise); the bounds match `compress` exactly and differ from the
     live backends by ~0.025 % (degenerate ties).
     `sddp_options.release_backends = false` keeps every backend loaded
     for the whole run (the old `off`: maximum memory).  Only the
     simplex basis (~30 KB per cell) carries
     the warm start across the release: the next solve rebuilds the LP
     from the snapshot, installs the saved basis (`basis_cross_mode`)
     and resumes with dual simplex.
   - `compress` (default for SDDP/cascade): backend released after
     every solve; the FlatLinearProblem is kept in memory — compressed
     (zstd level 1 by default, ~7× ratio) when the backend is released and
     decompressed on demand — and replayed on the next access via
     `LinearInterface::reconstruct_backend()`.  Cuts the
     solver-resident memory. The scenes of one phase share the
     constraint matrix, costs and scales bit for bit and differ only
     in a few percent of the bounds, so the snapshots are
     deduplicated across scenes. Each phase keeps one shared
     compressed base, and every cell stores only the compressed XOR
     of its bytes against that base, which is empty when the two are
     identical. The restore is bit-exact. On the CEN 2-year case the
     per-cell delta is about 3% of a full snapshot. The codec is
     chosen by `memory_codec`. The default `auto` resolves to zstd
     level 1, about 30% smaller than lz4 on real snapshots.
     `memory_codec = lz4` gives the fastest decompression.
     With `memory_checksum = true` (the default) every snapshot also
     stores an XXH3-64 hash of its original bytes, taken before the
     XOR delta and the codec. Each restore re-hashes the reconstructed
     bytes, so a same-size corruption that no codec can see (a memory
     bit flip, a delta applied to the wrong base) stops the run with a
     `checksum mismatch` error naming the cell, codec, sizes and both
     hashes, instead of silently solving a different LP.
     `memory_checksum = false` (CLI `--memory-checksum off`) keeps the
     legacy unchecked buffers.
   - `snapshot` *(back-compat alias → `compress` with
     `memory_codec = uncompressed`)*: same release/replay behaviour,
     but the in-memory snapshot is left uncompressed.
   - `rebuild` *(removed 2026-05-13)*: this mode formerly kept no
     snapshot and rebuilt each `(scene, phase)` LP lazily; it was
     removed.  The JSON value `"rebuild"` is now a back-compat alias
     that parses to `compress`.

   Label metadata (the structural column / row labels that LP names are
   synthesised from) is kept only when names are requested
   (`--lp-file`, `lp_debug`, `lp_error`): with names off no cell keeps
   any, in either mode, and diagnostics fall back to `c{i}` / `r{i}` or
   "unlabeled" (`lp_matrix_options.label_meta_without_names = true`
   keeps it, as before).  With names on, the `LinearInterface` and the
   retained flat LP share one copy instead of two
   (`lp_matrix_options.share_label_meta = false` restores the copy).

   Under `compress` the other per-cell residents are packed too
   (since 1.5.0; each one reachable unpacked with an explicit `memory`):
   the aperture state of the aperture-resident element types
   (`lp_matrix_options.aperture_resident_storage`), the solution cache
   of a released backend (`solution_cache_storage`) and the saved
   forward / backward / first-aperture simplex bases (`basis_storage`:
   two bits per status + `memory_codec` + XXH3-64; a basis equal to the
   forward basis shares its payload).  On CEN that is about 0.8 MB,
   1.2 MB and 175 KB per cell that used to stay unpacked.  A packed
   aperture state also drops the element objects (`FlowLP`, the
   profiles): between visits a cell holds only the packed bytes, and
   each aperture visit, sampled realization or write-out rebuilds the
   objects from the `System` input, reads the packed state back and
   drops them afterwards.  The `aperture_directory` data is loaded once
   per process and shared by the validation, the aperture ordering and
   every SDDP / cascade level, one value per cell of a
   scenarios x (stage, block) grid shared between elements (8 B per
   entry, 4 B when the element's values are exact floats).

   `GTOPT_LOG_LP_MEMORY=1` prints the resident bytes per item (MB and
   KB per cell, largest first) after the LP build, after every forward
   pass and after iteration 1: compressed LP, solution cache, its clamp
   bounds, the scale vectors, the label store, the aperture state, the
   flat-LP side arrays the codec does not pack, the cut replay journal,
   the element collections (objects plus their reported heap; the eight
   largest classes are listed), the state-variable registry, the LP
   fingerprints, the saved bases (with their plain `Basis` size for
   reference) and the aperture data, against the process RSS; the rest
   is the solver backends (cells with one are counted), the input data,
   the heap and the allocator.

   Two more switches keep the previous behaviour reachable:
   `sddp_options.release_after_alpha` (default `true`: each low-memory
   backend is released right after α registration instead of after the
   whole initialisation) and `sddp_options.free_solver_scratch` (default
   `true`: under `off`, the CPLEX / Gurobi / MindOpt copy-out getter
   buffers are freed after each forward solve and each iteration).

   Under `compress` the scale metadata of a cell (the column / row scale
   vectors, ~9 bytes per column and row) is bit-identical across the
   scenes of a phase.  `sddp_options.share_cell_scales` (default `true`)
   keeps one copy per phase, shared by its scenes: each cell restored
   during the α / state-link setup, after the post-initialisation sweep,
   right after each per-cell release of every pass (forward, simulation,
   aperture re-forward, async, backward, apertures) and after each
   iteration's release sweep hands its copy back to the shared one, so
   the scale metadata does not grow with the number of cells a pass has
   visited.  The hand-back runs on the thread that owns the cell, never
   inside `release_backend()`.  Before, each cell's first restore created a private copy
   that outlived the release, so the setup grew by
   `cells × 9 × (columns + rows)` bytes (tens of GB on a 5000-cell
   case).  A cell with cuts keeps private row scales (its row count
   differs from its siblings').  `false` restores one copy per cell.
   The setup itself restores at most one cell per concurrent scene task.

5. **Warm-start pre-padding**: forward-pass solution vectors are padded
   with zeros at save time so that `set_warm_start_solution()` can use a
   subspan instead of allocating a temporary vector every call.

6. **Monitor history cap**: the `SolverMonitor` background sampling
   thread caps its history at 7200 entries (~1 hour at 500ms), dropping
   the oldest 25% when full.

---

## 8. Relationship to PLP

The GTOpt SDDP solver draws on concepts from the PLP hydrothermal
scheduler [[5]](#ref5)[[6]](#ref6) — whose hydrothermal-coordination
method is summarised in §8.1 — the model now maintained by the
Chilean system operator ([CEN](https://www.coordinador.cl/operacion/documentos/modelacion-del-sen/modelos-para-la-planificacion-y-programacion-de-la-operacion/)):

| PLP concept | GTOpt equivalent |
|-------------|-----------------|
| SDDP forward/backward iteration | `SDDPMethod::forward_pass()` / `backward_pass()` |
| Elastic filter (`osi_lp_get_feasible_cut`) | `SDDPMethod::elastic_solve()` via `clone()` |
| LP cloning (`LPCont::get_lpi()`) | `LinearInterface::clone()` |
| `userstop` file | `sentinel_file` option in `SDDPOptions`, or SIGTERM / Ctrl-C (`signal_handling: graceful`, §4.8) |
| Cut file persistence | `save_cuts()` / `load_cuts()` in CSV format |
| `scloning` mode | Always-clone approach for elastic filter |
| Bound backpropagation from elastic filter | (REMOVED — see note below) |

PLP builds the feasibility cut on a temporary copy of the LP: it zeroes
the original objective, adds elastic slack variables, solves for
feasibility, extracts the dual ray and discards the copy.  GTOpt's
`elastic_solve()` follows the same pattern.

The `BackpropagateBounds` elastic filter mode (PLP-style direct bound
update from the elastic-clone solution values) was supported in early
versions of GTOpt but the implementation was deleted during the
forward-pass-installs-fcuts refactor.  The enum value was subsequently
removed; legacy `--set sddp_options.elastic_mode=backpropagate` calls
now silently fall back to the default mode (`chinneck`).  See §5.4
for the currently-supported modes.

### 8.1 Hydrothermal coordination with non-convex irrigation rules

The hydrothermal-coordination method behind PLP, and therefore behind the
gtopt SDDP solver, is described in Pereira-Bonvallet, Püschel-Løvengreen,
Matus and Moreno [[5]](#ref5).  The paper addresses the scheduling of a
hydrothermal system whose large reservoirs also serve agriculture, with
the prescribed water-sharing rules between the electricity and agriculture
sectors of the Chilean Central Interconnected System (SIC).

- **Problem.**  Minimise the expected electricity production cost while
  delivering the volumes of water the agreements assign to irrigation.
  Irrigation agreements such as Laja make the extraction rights depend on
  the stored volume (volume zones), so the feasible set is non-convex.
- **Method.**  A sub-optimal SDDP approach: the stochastic multi-stage
  problem is decomposed with Benders cuts (§2) while the non-convex
  rules are handled inside the convex SDDP framework.  The result is
  compared against a MILP formulation that captures the non-convexity
  exactly.
- **Findings.**  The SDDP-based approach yields feasible, near-optimal
  schedules whose cost is close to the MILP optimum.  The near-optimal
  policy, however, tends to keep lower stored volumes than the MILP
  optimum, which can reduce security of supply.

How the agreements map to gtopt elements (`VolumeRight`, `FlowRight`,
`RightBoundRule`, user constraints) is documented in the
[irrigation agreements modelling guide](../irrigation-agreements.md).
The paper's caveat on stored volumes is the reason to check reservoir
trajectories, not only the cost bounds, when an SDDP run includes
volume-dependent irrigation rules.

**Cut validity and the `bound_rule` warning.**  A `bound_rule` on the
`reservoir_volume` axis (FlowRight / VolumeRight, PLP's FijaLaja /
FijaMaule) is evaluated in `update_lp` at the stage-start volume and
written as a column bound.  That dependence on the state never enters
the Benders cuts, so under `method = sddp` or `cascade` the cuts are not
guaranteed valid: the lower bound can exceed the upper bound (a negative
gap) even in a deterministic run.  A 12-phase deterministic case with
step rules keyed to reservoir volume ended at a −21.7 % gap after 8
iterations, against +1.8 % (converging) without the rules.

`validate_planning` therefore emits ONE warning when the method is
`sddp` or `cascade` and such rules are active, with the count and the
first `sanity_options.max_offenders` names.  It never blocks the run:
Laja / Maule cases use these rules on purpose and their negative gaps
are expected.  Set `sanity_options.state_bound_rule_check = false` to
silence it (`enable = false` silences every sanity warning);
`gtopt_check_json` has the same check (`state_bound_rules`).

When a valid bound is required, replace the rule by state-linked linear
rows that the cuts see, e.g. a concave upper envelope of the (Laja)
rule as a PAMPL user constraint:

```text
flow_right('laja_riego').flow <= 570 + 0.25 * reservoir('ELTORO').eini;
```

A concave piecewise rule is the minimum of its segments, so one such row
per segment reproduces it exactly; a non-concave (step) rule can only be
over-approximated by its concave envelope.

A related study, Matus, Toro and Püschel-Løvengreen (ICSP 2016), adds
binary and linear security constraints to SDDP to model the Ralco
reservoir operation that avoids landslide events; see
[publications](../../PUBLICATIONS.md).

### 8.2 Cut-coefficient extraction: why we removed the `row_dual` mode

**Context.** Until 2026-04, `SDDPMethod` supported two ways of extracting
Benders-cut coefficients at the end of a backward solve:

1. **`reduced_cost` (kept, now the only mode)** — build the cut directly from
   the reduced costs of the *dependent columns* that implement the inter-phase
   state transition.  By strong duality, when a dependent column is fixed at
   the trial value `v̂ᵢ` of its source variable, the reduced cost at optimum
   equals the dual multiplier of that fixing constraint.  The cut is
   `α ≥ z* + Σ rcᵢ·(xᵢ − v̂ᵢ)`.

2. **`row_dual` (removed)** — explicitly add one coupling row per state
   variable to the phase LP (`xᵢ − dependentᵢ = 0`), solve, and read the
   row duals `πᵢ` to build `α ≥ z* + Σ πᵢ·(xᵢ − v̂ᵢ)`.  This mirrors the
   PLP implementation and the broader
   CEPEL family (PSR SDDP, NEWAVE, DECOMP, SUISHI).

**Why `row_dual` was removed.**

- **Mathematical redundancy.**  For an LP at optimum, the reduced cost of a
  column fixed to `v̂ᵢ` and the row dual of an equivalent fixing row are
  identical (both equal the Lagrange multiplier of the fixing constraint).
  The two modes produced cuts that differed only by floating-point noise.
  The equivalence is well-known — see Birge & Louveaux §5.1
  [[16]](#ref16), Shapiro §3 [[4]](#ref4), and Dowson §3.2 [[15]](#ref15).

- **Cost asymmetry.**  `row_dual` requires mutating the LP (adding one row
  per state variable before each solve and removing it after), which
  invalidates the solver's basis and warm-start caches and inflates the
  constraint matrix.  `reduced_cost` reads a value the solver already
  computes — it is strictly free after `resolve()`.

- **Literature survey.**  Modern SDDP implementations use the reduced-cost
  formulation exclusively:

  | Implementation | Cut coefficient source | Reference |
  |----------------|------------------------|-----------|
  | SDDP.jl (Dowson) | reduced cost of state-in columns | [[15]](#ref15) |
  | FAST / MSPPy | reduced cost | [[17]](#ref17) |
  | SDDiP (Zou, Ahmed, Sun) | reduced cost / Lagrangian | 2019 |
  | SINTEF EMPS | reduced cost | Wolfgang et al. 2009 |
  | Philpott & Guan analysis | reduced cost | [[7]](#ref7) |
  | Shapiro textbook derivation | reduced cost | [[4]](#ref4)[[16]](#ref16) |

  The `row_dual` formulation is a PLP/CEPEL dialect — it appears in the
  Brazilian operational-planning tool chain (PSR SDDP, NEWAVE, DECOMP,
  SUISHI, and the Chilean PLP derivative) because those codes predate
  modern LP solver APIs that expose reduced costs reliably on fixed
  columns.  It is not referenced in the peer-reviewed SDDP algorithmics
  literature outside that lineage.

- **Numerical behaviour.**  Both modes converge to the same lower bound on
  well-posed problems.  The former `SDDPMethod — reduced_cost and row_dual
  produce same objective` test (removed with this change) verified this
  empirically on a 2-phase linear planning problem.

- **PLP cut-file interoperability is preserved.**  The
  `boundary_cuts.csv` format generated by PLP stores only the final
  numeric coefficients `(πᵢ, α₀)` — it has no field identifying how they
  were computed.  By strong duality, PLP's `πᵢ` and GTOpt's `rcᵢ` are
  the same number at optimum, so the existing name-based loader in
  `source/sddp_cut_io.cpp` handles PLP-generated cut files unchanged.

**Consequences of the removal.**

- `SddpOptions::cut_coeff_mode`, the `CutCoeffMode` enum, the
  `build_benders_cut_from_row_duals()` / `propagate_trial_values_row_dual()`
  free functions, the `StateVarLink::coupling_row` field, and the
  `--sddp-cut-coeff-mode` CLI flag (plus JSON key and bash completion) are
  all gone.
- `PhaseStateInfo::forward_row_dual` is kept solely as a warm-start hint
  for the next backward solve; it is no longer consumed by cut
  construction.
- The `StateVariable` runtime slot holds `col_sol()` (trial value) and
  `reduced_cost()` (cut coefficient).  There is no `row_dual()` slot —
  the former `std::optional<double>` placeholder was dropped before the
  final removal because every downstream consumer would have needed a
  sentinel branch.

If a future requirement demands a PLP-verbatim dual path (e.g. for
bit-exact comparison with a running PLP instance during migration), the
cleanest reintroduction would be a standalone `plp_compat` reader in
`scripts/plp2gtopt` that converts PLP's solver logs to reduced-cost form
once, not a dual extraction mode inside the solver.

---

## 9. References

<a id="ref1"></a>
**[1]** J. F. Benders, "Partitioning procedures for solving mixed-variables
programming problems," *Numerische Mathematik*, vol. 4, pp. 238–252, 1962.
DOI: [10.1007/BF01386316](https://doi.org/10.1007/BF01386316)

<a id="ref2"></a>
**[2]** A. M. Geoffrion, "Generalized Benders decomposition," *Journal of
Optimization Theory and Applications*, vol. 10, no. 4, pp. 237–260, 1972.
DOI: [10.1007/BF00934810](https://doi.org/10.1007/BF00934810)

<a id="ref3"></a>
**[3]** M. V. F. Pereira and L. M. V. G. Pinto, "Multi-stage stochastic
optimization applied to energy planning," *Mathematical Programming*,
vol. 52, pp. 359–375, 1991.
DOI: [10.1007/BF01582895](https://doi.org/10.1007/BF01582895)

<a id="ref4"></a>
**[4]** A. Shapiro, "Analysis of stochastic dual dynamic programming method,"
*European Journal of Operational Research*, vol. 209, no. 1, pp. 63–72,
2011. DOI: [10.1016/j.ejor.2010.08.007](https://doi.org/10.1016/j.ejor.2010.08.007)

<a id="ref5"></a>
**[5]** E. Pereira-Bonvallet, S. Püschel-Løvengreen, M. Matus, and
R. Moreno, "Optimizing hydrothermal scheduling with non-convex irrigation
constraints: case on the Chilean electricity system," *Energy Procedia*,
vol. 87, pp. 132–140, 2016.
DOI: [10.1016/j.egypro.2015.12.342](https://doi.org/10.1016/j.egypro.2015.12.342)

<a id="ref6"></a>
**[6]** M. V. F. Pereira, "Optimal stochastic operations scheduling of
large hydroelectric systems," *International Journal of Electrical Power &
Energy Systems*, vol. 11, no. 3, pp. 161–169, 1989.
DOI: [10.1016/0142-0615(89)90025-2](https://doi.org/10.1016/0142-0615(89)90025-2)

<a id="ref7"></a>
**[7]** A. Philpott and Z. Guan, "On the convergence of stochastic dual
dynamic programming and related methods," *Operations Research Letters*,
vol. 36, no. 4, pp. 450–455, 2008.
DOI: [10.1016/j.orl.2008.01.013](https://doi.org/10.1016/j.orl.2008.01.013)

<a id="ref8"></a>
**[8]** V. L. de Matos, A. B. Philpott, and E. C. Finardi, "Improving the
performance of stochastic dual dynamic programming," *Journal of
Computational and Applied Mathematics*, vol. 290, pp. 196–208, 2015.
DOI: [10.1016/j.cam.2015.04.048](https://doi.org/10.1016/j.cam.2015.04.048)

<a id="ref9"></a>
**[9]** T. Homem-de-Mello, V. L. de Matos, and E. C. Finardi, "Sampling
strategies and stopping criteria for stochastic dual dynamic programming:
a case study in long-term hydrothermal scheduling," *Energy Systems*,
vol. 2, pp. 1–31, 2011.
DOI: [10.1007/s12667-011-0024-y](https://doi.org/10.1007/s12667-011-0024-y)

<a id="ref10"></a>
**[10]** B. Stott, J. Jardim, and O. Alsaç, "DC power flow revisited,"
*IEEE Transactions on Power Systems*, vol. 24, no. 3, pp. 1290–1300, 2009.
DOI: [10.1109/TPWRS.2009.2021235](https://doi.org/10.1109/TPWRS.2009.2021235)

<a id="ref11"></a>
**[11]** R. Romero and A. Monticelli, "A hierarchical decomposition approach
for transmission network expansion planning," *IEEE Transactions on Power
Systems*, vol. 9, no. 1, pp. 373–380, 1994.
DOI: [10.1109/59.317588](https://doi.org/10.1109/59.317588)

<a id="ref12"></a>
**[12]** S. Lumbreras and A. Ramos, "The new challenges to transmission
expansion planning. Survey of recent practice and literature review,"
*Electric Power Systems Research*, vol. 134, pp. 19–29, 2016.
DOI: [10.1016/j.epsr.2015.10.013](https://doi.org/10.1016/j.epsr.2015.10.013)

<a id="ref13"></a>
**[13]** J. Forrest and R. Lougee-Heimer, "CBC User Guide," in
*Emerging Theory, Methods, and Applications*, INFORMS, pp. 257–277, 2005.
DOI: [10.1287/educ.1053.0020](https://doi.org/10.1287/educ.1053.0020)

<a id="ref14"></a>
**[14]** M. P. Buitrago Villada, C. E. García Bujanda, E. Sierra Baeza, and
M. Matus, "Optimal Expansion and Reliable Renewable Energy Integration
in Long-Term Planning Using FESOP," *2022 IEEE Kansas Power and Energy
Conference (KPEC)*, pp. 1–6, 2022.
DOI: [10.1109/KPEC54747.2022.9814781](https://doi.org/10.1109/KPEC54747.2022.9814781).
Open access: [ResearchGate](https://www.researchgate.net/publication/358423681_Optimal_Expansion_and_Reliable_Renewable_Energy_Integration_in_Long-Term_Planning_Using_FESOP).

<a id="ref15"></a>
**[15]** O. Dowson and L. Kapelevich, "SDDP.jl: a Julia package for
stochastic dual dynamic programming," *INFORMS Journal on Computing*,
vol. 33, no. 1, pp. 27–33, 2021.
DOI: [10.1287/ijoc.2020.0987](https://doi.org/10.1287/ijoc.2020.0987)

<a id="ref16"></a>
**[16]** J. R. Birge and F. Louveaux, *Introduction to Stochastic
Programming*, 2nd ed. New York: Springer, 2011.
DOI: [10.1007/978-1-4614-0237-4](https://doi.org/10.1007/978-1-4614-0237-4)

<a id="ref17"></a>
**[17]** S. Rebennack, "Combining sampling-based and scenario-based
nested Benders decomposition methods: application to stochastic dual
dynamic programming," *Mathematical Programming*, vol. 156,
pp. 343–389, 2016.
DOI: [10.1007/s10107-015-0884-3](https://doi.org/10.1007/s10107-015-0884-3)

<a id="ref18"></a>
**[18]** V. Zverovich, C. I. Fabian, E. F. D. Ellison, and G. Mitra,
"A computational study of a solver system for processing two-stage
stochastic LPs with enhanced Benders decomposition," *Mathematical
Programming Computation*, vol. 4, pp. 211–238, 2012.
DOI: [10.1007/s12532-012-0038-z](https://doi.org/10.1007/s12532-012-0038-z)

<a id="ref19"></a>
**[19]** R. M. Van Slyke and R. Wets, "L-shaped linear programs with
applications to optimal control and stochastic programming," *SIAM
Journal on Applied Mathematics*, vol. 17, no. 4, pp. 638–663, 1969.
DOI: [10.1137/0117061](https://doi.org/10.1137/0117061)

---

## 10. Cascade Solver — Multi-Level Hybrid Solver

> For full cascade solver documentation, see
> [Cascade Method](cascade.md).

The **Cascade solver** (`method = "cascade"`) is a multi-level hybrid
algorithm that progressively refines the LP formulation and solver strategy
across a variable number of levels.  It accelerates convergence by starting
with a simplified network model (e.g. single bus, no Kirchhoff) and
gradually adding complexity, transferring solution information between
levels via optimality cuts.

### 10.1 Multi-Level Architecture

The cascade solver executes a sequence of **levels** defined in the
`cascade_options.level_array` array.  Each level has:

- **`name`** — human-readable identifier (for logging).
- **`model_options`** — LP construction overrides (`use_single_bus`,
  `use_kirchhoff`, `use_line_losses`, `kirchhoff_threshold`,
  `loss_segments`, `scale_objective`, `scale_theta`,
  `demand_fail_cost`, `reserve_fail_cost`).
  When present, a fresh `PlanningLP` is built.  When absent, the
  previous level's LP is reused.
- **`sddp_options`** — per-level solver settings (`max_iterations`,
  `min_iterations`, `apertures`, `convergence_tol`).  Absent fields
  inherit from the global `sddp_options`.
- **`transition`** — how to receive information from the previous level
  (optimality-cut inheritance).

**LP rebuild rule**: when `model_options` is present (even if all its
fields match the previous level), the LP is rebuilt from scratch.  When
absent, the previous level's LP and solver state are reused, allowing a
level to change only solver parameters (e.g. enable apertures) without
the cost of LP reconstruction.

**Named transfer**: optimality cuts use LP **column names**
(e.g. `Reservoir1_efin`) for cross-LP resolution.  This allows cuts
generated with one LP structure (e.g. single-bus) to be applied to a
different LP structure (e.g. multi-bus with Kirchhoff), as long as the
state-variable columns share the same names.

If the solver converges at any level, it returns immediately without
proceeding to subsequent levels.

### 10.2 Built-in Default Levels

When `cascade_options.level_array` is empty (or omitted), a built-in
4-level default is used:

| Level | Name | LP | Solver | Transition |
|-------|------|----|--------|------------|
| 0 | `uninodal_benders` | Single bus, no Kirchhoff, no losses | Benders only (no apertures) | -- |
| 1 | `transport_benders` | Multi-bus, no Kirchhoff, no losses | Benders only | Inherits optimality cuts from level 0 |
| 2 | `transport_sddp` | Reuses level 1 LP | SDDP with apertures | Inherits optimality cuts from level 1 |
| 3 | `full_sddp` | Kirchhoff + line losses | SDDP with apertures | Inherits optimality + feasibility cuts |

This default progression moves from a fast coarse approximation to the
full network model, transferring solution information at each step.

### 10.3 Level Configuration

Each level in `level_array` can contain three optional sub-objects.

#### `model_options` — LP Formulation

Controls how the LP is constructed for this level.  When present, a
fresh `PlanningLP` is built.  When absent, the previous level's LP is
reused.  Only set fields override the global `model_options`; absent
fields inherit from the global configuration.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `use_single_bus` | bool | `false` | Aggregate all buses into one |
| `use_kirchhoff` | bool | `true` | Enable DC power flow (voltage angles) |
| `use_line_losses` | bool | `false` | Model resistive line losses |
| `kirchhoff_threshold` | real | 0.0 | Min bus voltage [kV] for Kirchhoff |
| `loss_segments` | int | 1 | Piecewise-linear loss segments |
| `scale_objective` | real | 1000 | Divisor for objective coefficients (same default for every method; `1` = off) |
| `scale_theta` | real | auto | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians |
| `demand_fail_cost` | real | 1000 | Penalty for unserved demand [$/MWh] |
| `reserve_fail_cost` | real | 1000 | Penalty for unserved reserve [$/MWh] |

> **Note**: `annual_discount_rate` has moved to the `simulation`
> section.  For backward compatibility, it is still accepted in
> `model_options`.

#### `sddp_options` — Per-Level Solver Parameters

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `max_iterations` | int | from global `sddp_options` | Max training iterations for this level |
| `min_iterations` | int | from global `sddp_options` | Min iterations before convergence |
| `apertures` | array of UIDs | from global `sddp_options` | Aperture UIDs (empty = Benders only) |
| `convergence_tol` | real | from global `sddp_options` | Convergence tolerance |

#### `transition` — Transfer from Previous Level

Controls how information from the previous level is carried forward.
Level 0 has no transition (it is the starting point).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `inherit_optimality_cuts` | int | `0` | `0` = do not inherit; `-1` = inherit and keep forever; `N > 0` = inherit, then forget after N training iterations |

### 10.4 Configuration Example

Cascade options are set in their own `cascade_options` sub-object in the
JSON configuration (not inside `sddp_options`).  The global
`sddp_options` provide defaults that individual levels can override.

**2-level cascade** — uninodal warm-start followed by full network:

```json
{
  "options": {
    "method": "cascade",
    "model_options": {
      "use_kirchhoff": true,
      "demand_fail_cost": 5000
    },
    "sddp_options": {
      "max_iterations": 50,
      "convergence_tol": 0.001
    },
    "cascade_options": {
      "level_array": [
        {
          "name": "uninodal",
          "model_options": {
            "use_single_bus": true,
            "use_kirchhoff": false
          },
          "sddp_options": {
            "max_iterations": 15,
            "convergence_tol": 0.01
          }
        },
        {
          "name": "full_network",
          "model_options": {
            "use_single_bus": false,
            "use_kirchhoff": true
          },
          "sddp_options": {
            "max_iterations": 50,
            "convergence_tol": 0.001
          },
          "transition": {
            "inherit_optimality_cuts": true
          }
        }
      ]
    }
  }
}
```

**Reusing the LP** — a level without `model_options` reuses the
previous level's LP and solver state.  This is useful when you want
to change solver parameters (e.g. enable apertures) without rebuilding:

```json
{
  "options": {
    "method": "cascade",
    "sddp_options": {
      "max_iterations": 30,
      "convergence_tol": 0.01
    },
    "cascade_options": {
      "level_array": [
        {
          "name": "benders_warm_start",
          "model_options": {
            "use_single_bus": true,
            "use_kirchhoff": false
          },
          "sddp_options": {
            "max_iterations": 10
          }
        },
        {
          "name": "sddp_with_apertures",
          "sddp_options": {
            "max_iterations": 20,
            "apertures": [1, 2, 3]
          },
          "transition": {
            "inherit_optimality_cuts": true
          }
        }
      ]
    }
  }
}
```

To use the built-in 4-level default, simply omit `level_array` (or set
it to an empty array):

```json
{
  "options": {
    "method": "cascade",
    "sddp_options": {
      "max_iterations": 30,
      "convergence_tol": 0.01
    },
    "cascade_options": {}
  }
}
```

### 10.5 Iteration Budget

Each level has its own `max_iterations` budget (from its `sddp_options`
or from the global `sddp_options` default).  The global
`cascade_options.sddp_options.max_iterations` serves as the **global
iteration budget** across all levels.  Per-level
`sddp_options.max_iterations` controls iterations within each level.

If a level exhausts its budget without converging, the cascade proceeds
to the next level.  If the final level exhausts its budget, the solver
reports non-convergence.

---

## 11. See Also

- [Cascade Method](cascade.md) --- cascade (multi-level hybrid)
  solver documentation
- [Monolithic Method](monolithic.md) --- monolithic solver
  documentation (default solver, boundary cuts, solve timeout)
- [Mathematical Formulation](../formulation/mathematical-formulation.md) ---
  full LP/MIP formulation for GTOpt
- [Planning Guide](../planning-guide.md) --- worked examples and time
  structure concepts
- [Input Data Reference](../input-data.md) --- JSON/Parquet input format
  specification
- [Usage Guide](../usage.md) --- CLI reference including `--trace-log`
- [Contributing Guide](../../CONTRIBUTING.md) --- code style and testing guidelines
