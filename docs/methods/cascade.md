# Cascade Solver -- Multi-Level Hybrid SDDP in GTOpt

The methods and their validation are described in the gtopt paper,
M. Matus et al., engrXiv 2026, DOI
[10.31224/8872](https://doi.org/10.31224/8872); see
[publications](../../PUBLICATIONS.md) for the related papers.

## 1. Introduction

The **Cascade solver** (`method = "cascade"`) orchestrates multiple
SDDP/Benders decomposition levels, each with its own LP formulation and
solver configuration.  The key idea is to start with a simplified model
(e.g. uninodal/transport network) that converges quickly, then
progressively refine towards the full network model, warm-starting each
subsequent level with information from the previous one.

Each level internally runs an `SDDPMethod` instance (the same solver
documented in [SDDP Method](sddp.md)).  The cascade solver
adds an outer loop that manages LP construction, solver lifecycle, and
information transfer between levels.

### When to use the Cascade Solver

| Criterion | Plain SDDP | Cascade |
|-----------|-----------|---------|
| Network complexity | Single formulation | Graduated: uninodal -> transport -> full |
| Convergence speed | One level, all iterations | Faster via warm-start from simpler models |
| LP rebuild cost | One LP | Multiple LPs (amortized by fewer iterations) |
| Configuration effort | Minimal | Per-level settings required |

The cascade solver is most beneficial when:

- The full network model (Kirchhoff + line losses) takes many Benders
  iterations to converge.
- A simplified model (single bus) converges quickly and provides a good
  starting point for the full model.
- The problem has many phases, increasing the number of state variable
  links and thus the iterations needed for cut convergence.

### Architecture Overview

```mermaid
flowchart TD
    subgraph cascade["Cascade Solver"]
        direction TB
        L0["Level 0: Simplified LP<br/>(e.g. single-bus Benders)"]
        L1["Level 1: Full Network LP<br/>(e.g. Kirchhoff + losses)"]
        L2["Level 2: Refined<br/>(reuse LP, inherit cuts)"]

        L0 -->|"optimality cuts"| L1
        L1 -->|"Benders cuts"| L2
    end

    subgraph level["Each Level (SDDP)"]
        direction LR
        FW["Forward Pass<br/>(solve phases sequentially)"]
        BW["Backward Pass<br/>(generate Benders cuts)"]
        FW --> BW
        BW -->|"repeat until<br/>gap < ε"| FW
    end

    cascade --> level
```

---

## 2. Key Concepts

### 2.1 Levels

A cascade consists of an ordered sequence of **levels**, each defined in
the `cascade_options.level_array` array.  Each level specifies:

- **LP formulation** (`model_options`): network topology, Kirchhoff
  constraints, line losses, scaling.
- **Solver parameters** (`sddp_options`): iteration limits, apertures,
  convergence tolerance.
- **Transition rules** (`transition`): how to receive information from
  the previous level (optimality cuts).

### 2.2 LP Rebuild vs Reuse

When a level's `model_options` is **present**, a new `PlanningLP` is
built from scratch with the specified formulation.  When `model_options`
is **absent**, the previous level's LP and solver state are reused.
This distinction is important:

- **Rebuild** (model_options present): useful when the network topology
  changes (e.g. single bus -> multi-bus with Kirchhoff).  Column
  indices change, so cuts must be transferred via named resolution.
  The rebuilt LP takes `options.lp_matrix_options`, and an unset
  `equilibration_method` follows the level's own topology (`ruiz` for
  multi-bus Kirchhoff, `row_max` otherwise).
- **Reuse** (model_options absent): useful when only solver parameters
  change (e.g. enabling apertures for SDDP after a Benders warm-start).
  The solver state (cuts, basis) is preserved, avoiding rebuild cost.

### 2.3 Training Iterations and Simulation Pass

Each level runs up to N training iterations (forward + backward passes)
followed by 1 final simulation pass (forward-only).  The training
iterations generate Benders cuts and improve the lower bound; the
simulation pass evaluates the policy without adding cuts.

The `SDDPMethod` returns N+1 results: N training iterations + 1
simulation pass.  Only the N training iterations count towards the
global iteration budget.

### 2.4 Keyed Transfer

Cuts are serialized with a typed **state-variable key** per coefficient
— `(class, variable, uid)`, e.g. `(Reservoir, efin, 7)` or
`(Sddp, alpha, 1)` — never with a column index.  When a level rebuilds
the LP with a different formulation or a different (reduced) network,
column indices change (a 2-node LP has a handful of columns per block,
the full network thousands), and the loader resolves each key against
the new level's state-variable map.  No LP column names are needed.

A coefficient whose key does not exist in the new LP is dropped with a
warning (`coeff (...) not found in state variables`).  Reduced networks
must therefore keep every state element (reservoirs, batteries, other
storages) with its original `uid` — `gtopt-net reduce` does: it only
rewrites buses and lines and re-points components to their cluster bus.

### 2.5 Reduced Networks per Level

`CascadeLevel.system_file` points a level at a JSON file whose `system`
replaces the planning's system **for that level only** (its `options` and
`simulation` blocks are ignored; the level's `model_options` stay
authoritative).  The path is tried as given, then under
`options.input_directory`.  A level with `system_file` always builds a
fresh LP; a later level without `system_file` builds from the
**original** system again.

The level file's `system.user_constraint_file(s)` (PAMPL or JSON) are
loaded like the main case's, under the run's options (PAMPL limits): the
rules become user constraints of that level, and the run logs
`Cascade level <name>: loaded N user constraints from M PAMPL file(s)`.
A relative path is resolved against `options.input_directory` first (the
main-case rule), then against the directory of the level file, then as
given (CWD).  A missing or invalid file is an error, and so are files
that expand to zero constraints.  To run a level without the rules,
remove `user_constraint_files` from its file.  The same applies to the
SDDP `aperture_system_file` systems.  (Before this fix the level file's
PAMPL files were dropped silently.)

**Lazy base build** (`cascade_options.lazy_base_build`, default `true`).
Only level 0 can reuse the LP that `gtopt` builds from the full
`case.json` system before the cascade starts.  When level 0 has a
`system_file` (or is inactive), that base LP would be validated,
auto-scaled and built only to be discarded unsolved: on a 658-line
Chile-Peru case about 2.5 s, 3 GiB that stayed resident through the
whole cascade, plus the full system's build warnings (e.g. "global line
losses are off ... but 640 line(s) still get losses", built with level
0's lossless options).  With the lazy build gtopt keeps a cell-less
shell instead (log: `cascade: level 'L0' swaps in its own system_file
... — base LP build deferred`); every level builds its own LP and the
full system is built, validated and warned about once, at the first
level without `system_file`, with that level's options.

Two differences from the eager build, both in favour of the level's own
network: auto-scale values the user did not set (`scale_theta`,
`theta_max`, `scale_loss_link`) are computed per level
from the system that level solves instead of being inherited from the
full system, and `planning.json` in the output directory carries the
options as given (without those computed values).  The paths that read
the base LP before the solve keep the eager build: `--lp-only`,
`--lp-file`, LP fingerprints, the output certificate and the run
manifest.  `"lazy_base_build": false` restores the eager build.

The reduced systems are produced by `gtopt-net reduce`
(`scripts/gtopt_reduce_network`):

| Level shape | Command |
|-------------|---------|
| Zonal / country nodes | `gtopt-net reduce case.json --bus-group-regex '^(CL\|PE)_' -o L0.json` (or `--bus-groups groups.csv`) |
| X % of the buses | `gtopt-net reduce case.json --bus-ratio 0.3 --protect-constraint-lines -o L1.json` |
| Full network, exactly reduced (same optimum) | `gtopt-net exact-reduce case.json -o L2.json` ([rules](exact-network-reduction.md)) |

Each run also writes `<out>.busmap.csv`, `.linemap.csv`,
`.line_conversion.csv`, `.aggregator.csv` and `.reducer_config.json`;
`gtopt-net project-results` maps a reduced level's output back to the
original buses and lines (every original line is its reduced line times
the factor of `.line_conversion.csv`).

`--protect-line UID` keeps a line (e.g. an interconnector) intact in every
reduced level.  Parquet-stem line fields (`"tmax_ab": "<stem>"`) are
resolved relaxation-wise: a line is present if active in any stage, its
capacity is the maximum over the horizon, and a cluster bus is in service
whenever any member bus is.

Equivalent lines are written in per unit on a 100 MVA base with
`voltage = 10` (= √100): gtopt reads impedances only as `X/V²` and
`R/V²` (Kirchhoff, losses, scaling, the AC check), so these equal the
merged originals whatever their own convention (Ω at kV, p.u., PLEXOS).
The `10` is not a kV: the representative buses keep their real
`Bus.voltage`, and an equivalent with a transformer among its original
lines (`type: "transformer"`, a `tap_ratio` / `phase_shift_deg`, or end
buses more than 5 % apart in kV) is written with `type: "transformer"`,
so the input sanity check judges its X/R against `transformer_xr_max`
(300) instead of the line ceiling `line_xr_max` (100) — a transformer's R
is its copper loss only.  Equivalents carry no expansion or DLR fields,
the only `Line.voltage` uses that need a real kV.

Fixed bus groups (`--bus-group-regex` / `--bus-groups`) skip the
clustering: one bus per group (representative = smallest anchor uid in
the group, else smallest bus uid), lines inside a group vanish, lines
between groups are aggregated with their capacities summed (a single
link, e.g. an interconnector, keeps its capacity).

**Time-varying line data.**  With `--reduced-tag TAG` the per-line
schedules `Line/{active,reactance,resistance,voltage,tmax_ab,tmax_ba}.parquet`
are folded into new `Line/<field>_TAG.parquet` files for the
equivalents.  The fold follows how each equivalent was built, through
the local-simplify merges too: a series chain is active only when all
its lines are, its capacity is the minimum of its lines' capacities and
its X, R add; parallel lines are active when any is, their capacities
add over the active ones and X, R combine in parallel (loss-energy
preserving R).  Each line enters in the direction it runs along the
equivalent (its `tmax_ba` feeds the equivalent's `tmax_ab` when it is
written the other way), so `tmax_ab` and `tmax_ba` schedules are both
written when either is scheduled.  Missing data is an error, never a
zero: a stem with no column for the line, a stem other than the field
name, or a stage / block row the line's schedule does not cover.

**Validity of inherited cuts.**  A reduced level whose network is a
*relaxation* of the next level's — buses merged, inter-cluster
capacities summed, no Kirchhoff, no losses — has a cost-to-go
`Q_red(x) <= Q_full(x)` for every state `x`, so its Benders cuts are
valid lower bounds for the full network and can be inherited forever
(`inherit_optimality_cuts: -1`); the full level then converges to the
full-network optimum (pinned by `test_cascade_reduced_levels.cpp`).  A
reduced level **with** Kirchhoff on equivalent reactances, or with
losses on equivalent resistances, is not a relaxation in general: its
cuts can overestimate the full cost-to-go.  Inherit them with
`inherit_optimality_cuts: N > 0` (forget after N iterations) when an
exact final bound is required; with `-1` watch for a negative gap
(LB > UB) at the full level, the signature of an over-tight
inherited cut.

**Expansion cases.**  `gtopt-net reduce` gives every equivalent line a
new `uid` and writes only its impedance and `tmax`: line candidates
(`expcap`, `expmod`, `capmax`, costs, `replaces`) and tap ranges are
dropped.  A reduced level of a case with LINE expansion therefore has
no line-capacity state (its cuts carry no line information), and a
candidate of zero capacity becomes a line the level cannot build: the
level is then MORE constrained than the full network with that build,
not a relaxation, and its cuts can cut off the full optimum.  (In
general a cut coefficient whose key does not resolve in the next level
is dropped, which evaluates the cut at zero for that state; for a
capacity state that over-tightens the cut.)  For radial distribution feeders use
`opendss2gtopt.vad_cascade.prune_laterals` instead: it keeps the trunk
lines with their `uid` and candidates and moves the elements of the
pruned laterals to their trunk bus, an exact relaxation of a lossless
LinDistFlow case (see
[multi-year VAD](distribution-expansion.md#multi-year-vad-sddp-and-the-cascade)).

**Cuts of an earlier run: per-level `cuts_input_file`.**  Cuts saved
by an earlier full-network SDDP run of the same case are valid lower
bounds for the full final level, but not for a reduced level: there
they over-tighten the relaxation (LB above the level's own optimum).
Give the file to the full level only, through
`level_array[N].sddp_options.cuts_input_file`:

```json
"level_array": [
  {"name": "L0_zonal", "system_file": "L0.json",
   "sddp_options": {"max_iterations": 30}},
  {"name": "L1_full",
   "sddp_options": {"cuts_input_file": "prev_run/cuts/sddp_cuts.parquet"},
   "transition": {"inherit_optimality_cuts": -1}}
]
```

or on the command line
`--set cascade_options.level_array.1.sddp_options.cuts_input_file=prev_run/cuts/sddp_cuts.parquet`.

- The cascade loads the file itself, into that level only, after the
  inherited cuts.  No `--recover` is needed.  The path resolves like the
  base `cuts_input_file`: as given when absolute, else under
  `options.input_directory`.  The file goes through the same hot-start
  audit and splice (`integrity_options.hot_start_cut_*`).
- Both sets stay in the LP.  The file's cuts get iteration indices past
  every cut already in the level, so they never share a cut key or row
  label with the inherited cuts.  When the file's cuts already reach the
  level through inheritance, the file is not loaded again: an earlier
  level on the same `system_file` loaded the same path, and every
  transition since keeps its cuts (`inherit_optimality_cuts: -1`).  On a
  `--recover` resume the level's checkpoint already holds them, so they
  are not reloaded either.
- A state key of the file that does not resolve in the level's system
  follows the hot-start rule (`missing_key_mode = drop`).  The
  coefficient is dropped and the load prints the transfer warning with
  the counts and the first keys.  As for inherited cuts (Section 4.7),
  a dropped coefficient evaluates the cut at zero for that state.
- A missing file stops the cascade before level 0 solves:
  `cascade level_array[N]: sddp_options.cuts_input_file '...' not found`.
- `CascadeLevelStats.input_cuts` counts the installed cuts of the level
  file.
- With `inherit_optimality_cuts: N > 0`, the forget step removes
  exactly the inherited cuts, identified by cut key in every scene.  The
  level file's cuts and the level's own cuts stay.

**Scenes with several scenarios** cannot receive cuts from a file, because
the file does not name the scenario of a state.  A level that inherits cuts
(`inherit_optimality_cuts` or `inherit_feasibility_cuts` not 0) or that
names a `cuts_input_file` is then an error, found before the first level is
solved.  Use one scene per scenario, or set both options to 0: a cascade
without inherited cuts is valid.  A `--recover` resume ignores a checkpoint
of such a level with a warning.

**The base `sddp_options.cuts_input_file`** keeps its behaviour: the
SDDP hot start loads it under `--recover` (`recovery_mode >= cuts`), at
**every** level.  There are two exceptions:

- a level that sets its own `sddp_options.cuts_input_file` replaces it.
  `""` means no file at that level, which keeps a base file away from a
  reduced level.
- a level whose previous level loaded the same file, on the same
  `system_file`, through a `-1` transition, inherits those cuts and does
  not reload them.

A reduced level (`system_file` set) that would still receive the base
file logs a warning: the cuts may not be valid lower bounds there.

When the base file does reload at a level whose previous level also
loaded it (across a `system_file` change), the inherited copies of those
cuts carry the same cut keys as the ones the hot start just installed.
They are skipped, not installed twice, and counted in
`inherited.duplicates_skipped` of the level stats.  The kept copy is the
hot-start one, resolved against the level's own system.

### 2.6 Per-Level Outputs

By default only the last active level writes a solution; intermediate
levels skip their simulation pass.  With
`cascade_options.write_level_outputs: true` every intermediate active
level runs its simulation pass and writes a complete output set to
`<output_directory>/<level name>/`.  The directory name is the level
name made portable: every character outside letters, digits,
space and `- _ . + = , ; ( ) [ ] { } @ # ~ ! $ % & ' ^` becomes `_`
(`L0 "q"` writes to `L0 _q_/`), leading spaces and trailing dots /
spaces are dropped, a Windows device name (`CON`, `NUL`, `COM1`, ...)
gets a leading `_`, an empty result is `level_<index>`, and a name that
clashes with an earlier level's directory (ignoring case) gets
`_<index>` appended.  A name with a path separator, `.`, `..` or an
absolute path is still rejected.

| File / directory | Content |
|------------------|---------|
| `<Element>/…` | Per-element solution (Parquet/CSV, as `output_format`) |
| `solution.csv` | Per-(scene, phase) objective and status |
| `cuts/` | The level's cuts (also the `--recover` checkpoint) |
| `solver_status.json` | Copy of the solver status at the end of the level |
| `level_summary.json` | Iterations, bounds, gap, cuts, elapsed time, `system_file` |

The last active level keeps writing to `<output_directory>`, and
`<output_directory>/cascade_levels.csv` gets one row per finished level
(rewritten after every level).  For a reduced level, the busmap and line conversion
written next to its `system_file` project the level output back to the
original network (`gtopt-net project-results`).  Cost: one extra
forward (simulation) pass plus the write-out per intermediate level.

`run_gtopt` turns `write_level_outputs` on for a cascade (unless the
case or the gtopt arguments set it) and runs the output checks on every
level as soon as its `level_summary.json` appears, then on the final
output: negative LMPs, unserved demand, fictitious losses, battery and
hydro symptoms, LB / UB / gap per level.  Reports go to
`<output_directory>/checks/` (see [Output checks](../output-checks.md)).

### 2.7 Leaving Case Files Out of a Level

A case can be split into files: the main planning JSON, the fragments it
pulls in with `system.system_files`, and the PAMPL / JSON
`user_constraint_files` those name.  gtopt remembers which file every
element came from.  Two level fields use it:

| Field | Effect at this level |
|-------|----------------------|
| `exclude_files` | the LP is built **without** the elements of these files |
| `only_files` | the LP is built **only** with the elements of these files |

The filter is **level-scoped**: the next level starts again from the full
case (unless its own list says otherwise).  Each entry matches the
basename of a case file exactly or as a glob (`*` any run, `?` one
character, `[abc]` / `[a-z]` / `[!a]` a class): `laja.pampl`,
`laja_water_rights.json`, `*_water_rights.json`.  Rules:

- Both fields on one level is an error; an entry that matches no case
  file is an error (it lists the case files), so a typo never keeps
  everything silently.
- An element defined by several files (a PAMPL `param` re-declared with
  the same value in two files) is left out only when **every** one of
  them is excluded.  Elements that gtopt synthesises after loading
  (battery expansions, …) are always kept.
- **No dangling references.** After the filter, a kept element that still
  names a left-out one is an error that names both ends:
  `user_constraint_array 'g3_min' (kept, from agree.pampl) references
  'g3' via 'expression': generator_array 'g3' is only defined by the
  left-out file agree.json`.  JSON elements are checked on their string
  members (references by name), user constraints on the quoted element
  ids and the bare param / set / table names of their expressions.  A
  model meant to be dropped must therefore be **self-contained** in its
  files: references go from the optional files to the main case, never
  the reverse.
- A level with a list always builds its own LP (like `system_file`); on
  level 0 the base LP build is deferred (lazy base build, Section 2.5).
  It combines with `system_file`: the filter then acts on the swapped
  system (whose own fragments and PAMPL files are tagged the same way).
- `gtopt_state.json` keeps the file of every element (`element_origins`,
  written only when a level has a list), so a replay of the snapshot
  filters the same elements.  It is left out in confidential mode.
- No list: nothing changes (the LP is identical to a run without the
  feature).

The run logs, per level, what was left out:

```text
Cascade [warmup]: exclude_files laja_water_rights.json, laja.pampl, maule_water_rights.json, maule.pampl -> 214 element(s) left out of this level
Cascade [warmup]:   dropped laja.pampl: 61 user_constraint_array, 12 user_param_array
Cascade [warmup]:   dropped laja_water_rights.json: 18 flow_right_array, 4 volume_right_array
```

The use case is the irrigation agreements of the Chilean PLP cases:
`plp2gtopt --method cascade` writes each agreement as a self-contained
pair (`laja_water_rights.json` + `laja.pampl`, `maule_water_rights.json`
+ `maule.pampl`, see [Irrigation Agreements](../irrigation-agreements.md))
and gives every uninodal level (`use_single_bus` true, inherited like
any level option; in the default cascade the warm-up and uninodal
levels) an `exclude_files` with the pairs the case emits.  The network
levels, and always the last level, solve with the agreements
(`--no-cascade-exclude-agreements` keeps them on every level):

```json
"level_array": [
  {"uid": 1, "name": "warmup",
   "exclude_files": ["laja_water_rights.json", "laja.pampl",
                     "maule_water_rights.json", "maule.pampl"]},
  {"uid": 2, "name": "uninodal",
   "exclude_files": ["laja_water_rights.json", "laja.pampl",
                     "maule_water_rights.json", "maule.pampl"]},
  {"uid": 3, "name": "transport"}
]
```

Cuts and states of a level without the agreements stay usable by the
next level: the agreements only add constraints and state elements
(`VolumeRight` balances), so the inherited cuts — keyed on the reservoir
and storage states both levels share — remain lower bounds; the
agreement states simply start from their initial values.

---

## 3. Transfer Mechanism

The cascade solver transfers **optimality cuts** between levels.  This
is controlled via the `transition` sub-object on each level (except
level 0, which has no predecessor).

### 3.1 Cut Inheritance

When `inherit_optimality_cuts` is non-zero, the solver serializes all
stored optimality cuts from the previous level into a temporary Parquet
file keyed by state variable (Section 2.4), then loads them into the new
LP.  (Feasibility cuts are not carried across levels —
each level's forward pass regenerates them as needed.)

The transfer process:

1. At the end of the previous level (while its LP is still alive) the
   stored optimality cuts are serialized via `save_cuts_parquet()`, with
   one `(class, variable, uid)` key per coefficient.
2. The previous level's LP and solver are released.
3. At the next level, after the solver is initialized (so alpha
   variables exist), `load_cuts()` reads the file and resolves each key
   against the new level's state-variable map.
4. Coefficients whose key does not resolve are dropped with a warning.

**Dual threshold filtering** (the former `optimality_dual_threshold`
transition field) was removed: the main cell's row duals are stale for
cuts added after its last solve, so every inherited cut is transferred.

**Example: 6-phase system with cut inheritance**

```text
Level 0 [training]:   up to 15 iters, converges with N cuts
Level 1 [with_cuts]:  inherits N cuts -> converges in fewer iters
```

The 6-phase test case (`"Cascade 2-level with cut inheritance only
(6-phase)"`) demonstrates that level 1 converges in strictly fewer
iterations than level 0, and both levels reach the same optimal value.

### 3.2 Multi-Level Cut Cascade

A 3-level cascade can chain cut inheritance through progressively
refined LP formulations:

```text
Level 0 [benders]:  uninodal, fast convergence, rough solution
Level 1 [guided]:   full network, fresh LP from scratch
Level 2 [refined]:  same LP as level 1, inherits cuts -> faster
```

A representative pattern:

- Level 0 runs uninodal Benders (`use_single_bus=true`) for fast
  convergence.
- Level 1 builds a full network LP (`use_kirchhoff=true`) from scratch;
  the uninodal cuts are not transferred because the LP structure
  changed.
- Level 2 reuses level 1's LP (no `model_options`) and inherits
  optimality cuts, converging faster than level 1.

All three levels reach the same optimal value, and level 2 converges
in fewer iterations than level 1.

### 3.3 Fast deterministic L0

The first level of a long cascade only has to give the later levels a
starting set of cuts, so it can be a cheap **deterministic (nested)
Benders** on one hydrology:

```json
{
  "name": "uninodal",
  "model_options": {"use_single_bus": true},
  "sddp_options": {
    "num_apertures": 1,
    "aperture_quantile": 0.10,
    "forward_scenes": 1
  }
}
```

- `num_apertures = 1` with `aperture_quantile = q` keeps, per phase, the
  one aperture at exceedance probability q of the wettest → driest
  `Phase.apertures` list (`0.10` = P10, a wet but not extreme
  hydrology).  Without `aperture_quantile` the level keeps its
  `aperture_selection_mode` (`head` = P0, the wettest; the converters
  set `head` on L0).
- `forward_scenes = 1` builds the level with ONE scene active: the scene
  holding the source scenario of the first phase's selected aperture
  (else the first active scene).  Its forward pass draws from the
  selected apertures (`forward_sampling_mode = apertures` for this
  level), so the forward and the backward pass solve the same inflows:
  the level is deterministic and its bounds meet (LB = UB) at
  convergence.  When it is the last level, its simulation pass runs on
  the same selected-aperture hydrology: the simulation evaluates the
  model that was iterated, not the scene's own inflows.  The level always builds its own LP (the caller's base LP
  has every scene), so `lazy_base_build` defers the base build.
- **Transition.**  The next level installs every inherited cut of a
  `forward_scenes` level on **each** of its scenes (and stores each copy,
  so a later level inherits them too); `CascadeLevelStats.inherited.
  installed` counts the installed copies, `rows_read` the file rows.
  The single scene ran at probability 1 (scenario probabilities are
  renormalised over the active scenes), so each copy is rescaled to its
  scene's probability p: `α ≥ p · (rhs + g·x)`.
  The cuts stay subject to the usual checks (`inherit_cuts_lb_tol`,
  `inherit_cuts_lb_failed`).
- **Validity.**  The level relaxes only the network (uninodal); the
  hydrology is a real historical aperture.  Its cuts are valid for a
  later level whose backward set contains that aperture in every phase:
  with `head` (P0) this holds by construction for the `head` / `stride`
  selections of the later levels (both keep the wettest entry); with
  another quantile, include the L0 aperture in the later levels' sets
  or rely on the inheritance checks.
- **Order.**  Like `head` / `stride` / `tail`, the quantile reads each
  phase's wetness order: gtopt's own inflow-energy index over
  `Phase.apertures` (`sddp_options.aperture_order = "auto"`, default since
  1.5.0, for every case), or the list as written when `"given"` is set
  by hand.  `aperture_order_check` verifies a `"given"`
  order; it reports a quantile level under its `aperture_selection_mode`.
  See [SDDP: wetness order](sddp.md#aperture-wetness-order).

`plp2gtopt --cascade-l0-hydrology` writes this level: `p0` (default,
`head`), `pNN` (`aperture_quantile = NN/100`) or `legacy` (the pre-1.5
L0: `head`, every scene).

### 3.4 Line losses of a lossless level, served as demand

A line-loss model needs two flow variables (or tangent rows) per line
and block.  `transition.demand_loss_estimate = "previous_level"` gives a
level the network losses without any of them: the previous level runs
lossless, its line flows give the losses analytically, and this level
serves them as extra demand.

After the previous active level ends, and before this level's LP is
built, the cascade takes the flows of that level's last forward pass
(its simulation pass when it runs one) in every scene and computes

```text
loss_l,stb = R_l / V_l^2 * f_l,stb^2        [MW]   (R in ohm, V in kV)
eps_tb     = scale * sum_s p_s sum_l loss_l,stb
                   / sum_s p_s sum_d served_d,stb
```

`eps_tb` is added to the `Demand.lossfactor` of every demand of this
level: a demand withdraws `(1 + lossfactor_d + eps_tb) * load`.

- One factor per (stage, block), equal for all demands and all
  scenarios: `Demand.lossfactor` has no scenario axis.
- R, V and the per-unit base are those of the LP loss models
  ([formulation](../formulation/mathematical-formulation.md#losses-of-a-lossless-solution-served-as-demand)).
  A line without resistance uses `lossfactor * |f|` (DC link, converter
  station).  A line that states it has no losses (`use_line_losses =
  false`, `line_losses_mode = "none"`) and a lossless zero-impedance tie
  count 0.
- The columns and coefficients are recorded once, when the previous
  level's LP is built; each forward solve reads only the primal.  R, V,
  `lossfactor` and the per-unit base are input data (per stage or block)
  that nothing changes after the build: a dynamic line rating (`dlr`),
  `units_out`, apertures, forward sampling and profiles move limits and
  right-hand sides only.  A line or demand inactive in a stage has no
  column there and counts nothing.
- Battery-charge and pump loads get no factor and are not in the
  denominator.  A demand's own `lossfactor` is kept and the estimate
  added to it (the log gives the count).
- `demand_loss_scale` (default 1) multiplies the factor.  A reduced
  network has no internal lines, so its flows give fewer losses than the
  full network: calibrate the scale for such a level.
- A level with a loss model on any of its lines ignores the estimate
  with a WARNING (the losses would count twice).  With lines that carry
  their own `use_line_losses` / `line_losses_mode`, a lossless level needs
  `line_losses_override = true` next to `use_line_losses = false`.
- A single-bus previous level has no flows: WARNING, factor 0.
- **Loop flows of a transport level.**  Without Kirchhoff rows and
  without losses, a meshed network may circulate power around a loop up
  to the line limits at zero cost, and `R f^2` counts it.  A factor above
  10 % (before the scale) logs a WARNING; it is still used as computed,
  and smaller loop flows stay unnoticed.  Give the lines a small `tcost`
  (e.g. 0.01 $/MWh), which removes the free loops, or take the estimate
  from a level with `use_kirchhoff = true`, whose flows are unique.
- The option belongs to the level's `transition`, so it is never
  inherited (`model_options_inherit` does not touch it), and the factors
  are attached to this level's LP only: the next level starts from the
  case data again.  They do not appear in `planning.json`: an energy
  balance of the level's output must take them from the file below.
- The previous level may use another network (`system_file`); the levels
  share stages and blocks.
- Optimality cuts of a level with the estimate carry the cost of the
  estimated losses.  A later level that inherits them while its true
  losses are lower can start with LB above UB
  (`inherit_cuts_lb_tol` reports it).

The level logs the energy-weighted mean, the minimum and the maximum
factor in %, and writes `demand_loss_estimate_<level>.csv` in its output
directory: `stage, block, duration, probability, loss_mw, demand_mw,
scale, lossfactor` (expected MW over the scenarios).  The same table,
unscaled, is kept next to `cascade_progress.json`: `--recover` /
`--hot-start` at this level reads it and applies the current
`demand_loss_scale`; if it is missing the run stops with an error.

Transport, full network without losses, full network with losses:

```json
"level_array": [
  {"name": "transport",
   "model_options": {"use_kirchhoff": false, "use_line_losses": false}},
  {"name": "full",
   "model_options": {"use_kirchhoff": true, "use_line_losses": false},
   "transition": {"inherit_optimality_cuts": -1,
                  "demand_loss_estimate": "previous_level",
                  "demand_loss_scale": 1.0}},
  {"name": "lossy",
   "model_options": {"use_kirchhoff": true, "use_line_losses": true,
                     "line_losses_mode": "tangent_signed_flow"}}
]
```

---

## 4. Configuration Reference

### 4.1 JSON Schema Overview

Cascade options are set in their own `cascade_options` sub-object
within the top-level `options` object:

```json
{
  "options": {
    "method": "cascade",
    "sddp_options": { ... },
    "cascade_options": {
      "model_options": { ... },
      "sddp_options": { ... },
      "level_array": [ ... ]
    }
  }
}
```

The option resolution chain is:

1. **Base `sddp_options`** (top-level) -- provides defaults for all
   SDDP parameters (convergence_tol, elastic_penalty, etc.)
2. **`cascade_options.sddp_options`** -- overrides base for cascade
   levels; `max_iterations` here is the global iteration budget
3. **Per-level `sddp_options`** -- overrides cascade global for a
   specific level

### 4.2 CascadeOptions Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `model_options` | ModelOptions | (none) | Global model defaults for all levels |
| `sddp_options` | SddpOptions | (none) | Global SDDP defaults; `max_iterations` = global budget |
| `level_array` | array | `[]` | Array of CascadeLevel objects |
| `write_level_outputs` | bool | `false` | Write a full output set per intermediate level to `<output_directory>/<level name>/` (Section 2.6) |
| `model_options_inherit` | string | `"cumulative"` | Default for every level's `model_options_inherit` (Section 4.6) |
| `lazy_base_build` | bool | `true` | Do not build the full-system base LP when level 0 never reuses it (`system_file` or inactive); every level builds its own (Section 2.5) |

When `level_array` is empty, a single default level is created that
passes through all options, making the cascade solver equivalent to a
plain SDDP solver.

### 4.3 CascadeLevel Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `uid` | int | (auto) | Unique level identifier |
| `name` | string | `"level_N"` | Human-readable name (for logging) |
| `active` | bool | `true` | `false` skips the level entirely |
| `model_options` | ModelOptions | (absent) | LP formulation overrides; absent = reuse previous LP |
| `model_options_inherit` | string | from global | `"cumulative"`: merge `model_options` onto the previous level's effective options; `"base"`: onto the cascade base only (Section 4.6) |
| `system_file` | string | (absent) | JSON whose `system` replaces the network for this level (Section 2.5) |
| `aperture_system_file` | string | (absent) | Simplified system for this level's backward-pass apertures |
| `exclude_files` | array of string | `[]` | Case files (basename or glob) whose elements this level leaves out; exclusive with `only_files` (Section 2.7) |
| `only_files` | array of string | `[]` | Case files (basename or glob) whose elements are the only ones this level keeps; exclusive with `exclude_files` (Section 2.7) |
| `sddp_options` | CascadeLevelMethod | (absent) | Per-level solver parameters |
| `transition` | CascadeTransition | (absent) | Transfer rules from previous level |

### 4.4 CascadeLevelMethod Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `max_iterations` | int | from global; `500` at level 0 | Max training iterations for this level. When neither the level nor the global `sddp_options.max_iterations` budget sets a cap, level 0 (which builds the global lower bound from scratch) falls back to the `[sddp] max-iterations-level0` built-in default (500); later levels inherit the plain `[sddp] max-iterations` default (100). Any explicit cap wins |
| `min_iterations` | int | from global | Min iterations before convergence |
| `apertures` | array of UIDs | from global | Aperture UIDs; `[]` = pure Benders, absent = inherit |
| `num_apertures` | int | from global | Per-phase aperture count, picked from the phase's wetness order by `aperture_selection_mode` |
| `aperture_selection_mode` | string | `cascade_options.sddp_options`, else an explicitly set global value, else `strata` | `strata` (the default since 1.5.0, as for plain SDDP: N ranges around quantile points of the wetness order, each with its own probability as weight (never moved), represented by its median aperture and moved wetter only as needed, so the subset is never drier than the whole list and as close as possible to its energy; see [SDDP](sddp.md)), `stride` (N spread over the wetness order at `round(i·(M−1)/(N−1))`), `head` (the N wettest), `tail` (the N driest). A rule set by hand — on the level, in `cascade_options.sddp_options` or in the global `sddp_options` (mode or `aperture_quantile`) — wins over the `strata` default; an unset global rule does not. Setting it on a level drops an inherited `aperture_quantile` |
| `aperture_quantile` | number | from global | Quantile selection in [0, 1]: the N apertures nearest this exceedance probability (`0.10` = P10); replaces `aperture_selection_mode` (see [Planning options](../planning-options.md)) |
| `forward_scenes` | int | every scene | `1`: the level keeps ONE representative scene and its forward pass samples the selected apertures (`forward_sampling_mode = apertures` for the level). See [3.3 Fast deterministic L0](#33-fast-deterministic-l0). Other values are rejected |
| `aperture_chunk_mode` | string | from global | `per_scene`, `per_aperture` or `chunked` (see [SDDP, Aperture task grouping](sddp.md#aperture-task-grouping)) |
| `aperture_chunk_size` | int | from global | K apertures per task under `chunked` (legacy `-1` = `per_scene`) |
| `aperture_solve_mode` | string | from global | `cold`, `warm`, `reduced_cost`, `dual_shared`, `screened` |
| `aperture_screen_count` | int | from global | `screened` only: synthesised cuts re-solved exactly |
| `aperture_seed_basis` | bool | from global | Seed each iteration's first aperture from the previous basis |
| `aperture_infeasibility` | string | from global | `feasibility_cut` (alias `fcut`, default), `feasibility_cut_reforward` (alias `reforward`, PLP fasedual) or `drop` for proven-infeasible apertures (see [SDDP §4.4](sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility)) |
| `aperture_fcut_after_drops` | int | from global | Drops of an aperture before it switches to feasibility cuts on this level (counters restart at every level) |
| `aperture_fcut_sharing` | bool | from global | Install aperture feasibility cuts on every scene |
| `aperture_fcut_reduced_iterations` | int | from global | `feasibility_cut_reforward`: iterations of this level (0-based) with the reduced s-1..s re-forward window |
| `algorithm_switch_iteration` | int | from global | Mixed LP algorithm schedule of this level: the level's first N iterations use the configured algorithms, then both passes switch to `algorithm_after_switch` with a warm basis (counted from the level's first iteration; 0 = off; plp2gtopt emits 2 on every level (10 on the warm-up level until 2026-12-18); see [SDDP, Mixed algorithm schedule](sddp.md#mixed-algorithm-schedule)) |
| `algorithm_after_switch` | string | from global | LP algorithm after the switch on this level (`dual`, `primal`, `barrier`, `default`) |
| `shared_root_phase` | string | from global | Solve a deterministic phase 0 once for all scenes in this level's training forward passes (`off`, `auto`; see [SDDP, Shared Root Phase](sddp.md#461-shared-root-phase-shared_root_phase)) |
| `convergence_tol` | real | from global | Relative gap tolerance |
| `stationary_tol` | real | from global | ΔUB stationarity tolerance |
| `stationary_window` | int | from global | Stationarity look-back window |
| `stationary_bound` | string | from global | Signal the stationary stop watches: `ub_lb` (default), `ub_best_lb`, `ub_best`, `ub`, `lb`, `either`, `both`, `off` |
| `stationary_ub_best_filter` | string | from global | Best-UB eligibility filter: `none` (default) or `clean` (sddp.md §4.5) |
| `stationary_ub_best_max_gap` | number | from global | Largest effective gap of a best-UB eligible iteration under `clean` (default 0.10) |
| `stationary_window_scope` | string | from global | `cumulative` (default): the previous levels' seeded iterations count toward `stationary_window`; `level`: own iterations only |
| `stationary_lb_tol` | real | from global | LB tolerance of the `ub_lb` stationary stop (LB moderately stationary) |
| `stationary_stop_with_fcuts` | bool | from global | Accept this level's stationary stop on an iteration that built aperture feasibility cuts (default `true`; `false` = the cuts block it; see [SDDP §4.4](sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility)) |
| `elastic_mode` | string | from global | Elastic-filter mode of this level |
| `elastic_penalty` | real | from global | Elastic slack penalty of this level |
| `forward_solver_options` | SolverOptions | from global | Forward-pass solver options for this level, layered on `sddp_options.forward_solver_options`: the optional fields the level sets win (tolerances, `mip_gap`, `time_limit`, `scaling`, `barrier_solver`, `mip_lp_algorithm`, `mip_heuristic_effort`, `param_file`, …); `algorithm`, `threads` and `crossover` are not per-level. CLI: `--set cascade_options.level_array.N.sddp_options.forward_solver_options.barrier_solver=ipx` |
| `backward_solver_options` | SolverOptions | from global | Backward-pass counterpart of `forward_solver_options` |
| `cuts_input_file` | string | (absent) | Cut file loaded into this level only, after the inherited cuts, without `--recover`. When set, the base `sddp_options.cuts_input_file` is not used at this level; `""` = no file. See Section 2.5. CLI: `--set cascade_options.level_array.N.sddp_options.cuts_input_file=PATH` |

### 4.5 CascadeTransition Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `inherit_optimality_cuts` | int | `0` | `0` = do not inherit; `-1` = inherit and keep forever; `N > 0` = inherit, then forget after N training iterations |
| `inherit_cuts_missing_key` | string | `"skip_cut"` | Inherited cut with a state key `(class, var, uid)` that does not resolve in this level: `"skip_cut"` leaves the cut out (valid), `"drop"` drops the coefficient and keeps the cut (the behaviour before 2026-11; over-tightens a capacity cut), `"error"` fails the level (Section 4.7) |
| `inherit_cuts_key_match` | string | `"uid_or_name"` | `"uid_or_name"`: a key whose uid does not resolve is matched by the element name recorded in the cut file (a renumbered element keeps its cuts); `"uid"`: uid only (the behaviour before 2026-11) |
| `inherit_cuts_key_mismatch` | string | `"error"` | A key whose uid resolves to an element of ANOTHER name (a reused uid): `"error"` fails the level; `"warn"` re-resolves it by name |
| `inherit_cuts_state_map_file` | string | unset | CSV state map `x_prev = M · x_this` of the transition (Section 4.8); `gtopt-net reduce` writes `<out>.state_map.csv` |
| `inherit_cuts_max_loss` | real | `0.10` | Fraction of inherited cuts that may be lost before the transfer report is logged at ERROR level |
| `inherit_cuts_lb_tol` | real | `1e-4` | Inherited-bound check: after the level's first iteration, LB above UB by more than this (relative) is a WARNING; negative disables |
| `inherit_cuts_lb_failed` | string | `"warn"` | Action on a failed inherited-bound check: `"warn"` keeps the cuts and the level iterates on (its gap may be negative), `"purge"` drops the level's cuts and re-solves with its own cuts only; LB above UB never stops the cascade |
| `demand_loss_estimate` | string | `"none"` | `"previous_level"`: analytic line losses `R/V²·f²` of the previous level's flows, added to the loss factor of this level's demands ([Section 3.4](#34-line-losses-of-a-lossless-level-served-as-demand)). CLI: `--set cascade_options.level_array.N.transition.demand_loss_estimate=previous_level` |
| `demand_loss_scale` | real | `1.0` | Multiplier of that factor (>= 0), e.g. for the lines a reduced network removed |

The same fields, with the other cascade options, are listed in the
options reference: [Planning Options — CascadeOptions Fields](../planning-options.md#cascadeoptions-fields).

#### Cut Forgetting Semantics

When `inherit_optimality_cuts` is a positive integer N, the solver runs
in two phases:

1. **Phase 1** (up to N iterations): solve with inherited cuts plus
   self-generated cuts.  The per-level iteration cap is temporarily set
   to `min(N, remaining_budget)`.
2. **Phase 2** (remaining budget): delete all inherited cuts from the LP,
   then re-solve using only self-generated cuts.

This prevents over-reliance on potentially inaccurate cuts from a
simplified LP while still benefiting from the warm-start.

### 4.6 Level model options: cumulative or base

A level's `model_options` are merged onto the previous level's
**effective** options by default (`model_options_inherit =
"cumulative"`): an option set by an earlier level stays in force on
every later level that does not restate it.  A lossless level 0
(`line_losses_mode: "none"`) followed by a final level that sets only
`continuous_phases: "none"` therefore solves the final MIP lossless
too.  With `"base"` the level merges onto the cascade base
(the planning `model_options` plus `cascade_options.model_options`) and
ignores the earlier levels.

Cumulative stays the default, for compatibility.  The shipped cascades
(`plp2gtopt -M cascade` / `cascade-reduced`, `gtopt-daily`,
`pp2gtopt`, `ose2gtopt --method cascade`, `opendss2gtopt-vad-cascade`)
state `lossless` on every level: `true` on the relaxation levels
(`warmup`, `uninodal`, `transport`, `full_network_lossless`, the reduced
levels, `ose2gtopt`'s `reduced_transport`, the VAD `transport_lp` /
`*_lossless_lp`), the case's value (default `false`) on the final level
and on the levels that keep the line losses (`ose2gtopt`'s
`reduced_flowgates`, the VAD `ldf_lp`),
so the relaxations' `lossless = true` never carries into the lossy
final level.  `lossless = true` drops the fictitious electrical and
network losses (lines, battery and storage efficiencies and standing
losses, pumps, converters); water losses such as seepage stay.  In
cumulative mode the cascade logs one warning per level that names every
option it inherits from an earlier level's override, the level that set
it, and the base value:

```
Cascade [L1_mip]: model_options inherited from earlier levels
(model_options_inherit = cumulative): line_losses_mode="none"
(from L0_lossless, base unset).  Restate them on this level or set
model_options_inherit = base
```

A level's own `model_options_inherit` wins over the cascade-wide one.

### 4.7 Inherited cut transfer: keys, report and checks

An inherited cut `α ≥ a + Σ b_k · x_prev[k]` names its states by
`(class, var, uid)`.  The cut file also carries a fingerprint: the
element name behind every key, the scene and phase layout, the cut
space and `scale_objective`.  Each level resolves every coefficient in
this order:

1. **by uid** — the same element.  If the fingerprint names another
   element under that uid (a reused uid), the load fails
   (`inherit_cuts_key_mismatch = "error"`, default): the cut would act
   on the wrong element.  `"warn"` re-resolves it by name instead.
2. **by name** (`inherit_cuts_key_match = "uid_or_name"`, default) — a
   renumbered element keeps its cuts.
3. **through the state map** (`inherit_cuts_state_map_file`, Section
   4.8) — aggregated, split or merged elements.
4. otherwise **unmapped**: `inherit_cuts_missing_key` decides (below).

Multicut α columns are keyed by the writer's scene index; the loader
re-routes each by its scene uid, so a reordered scene array keeps every
cut on its own scene.  Coefficients and rhs are physical ($ and state
units), so a level with another `scale_objective` or other column
scales reads them exactly — no rescaling is needed, and a file that is
not in physical space is refused.

Every level that inherits cuts logs one transfer report when anything
was lost, re-resolved or re-routed:

```
Cascade [L1_full]: inherited-cut transfer (from ...)
    8 cut row(s) read, 8 installed, 0 LOST (0.0%: 0 skipped for
    unresolved keys, 0 unknown phase, 0 unknown scene)
    coefficients: 664 = 88 by uid + 576 by name + 0 through the state map
    + 0 UNMAPPED (0.0%)
```

When more than `inherit_cuts_max_loss` (10 %) of the cuts are lost
(unresolved keys, phases or scenes this level does not have), the block
is an ERROR: the level inherits almost nothing.  After the level's
first iteration the cascade checks that the inherited lower bound does
not exceed the upper bound (`inherit_cuts_lb_tol`); if it does, a
WARNING names the transition and how its coefficients were resolved.
`inherit_cuts_lb_failed` decides what happens then:
`warn` (default) keeps the cuts — the level iterates on and stops by
its own rule (UB best no longer improving), possibly with a negative
gap; the level's log line, the summary and `cascade_levels.csv` /
`level_summary.json` (`inherited_lb_check_failed`, `inherited_purged`)
report that LB ended above UB.  LB above UB is never an error: it
never stops the cascade, never marks the solution invalid and never
suppresses the output.  `purge` removes the inherited cuts
and every cut built on them in the first iteration(s) and re-solves the
level with its own cuts only (a forget pass, `inherit_optimality_cuts
= N`, acts at its forget point instead).
Foreign boundary cuts (a `boundary_cuts_file` from another system) are
the known exception: their negative gap is expected.  Every
plp2gtopt case loads the PLP boundary cuts through
`system.future_cost_array`, so a small LB > UB on a plp cascade level is
this effect, not a transfer error.  Example (a run of the 4-level
default, before `full_network_lossless` split the terminal
level): a 23-year PLP case, first
12 stages, 1 hydrology, default 4-level plp2gtopt cascade: every
inherited coefficient resolves by identity (66 cuts / 484 coefficients
into L1, 99 / 749 into L2, 132 into L3, none lost or unmapped), and L1
`uninodal` ends at gap −0.07 % from the boundary cuts.  The counts are
also written to the level's `level_summary.json` (`inherited_cuts`) and
to `cascade_levels.csv` (`inherited_installed`, `inherited_lost`,
`inherited_coeffs_unmapped`, `inherited_lb_check_failed`).

`transition.inherit_cuts_missing_key` decides what happens to a cut
with an unmapped coefficient:

- `"skip_cut"` (default): leave out every cut with an unmapped key.
  A subset of valid cuts is still valid, so the lower bound stays a
  bound.
- `"drop"` (the behaviour before 2026-11): drop the coefficient and
  keep the cut.  The cut is then evaluated as if that state were zero.
  For a state whose cost-to-go decreases as it grows (installed
  capacity, stored energy), this is not a relaxation: the bound
  over-tightens and can exceed the optimum.
- `"error"`: fail the level, naming the keys (for production
  cascades that must not lose a coefficient).

The non-cascade cut loaders (`cuts_input_file`, `--recover` hot start)
use the same resolution and report, with `"drop"` for unmapped keys as
before.

Why cuts become incompatible between levels:

| Cause | Effect | Handling |
|-------|--------|----------|
| `gtopt-net reduce` aggregates lines into corridors with fresh uids (original max + 100001) | corridor keys unresolved in the full level | Σ state map (`<out>.state_map.csv`) |
| levels with different element sets (single-bus, pruned feeder, reduced candidate list) | fine → coarse: keys of removed states unresolved; coarse → fine: nothing lost (no coefficient on the new states) | report; `skip_cut` |
| levels with different phases | whole rows dropped | counted as lost, reported |
| uid reused by a different element | silent wrong coefficient before 2026-11 | fingerprint name check: error |
| multicut α keyed by scene index | cut on the wrong scene's α before 2026-11 when scenes reorder | re-routed by scene uid |
| scenes that differ | rows dropped | counted as lost, reported |
| `scale_objective` / column scales differ | none: cuts are physical | `cut_space` check |
| costs, discounting or penalties differ, or the earlier level is not a relaxation | cut not a lower bound | inherited-bound check (LB > UB) |

Example: IEEE 123, 5 years, a lossless LP level 0 on the pruned feeder
with every line renumbered (same names), then the full MIP level
(2 MIP iterations).  The 8 inherited cuts reference 576 line
coefficients whose uids do not resolve.  With uid-only matching and
`"drop"` the MIP level's lower bound is 16.62 M, 11 % above the
monolithic optimum (14.96 M): the bound is wrong, and the gap is
negative.  With `"skip_cut"` the 8 cuts are left out and the bound is
14.94 M, but the first MIP iteration starts from a 78.9 % gap.  With
name matching (default) all 8 cuts transfer (664 coefficients: 88 by
uid, 576 by name, none unmapped): the first iteration starts from a
1.3 % gap, the bound after 2 iterations is 14.94 M (valid, below the
14.96 M optimum).

### 4.8 State maps between levels

When a level models a state differently — an aggregated corridor, a
split candidate, merged storages — give its transition a state map, a
CSV file with one row per term of `x_prev[from] = Σ coeff · x_this[to]`:

```
from_class,from_var,from_uid,to_class,to_var,to_uid,coeff
Line,*,100001,Line,*,12,1.0
Line,*,100001,Line,*,15,1.0
```

A `*` var maps every variable of the element onto the same variable of
each target.  Substituting the map turns an inherited cut
`α ≥ a + bᵀ x_prev` into `α ≥ a + (Mᵀ b)ᵀ x_this`; the rhs is unchanged.
A coefficient is mapped only when every term of its row resolves.

Validity: the mapped cut is a lower bound of this level's cost-to-go
when `V_prev(M·x) ≤ V_this(x)` for every state `x` of this level.

- identity: exact when both levels model the element the same way,
  valid when the earlier level is a relaxation (lossless, transport, LP
  relaxation, pruned feeder).
- sum (`x_coarse = Σ x_fine`: a corridor of summed capacity, merged
  storages): valid when the coarse level is a relaxation for the summed
  state (it can carry every flow its members can, at no higher cost).
  An equivalent-reactance DC corridor is not guaranteed to be one.
- split and other maps: valid only under the same condition; gtopt
  counts mapped coefficients separately so they can be audited.

Cuts never transfer validly from a finer level to a relaxation of it.
`gtopt-net reduce` writes the Σ rows of its inter-cluster corridors and
parallel merges; series merges (capacity = minimum, not sum) get none,
so their coefficients stay unmapped.

```mermaid
flowchart LR
    A["Inherit cuts<br/>from Level ℓ-1"] --> B["Phase 1:<br/>Solve with inherited<br/>+ self-generated cuts<br/>(up to N iters)"]
    B --> C["Delete inherited cuts"]
    C --> D["Phase 2:<br/>Solve with only<br/>self-generated cuts<br/>(remaining budget)"]
```

### 4.9 ModelOptions Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `use_single_bus` | bool | `false` | Collapse network to a single bus (copper-plate) |
| `use_kirchhoff` | bool | `true` | Enable DC Kirchhoff voltage-law constraints |
| `use_line_losses` | bool | `false` | Model resistive line losses |
| `kirchhoff_threshold` | real | 0.0 | Min bus voltage [kV] for Kirchhoff |
| `loss_segments` | int | 1 | Piecewise-linear segments for quadratic losses |
| `scale_objective` | real | 1000 | Divisor for objective coefficients |
| `scale_theta` | real | auto | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians |
| `demand_fail_cost` | real | 1000 | Penalty for unserved demand [$/MWh] |
| `reserve_fail_cost` | real | 1000 | Penalty for unserved reserve [$/MWh] |

> **Note**: `annual_discount_rate` has moved to the `simulation`
> section.  For backward compatibility, it is still accepted in
> `model_options`.

See also [Input Data Reference](../input-data.md) for the full JSON input
specification.

---

## 5. Examples

### 5.1 Cut Inheritance (2-Level)

Two levels on the same full-network LP.  Level 0 trains cuts from
scratch; level 1 inherits those cuts and converges faster.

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
          "name": "training",
          "model_options": {
            "use_single_bus": false,
            "use_kirchhoff": true
          },
          "sddp_options": {
            "max_iterations": 15,
            "apertures": []
          }
        },
        {
          "name": "with_cuts",
          "model_options": {
            "use_single_bus": false,
            "use_kirchhoff": true
          },
          "sddp_options": {
            "max_iterations": 20,
            "apertures": []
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

**What happens:**

- Level 0 runs up to 15 Benders iterations on the full network,
  generating cuts until convergence.
- Level 1 builds a fresh LP (same formulation) and loads all cuts
  from level 0 via named CSV transfer.  It converges in fewer
  iterations because the inherited cuts provide a warm-started
  lower bound approximation.
- Both levels reach the same optimal value.

### 5.2 Multi-Level Cut Cascade (3-Level)

A full cascade from uninodal Benders through full network to refined
convergence with inherited cuts.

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
          "name": "benders",
          "model_options": {
            "use_single_bus": true
          },
          "sddp_options": {
            "max_iterations": 15,
            "apertures": [],
            "convergence_tol": 0.01
          }
        },
        {
          "name": "guided",
          "model_options": {
            "use_single_bus": false,
            "use_kirchhoff": true
          },
          "sddp_options": {
            "max_iterations": 20,
            "apertures": [],
            "convergence_tol": 0.01
          }
        },
        {
          "name": "refined",
          "sddp_options": {
            "max_iterations": 20,
            "apertures": [],
            "convergence_tol": 0.01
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

**What happens:**

1. **Level 0 (benders)**: uninodal Benders converges quickly, producing
   a rough solution and cuts for the simplified LP.
2. **Level 1 (guided)**: builds a full network LP (Kirchhoff enabled)
   from scratch without inheriting cuts (since the LP structure changed,
   the uninodal cuts would not be useful).
3. **Level 2 (refined)**: reuses level 1's LP (no `model_options`),
   inherits all optimality cuts from level 1.  Converges faster than
   level 1 because the cuts provide a warm-started lower bound.

Note that level 2 omits `model_options`, so it reuses level 1's LP
and solver state.  This avoids rebuilding the LP and preserves the
solver's internal basis.

### 5.3 LP Reuse (Benders -> SDDP)

A 2-level cascade where the second level reuses the LP but switches
from Benders to SDDP with apertures:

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
            "max_iterations": 10,
            "apertures": []
          }
        },
        {
          "name": "sddp_with_apertures",
          "sddp_options": {
            "max_iterations": 20,
            "apertures": [1, 2, 3]
          },
          "transition": {
            "inherit_optimality_cuts": -1
          }
        }
      ]
    }
  }
}
```

Level 1 omits `model_options`, so it reuses level 0's LP.  The solver
state (cuts, basis) is preserved, and only the solver parameters
change (apertures enabled, higher iteration limit).

---

## 6. Simulation Mode

When a level uses `max_iterations = 0`, it runs only the simulation
pass (a single forward pass without cut generation).  This is useful
for policy evaluation with inherited cuts from a previous level:

```json
{
  "name": "evaluate_policy",
  "sddp_options": {
    "max_iterations": 0
  },
  "transition": {
    "inherit_optimality_cuts": true
  }
}
```

In this mode:

- No training iterations are executed.
- The forward pass uses inherited cuts for future cost approximation.
- Convergence status is inherited from the last training iteration
  of the previous level.
- No new cuts are generated or saved.

---

## 7. Implementation Notes

### 7.1 CascadePlanningMethod Class

The `CascadePlanningMethod` class (defined in `cascade_method.hpp`,
implemented in `cascade_method.cpp`) inherits from `PlanningMethod`
and implements the `solve()` interface.

Key members:

| Member | Description |
|--------|-------------|
| `m_base_opts_` | Base SDDPOptions from global configuration |
| `m_cascade_opts_` | CascadeOptions with level definitions |
| `m_all_results_` | Concatenated iteration results from all levels |
| `m_level_stats_` | Per-level statistics (after solve) |
| `m_owned_lps_` | Owned PlanningLPs built for levels with `model_options` |

### 7.2 LP Lifecycle

When a level specifies `model_options`, the solver clones the base
`Planning` data, applies the model option overrides, and constructs a
new `PlanningLP`.  The new LP is owned by the cascade solver via
`m_owned_lps_` (a vector of `unique_ptr<PlanningLP>`).

The caller's `PlanningLP` is reused only by level 0.  When level 0
cannot reuse it (`system_file`, inactive) and `lazy_base_build` is on,
`build_solve_and_output()` passes a `PlanningLP::DeferCells` shell
(planning, options and simulation, no cells, no system validation); the
final level's LP becomes its write-out delegate as usual.

LP names are automatically enabled (`use_lp_names >= 1`) for all
cascade-built LPs, even if the user's configuration does not request
them.  This is required for named cut transfer.

### 7.3 Iteration Budget

The cascade solver supports two levels of iteration control:

- **Per-level budget**: `CascadeLevelMethod::max_iterations` limits
  training iterations within a single level.
- **Global budget**: `CascadeOptions::sddp_options::max_iterations`
  limits the total training iterations across all levels.

The effective per-level limit is
`min(per_level_max, remaining_global_budget)`.  When the global budget
is exhausted, the cascade stops regardless of which level is active.

> **Level-0 default**: when neither the level nor the
> global budget sets a cap, level 0 falls back to the
> `[sddp] max-iterations-level0` built-in default (**500**) instead of
> the plain `max-iterations` default (100) — level 0 builds the global
> lower bound from scratch, while later levels inherit a converged
> envelope from their predecessor.  Any explicit cap (per-level or the
> global budget) wins; a level-0 checkpoint written before this default
> sees a changed `max_iterations` fingerprint and the level is
> re-entered for further training (`reenter_changed_levels`, the
> default).

### 7.4 Level Statistics

After solving, `level_stats()` returns a vector of
`CascadeLevelStats`, one per level:

| Field | Description |
|-------|-------------|
| `name` | Level name |
| `iterations` | Training iterations (excludes simulation pass) |
| `lower_bound` | Final lower bound |
| `upper_bound` | Final upper bound |
| `gap` | Final relative gap |
| `converged` | Whether convergence tolerance was met |
| `elapsed_s` | Wall-clock time for this level |
| `cuts_added` | Total cuts added across all iterations |

### 7.5 Convergence Behavior

- If a level converges at an intermediate position, the cascade
  **continues to the next level** (to refine with a better LP
  formulation).
- If the **final** level converges, the solver returns immediately.
- If the global iteration budget is exhausted, the solver stops and
  reports non-convergence.
- The overall convergence flag is taken from the last iteration
  result across all levels.

Each level inherits the full convergence machinery from the SDDP solver,
including the **stationary-gap secondary criterion** (see
[SDDP_SOLVER.md §4.5](sddp.md#45-convergence-check)).  Per-level
`sddp_options` can set `stationary_tol`, `stationary_window` and
`stationary_bound` to enable secondary convergence detection at that
level — useful when simplified models converge to a non-zero gap
plateau, or when the UB keeps moving without getting lower
(`stationary_bound = ub_lb`, the default: the current UB has stalled
and the LB is moderately stationary; the UB-LB gap is not a criterion).  With `stationary_window_scope = cumulative` (the
default) a level counts the last iterations of the previous levels
toward its `stationary_window` minimum, so a level that inherits a
stable policy can stop after fewer than `stationary_window` iterations
of its own (`min_iterations` still applies);
`stationary_window_scope = level` requires `stationary_window`
iterations of the level's own (see
[SDDP_SOLVER.md §4.5](sddp.md#45-convergence-check)).

```mermaid
flowchart TD
    Start([Start Cascade]) --> L["Level ℓ = 0"]
    L --> Solve["Run SDDP for Level ℓ<br/>(up to min(per_level_max, remaining_budget))"]
    Solve --> Conv{"Level ℓ<br/>converged?"}
    Conv -->|Yes| Last{"Is ℓ the<br/>last level?"}
    Conv -->|No| Budget{"Global budget<br/>exhausted?"}
    Last -->|Yes| Done([Return: converged])
    Last -->|No| Next["ℓ = ℓ + 1<br/>Transfer cuts"]
    Next --> Solve
    Budget -->|Yes| Stop([Return: non-converged])
    Budget -->|No| Next2["ℓ = ℓ + 1<br/>Transfer cuts"]
    Next2 --> Solve
```

### 7.6 Cut Save Policy

Intermediate levels save cuts every iteration (`save_per_iteration =
true`) to `<cut dir>/<level name>/` — or `<output>/<level name>/cuts/`
under `write_level_outputs` — so `--recover` can resume inside a level.
The last level uses the base `save_per_iteration` setting and path.

### 7.7 Stop Requests and Resume

`cascade_progress.json` (next to the level cut directories) marks each
level `done` or `in_progress`.  A level is `done` when it converged or
reached its `max_iterations` (or the global budget).  A level cut short
by a stop request (SIGTERM / SIGINT / SIGHUP, the sentinel or API stop
file) stays `in_progress` with the iterations done so far in `iters`;
the cascade does not start the next level, and the log gives the real
reason (`stopped — stop requested (SIGTERM) after 4 of 8 iteration(s)`).

`--recover` / `--hot-start` resumes at the first level that is not
`done`.  That level reloads its own per-iteration cuts, and the
iterations it already did count against its cap: a level stopped after
4 of `max_iterations = 8` runs 4 more, not 8 (log: `resuming after 4
iteration(s) already in the checkpoint, 4 of max_iterations=8 left`).
A plain (non-cascade) SDDP hot start still runs `max_iterations` more.

---

## 8. References

<a id="cref1"></a>
**[1]** R. Romero and A. Monticelli, "A hierarchical decomposition
approach for transmission network expansion planning,"
*IEEE Transactions on Power Systems*, vol. 9, no. 1, pp. 373–380, 1994.
DOI: [10.1109/59.317588](https://doi.org/10.1109/59.317588)

<a id="cref2"></a>
**[2]** A. M. Geoffrion, "Generalized Benders decomposition," *Journal
of Optimization Theory and Applications*, vol. 10, no. 4,
pp. 237--260, 1972.
DOI: [10.1007/BF00934810](https://doi.org/10.1007/BF00934810)

<a id="cref3"></a>
**[3]** S. Rebennack, "Combining sampling-based and scenario-based
nested Benders decomposition methods: application to stochastic dual
dynamic programming," *Mathematical Programming*, vol. 156,
pp. 343--389, 2016.
DOI: [10.1007/s10107-015-0884-3](https://doi.org/10.1007/s10107-015-0884-3)

<a id="cref4"></a>
**[4]** V. Zverovich, C. I. Fabian, E. F. D. Ellison, and G. Mitra,
"A computational study of a solver system for processing two-stage
stochastic LPs with enhanced Benders decomposition," *Mathematical
Programming Computation*, vol. 4, pp. 211--238, 2012.
DOI: [10.1007/s12532-012-0038-z](https://doi.org/10.1007/s12532-012-0038-z)

<a id="cref5"></a>
**[5]** J. R. Birge and F. Louveaux, *Introduction to Stochastic
Programming*, 2nd ed. New York: Springer, 2011.
DOI: [10.1007/978-1-4614-0237-4](https://doi.org/10.1007/978-1-4614-0237-4)

<a id="cref6"></a>
**[6]** M. V. F. Pereira and L. M. V. G. Pinto, "Multi-stage
stochastic optimization applied to energy planning," *Mathematical
Programming*, vol. 52, pp. 359--375, 1991.
DOI: [10.1007/BF01582895](https://doi.org/10.1007/BF01582895)

<a id="cref7"></a>
**[7]** O. Dowson and L. Kapelevich, "SDDP.jl: a Julia package for
stochastic dual dynamic programming," *INFORMS Journal on Computing*,
vol. 33, no. 1, pp. 27--33, 2021.
DOI: [10.1287/ijoc.2020.0987](https://doi.org/10.1287/ijoc.2020.0987)

<a id="cref8"></a>
**[8]** J. Forrest and R. Lougee-Heimer, "CBC User Guide," in
*Emerging Theory, Methods, and Applications*, INFORMS, pp. 257--277,
2005.
DOI: [10.1287/educ.1053.0020](https://doi.org/10.1287/educ.1053.0020)

<a id="cref9"></a>
**[9]** S. Lumbreras and A. Ramos, "The new challenges to transmission
expansion planning. Survey of recent practice and literature review,"
*Electric Power Systems Research*, vol. 134, pp. 19--29, 2016.
DOI: [10.1016/j.epsr.2015.10.013](https://doi.org/10.1016/j.epsr.2015.10.013)

<a id="cref10"></a>
**[10]** M. P. Buitrago Villada, C. E. García Bujanda, E. Sierra Baeza, and
M. Matus, "Optimal Expansion and Reliable Renewable Energy Integration
in Long-Term Planning Using FESOP," *2022 IEEE Kansas Power and Energy
Conference (KPEC)*, pp. 1–6, 2022.
DOI: [10.1109/KPEC54747.2022.9814781](https://doi.org/10.1109/KPEC54747.2022.9814781).
Open access: [ResearchGate](https://www.researchgate.net/publication/358423681_Optimal_Expansion_and_Reliable_Renewable_Energy_Integration_in_Long-Term_Planning_Using_FESOP).

---

## 9. See Also

- [SDDP Method](sddp.md) -- base SDDP solver documentation,
  including convergence theory, cut types, elastic filter, and
  configuration reference
- [Monolithic Method](monolithic.md) -- monolithic solver
  documentation
- [Input Data Reference](../input-data.md) -- JSON/Parquet input format
  specification (includes `cascade_options` reference)
- [Mathematical Formulation](../formulation/mathematical-formulation.md)
  -- full LP/MIP formulation
- [Planning Guide](../planning-guide.md) -- worked examples and
  time structure concepts
