# User-Defined Constraints — Syntax Reference

GTOpt supports **user-defined linear constraints** that are added directly
to the LP formulation. Constraints are expressed in an AMPL-inspired syntax
that references power system elements and their LP variables, with optional
domain restrictions over scenarios, stages, and blocks.

**Warning: user constraints can break the LP.**  A user row can bring
numerical problems (coefficients of very different size, mixed units),
singularity or degeneracy (rows that repeat or depend on the built-in
balances) and infeasibility.  Before adding one:

1. write it in physical units and let gtopt scale the columns;
2. prefer an inequality, and never restate a balance the model has;
3. make it soft with a `penalty` in the range of the other costs;
4. test on a small case and check the `LP_QUALITY` lines and kappa.

See
[User constraints in LP numerics](methods/lp-numerics.md#68-user-constraints)
for the reasons and a real incident.

---

## Table of Contents

1. [Quick Start](#1-quick-start)
2. [Syntax Overview](#2-syntax-overview)
3. [Element Types and Attributes](#3-element-types-and-attributes)
4. [Element Identification](#4-element-identification)
5. [Aggregation with sum()](#5-aggregation-with-sum)
6. [Domain Specifications](#6-domain-specifications)
7. [Comments](#7-comments)
8. [Examples](#8-examples)
9. [External Constraint Files](#9-external-constraint-files)
10. [Formal Grammar (BNF)](#10-formal-grammar-bnf)
11. [Error Diagnostics](#11-error-diagnostics)
12. [Constraint Directives](#12-constraint-directives)
13. [Comparison with AMPL](#13-comparison-with-ampl)
14. [Best Practices](#14-best-practices)
15. [See Also](#15-see-also)

---

## 1. Quick Start

Add a `user_constraint_array` to the `system` section of your JSON case file:

```json
{
  "system": {
    "bus_array": [...],
    "generator_array": [...],
    "user_constraint_array": [
      {
        "uid": 1,
        "name": "gen_pair_limit",
        "expression": "generator('G1').generation + generator('G2').generation <= 300"
      }
    ]
  }
}
```

This adds a constraint to the LP: the sum of generation from G1 and G2
must not exceed 300 MW in every scenario, stage, and block.

---

## 2. Syntax Overview

A constraint expression has three parts:

```text
<linear_expression> <operator> <rhs> [, for(<domain>)]
```

| Part | Description | Example |
|------|-------------|---------|
| Linear expression | Sum of `coefficient * element.attribute` terms | `2 * generator('G1').generation - demand('D1').load` |
| Operator | Comparison: `<=`, `>=`, or `=` | `<=` |
| RHS | Right-hand side: number or another linear expression | `300` |
| Domain (optional) | Index restriction: `for(stage in ..., block in ...)` | `for(stage in {1,2,3}, block in 1..24)` |

### Arithmetic and operator precedence

Linear expressions support the standard arithmetic operators with
C/Python-style precedence (highest to lowest):

| Precedence | Operators | Associativity | Notes |
|------------|-----------|---------------|-------|
| 1 (tightest) | `(` `)` | — | Grouping subexpressions |
| 2 | unary `-`, unary `+` | right | `-(a - b)` distributes the sign |
| 3 | `*`, `/` | left | Division is by numeric constants only |
| 4 (loosest) | binary `+`, `-` | left | Term addition/subtraction |

**Parentheses** let you factor out a shared coefficient or divisor:

<!-- pampl-check: lines -->
```text
2 * (generator('G1').generation + generator('G2').generation) <= 300
(generator('G1').generation + generator('G2').generation) / 4 <= 25
```

**Constant folding.** Any subexpression that contains only numeric
literals is folded at parse time, so `(2 + 3) * x`, `2 * 3 * x` and
`6/2 * x` all resolve to a coefficient of `5`, `6`, and `3`
respectively.

**Params are coefficients.** A named param (scalar, monthly or
stage-indexed, see [PAMPL format](#pampl-format)) is data, never a decision
variable. Each param is resolved per stage when the LP is built, so a param
may multiply a variable, another param, or a parenthesised sum, on either
side and in any order:

<!-- pampl-check: lines -->
```text
generator('G1').generation >= a * b                  # param x param
a * generator('G1').generation <= 100                # param x variable
generator('G1').generation * a <= 100                # variable x param
a * b * generator('G1').generation <= 100            # param x param x variable
(a + 2) * generator('G1').generation <= 100          # distributes: a*x + 2*x
a * (generator('G1').generation - generator('G2').generation) <= 100
generator('G1').generation <= pct_elec * seasonal    # monthly param: this stage's month
waterway('W').flow >= a + k_dry * flow('F').flow     # k_dry monthly: k_dry[stage month]
waterway('W').flow >= a + k_dry[month] * flow('F').flow
k_dry * block.duration * waterway('W').flow <= 100   # param x duration x variable
```

On a stage whose calendar month is July, `k_dry * flow('F').flow` is the
flow column with coefficient `k_dry[7]`; the next stage reads its own
month's entry. A param also multiplies a wrapper (`a * sum(...)`,
`a * abs(...)`, `a * max(...)`, `a * sum{b in stage} ...`).

**Element parameters are coefficients too.** An element attribute that
is a registered parameter, not an LP variable (`generator('G1').gcost`,
`generator('G1').heat_rate`, `operating_map('m').ratio_2`, ...), may
multiply a variable on either side and in any order. It is read per
scenario, stage and block like a bare parameter term, so a scheduled
value gives each block its own coefficient:

<!-- pampl-check: lines -->
```text
generator('G1').gcost * generator('G1').generation <= 1000     # param x variable
generator('G1').generation * generator('G1').gcost <= 1000     # variable x param
2 * generator('G1').gcost * generator('G1').gcost * generator('G1').generation <= 1000
```

The parser cannot tell an element parameter from an element variable
(both are `class('id').attr`), so it accepts a product of single element
references and the LP build classifies each one: at most one factor of a
product may be an LP variable (or a `prev(...)` / `state(...)` lag), all
the others must be registered parameters. Two variables fail the LP build
with `user_constraint '<name>': non-linear product: ...`, naming both
references. An attribute that is both a parameter and an LP variable
(`lng_terminal('T').delivery`) counts as the variable.

**Linearity is enforced.** A product is linear when at most one factor
contains a decision variable. The parser rejects, with
`Non-linear product: ...`:

- A product of two variable-bearing expressions that are not both single
  element references: `(generator('G1').generation + 1) *
  (generator('G2').generation + 1)` is an error. The scalars `options.X`,
  `system.X` and `stage.X` count as variable-bearing here; write the
  number or a named param instead. The only scalar that may multiply a
  variable is `block.duration`. A product of single element references
  (`generator('G1').generation * generator('G2').generation`,
  `a * generator('G1').generation * line('L1').flow`) parses and is
  rejected by the LP build when two factors are variables (see "Element
  parameters are coefficients too" above).
- `block.duration * block.duration`, and a per-block profile `[...]` times
  another profile or times a sum of several terms.
- Division by a variable or by a parameter:
  `generator('G1').generation / generator('G2').generation` and
  `generator('G1').generation / a` are errors. Division by zero is also
  rejected at parse time.

<!-- pampl-check: rejected -->
```text
(generator('G1').generation + 1) * (generator('G2').generation + 1) <= 100
stage.month * generator('G1').generation <= 100
block.duration * block.duration * generator('G1').generation <= 100
[1, 2] * [3, 4] * generator('G1').generation <= 100
[1, 2] * (generator('G1').generation + generator('G2').generation) <= 100
generator('G1').generation / generator('G2').generation <= 100
generator('G1').generation / a <= 100
generator('G1').generation / (2 - 2) <= 100
```

At least one side of every `*` must be free of decision variables (numbers,
params, element parameters and `[...]` profiles only). Every `/` divisor must collapse to a
nonzero numeric constant.

### Range constraints

Range constraints bound an expression from both sides:

<!-- pampl-check: lines -->
```text
100 <= generator('G1').generation <= 500
```

This creates a single LP row with both lower and upper bounds.

### Nonlinear shortcuts (auto-linearized)

The parser accepts three convex nonlinear shortcuts and lowers them
into plain LP rows behind the scenes. You can use them in any
single-sided constraint; `abs`, `max` and `min` are rejected inside a
range constraint (parse error), `if ... then ... else` is linear and is
allowed there. Arguments may be arbitrary linear expressions.

#### `abs(expr)` — absolute value

<!-- pampl-check: lines -->
```text
abs(generator('G1').generation - 50) <= 50
```

is lowered as:

```text
t >= 0
generator('G1').generation - 50 - t <= 0
-(generator('G1').generation - 50) - t <= 0
+ t          -- replaces abs(...) in the original row
```

**Convexity rules.** `c · abs(x)` must appear on the convex side:
`c > 0` with `<=`, or `c < 0` with `>=`. Any other combination (e.g.
`abs(x) >= k`) is non-convex and is rejected with a diagnostic at LP
construction time. Nested `abs(abs(...))` is rejected at parse time.

#### `max(e1, e2, ...)` and `min(e1, e2, ...)`

<!-- pampl-check: lines -->
```text
max(generator('G1').generation, generator('G2').generation) <= 80
min(generator('G1').generation, generator('G2').generation) >= 5
```

are lowered into one free auxiliary variable `t` plus one row per
argument:

```text
-- max(...) <=  : t - t bounds free, arg_i - t <= 0  ∀ i
-- min(...) >=  : same shape with t - arg_i <= 0
```

The outer coefficient is preserved, so
`-3 * max(a, b) >= k` rewrites to the equivalent convex `<=` form.
At least two arguments are required. A `max`/`min` on the wrong side
of the inequality is non-convex and is rejected with a diagnostic.

If every argument is a constant, the expression is folded at parse
time (`max(3, 7)` → `7`).

#### `if cond then A else B` — data-only conditional

<!-- pampl-check: blocks -->
```text
if stage = 1 then (generator('G1').generation)
             else (generator('G1').generation * 0.5)
    <= 60
```

The condition is evaluated **per domain instance** at LP-construction
time against the loop coordinates — `scenario`, `stage`, and `block`
— so only one of the two branches is emitted into the LP row for
each (scenario, stage, block). The condition never produces an LP
variable; it is pure data.

Supported atoms:

| Form | Meaning |
|------|---------|
| `stage = 2` | Stage UID equality |
| `stage != 2` | Inequality |
| `stage in {1, 2, 3}` | Set membership (integers and `a..b` ranges) |
| `block > 12` | `<`, `<=`, `>`, `>=` on integer UIDs |
| `stage in chronological` | Kind of stage; also `typical_period` and `load_blocks` (section 6) |

Multiple atoms can be joined with `and` / `&&`:

```text
if stage = 1 and block in {1..12} then ... else ... <= 60
```

The `else` branch is optional; an omitted `else` means the LP row
contains only the constant RHS when the condition is false.

### Time-coupling: `prev()` and `block.duration`

Two constructs let a per-block constraint reference time, which together make
it possible to write a storage/reservoir balance entirely in user-constraint
text (see [Example 23](#example-23--a-reservoir-modeled-in-user-constraint-text)).

**`prev(<element_ref>)`** — the lagged value of an element attribute at the
**previous chronological block**:

```text
prev(decision_variable('vol').value)   -- vol at the block before this one
```

- At block `b > 0` of a stage it resolves to block `b − 1` (the stage must
  set `"chronological": true`).
- At the **first block** of a stage it resolves to the cross-stage / cross-phase
  **incoming** value — for a `block_state` decision variable that is the
  previous stage's end-of-stage value (or the `initial_value` on the very first
  stage). This is what carries a reservoir's storage across stages and, under
  `method=sddp`, across phases.
- `prev(...)` may not be nested and takes a single element reference (no `sum`,
  no numeric argument).

**`<attr>_prev`** (e.g. `generator('G').generation_prev`) is the lagged column
of an ordinary LP attribute:

- inside a chronological stage: the same attribute at block `b − 1`;
- at the first block of a stage whose previous stage is in the **same phase**
  (same LP) and chronological: the previous stage's **last** block. This is
  `model_options.prev_stage_link = "stage"` (default); `"none"` restores the
  legacy constant 0 at every stage start after the first;
- at the first block of a **periodic** stage (`Stage.periodic`: a typical
  day / week repeated in a cycle, at least 2 blocks) under
  `model_options.prev_stage_link = "period"`: the **last** block of the same
  stage — the period wraps (also at the horizon start and at a later-phase
  start, where no initial value or 0 is used);
- at the first block of the **horizon** (no previous stage): the constant
  `initial_<attr>` when the element defines it — `Generator.initial_generation`
  for `generation_prev` (PLEXOS *Initial Generation*) — folded into the row,
  so `gen − gen_prev ≤ 60` with `initial_generation: 80` reads `gen ≤ 140`;
  otherwise 0;
- at the first block of a **later phase**: no value by default — the plain
  attribute carries no cross-phase state, so a row with a `_prev` term is
  **not emitted** at that block (no ramp coupling across the boundary), and
  the horizon initial value is never reused there. With
  `model_options.prev_stage_link = "phase"` the term instead chains to the
  previous phase's terminal value (see below).

**`_prev` across a phase boundary.** Each phase is its own LP, and an ordinary
attribute such as `generation` is not an SDDP state variable, so at the first
block of phase 2, 3, … `x_prev` has no value unless chaining is requested.
Under the default `prev_stage_link = "stage"` the boundary is **free**: a row
with a `_prev` term is not emitted at that block, so neither a ramp-up nor a
ramp-down row couples the two phases there, and the native `Commitment` ramp
rows (C4/C5) are not written at a later-phase start either (`initial_power`
applies at the horizon start only).  Earlier builds read the constant 0
there: a ramp row `gen − gen_prev ≤ R` became `gen ≤ R`, and with
`pmin > R` the phase LP was infeasible (found by a CPLEX IIS
of a CEN PCP validation case: the `pangueramp_constraint` row with
`generation_prev` forced to 0). The LP build logs one WARN per affected
constraint:

```text
user_constraint 'PANGUEramp': 3 `_prev` term(s) at the first block of a later
phase have no previous-block value …
```

Single-phase runs (`monolithic` with one phase, the usual PCP / unit-commitment
setup) are not affected. To keep the ramp across the boundary, use
`prev_stage_link = "phase"` (below), put the ramp-coupled horizon in one
phase, or model the coupled quantity as a `block_state` `decision_variable`,
whose `prev(...)` *is* carried across phases.

*Cross-phase chaining — `model_options.prev_stage_link = "phase"`.* The
design proposed for this limitation is implemented behind that opt-in value
(every chained attribute adds one SDDP cut dimension, hence the option):

1. Before the cells build, every user-constraint expression is scanned and the
   `(class, element, attribute)` triples referenced as `<attr>_prev` are
   recorded (the `_prev`-stripped base attribute; `prev(...)`-wrapped refs are
   excluded — those already resolve to a `block_state` `value_in`).
2. In the producing phase, the attribute's column at the **last block of the
   last stage that carries one** is registered as a cross-phase state
   *source* (`StateVariable` keyed by scenario / terminal stage / class /
   element / attribute) — exactly as `block_state` decision variables and
   reservoir volumes already are. Elements with no column at the phase tail
   (inactive or zero-capacity there) register nothing.
3. In the consuming phase, the `_prev` term resolves to an incoming column
   `<attr>_in`, created **fixed at 0** and
   linked to the source as a state *target* via the standard deferred state
   link. The monolithic / cascade sequential solve pins it to the producing
   column's value before the consuming LP solves; the SDDP forward pass does
   the same per trial state, and the backward pass prices it like any other
   state. When the link has no producer, the column stays 0 and the build
   logs the commissioning WARN.
4. The horizon start is untouched: it still reads `initial_<attr>` under
   `"phase"`, and the first stage of a later phase never re-applies it.

The chained boundary behaves exactly like an ordinary stage boundary: a
multi-phase run dispatches as if the phases were one continuous horizon.

**`block.duration`** — a singleton scalar giving the **current block's
duration Δt (hours)**. Unlike `stage.duration` (the whole-stage total), it
varies block to block, so it converts a per-block **rate** (power, flow) into
the **energy / volume** it contributes over the block:

```text
generator('g').generation * block.duration   -- MWh drawn over the block
```

> **Duration trap.** A per-block term is a *rate*, not an energy: `generator('g').generation`
> is power (MW), and GTOpt does **not** auto-multiply it by Δt. A storage
> balance written without `* block.duration` is only correct when every block
> is exactly 1 hour long. For multi-hour blocks you **must** write the explicit
> `* block.duration` factor — this mirrors the native reservoir, whose energy
> balance scales each flow column by the block duration. (`block.duration` is
> the only singleton scalar allowed to multiply a variable; named params
> may multiply variables too, see "Params are coefficients" above.)

### State variables: `state()`

`state(<element_ref>)` asserts that the wrapped reference is a cross-phase
**state** column (a `DecisionVariable` with `"state": true` / `"block_state":
true`). It is a typing hint that documents intent and is checked during
resolution; it does not change the LP value.

### Decision variables: `scope` and where a column is visible

A `DecisionVariable` (`decision_variable('X').value`) gets one LP column per
cell of its `scope`. A user constraint of any scope may reference it; every
row resolves to the column of the cell that contains the row's
(scenario, stage, block):

| DV `scope` | Columns | Visible from |
|------------|---------|--------------|
| `block` (default) | one per (scenario, stage, block) | that block only |
| `stage` | one per (scenario, stage) | every block of that stage, same scenario |
| `phase` | one per (scene, phase) LP | every block, stage and scenario of the phase |
| `global` | one per (scene, phase) LP | every block, stage and scenario of the phase |
| `block: N` selector | one, on block `N` of each (scenario, stage) | block `N` only |

So `x <= decision_variable('g').value` written as an ordinary per-block
constraint with a `global` `g` bounds `x` on every block by the same single
column: the cell column is built before any block or stage row.

**Variables bundled in a `UserModel`.** `decision_variable('X')` resolves a
variable declared in a `UserModel`'s `variable_array` exactly like a
standalone one, from the model's own constraints **and** from any standalone
user constraint (top-level `user_constraint_array` or PAMPL file). The
bundled columns are built before the first standalone constraint of each
(scenario, stage), so the order of the arrays does not matter. A bundled
variable is inactive where its own `active` (or, when it has none, the
model's) says so; there its terms are an implicit 0, like any inactive
element.

**Non-anticipative (here-and-now) decisions.** A `phase`/`global` column is
shared by *all scenarios of a scene*, so it cannot adapt to the scenario: it
is a first-stage decision in the stochastic-programming sense. Put the
scenarios in one scene (the default when `scene_array` is omitted) and give
the decision `scope: "global"` — no `nonanticipative` flag is needed. When
the scenarios are split into several scenes (e.g. one scene per hydrology),
add `"nonanticipative": true` (see *Nonanticipative across scenes* below). A
`stage` (or `block`) column is per scenario (wait-and-see). A probability-
weighted cost (`cost_type: "energy"` / `"power"`) on a shared column is
weighted by the scene's total probability, not one scenario's.

**Limits of a "global" column.**

- *Across scenes*: each scene is a separate LP, so each scene has its own
  copy. Non-anticipativity holds within a scene, but not across scenes —
  unless the variable sets `"nonanticipative": true` (below).
- *Across phases* (SDDP, cascade, multi-phase monolithic): each phase LP has
  its own copy, and gtopt chains them so a `global` variable is still ONE
  value for the whole horizon. Without an explicit `state`, a `global`
  variable in a run with more than one phase is carried as an **implicit
  state variable** (`"state": true, "link": true`): phase *p*'s copy is
  linked to phase *p−1*'s, the forward pass pins it to the first phase's
  value (equality coupling), and SDDP carries it in every cut like a
  reservoir volume. Its `cost` (and `obj_constant`) is charged **once**, in
  the first phase. An explicit `"state": true` keeps the user's own
  state + link (cost charged per phase LP, as for any state column). An
  explicit `"state": false` opts out: each phase gets an independent copy
  and a warning is logged — say `scope: "phase"` to request per-phase copies
  without the warning. The FutureCost user α (`use_user_alpha` +
  `user_alpha_uid`) is exempt: its per-phase copy is the per-phase
  cost-to-go. The same rule applies to the variables bundled in a
  `UserModel`.

  Method notes: under SDDP the first-phase decision sees the later phases
  through the cuts, so the converged bound equals the single-LP monolithic
  optimum. Multi-phase *monolithic* solves the phases in sequence without
  cuts, so the first phase decides myopically (later phases still share
  its value).

**Example — an LNG cargo calendar decided once.** The number of cargoes
(or a delivery schedule) must be fixed before the weather and hydrology
are known and cannot be revised later in the horizon:

```json
"decision_variable_array": [
  { "uid": 1, "name": "cargo", "lower_bound": 0, "upper_bound": 100,
    "cost": 1.0, "scope": "global" }
],
"user_constraint_array": [
  { "uid": 1, "name": "lng_cap",
    "expression":
      "generator('lng').generation <= decision_variable('cargo').value" }
]
```

With all hydrology scenarios in one scene, `cargo` is shared by every
scenario (non-anticipative) and, through the implicit state, by every
phase: one here-and-now decision that SDDP optimises against the
expected cost of all scenarios and phases.

**Nonanticipative across scenes (`"nonanticipative": true`).** A `global`
variable with this flag is ONE value for every scene: a here-and-now
decision taken before the scene (the hydrology, …) is known. gtopt then
builds the active scenes as **one extensive-form LP per phase**: the scenes
are folded into a single LP scene whose scenarios are the union of theirs.
Each scenario keeps its own data, probability and state columns
(reservoirs, batteries, …), so the dispatch still adapts per scenario; only
the variable is a single shared column. A probability-weighted cost
(`cost_type: "energy"`) uses the total probability mass and is charged
once; a `raw` cost is charged once at face value (the anticipative run
charges it once per scene). One INFO line names the merged scenes:
`nonanticipative decision variable(s) 'cargo': scenes [1 'wet', 2 'dry']
merged into one LP scene (uid 1, 2 scenarios) — one shared value across
them`.

```json
"scene_array": [
  { "uid": 1, "name": "wet", "first_scenario": 0, "count_scenario": 1 },
  { "uid": 2, "name": "dry", "first_scenario": 1, "count_scenario": 1 }
],
"decision_variable_array": [
  { "uid": 1, "name": "cargo", "lower_bound": 0, "upper_bound": 100,
    "cost": 50.0, "cost_type": "energy", "scope": "global",
    "nonanticipative": true }
]
```

What changes with the merge:

- *Everything scene-level is shared.* Every other `phase`/`global`
  variable and the capacity-expansion columns (one per scene LP) also
  become one column across the merged scenes, i.e. nonanticipative too.
- *Output.* Element results still come out per original scene
  (`scene=<uid>` partition / `_s<uid>` CSV shard), each holding only its
  own scenarios' rows; stage-only streams are written to every original
  scene. The shared variable itself is one column: its value and cost are
  written once, in the shard of the first merged scene. `solution.csv` has
  one row per phase for the merged LP (uid of the first merged scene).
- *Monolithic.* Exact for one phase. With several phases monolithic is
  sequential (myopic, see the method notes above), but every phase still
  uses one value shared by all scenes.
- *SDDP / cascade.* Supported with the deterministic backward pass (no
  apertures): the merged LP is re-solved, so the cuts are exact over the
  joint state of every scenario and the first-phase value is carried to
  later phases as the implicit state. Every combination that cannot honour
  the merge is a hard error before anything is solved (see the table).
- *Errors* (hard, naming the variable): the flag on a non-`global` scope;
  on the FutureCost user α (α is a per-scene cost-to-go); a run with
  FutureCost **boundary cuts** (they are assigned by scene, and the merged
  run has a single scene); and active scenes whose scenarios are not one
  contiguous range of `scenario_array`.
- `"state": false` keeps its meaning: one independent copy per phase, each
  shared by all the merged scenes.

*`nonanticipative` × method / option.* "Error" rows fail fast with an
`InvalidInput` error naming the variable and the option (cascade: also the
level), each covered by a test. "Supported" rows are covered by a test that
checks the optimum, except those marked "generic" (no merge-specific code
path; not separately tested).

| Method / option | Status | Why |
|-----------------|--------|-----|
| monolithic, one phase | supported | exact extensive form |
| monolithic, several phases | supported | sequential (myopic), one shared value per phase |
| monolithic `mip_start` / MIP | supported (generic) | the merged LP is an ordinary LP/MIP |
| SDDP, no apertures (`apertures: []`, `num_apertures: 0`, or no `aperture_array`) | supported | deterministic backward pass re-solves the merged LP |
| `Phase.apertures` without `aperture_array` | supported | inert (no aperture pool) |
| backward apertures: `aperture_array`, `sddp_options.apertures`, `num_apertures` > 0, `aperture_selection_mode`, `aperture_chunk_mode` | **error** | the aperture pass perturbs only a scene's first scenario |
| cascade `level_array[N].sddp_options.apertures` / `num_apertures` > 0 (e.g. default L1 = 8); `num_apertures = 0` is supported | **error** | same, checked for every level before level 0 runs |
| `cut_sharing_mode = none` / `multicut` | supported | one scene: sharing is a no-op |
| `cut_sharing_mode = markov` | **error** | `markov_states` has one entry per original scene |
| `forward_sampling_mode = resampled` | supported | one scene: no-op |
| scene probabilities (`probability_factor`) | supported | each scenario keeps its own weight |
| multi-phase `"state": false` | supported | independent per-phase copies, each shared by all scenes |
| `low_memory_mode = compress` | supported | per-cell snapshots, unchanged |
| `basis_cross_mode` | supported | per-cell basis reuse, unchanged |
| `elastic_mode`, feasibility cuts, `update_lp_skip`, `simulation_mode` without loaded cuts | supported (generic) | act on the merged LP's own columns |
| FutureCost boundary cuts (`cuts_file`, `boundary_cuts_file`) | **error** | one cut α tied to the first scenario's state |
| hot start: `cuts_input_file`, `cut_recovery_mode` under `--recover` | **error** | cut files store (class, variable, uid) without the scenario |
| cascade `transition.inherit_optimality_cuts` ≠ 0 (incl. `--recover` resume) | **error** | same cut-file round trip |
| cascade without cut inheritance | supported | every level re-merges the same scenes |
| SDDP investment master (`solve_investment_master`) | **error** | one master α per original scene |
| FutureCost user α marked `nonanticipative` | **error** | α is a per-scene cost-to-go |
| non-`global` scope; non-contiguous active scenes | **error** | see above |
| `lp_debug_scene_min/max`, per-scene SDDP logs | supported (generic) | address the merged scene (uid of the first merged scene) |

**Unreachable columns.** If a term names a scope-restricted variable that
has no column at the row's (scenario, stage, block) — e.g. a `block: 1`
variable referenced on block 2, or a coarse variable whose anchor stage is
inactive — the term is NOT treated as an implicit 0. `strict`/`debug` mode
aborts with `... has no LP column at (scenario s, stage t, block b) — the
decision_variable has single-block selector (block 1), so its column is not
reachable from this row`; `normal` mode logs that warning once per term and
drops the term. (The implicit-0 rule still applies to elements whose column
is omitted because the element is idle, e.g. a generator with `pmax = 0` on
that block.)

**Terms with no column: implicit 0 vs. mismatch.** The same distinction
applies to every element class. When a known element/attribute has no LP
column at a row's block, gtopt classifies why:

| Reason | Example | Handling |
|--------|---------|----------|
| inactive element | `active: [1, 0]`, referenced in stage 2 | implicit 0 |
| zero capacity | generator `pmax = 0` (or demand `lmax = 0`, line `tmax_ab = tmax_ba = 0`) on that block; a `reserve_provision` / `inertia_provision` whose unit (or demand) has no capacity there, or with a maximum or factor of 0; the `offtake` of a fuel, the flows of a `converter` and the `emissions` of a source whose units have no capacity | implicit 0 |
| no column at this block | per-block omission inside a stage that has the column on other blocks | implicit 0 |
| `prev` at first block | `prev(x)` / `x_prev` on a stage's first block with no incoming value | implicit 0 (but see `x_prev` below) |
| attribute not built | e.g. `line.loss` on a lossless line, a generator with `pmax = 0` on every block | implicit 0 |
| suppressed by mode | `line(...)` under `use_single_bus`, `bus.theta` without Kirchhoff, `bus.vsq` / `generator.qgen` outside LinDistFlow | implicit 0 |
| **scope mismatch** | the element is **active** with capacity here and its column was registered at an **earlier stage of the same LP**, but not at this one (e.g. a `reserve_provision.up` whose zone is inactive in this stage while its unit has capacity) | `strict`/`debug`: error; `normal`: warning once per term, term dropped |

**Inactive element ⇒ implicit 0, for every element class.** A term on an
element whose `active` schedule is off at the row's stage contributes 0 at
that stage, whatever the class (generator, demand, line, battery,
reservoir, thermal / hydrogen / ammonia / commodity storage, LNG terminal,
converter, seepage, ...) and however it is referenced: by name
(`battery('bat1').charge`), by bare uid (`battery(7).charge`), or as a
`sum(...)` member.  This holds also when the element is inactive in the
**first** stage(s) and has not built any column yet: at the stage where it
becomes active the term is a normal term.  An attribute typo on such an
element is reported at the first stage where it is active.  A name or uid
that is not an element of the class at all still aborts the build
(`unknown battery name 'nope'`, `unknown battery uid 99`).

Implicit-0 drops are counted per constraint and reported once, at the end
of the LP build, as one INFO line per constraint:
`user_constraint 'X': N term occurrence(s) contribute 0 — the element has
no LP column there by design (inactive element: 3, zero capacity: 12)`.
An explicit id inside `sum(...)` that names no known element/attribute
(`sum(generator('g1', 'typo').generation)`) logs a warning once per id and
contributes 0 (a single-term typo still aborts).

Scope-restricted DecisionVariables follow the same rule: one that is
**inactive** at the row's stage is an implicit 0 (not a scope error), and
`sum(decision_variable(all).attr)` over a mix of scopes skips the members
with no column at that block (counted as `scope-restricted member of
sum(all)` in the INFO summary).  An explicit reference — single term or
listed id — to an active single-block / coarse-scope variable that is not
reachable from the row is still the error described above.

### Integer decision variables

A `DecisionVariable` with `"integer": true` creates integer LP columns
(a MIP). With bounds exactly `[0, 1]` they are binary; with other bounds
they are general integers. The flag works at every `scope`:

| `scope` | Integer columns |
|---------|-----------------|
| `block` (default) | one per (scenario, stage, block) |
| `stage` | one per (scenario, stage) |
| `phase` / `global` | one per (scene, phase) cell |

`"relax": true` keeps the columns continuous over their bounds, like
`Commitment.relax`. A continuous phase (`Phase.continuous`,
`model_options.continuous_phases`, or the `--no-mip` CLI flag) also relaxes
them. The effective rule is `relax || phase.continuous`.

A coarse `"state": true` variable may be integer: its column is then both
a cross-phase state and an integer column. For a `"block_state": true`
variable only the per-block volume columns are integer. The incoming
`value_in` column is a pinned copy of the previous phase's state, so it
stays continuous.

```json
{ "uid": 7, "name": "units_on", "lower_bound": 0, "upper_bound": 3,
  "integer": true }
```

Integer columns need a MIP-capable solver (CPLEX, HiGHS, CBC, Gurobi, …);
CLP solves only the LP relaxation.

**Recipe: forbidden (prohibited / vibration) operating zones.**  A
committed unit has the native field `Commitment.prohibited_zones`
(band binaries, envelope and in-band reserve headroom; see
[Unit commitment](unit-commitment.md#prohibited-operating-zones)); use
it when the unit has a Commitment.  The recipe below is for a unit
without one.  A unit
of capacity `pmax` that must not run inside `(lo, hi)` MW gets one
binary per block and two rows (Lee & Breipohl 1993):

```json
{ "uid": 10, "name": "fz_D4_1", "lower_bound": 0, "upper_bound": 1,
  "integer": true }
```

```text
generator('D4').generation - (pmax - lo) * decision_variable('fz_D4_1').value <= lo
generator('D4').generation - hi * decision_variable('fz_D4_1').value >= 0
```

`y = 0` keeps the unit at or below `lo` (off included), `y = 1` at or
above `hi`.  For several zones sorted by `lo`, add one binary per zone
and `y_{k+1} <= y_k`.  Worked case with a hand-solved check:
`cases/hydro_pumped_wpv_24h` (`fz_d4_3h`).  With several identical
units in a plant the zones rarely change the plant optimum (the output
can be split around them); they bind for single units or together with
minimum-output / start-stop rules.

### Element references

Elements are referenced by type and identifier (name or UID):

```text
generator('TORO').generation    -- by name
generator('uid:23').generation  -- by UID
```

---

## 3. Element Types and Attributes

An element reference `class("id").attr` names either an **LP variable**
of the element (a decision column, or a fixed linear combination of
columns) or one of its **input parameters** (a constant at the row's
stage and block).  This section is the complete contract: the tables
below list exactly what the resolver accepts, and
`test_user_constraint_attr_catalogue.cpp` fails when code and tables
drift apart.

**Scope** says how often the variable exists: `block` = one value per
block, `stage` = one value per stage, read by every block of the stage
(state / expansion columns).  Every block attribute also accepts the
`<attr>_prev` suffix (previous chronological block) and `prev(...)`
(see §2, "Time-coupling").

Resolution rules, identical for every class:

- **Physical units.**  Every term is written in physical units; the
  resolver reads each column's scale from the LP and converts (see
  "Variable Scaling").
- **Implicit 0.**  A known element without a column at the row's block
  contributes 0, never an error: inactive at that stage (`active`),
  zero capacity on that block or on the whole horizon, a column dropped
  by `model_options.lp_reduction`, an optional column the element does
  not build (`capainst` on a non-expandable unit, `drain` without a
  spillway, `loss` on a lossless line), or a class switched off by the
  planning mode (`line` under `use_single_bus`, `bus.theta` without
  Kirchhoff, `bus.vsq` / `generator.qgen` outside LinDistFlow).  Drops
  are counted per constraint and reported at INFO.
- **Errors.**  An unknown class, an unknown element name or uid, or an
  attribute that is neither a variable nor a parameter of the class is
  a hard error naming the term, with a "did you mean" / "valid
  attributes are" hint.  `drain` exists only on `reservoir` and
  `junction`: the other storages never build a drain column, so
  `battery(...).drain` (or `lng_terminal`, whose flare is the gas-side
  `flare`, `volume_right`, `allowance_pool`, the carrier storages) is an
  error too, and so is
  `reserve_zone(...).up` / `.dn` on a hard requirement (no shortage
  cost: the row has no "requirement met" column).  An optional parameter
  left unset is an error too ("parameter ... has no value"), never a silent 0.
- **Variables shadow parameters.**  When a name is both an LP variable
  and a parameter of the class (`lng_terminal.delivery`: a rate in m³/h
  as a variable, a volume per stage in m³ as a parameter;
  `allowance_pool.free_allocation`, the legacy spelling of the
  `delivery` parameter), the reference is always the variable, and the
  implicit-0 rule applies where it has no column.  The parameter is
  never substituted.
- **Aliases.**  The spellings in the "Also accepted" column are folded
  onto the canonical attribute by the parser.  Two class aliases are
  accepted as well: `simple_commitment` (= `commitment`) and
  `filtration` (= `seepage`).

### LP variables

| Element type | Variable | Also accepted | Scope | Meaning |
|--------------|----------|---------------|-------|---------|
| `generator` | `generation` | | block | Power output (MW) |
| `generator` | `qgen` | | block | Reactive output (MVAr); `network_model = "lindistflow"` units with a `qmin`/`qmax` range or an inverter capability (a fixed `power_factor` unit has no column) |
| `generator` | `capainst` | | stage | Installed capacity of an expandable unit (MW) |
| `generator` | `capacost` | | stage | Annualized expansion cost of the stage ($/h: annual cost / 8760) |
| `generator` | `expmod` | | stage | Expansion modules built (count, integer when `integer_expansion`) |
| `demand` | `load` | | block | Served load (MW) |
| `demand` | `fail` | | block | Unserved load / curtailment (MW) |
| `demand` | `capainst` | | stage | Installed capacity of an expandable demand (MW) |
| `demand` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `demand` | `expmod` | | stage | Expansion modules built |
| `line` | `flow` | | block | Signed active power flow A→B (MW), `flowp − flown` |
| `line` | `loss` | | block | Total line losses, both directions (MW); the same value as `Line/loss_sol` for the active loss mode |
| `flowgate` | `flow` | | block | Weighted sum of the flows of its lines (MW); not available under `use_single_bus` |
| `flowgate` | `slack_pos` | | block | Flow above `max_flow` (MW); soft flowgates only |
| `flowgate` | `slack_neg` | | block | Flow below `min_flow` (MW); soft flowgates only |
| `line` | `capainst` | | stage | Installed transfer capacity of an expandable line (MW) |
| `line` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `line` | `expmod` | | stage | Expansion modules built |
| `line` | `phase_shift_angle` | | block | Angle α of a controllable phase shifter (degrees; `phase_shift_mode = "controllable"` only) |
| `line_commitment` | `status` | | block | Line in service (switching / OTS status, 0–1) |
| `bus` | `theta` | `angle` | block | Voltage angle (rad); Kirchhoff (`node_angle`) mode only |
| `bus` | `vsq` | | block | Squared voltage magnitude `w` (p.u.²); `network_model = "lindistflow"` only (a DC-zone bus of the mixed model: its fixed set point) |
| `battery` | `energy` | | block | State of charge at the end of the block (MWh) |
| `battery` | `eini` | | stage | State of charge at the start of the stage (MWh) |
| `battery` | `efin` | | stage | State of charge at the end of the stage (MWh) |
| `battery` | `soft_emin` | | stage | Shortfall below the soft minimum SoC (MWh) |
| `battery` | `charge` | | block | Charging power (MW); `battery_flow_mode = split` |
| `battery` | `discharge` | | block | Discharging power (MW); `battery_flow_mode = split` |
| `battery` | `flow` | | block | Signed power, + = discharge (MW); `battery_flow_mode = single` |
| `battery` | `throughput` | | block | Cycling throughput, the absolute value of `flow` (MW); `single` mode with a cycling cost |
| `battery` | `capainst` | | stage | Installed energy capacity of an expandable battery (MWh) |
| `battery` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `battery` | `expmod` | | stage | Expansion modules built |
| `converter` | `charge` | | block | Charging power drawn from the grid (MW) |
| `converter` | `discharge` | | block | Discharging power fed to the grid (MW) |
| `converter` | `flow` | | block | `discharge − charge` (MW) |
| `converter` | `capainst` | | stage | Installed power capacity of an expandable converter (MW) |
| `converter` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `converter` | `expmod` | | stage | Expansion modules built |
| `capacitor` | `capainst` | | stage | Installed capacitor bank size of an expandable capacitor (MVAr) |
| `capacitor` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `capacitor` | `expmod` | | stage | Expansion modules built |
| `commitment` | `status` | | block | Unit on/off `u` (0–1; binary unless `relax`) |
| `commitment` | `startup` | | block | Start-up `v` (0–1) |
| `commitment` | `shutdown` | | block | Shut-down `w` (0–1) |
| `commitment` | `power` | | block | Output above the committed minimum (MW); segment formulation |
| `reserve_provision` | `up` | `uprovision`, `up_provision` | block | Up-reserve provided (MW) |
| `reserve_provision` | `dn` | `dprovision`, `dn_provision`, `down` | block | Down-reserve provided (MW) |
| `reserve_zone` | `up` | `urequirement`, `up_requirement` | block | Up-reserve requirement met (MW); priced zones only (`urcost` or `reserve_shortage_cost`): on a hard requirement it is an error, not 0 |
| `reserve_zone` | `dn` | `drequirement`, `dn_requirement`, `down` | block | Down-reserve requirement met (MW); priced zones only (`drcost` or `reserve_shortage_cost`): on a hard requirement it is an error, not 0 |
| `inertia_zone` | `req` | | block | Inertia requirement met (MW·s) |
| `inertia_provision` | `prov` | | block | Inertia-providing capacity committed (MW) |
| `reliability_zone` | `eens` | | stage | Expected energy not supplied (MWh/yr); `reliability_mode = "radial_flow"` only |
| `reliability_zone` | `saidi` | | stage | System average interruption duration index (h/(cust·yr)) |
| `reliability_zone` | `saifi` | | stage | System average interruption frequency index (int./(cust·yr)) |
| `reservoir` | `volume` | | block | Stored water at the end of the block (hm³) |
| `reservoir` | `energy` | | block | Same column as `volume` (storage-generic name) |
| `reservoir` | `eini` | | stage | Volume at the start of the stage (hm³) |
| `reservoir` | `efin` | | stage | Volume at the end of the stage (hm³) |
| `reservoir` | `drain` | `spill` | block | Spillway discharge (m³/s) |
| `reservoir` | `soft_emin` | | stage | Shortfall below the soft minimum volume (hm³) |
| `reservoir` | `extraction` | | block | Water extracted from the reservoir (m³/s) |
| `waterway` | `flow` | | block | Water flow (m³/s) |
| `turbine` | `generation` | | block | Power output of the turbine's generator (MW) |
| `turbine` | `flow` | | block | Turbined flow (m³/s); flow-connected turbines |
| `junction` | `drain` | | block | Junction drain / spill (m³/s) |
| `flow` | `flow` | `discharge` | block | Inflow (+) or outflow (−) at the junction (m³/s) |
| `seepage` | `flow` | `seepage`, `filtration` | block | Reservoir seepage flow (m³/s) |
| `flow_right` | `flow` | | block | Flow delivered to the right (m³/s) |
| `flow_right` | `bypass` | | block | Pass-through flow `junction_a → junction_b` (m³/s); opt-in |
| `volume_right` | `energy` | | block | Right's balance at the end of the block (hm³) |
| `volume_right` | `eini` | | stage | Balance at the start of the stage (hm³) |
| `volume_right` | `efin` | | stage | Balance at the end of the stage (hm³) |
| `volume_right` | `soft_emin` | | stage | Shortfall below the soft minimum balance (dam³) |
| `volume_right` | `extraction` | `fout` | block | Water drawn against the right (m³/s) |
| `volume_right` | `flow` | | block | Same column as `extraction` |
| `volume_right` | `saving` | | block | Water saved into the right (m³/s) |
| `volume_right` | `forfeit` | | block | Saving forfeited (m³/s) |
| `fuel` | `offtake` | | block | Fuel burnt by the linked generators, `Σ heat_rate · duration · generation` (fuel units per block); no LP column |
| `fuel_group` | `offtake` | | block | Weighted fuel burn of the member fuels in the block (group unit) |
| `emission_source` | `emissions` | | block | Emissions of the source (t per block) |
| `allowance_pool` | `energy` | | block | Allowances held at the end of the block (tCO₂) |
| `allowance_pool` | `eini` | | stage | Allowances at the start of the stage (tCO₂) |
| `allowance_pool` | `efin` | | stage | Allowances at the end of the stage (tCO₂) |
| `allowance_pool` | `soft_emin` | | stage | Shortfall below the soft minimum holding (tCO₂) |
| `allowance_pool` | `free_allocation` | | block | Free allocation inflow (tCO₂/h); a constant under `lp_reduction` |
| `allowance_pool` | `auction` | | block | Allowances bought at auction (tCO₂) |
| `lng_terminal` | `volume` | | block | Tank level at the end of the block (m³) |
| `lng_terminal` | `energy` | | block | Same column as `volume` |
| `lng_terminal` | `eini` | | stage | Tank level at the start of the stage (m³) |
| `lng_terminal` | `efin` | | stage | Tank level at the end of the stage (m³) |
| `lng_terminal` | `soft_emin` | | stage | Shortfall below the soft minimum level (m³) |
| `lng_terminal` | `delivery` | | block | Scheduled LNG inflow rate (m³/h); a constant under `lp_reduction` |
| `lng_terminal` | `fuel` | | block | LNG drawn by the linked generators `Σ heat_rate · generation` (m³/h); no LP column |
| `lng_terminal` | `spot` | | stage | Spot cargoes bought in the stage (cargoes) |
| `lng_terminal` | `diversion` | | stage | Share of the stage delivery rerouted before it lands (p.u. in [0, `diversion_max`]; binary with `diversion_integer`); `surplus_mode = "reroute"` with a delivery landing in the stage |
| `lng_terminal` | `regas` | | block | Send-out into the attached `gas_node` (m³/h of LNG; injects `regas_factor · regas` km³/h) |
| `lng_terminal` | `flare` | | block | Gas-side flare at the attached `gas_node` (km³/h of gas); `surplus_mode = "flare"` |
| `gas_node` | `pi` | | block | Squared pressure π = p² (bar²) |
| `gas_supply` | `flow` | | block | Gas injection (km³/h) |
| `gas_demand` | `served` | | block | Served gas `load − fail` (km³/h); no LP column, the load rides on the RHS |
| `gas_demand` | `fail` | | block | Shed gas (km³/h); demands with a `fail_cost` |
| `gas_pipe` | `flow` | | block | Pipe flow (km³/h); with `linepack: true` the mean `(flow_in + flow_out)/2` |
| `gas_pipe` | `flow_in` | | block | Inlet flow of a line-pack pipe (km³/h) |
| `gas_pipe` | `flow_out` | | block | Outlet flow of a line-pack pipe (km³/h) |
| `gas_pipe` | `linepack` | | block | Gas stored in a line-pack pipe (km³) |
| `gas_compressor` | `flow` | | block | Throughput (km³/h) |
| `gas_compressor` | `fuel` | | block | Fuel gas burnt (km³/h); `fuel_model: saldarriaga` |
| `gas_compressor` | `power` | | block | Electric drive power (MW); `drive: electric` |
| `gas_turbine` | `generation` | | block | Output of the linked generator (MW) — the `generator(...).generation` column |
| `gas_turbine` | `fuel` | | block | Gas burnt `heat_rate · generation` (km³/h); no LP column |
| `thermal_storage` | `energy` | | block | Stored heat at the end of the block (MWh_th) |
| `thermal_storage` | `eini` | | stage | Stored heat at the start of the stage |
| `thermal_storage` | `efin` | | stage | Stored heat at the end of the stage |
| `thermal_storage` | `soft_emin` | | stage | Shortfall below the soft minimum |
| `thermal_storage` | `charge` | | block | Charging flow from the node |
| `thermal_storage` | `discharge` | | block | Discharging flow to the node |
| `thermal_storage` | `capainst` | | stage | Installed capacity of an expandable storage |
| `thermal_storage` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `thermal_storage` | `expmod` | | stage | Expansion modules built |
| `hydrogen_storage` | `energy` | | block | Stored hydrogen at the end of the block |
| `hydrogen_storage` | `eini` | | stage | Stored hydrogen at the start of the stage |
| `hydrogen_storage` | `efin` | | stage | Stored hydrogen at the end of the stage |
| `hydrogen_storage` | `soft_emin` | | stage | Shortfall below the soft minimum |
| `hydrogen_storage` | `charge` | | block | Injection from the node |
| `hydrogen_storage` | `discharge` | | block | Withdrawal to the node |
| `hydrogen_storage` | `capainst` | | stage | Installed capacity of an expandable storage |
| `hydrogen_storage` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `hydrogen_storage` | `expmod` | | stage | Expansion modules built |
| `ammonia_storage` | `energy` | | block | Stored ammonia at the end of the block |
| `ammonia_storage` | `eini` | | stage | Stored ammonia at the start of the stage |
| `ammonia_storage` | `efin` | | stage | Stored ammonia at the end of the stage |
| `ammonia_storage` | `soft_emin` | | stage | Shortfall below the soft minimum |
| `ammonia_storage` | `charge` | | block | Injection from the node |
| `ammonia_storage` | `discharge` | | block | Withdrawal to the node |
| `ammonia_storage` | `capainst` | | stage | Installed capacity of an expandable storage |
| `ammonia_storage` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `ammonia_storage` | `expmod` | | stage | Expansion modules built |
| `commodity_storage` | `energy` | | block | Stock at the end of the block |
| `commodity_storage` | `eini` | | stage | Stock at the start of the stage |
| `commodity_storage` | `efin` | | stage | Stock at the end of the stage |
| `commodity_storage` | `soft_emin` | | stage | Shortfall below the soft minimum |
| `commodity_storage` | `charge` | | block | Injection from the node |
| `commodity_storage` | `discharge` | | block | Withdrawal to the node |
| `commodity_storage` | `capainst` | | stage | Installed capacity of an expandable storage |
| `commodity_storage` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `commodity_storage` | `expmod` | | stage | Expansion modules built |
| `hydrogen_demand` | `load` | | block | Hydrogen offtake |
| `commodity_demand` | `load` | | block | Commodity offtake |
| `carrier_converter` | `input` | | block | Input-carrier flow drawn by the converter |
| `carrier_converter` | `capainst` | | stage | Installed capacity of an expandable converter |
| `carrier_converter` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `carrier_converter` | `expmod` | | stage | Expansion modules built |
| `carrier_process` | `activity` | | block | Activity of the process (mode 1) |
| `carrier_process` | `activity_2` | | block | Activity in mode 2 (likewise `activity_3` … `activity_8`) |
| `carrier_process` | `activity_3` | | block | Activity in mode 3 |
| `carrier_process` | `activity_4` | | block | Activity in mode 4 |
| `carrier_process` | `activity_5` | | block | Activity in mode 5 |
| `carrier_process` | `activity_6` | | block | Activity in mode 6 |
| `carrier_process` | `activity_7` | | block | Activity in mode 7 |
| `carrier_process` | `activity_8` | | block | Activity in mode 8 |
| `carrier_process` | `capainst` | | stage | Installed capacity of an expandable process |
| `carrier_process` | `capacost` | | stage | Annualized expansion cost ($/h: annual cost / 8760) |
| `carrier_process` | `expmod` | | stage | Expansion modules built |
| `decision_variable` | `value` | | block (or the variable's `scope`) | The user variable (§2, "Decision variables") |
| `decision_variable` | `value_in` | | stage | Incoming value of a `block_state` variable (written `prev(...)` at the first block) |
| `user_constraint` | `slack` | | block | Violation of a soft constraint (`penalty` set) |
| `user_constraint` | `slack_pos` | | block | Positive-side violation of a soft equality / range |
| `user_constraint` | `slack_neg` | | block | Negative-side violation of a soft equality / range |

Classes with parameters or names but no LP variable of their own:
`emission_zone`, `reservoir_discharge_limit`, the carrier nodes
(`thermal_node`, `hydrogen_node`, `ammonia_node`, `commodity_node`)
and `simple_commitment` (= `commitment`).  `sum(...)` iterates them all.

### Element parameters

Parameters resolve to constants at the (stage, block) of the row, e.g.
`gas_pipe('S_A').flow <= 0.8 * gas_pipe('S_A').fmax`.  Parameter names
also accept the input-key aliases of the naming dialects
(`share/gtopt/naming_dialects.json`, e.g. `tmax` → `tmax_ab`).

| Element type | Parameters |
|--------------|------------|
| `generator` | `pmax`, `pmin`, `gcost`, `lossfactor`, `heat_rate`, `emission_rate`, `initial_generation` |
| `demand` | `lmax`, `fcost`, `lossfactor`, `qload` |
| `line` | `tmax_ab`, `tmax_ba`, `max_flow` (= `tmax_ab`), `min_flow`, `max_rating`, `min_rating`, `overload_max_rating`, `overload_min_rating`, `outage_max_rating`, `outage_min_rating`, `units_out`, `conductor_rating_ab`, `conductor_rating_ba`, `equipment_rating_ab`, `equipment_rating_ba`, `security_limit_ab`, `security_limit_ba`, `ste_rating_ab`, `ste_rating_ba`, `lte_rating_ab`, `lte_rating_ba`, `loss_envelope`, `tcost`, `reactance`, `voltage`, `tap_ratio`, `phase_shift_deg`, `lossfactor`, `resistance` |
| `flowgate` | `min_flow`, `max_flow` (MW) |
| `battery` | `emin`, `emax`, `ecost`, `input_efficiency`, `output_efficiency` |
| `reservoir` | `emin`, `emax`, `ecost`, `capacity` |
| `turbine` | `production_factor`, `efficiency`, `capacity` |
| `waterway` | `fmin`, `fmax`, `capacity`, `lossfactor`, `fcost` |
| `flow_right` | `fmin`, `fmax`, `target`, `fcost`, `uvalue` |
| `volume_right` | `fmax`, `emin`, `emax`, `demand`, `saving_rate`, `fail_cost` |
| `fuel` | `price`, `heat_content`, `combustion_emission_factor`, `upstream_emission_factor`, `max_offtake`, `max_offtake_cost`, `min_offtake`, `min_offtake_cost`, `max_offtake_day`, `max_offtake_day_cost` |
| `fuel_group` | `max_offtake_day` (group unit/day), `max_offtake_day_cost` ($/group unit) |
| `emission_zone` | `cap`, `cap_cost`, `price` |
| `emission_source` | `rate`, `upstream_rate`, `fuel_rate`, `upstream_fuel_rate` |
| `allowance_pool` | `emin`, `emax`, `ecost`, `delivery`, `auction_price`, `auction_cap` |
| `lng_terminal` | `emin`, `emax` (m³), `ecost`, `delivery` (m³ per stage), `delivery_cost`, `spot_cargo_max`, `spot_cost`, `diversion_cost`, `diversion_value` ($/m³) |
| `gas_node` | `pmin`, `pmax` (bar), `pressure_cost` |
| `gas_supply` | `fmin`, `fmax` (km³/h), `cost` ($/km³), `volume` (km³ per stage) |
| `gas_demand` | `load` (scheduled, km³/h), `fail_cost` |
| `gas_pipe` | `fmax` |
| `gas_compressor` | `fmax`, `max_ratio`, `power_max` |
| `gas_turbine` | `heat_rate` (km³/MWh) |
| `thermal_storage` | `emin`, `emax`, `ecost`, `input_efficiency`, `output_efficiency` |
| `hydrogen_storage` | `emin`, `emax`, `ecost`, `input_efficiency`, `output_efficiency` |
| `ammonia_storage` | `emin`, `emax`, `ecost`, `input_efficiency`, `output_efficiency` |
| `commodity_storage` | `emin`, `emax`, `ecost`, `input_efficiency`, `output_efficiency` |
| `hydrogen_demand` | `lmax`, `lmin`, `price`, `min_energy`, `max_energy`, `min_energy_cost` |
| `commodity_demand` | `lmax`, `lmin`, `price`, `min_energy`, `max_energy`, `min_energy_cost` |
| `carrier_converter` | `efficiency`, `ocost` |
| `carrier_process` | `vcost`, `capacity_factor`, `capacity_to_activity`, `annual_fixed_cost`, `capmin` |
| `operating_map` | `ratio_1` … `ratio_8` (effective ratio value × factor of flow binding i, per block; one-mode maps only), `state_1` … `state_4` (state of axis j, schedule axes only), `capacity_value` (the `capacity_value` column at the block's state) — written out: `ratio_1`, `ratio_2`, `ratio_3`, `ratio_4`, `ratio_5`, `ratio_6`, `ratio_7`, `ratio_8`, `state_1`, `state_2`, `state_3`, `state_4`, `capacity_value` |
| `diesel_supply` | `fmin`, `fmax` (m³/h), `cost` ($/m³), `volume` (m³ per stage) |
| `diesel_tank` | `emin`, `emax` (m³), `ecost` ($/m³), `input_efficiency`, `output_efficiency` (p.u.) |
| `diesel_route` | `fmin`, `fmax` (m³/h), `cost` ($/m³ freight), `efficiency` (p.u.) |
| `diesel_demand` | `load` (m³/h), `fail_cost` ($/m³) |
| `diesel_generator_link` | `heat_rate` (m³/MWh), `fuel_active` (0/1, from the generator fuel_schedule) |
| `fuel_oil_supply` | `fmin`, `fmax` (m³/h), `cost` ($/m³), `volume` (m³ per stage) |
| `fuel_oil_tank` | `emin`, `emax` (m³), `ecost` ($/m³), `input_efficiency`, `output_efficiency` (p.u.) |
| `fuel_oil_route` | `fmin`, `fmax` (m³/h), `cost` ($/m³ freight), `efficiency` (p.u.) |
| `fuel_oil_demand` | `load` (m³/h), `fail_cost` ($/m³) |
| `fuel_oil_generator_link` | `heat_rate` (m³/MWh), `fuel_active` (0/1, from the generator fuel_schedule) |
| `coal_supply` | `fmin`, `fmax` (t/h), `cost` ($/t), `volume` (t per stage) |
| `coal_stockpile` | `emin`, `emax` (t), `ecost` ($/t), `input_efficiency`, `output_efficiency` (p.u.) |
| `coal_route` | `fmin`, `fmax` (t/h), `cost` ($/t freight), `efficiency` (p.u.) |
| `coal_demand` | `load` (t/h), `fail_cost` ($/t) |
| `coal_generator_link` | `heat_rate` (GJ/MWh; t/MWh on one ungraded node), `max_sulfur` (p.u. of the blend), `min_heating_value` (GJ/t), `fuel_active` (0/1) |
| `firewood_supply` | `fmin`, `fmax` (t/h), `cost` ($/t), `volume` (t per stage) |
| `firewood_demand` | `load` (t/h), `fail_cost` ($/t) |
| `firewood_generator_link` | `heat_rate` (t/MWh), `fuel_active` (0/1) |
| `lpg_supply` | `fmin`, `fmax` (t/h), `cost` ($/t), `volume` (t per stage) |
| `lpg_demand` | `load` (t/h), `fail_cost` ($/t) |
| `kerosene_supply` | `fmin`, `fmax` (m³/h), `cost` ($/m³), `volume` (m³ per stage) |
| `kerosene_demand` | `load` (m³/h), `fail_cost` ($/m³) |
| `thermal_demand` | `load` (MW_th), `fail_cost` ($/MWh_th) |
| `user_constraint` | `rhs` |

**Operation table outputs.**  `operation_table('table').output` is a
number that gtopt computes at the start of each stage from the state and
the inflows ([input data §3.46](input-data.md#346-operation-table)):

```
constraint lake_cap: generator('hydro').generation <= operation_table('lake_rule').cap;
constraint energy:   sum{b in stage} dur[b] * generator('hydro').generation
                       <= 24 * operation_table('lake_rule').cap;
```

It is data of the right-hand side, written again before every solve (each
stage of the forward pass, sampled inflow and aperture), so it adds no
variable.  It takes the unit the table gives it.  Limits, each an error
at LP build:

- it may be multiplied by numbers and params, never by another element;
- it cannot go inside `abs`, `min` or `max`: compute that in the table;
- the constraint has `scope` block (default) or stage;
- the table and the output must exist.

Singleton scalars (no element id): `options.annual_discount_rate`,
`options.scale_objective`, `options.scale_theta`,
`options.kirchhoff_threshold`, `options.use_kirchhoff`,
`options.use_single_bus`, `options.use_line_losses` (booleans as 0/1),
`stage.month`, `stage.uid`, `stage.duration` and `block.duration`.

### Variable Scaling

Some LP columns are scaled to improve the solver's numerical
conditioning (physical = LP × scale).  User constraints are written in
**physical units**: the resolver reads every column's scale from the LP
(`LinearProblem::get_col_scale`) when the row is flattened, so every
attribute above — including weighted combinations such as `line.flow`,
`line.loss` and `fuel.offtake` — is physical whatever its scale.  The
usual scaled columns:

| Variable | Scale factor (physical = LP × scale) | Default |
|----------|--------------------------------------|---------|
| `reservoir.volume` / `energy` / `eini` / `efin` / `soft_emin` | energy scale (`energy_scale`, `energy_scale_mode`, `variable_scales`) | auto from capacity |
| `reservoir.extraction`, `reservoir.drain` | flow scale (`variable_scales`) | 1 |
| `battery.energy` / `eini` / `efin` / `soft_emin` | energy scale (`variable_scales`) | 1 |
| `bus.theta` | `1 / scale_theta` (θ_LP = scale_theta · θ) | 3·median(X/V²) |
| LinDistFlow area power columns | `power_scale_mode = area` per-area base | 1 |
| All other variables | 1.0 (no scaling) unless set in `variable_scales` | — |

For example, `reservoir("R1").volume >= 5000` (dam³) becomes
`scale × volume_LP ≥ 5000` in the LP.

---

## 4. Element Identification

Elements can be referenced by **name** (single-quoted string) or by **numeric UID**
(bare integer):

```text
# By name (single-quoted string)
generator('TORO').generation
demand('D1').load
line('L1_2').flow

# By explicit UID prefix (single-quoted string)
generator('uid:23').generation

# By bare numeric UID (integer — automatically treated as uid:N)
generator(3).generation        -- equivalent to generator('uid:3')
demand(7).load                 -- equivalent to demand('uid:7')
battery(1).energy              -- equivalent to battery('uid:1')
```

**Mixing name and UID references** in the same expression is allowed:

<!-- pampl-check: lines -->
```text
generator('G1').generation + generator(5).generation <= 300
```

---

## 5. Aggregation with `sum()`

The `sum()` function aggregates a variable across multiple elements of the
same type, inspired by AMPL's `sum{...}` syntax. This avoids listing each
element individually.

### Syntax

```text
sum( element_type ( id_list ) . attribute )
```

Where `id_list` is one of:
- **Explicit list**: `'G1', 'G2', 'G3'` or `1, 2, 3` or mixed
- **All elements**: `all`

### Examples

<!-- pampl-check: lines -->
```text
# Sum generation over specific generators (by name)
sum(generator('G1', 'G2', 'G3').generation) <= 500

# Sum generation over specific generators (by UID)
sum(generator(1, 2, 3).generation) <= 500

# Mixed name and UID references
sum(generator('G1', 2, 'uid:3').generation) <= 500

# Sum over ALL generators in the system
sum(generator(all).generation) <= 1000

# Sum with a coefficient
0.5 * sum(demand('D1', 'D2').load) <= 200

# Combined: sum + individual elements
sum(generator('G1', 'G2').generation) + demand('D1').load <= 1000

# Balance constraint: total generation minus total demand
sum(generator(all).generation) - sum(demand(all).load) = 0
```

### Filtering `sum(all)` with predicates

`sum(type(all : ...).attribute)` restricts the aggregate to elements
whose metadata matches a conjunction of predicates.  Predicates are
separated by `and` (or `&&`) and all must hold (AND semantics):

<!-- pampl-check: lines -->
```text
# All thermal generators
sum(generator(all : type = 'thermal').generation) <= 150

# Thermal generators on bus 1
sum(generator(all : type = 'thermal' and bus = 1).generation) <= 150

# AC lines (anything not of type "dc")
sum(line(all : type != 'dc').flow) <= 1000

# Numeric comparisons on metadata
sum(generator(all : bus >= 10).generation) <= 300

# Set membership
sum(generator(all : type in {'hydro', 'solar'}).generation) <= 500
```

Supported operators: `=`, `==`, `!=` / `<>`, `<`, `<=`, `>`, `>=`, and
`in { … }`.  String values are double- or single-quoted; bare numbers
compare numerically (node / bus / generator keys hold the element
**uid**, e.g. `gas_supply(all : gas_node = 3)`).  Predicates consult
per-element metadata that
each element registers during LP assembly; currently available keys:

| element    | metadata keys            |
|------------|--------------------------|
| generator  | `type`, `bus`, `fuel`    |
| demand     | `type`, `bus`            |
| line       | `type`, `bus_a`, `bus_b` |
| battery    | `type`                   |
| bus        | `type`                   |
| gas_node   | `type`                   |
| gas_supply, gas_demand | `type`, `gas_node` |
| gas_pipe   | `type`, `gas_node_a`, `gas_node_b` |
| gas_compressor | `type`, `gas_node_in`, `gas_node_out` |
| gas_turbine | `type`, `gas_node`, `generator` |
| carrier_converter, carrier_process | `type` |
| thermal_storage, hydrogen_storage, ammonia_storage, commodity_storage | `type` |

A generator's `fuel` is its `Generator.fuel` reference: `fuel = "GAS"`
matches by the Fuel's name, `fuel = 3` by its uid (the per-block
`fuel_per_block` override is not consulted).

An element that does not set a key of its class (an untyped generator
under `type = 'thermal'`, a generator without a fuel under
`fuel != 'GAS'`) is excluded from the sum: the predicate is
unsatisfied.  A key that is not in the table for the class (`fual`,
`fuel` on a demand, any key on a class without metadata) is a build
error naming the key and the valid keys, never an empty sum.  The legacy
shortcut `sum(generator(all, type='thermal').generation)` still
parses and lowers to a single-predicate filter.

### AMPL comparison

| GTOpt | AMPL equivalent |
|-------|-----------------|
| `sum(generator('G1','G2').generation)` | `sum{g in {"G1","G2"}} generation[g]` |
| `sum(generator(all).generation)` | `sum{g in GENERATORS} generation[g]` |
| `sum(generator(all : type = 'thermal').generation)` | `sum{g in GENERATORS : type[g] = 'thermal'} generation[g]` |
| `0.5 * sum(demand(all).load)` | `0.5 * sum{d in DEMANDS} load[d]` |
| `sum{b in rolling(12)} dur[b] * generator('G1').generation` | `sum{b in BLOCKS: t[b] > t0 - 12 and t[b] <= t0} dur[b] * generation[b]` |

### Time windows

`sum{b in W} expr` and `mean{b in W} expr`, with braces, add an expression
over TIME.  `W` is a window of blocks:

| Window `W` | Blocks | Rows |
|------------|--------|------|
| `stage` | The blocks of the stage | one per block, or one with `scope stage` |
| `day` | The blocks of the 24 h, counted from the start of the stage, that hold the block of the row | one per block |
| `rolling(H)` | The last `H` hours, up to the block of the row (`0 < H <= 8784`) | one per block |
| `week` | The calendar week, from Monday 00:00 | one per week, at its last block |
| `month` | The calendar month | one per month, at its last block |

```pampl
# at most 3 starts of the plant in any 12 hours
constraint starts_12h:
  sum{b in rolling(12)} (commitment('U1').startup + commitment('U2').startup
    + commitment('U3').startup + commitment('U4').startup) <= 3,
  for(stage in chronological);

# mean flow of every calendar month of at least 140 m3/s
constraint month_flow:
  mean{b in month} turbine('T1').flow >= 140;

# at most 20000 MWh per calendar week
constraint week_energy:
  sum{b in week} dur[b] * generator('G1').generation <= 20000;
```

Three forms of the total:

| Form | Value | Use |
|------|-------|-----|
| `sum{b in W} x` | sum of `x`, not weighted | events: starts, stops |
| `sum{b in W} dur[b] * x` | integral over the hours of the window | energy (MWh); a flow in m³/s gives (m³/s)·h, 1 = 3600 m³ |
| `mean{b in W} x` | the integral divided by the hours of the window | mean power or flow, in the unit of `x` |

Write a mean limit with `mean{...}`: `sum{b in month} dur[b] * q >= 140 *
720` is wrong in a month of 31 days and in a month cut by the horizon.

**`rolling(H)`, which blocks count.**

- `sum{b in rolling(H)} x`: the block of the row and the blocks that START
  less than `H` hours before it.  A start happens at the beginning of its
  block, so two starts exactly `H` hours apart are not in the same window.
  With blocks of 5 h, `rolling(12)` has the blocks that start 0, 5 and 10
  hours before.
- `dur[b] * x` and `mean`: the `H` hours that end with the END of the block of
  the row.  A block cut by the start of the window counts with its hours
  inside: with blocks of 5 h, `rolling(12)` has 5 + 5 + 2 hours.

With blocks of one hour and a whole `H` both are the last `H` blocks.

**Kinds of stage** (section 6):

| Window | `chronological` | `typical_period` | `load_blocks` |
|--------|-----------------|------------------|---------------|
| `rolling(H)` | Goes back into the chronological stages before it in the same phase | Wraps to the end of the period; a window longer than the period counts a block more than once | Error: no order |
| `week` | Needs `Stage.start_date`.  A block joins the week that holds its midpoint | The typical week: the period repeated up to 168 h, one row per stage.  A stage that lasts less than a week, or in a `cycle_group`, needs a `start_date` inside one week | Error, except a stage with `start_date` that is inside one week |
| `month` | `Stage.start_date` (a stage may hold parts of two months), else `Stage.month` for the whole stage | `Stage.month`, with all the repetitions of the period; else a `start_date` inside one month | As `typical_period`; `sum` needs `dur[b]` |

A stage with `sampling: "point"` has no time windows of these three kinds.
Stages without dates are taken one after another, as `<attr>_prev` does; two
stages whose `start_date` do not follow each other cut a `rolling` window.

**Windows over several stages.**  A window joins the stages of one phase
(one LP).  When it needs a stage of ANOTHER phase, the build stops with an
error: that LP does not have those columns.  Then:

- put the stages in one phase, or
- restrict the constraint with `for(...)` to the windows that stay inside a
  phase, or
- carry the total in a state, which SDDP passes from phase to phase.  Here
  stages 1 and 2 are April, in two phases:

```pampl
# decision_variable 'used': block_state, link, lower_bound 0, initial_value 0
constraint used_balance:
  decision_variable('used').value - prev(decision_variable('used').value)
    - generator('G1').generation * block.duration = 0,
  for(stage in 1..2);
constraint april: decision_variable('used').value <= 36000, for(stage in 1..2);
```

  `prev(...)` needs ordered blocks: the stages are chronological, typical
  periods, or have one block.  A `VolumeRight` with `reset_month` is the native element for a volume of
  water per season.

**Windows cut by the horizon.**  The first and the last window of the horizon
may have hours that gtopt does not know:

- `sum` in the three windows, and `mean` in `rolling`: the unknown hours count
  as 0.  The row is written only where that cannot remove a solution: a limit
  from above of variables that cannot be negative.  A minimum, an equality, a
  range or a signed variable (`line.flow`) gets no row in a cut window, with
  one warning per constraint.  gtopt does not know the starts before the
  horizon;
- `mean` in `week` and `month`: the mean of the known hours.  The row is always
  written.

**Limits of `rolling`, `week` and `month`** (each one is an error):

- they are terms of the constraint: not inside `abs`, `min`, `max`, `if` or
  another time window;
- the scope is `block` (the default), without `daily_sum`;
- a constraint with `week` or `month` has only that window.  A term outside it
  must have one value in the whole window (`capainst` in one stage, a param);
- `for(...)` selects whole weeks and months.  The window is never cut by the
  clause: a clause without the last block of a window it touches is an error.

A soft `week` or `month` row (`penalty`) has one slack.  It costs `penalty` per
unit of the `sum`; the slack of a `mean` costs `penalty` per unit and hour, so
`penalty 5` is 5 USD/MWh in both forms of an energy limit.

---

## 6. Domain Specifications

By default, a constraint applies to **every** scenario, stage, and block.
Use a `for(...)` clause to restrict the domain:

### Dimension names

| Dimension | Meaning |
|-----------|---------|
| `scenario` | Scenario index |
| `stage` | Stage (investment period) index |
| `block` | Block (operating hour) index |

### Index set forms

| Form | Meaning | Example |
|------|---------|---------|
| `all` | Every index | `stage in all` |
| `N` | Single value | `stage = 3` |
| `N..M` | Range (inclusive) | `block in 1..24` |
| `{N, M, ...}` | Explicit set | `stage in {1, 3, 5}` |
| `{N, M..P, Q}` | Mixed values and ranges | `block in {1, 5..10, 20}` |

### Kinds of stage

Three names take the stages by their kind, not by their uid:

| Name | Stage | Fields |
|------|-------|--------|
| `chronological` | The real hours one after another, each once (a PCP week) | `chronological: true`, not periodic |
| `typical_period` | A typical day or week that repeats: its blocks are in order and its end is linked to its start | `periodic: true`, or `period_hours`, or `sampling: "point"` |
| `load_blocks` | Plain load blocks: each block joins hours of the stage, in no order | neither |

One file then serves a case with an hourly week and later stages of other
kinds, whatever the method that solves them:

```pampl
# the mean of every day; the mean of the stage with plain load blocks
constraint lake_day:
  sum{b in day} dur[b] * turbine('T1').flow <= 24 * 30, for(stage in chronological);
constraint lake_mean scope stage:
  sum{b in stage} dur[b] * (turbine('T1').flow - 30) <= 0, for(stage in load_blocks);
```

The names are valid for `stage` only.  They can be combined with a
`block` set, not with a list of stages.

### Syntax variants

Both `in` and `=` are accepted:

```text
for(stage in {1,2,3})     -- using 'in'
for(stage = 1)            -- using '=' (single value)
```

Unspecified dimensions default to `all`:

```text
for(block in 1..24)       -- all scenarios, all stages, blocks 1-24
```

---

## 7. Comments

Expressions support line comments using `#` or `//`. Everything after the
comment marker to the end of the line is ignored:

<!-- pampl-check: blocks -->
```text
generator('G1').generation <= 100   # limit gen output

generator('G1').generation          // first gen
+ generator('G2').generation        // second gen
<= 300
```

Multi-line expressions with comments are useful for documenting complex
constraints:

<!-- pampl-check: blocks -->
```text
# Total system generation capacity constraint
sum(generator(all).generation)    # MW total
<= 1000                          # system-wide limit
, for(block in 1..24)             # applies to all 24 blocks
```

---

## 8. Examples

### Example 1 — Simple generation cap

Limit generator G1 to 100 MW:

```json
{
  "uid": 1,
  "name": "g1_cap",
  "expression": "generator('G1').generation <= 100"
}
```

### Example 2 — Joint generation limit

The sum of two generators must not exceed 300 MW:

```json
{
  "uid": 2,
  "name": "gen_pair_limit",
  "expression": "generator('TORO').generation + generator('uid:23').generation <= 300, for(stage in {4,5,6}, block in 1..30)"
}
```

### Example 3 — Minimum generation requirement

Generator G1 must produce at least 50 MW:

```json
{
  "uid": 3,
  "name": "min_gen",
  "expression": "generator('G1').generation >= 50"
}
```

### Example 4 — Line flow limit

Restrict flow on line L1_2 to 200 MW:

```json
{
  "uid": 4,
  "name": "flow_limit",
  "expression": "line('L1_2').flow <= 200"
}
```

### Example 5 — Generation-load balance

Generator G1 output must equal demand D1 load:

```json
{
  "uid": 5,
  "name": "gen_demand_balance",
  "expression": "generator('G1').generation = demand('D1').load"
}
```

### Example 6 — Range constraint

Generator output must be between 50 and 250 MW:

```json
{
  "uid": 6,
  "name": "gen_range",
  "expression": "50 <= generator('G1').generation <= 250"
}
```

### Example 7 — Weighted sum with coefficients

Partial contributions from two generators:

```json
{
  "uid": 7,
  "name": "weighted_cap",
  "expression": "0.8 * generator('G1').generation + 0.5 * generator('G2').generation <= 200"
}
```

### Example 8 — Cross-element CHP coupling

Model combined heat-and-power relationship (generation proportional to
load):

```json
{
  "uid": 8,
  "name": "chp_coupling",
  "expression": "generator('CHP').generation - 1.5 * demand('HeatLoad').load = 0"
}
```

### Example 9 — Battery energy limit during peak hours

Limit battery state of energy during peak blocks:

```json
{
  "uid": 9,
  "name": "bess_peak_limit",
  "expression": "battery('BESS1').energy <= 400, for(block in {18, 19, 20, 21})"
}
```

### Example 10 — Scenario-specific constraint

Different limit in scenarios 1 and 2 only:

```json
{
  "uid": 10,
  "name": "scenario_limit",
  "expression": "generator('G1').generation <= 150, for(scenario in {1, 2})"
}
```

### Example 11 — Inactive constraint (disabled)

A constraint that is defined but not active:

```json
{
  "uid": 11,
  "name": "maintenance_limit",
  "active": false,
  "expression": "generator('G1').generation <= 10"
}
```

To enable a constraint only in some stages, give a per-stage schedule in
`active_stages` (one 0/1 entry per stage, or a file field).  A stage with
0 emits no row at all, which is better for LP numerics than a huge
never-binding right-hand side.  Both `active` and `active_stages` must
allow the stage:

```json
{
  "uid": 11,
  "name": "dated_limit",
  "active_stages": [0, 1, 1],
  "expression": "generator('G1').generation <= 10"
}
```

### Example 12 — Zero unserved energy requirement

Force no load curtailment on demand D1:

```json
{
  "uid": 12,
  "name": "no_curtailment",
  "expression": "demand('D1').fail = 0"
}
```

### Example 13 — Generator referenced by numeric UID

Use the bare integer syntax instead of `'uid:3'`:

```json
{
  "uid": 13,
  "name": "gen_uid_limit",
  "expression": "generator(3).generation <= 200"
}
```

### Example 14 — Sum over all generators (budget constraint)

Limit total system generation using `sum()`:

```json
{
  "uid": 14,
  "name": "total_gen_cap",
  "expression": "sum(generator(all).generation) <= 1000"
}
```

### Example 15 — Sum over specific generators

Constrain a subset of generators:

```json
{
  "uid": 15,
  "name": "thermal_limit",
  "expression": "sum(generator('G1', 'G2', 'G3').generation) <= 500, for(block in 1..12)"
}
```

### Example 16 — Sum with coefficient (weighted budget)

Weighted sum of demand served:

```json
{
  "uid": 16,
  "name": "weighted_demand",
  "expression": "0.5 * sum(demand('D1', 'D2').load) <= 200"
}
```

### Example 17 — Balance: total generation equals total demand

System-wide power balance using two `sum()` terms:

```json
{
  "uid": 17,
  "name": "system_balance",
  "expression": "sum(generator(all).generation) - sum(demand(all).load) = 0"
}
```

### Example 18 — Reservoir volume constraint

Limit reservoir volume during dry season:

```json
{
  "uid": 18,
  "name": "reservoir_min_vol",
  "expression": "reservoir('RES1').volume >= 1000, for(stage in {3, 4})"
}
```

### Example 19 — Converter charge/discharge limit

Limit total converter throughput:

```json
{
  "uid": 19,
  "name": "converter_limit",
  "expression": "converter('CV1').charge + converter('CV1').discharge <= 100"
}
```

### Example 20 — Expression with comments

Use `#` or `//` for inline documentation (useful in external files):

```json
{
  "uid": 20,
  "name": "documented_limit",
  "expression": "generator('G1').generation + generator('G2').generation <= 300 # peak capacity"
}
```

### Example 21 — Reserve provision limit

Limit up-reserve provision of a specific provider:

```json
{
  "uid": 21,
  "name": "up_reserve_limit",
  "expression": "reserve_provision('RP1').up <= 50"
}
```

### Example 22 — Reserve zone total up-reserve

Constrain total up-reserve in a zone across all provisions:

```json
{
  "uid": 22,
  "name": "zone_up_reserve_min",
  "expression": "reserve_zone('RZ1').up >= 100"
}
```

### Example 23 — A reservoir modeled in user-constraint text

A hydro reservoir can be expressed entirely in user-constraint text — no native
`reservoir` element — using a `block_state` decision variable (the per-block
volume) plus a balance and a terminal target. The `block_state` variable
creates one volume column per block, an incoming column reachable as the
first-block `prev(...)`, and registers the last block as the cross-phase SDDP
state, so the same machinery the native reservoir uses carries storage across
stages and phases. The release here is a hydro generator; the
`* block.duration` factor turns its power into the volume drawn over each block
(required whenever blocks are not exactly 1 hour — see the duration trap in
[§2](#time-coupling-prev-and-blockduration)).

```json
{
  "system": {
    "decision_variable_array": [
      {
        "uid": 101, "name": "vol", "scope": "block",
        "lower_bound": 0, "upper_bound": 1000,
        "link": true, "block_state": true, "initial_value": 600
      }
    ],
    "user_constraint_array": [
      {
        "uid": 201, "name": "vol_balance",
        "expression": "decision_variable('vol').value - prev(decision_variable('vol').value) + generator('HYDRO').generation * block.duration = inflow * block.duration"
      },
      {
        "uid": 202, "name": "vol_terminal",
        "expression": "decision_variable('vol').value >= 150, for(stage in {12})"
      }
    ]
  }
}
```

Here `inflow` is a named user parameter (a `param inflow = ...;` line of a
[PAMPL file](#pampl-format), or an entry of the JSON `user_param_array`);
`inflow * block.duration` on the right-hand side is the inflow volume of the
block, folded into the row's bound per block. Set it to
`0` for a pure-drawdown reservoir. The terminal `vol >= 150` plays the role of
the native reservoir's `efin`. Stages carrying multiple blocks must set
`"chronological": true` so the within-stage `prev(...)` lag is well-defined.

---

## 9. External Constraint Files

When there are many constraints, store them in a separate file.

### JSON format

```json
{
  "system": {
    "bus_array": [...],
    "user_constraint_file": "constraints.json"
  }
}
```

External JSON file (`constraints.json`):

```json
[
  {
    "uid": 1,
    "name": "gen_limit",
    "expression": "generator('G1').generation <= 100"
  },
  {
    "uid": 2,
    "name": "flow_limit",
    "expression": "line('L1').flow <= 200"
  }
]
```

### PAMPL format

PAMPL (pseudo-AMPL) files provide a more readable syntax with named
constraints, parameters, and comments:

```pampl
# System constraints
param pct_elec = 35;
param seasonal[month] = [0,0,0,100,100,100,100,100,100,100,0,0];

constraint gen_limit "Combined generation limit":
  generator('G1').generation + generator('G2').generation <= 300;

constraint seasonal_limit:
  generator('G1').generation <= pct_elec * seasonal[month];
```

#### Monthly params

`param p[month] = [v_jan, ..., v_dec];` declares a monthly param. It takes
exactly 12 values, January first. A constraint refers to it as `p[month]`
or by its bare name `p`; both forms give the same value. On each stage the
value is the entry for that stage's calendar month (`Stage.month`).
`month` is the only index a constraint may use: `p[1]` and `p[stage]` are
parse errors. `p[month]` also checks that `p` is monthly. If `p` is
written that way but is a scalar or stage-indexed param, the LP build
stops with `parameter 'p' is written 'p[month]' but it is not a monthly
param`.

A monthly param needs `Stage.month`. When a constraint uses a monthly param
on a stage with no `month`, the LP build stops with an error that names
the param and the stage, for example:

```text
UserConstraint monthly parameter 'seasonal' requires stage.month to be set
on stage uid=1 but the stage has no calendar month. ...
```

gtopt never falls back to a default month. Set `"month": "january"` (and
so on) on every stage in `simulation.stage_array` where the constraint is
active. Alternatively, restrict the constraint with `for(stage in {...})`
to stages that have a month.

Monthly and stage-indexed params may appear anywhere a param may: alone,
multiplied by other params, or as the coefficient of a variable
(`seasonal[month] * generator('G1').generation <= 40`). Each factor uses
its value for the stage being built.

#### Stage sets and stage-indexed params

A param can take one value per stage, following AMPL syntax: declare a
set of stage uids, then give `<stage uid> <value>` pairs for the param
over that set.

```pampl
set FORCED_STAGES within stage := 2 5 6;

param forced_flow{FORCED_STAGES} := 2 40.0  5 35.5  6 0;
param cap{FORCED_STAGES} default 100 := 5 80;   # other stages -> 100

constraint toro_cap:
  generator('ELTORO').generation <= cap;
```

The grammar is:

```text
set_stmt     := 'set' IDENT 'within' 'stage' ':=' INTEGER* ';'
indexed_param:= 'param' IDENT '{' SET_IDENT '}' ['default' VALUE_EXPR]
                ':=' (INTEGER NUMBER)* ';'
```

- The elements are separated by whitespace and/or commas, as in an AMPL
  data section.  Data values are numeric literals.
- `within stage` is required.  It states that the elements are stage
  uids.  Stage is the only axis supported.
- A constraint refers to the param by its bare name (`cap` above; `[month]`
  indexes monthly params only).  On
  each stage it resolves to that stage's entry.  A stage that has no
  entry takes the `default` value.  If there is no `default`, the LP
  build stops with an error that names the param and the stage.
- The parser rejects the following: an undeclared set; a set without
  `within stage`; a key that is not a member of the set; duplicate keys
  or elements; a missing value; a set whose name is already used by a
  set or param; and an indexed param whose name is already used.
- A monthly or stage-indexed param has no single value, so another
  param's value expression (`param q = p * 2;`) cannot use it.
- Numeric literals may use an exponent (`1e-05`), here and in every
  other PAMPL value.
- In JSON, a stage-indexed param is
  `{"name": "cap", "value": 100, "stage_uids": [5], "stage_values": [80]}`.
  Here `value` is the default.

#### Variables: `var`

A `var` with attributes declares an LP column.  The constraints of the
file use its bare name:

```pampl
# The unit runs below 10 MW or above 30 MW, never in between.
var high binary "unit runs above the band";
constraint low: generator('U1').generation - 90 * high <= 10;
constraint top: generator('U1').generation - 30 * high >= 0;

var n >= 0, <= 3, integer;        # 0, 1, 2 or 3
var y <= 50 scope stage;          # one value per stage
```

- Attributes, in any order, commas optional: `>= a`, `<= b`, `binary`,
  `integer`, `scope block|stage|phase|global` (default `block`) and a doc
  string.
- Without `>=` the lower bound is **0**.  AMPL would leave the variable
  free; write `>= -100` when it can be negative.
- The column is a [decision variable](#decision-variables-scope-and-where-a-column-is-visible)
  without cost.  It is named after the variable (`module.name` in a file
  with a `module` line).  Other files and the JSON refer to it as
  `decision_variable('module.name').value`.
- Integer variables need a MIP solver.  A continuous phase (`--no-mip`,
  the SDDP levels) relaxes them.
- A `var` **without** attributes (`var slack_cap;`) creates no column: it
  only names the slack of constraint `cap`.

#### Changing the data of an element: `let`

A constraint can only tighten a limit.  `let` changes the data itself, so
it can also loosen one:

```pampl
# The unit may run down to 20 MW (its technical minimum is 80 MW).
let commitment('uc_PANGUE_U1').pmin := 20;
let commitment('uc_GUACOLDA_U3').min_up_time := 11;
# The unit gives this reserve only from 35 MW up.
let reserve_provision('U3_agc').output_min := 35;
```

- The value is a number or an expression of params.  It holds in **every
  stage and block**.
- The element is given by name or by uid (`generator(7)`).
- Fields that can be changed:

| Class | Fields |
|-------|--------|
| `generator` | `pmin`, `pmax`, `capacity` (MW) |
| `commitment` | `pmin` (MW), `ramp_up`, `ramp_down`, `startup_ramp`, `shutdown_ramp` (as in the JSON), `min_up_time`, `min_down_time`, `hot_min_up_time`, `warm_min_up_time`, `cold_min_up_time` (h), `startup_cost`, `shutdown_cost`, `must_run` (0 or 1) |
| `reserve_provision` | `urmin`, `urmax`, `drmin`, `drmax`, `output_min`, `output_max` (MW) |
| `reservoir` | `emin`, `emax`, `efin` (hm³), `fmin`, `fmax` (m³/s) |
| `waterway` | `fmin`, `fmax` (m³/s) |
| `turbine` | `capacity` (m³/s) |
| `battery` | `emin`, `emax` (MWh), `pmax_charge`, `pmax_discharge` (MW) |
| `line` | `tmax_ab`, `tmax_ba` (MW) |

- A member of a configuration commitment (`Commitment.members`) is named
  as in the constraints: `let commitment('uc_CC_diesel').pmin := 20;`.  A
  member has `pmin` and `startup_cost`; the other fields are those of its
  configuration.
- `commitment.pmin` is the technical minimum of a unit that runs;
  `generator.pmin` forces the unit to run.
- The changes are made after all the files are read.  An unknown element,
  or two statements that give one field different values, stops the run.
  The log has one line per change with the old and the new value.
- `exclude_files` / `only_files` of a cascade level remove the variables
  and the constraints of a file, not the changes of its `let` statements.

Optional header clauses go between the name (or description) and the
colon, in any order:

| Clause | Effect |
|--------|--------|
| `penalty <value>` | Soft constraint with a per-unit slack cost `> 0` (`UserConstraint.penalty`) |
| `penalty soft <value>` | Soft constraint at the cost `>= 0` (`penalty_mode: soft`); `penalty soft 0` is a FREE slack |
| `penalty hard` | Hard constraint, spelled out (`penalty_mode: hard`; same as no `penalty` clause) |
| `rhs [v]` | Right-hand side `v` in every stage and block (`UserConstraint.rhs` as a scalar) |
| `rhs [v0, v1, ...]` | Per-block scheduled right-hand side (`UserConstraint.rhs` as `[[v0, v1, ...]]`): one value per block of a single stage.  On a multi-stage case the build fails naming the stage with no value; restrict the constraint with `for(stage in {...})` or use the nested form below |
| `rhs [[s1b1, s1b2, ...], [s2b1, ...], ...]` | Multi-stage scheduled right-hand side: one inner list per stage (in stage order), one value per block of that stage -- the JSON TB matrix `[[stage 1 blocks], [stage 2 blocks], ...]` verbatim.  Entries are value expressions (literals, params, arithmetic).  Rows may differ in length; a stage or block without a value fails the build naming the constraint and the (stage, block) |
| `rhs "field"` | Right-hand side read from an input table, exactly as the JSON string form `"rhs": "field"` (`UserConstraint/<field>.parquet`, or the `file@column` grammar of every field schedule); the name is also the AMPL param of `user_constraint("X").rhs` |
| `scope block\|stage\|phase\|global` | Row granularity (`UserConstraint.scope`); `stage` emits one row per (scenario, stage) and per-block terms must be wrapped in `sum{b in stage}` |

```pampl
# Hourly cap over two daily stages of 3 blocks each (one row per stage)
param base = 40;
constraint g1_cap rhs [[base, base, 60], [50, 50, 2*base]]:
  generator('g1').generation <= 0;

# The same schedule from an input table
constraint g1_cap_file rhs "g1_cap":
  generator('g1').generation <= 0;
```

```pampl
# Stage-average cap: mean of q over the stage <= mean of qmax
constraint avg_cap "stage-average cap" scope stage:
  sum{b in stage} dur[b] * flow_right('q').flow
    - sum{b in stage} dur[b] * flow_right('qmax').flow <= 0;
```

#### Table data: numeric sets, n-D params and `table` (OperatingMap)

Data for operating maps uses standard AMPL syntax.  A
numeric set is a sorted list of breakpoints; a multi-dimensional param
over numeric sets is stored sparse, and `.` marks a missing entry
(absent, never zero):

```pampl
set TGEN := 48.6 51.31;
set TCOND := 22 24.21 26.41;

# Table form (two dimensions): rows TGEN, columns TCOND
param cop{TGEN, TCOND}:  22     24.21  26.41 :=
                 48.6    0.651  0.601  .
                 51.31   0.680  0.640  0.590 ;

# List form (any dimension): keys then value
param qcap{TGEN, TCOND} := 48.6 22 34.77   48.6 24.21 28.9 ;
```

The same data from an external table (a separate `.pampl` file: a set
is declared once), read through Arrow (CSV or Parquet, by extension)
relative to the `.pampl` file; key columns fill the sets (sorted unique
values when the set is empty or new), value columns the params;
`p ~ col` reads column `col` into param `p`:

```ampl
set TGEN;  set TCOND;
table ads_map IN "ads_map.csv": [TGEN, TCOND], cop, qcap ~ QCAP_kW;
read table ads_map;   # optional: the table statement already read it
```

An `OperatingMap` references this data by name (`"param": "param:cop"`
on a value, `"grid": "set:TGEN"` on an axis); units are declared in the
JSON map.  `interp(T, x1, ..., xn)` evaluates T at data arguments
(numbers, params, per-block profiles `[v0, v1, ...]`) with the same
weights as the native map, as a per-block coefficient of a variable
term; `pwl(x, T)` is `interp(T, x)` for a one-dimensional T:

```pampl
constraint ads_cold "cooling output of the ADS":
  cold_out - interp(cop, [48.6, 48.6], [24.1, 25.3])
           * carrier_process('ads').activity = 0;
```

A variable argument (the λ lowering) is stage 2 of the operating map.
Errors name the file and line: a ragged table row, a key outside its
set, an entry given twice, a non-numeric column.

PAMPL files are loaded automatically when referenced:

```json
{
  "system": {
    "user_constraint_file": "constraints.pampl"
  }
}
```

#### Run-time options: `module` and `default` params

A PAMPL file can expose some of its numbers as run-time options, so a
case, the command line or a cascade level changes them without a new
conversion.  The file declares its module once, as its first statement,
and writes each option as an AMPL param with a `default`:

```pampl
module conv_laja;

# options: the converter writes only the default
param costo_ahorro_tucap >= 0, default 50 "Tucapel savings cost [USD/hm3]";
param cap_frac >= 0, <= 1, default 1;
param mixto_en_cap binary, default 0;

# fixed data: `=` (not an option)
param vol_max = 5582;

constraint laja_cap "capped share of the requirement":
  flow_right('laja_der_riego').flow
  - cap_frac * flow_right('laja_qdefm').flow <= 0;
```

- `module NAME;` must be the first statement and appears once.  Every
  param of the file is stored as `NAME.<param>` (`conv_laja.vol_max`),
  and a bare name inside the file resolves to the file's module first,
  then to a global param (a JSON `user_param_array` entry).  Two modules
  can therefore declare the same param name.  `module` is not a
  reserved word: only the exact form `module NAME;` is the statement.
- An option is a scalar `param p ... default v;`.  The attributes come in
  any order, commas optional: `>= a`, `<= b`, `binary`, `integer` and a
  trailing doc string.  The default must satisfy them.  A `default` param
  needs the `module` line (options are named `ampl.<module>.<param>`).
- A param written with `=` (scalar, `[month]` or `{SET}`) is fixed data:
  setting it as an option is an error.

The value of `ampl.conv_laja.costo_ahorro_tucap` comes from, lowest
precedence first:

1. the PAMPL default;
2. the planning JSON, `options.ampl` (module -> param -> number), merged
   key by key over several planning files:
   `{"options": {"ampl": {"conv_laja": {"costo_ahorro_tucap": 100}}}}`;
3. the command line, `--set ampl.conv_laja.costo_ahorro_tucap=100`;
4. a cascade level, `cascade_options.level_array[i].ampl` (same map
   type, that level only: the next level starts again from 1-3).  A
   level with an `ampl` map always builds its own LP.

The global values (2 and 3) are known before the PAMPL files are parsed:
the parser substitutes them for the default, so they reach every use,
also the values it folds into numbers (a `penalty <expr>`, a param
defined from other params, `rhs [...]` lists).  A level value reaches
only the uses resolved when the LP is built (coefficients, constants,
`state()` arguments).  Setting a folded param per level is therefore an
error that names the use, for example `'ampl.conv_laja.pen' cannot be
set per level: the PAMPL parser folded it into a number in penalty of
constraint 'c'`.

Checks (every run, O(number of keys)):

- an unknown module or param in `options.ampl` or a level map is an
  error that lists the nearest declared options (`did you mean
  'ampl.conv_laja.costo_ahorro_tucap'?`); a level key whose module that
  level's `exclude_files` / `only_files` left out is only a warning;
- a value outside the declared `>=` / `<=` / `binary` / `integer` is an
  error;
- a case reloaded from `gtopt_state.json` has no PAMPL file to parse
  again: a new value (`--set` or JSON) of an option that was folded into a
  number is an error that names the use; the options resolved at LP build
  can still be changed there;
- one INFO line per option with its effective value and source
  (`ampl.conv_laja.cap_frac = 1 (default; default 1)`); the source
  (`default`, `json`, `cli`, `level:<name>`) and the declared default
  are stored on the param (`user_param_array[].source` / `default`), so
  `gtopt_state.json` records the effective values.

`gtopt --list-ampl-options case.json` loads the case and prints every
declared option (module, name, default, effective value, domain, source,
doc) without building an LP.

A case without a `module` line and without `options.ampl` behaves exactly
as before: no param is renamed, no new JSON member is written.

### Multiple external files

Use `user_constraint_files` (plural, array) to load multiple files
independently. Each file is parsed with auto-incremented UIDs to avoid
collisions:

```json
{
  "system": {
    "user_constraint_files": [
      "laja.pampl",
      "maule.pampl"
    ]
  }
}
```

This keeps each constraint set self-contained and avoids combining
files. Both `user_constraint_file` (singular) and
`user_constraint_files` (plural) can coexist — all sources are
accumulated.

### Combining inline and external

Both `user_constraint_array` and external files can be used
simultaneously. Constraints from all sources are accumulated:

```json
{
  "system": {
    "user_constraint_array": [
      {"uid": 1, "name": "inline_limit", "expression": "..."}
    ],
    "user_constraint_files": ["more_constraints.pampl"]
  }
}
```

### Multi-file merge

When loading from multiple JSON files (the standard GTOpt pattern),
constraints from all files are accumulated via `System::merge()`:

```bash
gtopt base.json overrides.json
```

---

## 10. Formal Grammar (BNF)

```text
constraint     := expr comp_op expr [',' for_clause]
               |  number comp_op expr comp_op number [',' for_clause]

expr           := add_expr

add_expr       := mul_expr (('+' | '-') mul_expr)*

mul_expr       := unary (('*' | '/') unary)*

unary          := ('+' | '-') unary
               |  primary

primary        := number
               |  '(' add_expr ')'
               |  sum_expr
               |  abs_expr              -- F5: absolute value
               |  minmax_expr           -- F7: min / max envelope
               |  if_expr               -- F8: data-only conditional
               |  prev_expr             -- previous-block / incoming lag
               |  state_expr            -- state-column typing assertion
               |  element_ref
               |  scalar_ref            -- options.X / system.X / stage.X / block.duration
               |  IDENT [ '[' 'month' ']' ]   -- parameter reference

-- Linearity rules (enforced at parse time):
--   * At most one operand of every '*' may contain a decision variable;
--     the other must be free of variables: numbers, named params (scalar,
--     monthly, stage-indexed — resolved per stage at LP build) and
--     `[...]` profiles.  options./system./stage. scalars count as
--     variable-bearing; `block.duration` is the one scalar that may
--     multiply a single variable term (recorded as a per-block Δt
--     weight).  A single element reference may be an element
--     parameter: the product is kept and the LP build allows at most
--     one LP-variable factor per term (element parameters are read
--     per block).
--   * The right operand of every '/' must fold to a nonzero numeric
--     constant (no variable, no param).
--   * `IDENT[month]` is a synonym of the bare IDENT for a monthly param
--     (the stage's calendar month picks the entry); no other index.
--   * Any subexpression made of numeric literals is constant-folded.
--   * abs / max / min are not allowed inside a RANGE constraint
--     (`lo <= expr <= hi`): only single-sided `<=` / `>=` are convex.
--     if-then-else is linear and may appear in a range.
--   * prev(...) and state(...) take a single element_ref and do not nest.

element_ref    := element_type '(' element_id ')' '.' IDENT

scalar_ref     := ('options' | 'system' | 'stage' | 'block') '.' IDENT

prev_expr      := 'prev' '(' element_ref ')'

state_expr     := 'state' '(' element_ref ')'

sum_expr       := 'sum' '(' element_type '(' id_list [':' predicates] ')'
                  '.' IDENT ')'
               |  'sum' '{' IDENT 'in' time_window '}'
                  [ 'dur' '[' IDENT ']' '*' ] mul_expr   -- time aggregation
               |  'mean' '{' IDENT 'in' time_window '}' mul_expr
time_window    := 'stage' | 'day' | 'week' | 'month'
               |  'rolling' '(' NUMBER ')'               -- hours

predicates     := predicate (('and' | '&&') predicate)*

predicate      := IDENT pred_op (number | STRING | '{' value_list '}')

pred_op        := '=' | '==' | '!=' | '<>' | '<' | '<=' | '>' | '>=' | 'in'

abs_expr       := 'abs' '(' add_expr ')'

minmax_expr    := ('max' | 'min') '(' add_expr (',' add_expr)+ ')'

if_expr        := 'if' if_cond 'then' '(' add_expr ')'
                  [ 'else' '(' add_expr ')' ]

if_cond        := if_atom (('and' | '&&') if_atom)*

if_atom        := index_dim if_cmp_op number
               |  index_dim 'in' '{' number_or_range (',' number_or_range)* '}'

if_cmp_op      := '=' | '==' | '!=' | '<>' | '<' | '<=' | '>' | '>='

number_or_range := number
                |  number '..' number

id_list        := 'all'
               |  element_id (',' element_id)*

element_id     := STRING          -- name: 'G1' or 'uid:3'
               |  number          -- bare UID: 3 → uid:3

element_type   := <any class of §3>  -- generator, demand, line, battery,
                                     -- reservoir, lng_terminal, gas_pipe, …
                                     -- (+ simple_commitment, filtration)

comp_op        := '<=' | '>=' | '='

for_clause     := 'for' '(' index_spec (',' index_spec)* ')'

index_spec     := index_dim ('in' | '=') index_set

index_dim      := 'scenario' | 'stage' | 'block'

index_set      := 'all'
               |  '{' index_values '}'
               |  number '..' number
               |  number

index_values   := index_value (',' index_value)*

index_value    := number
               |  number '..' number

comment        := ('#' | '//') <anything to end of line>

STRING         := '"' <characters> '"' | "'" <characters> "'"
IDENT          := [a-zA-Z_][a-zA-Z0-9_]*
number         := ( [0-9]+ ['.' [0-9]*] | '.' [0-9]+ )
                  [ ('e' | 'E') ['+' | '-'] [0-9]+ ]   -- 1, 2.5, .5, 1e-05
```

**Reserved keywords.** The tokens `abs`, `max`, `min`, `if`, `then`,
`else`, `and`, `in`, `all`, `sum`, `for`, `state`, `prev`, `dur`, `day`,
`month`, `scenario`, `options`, `system`, `stage`, `block` and every
element class name of §3 are reserved by the grammar above — they cannot
be used as parameter or set names.

---

## 11. Error Diagnostics

When a constraint expression fails to parse, the parser throws a
`gtopt::ConstraintParseError` (which derives from `std::invalid_argument`
for backward compatibility). The error's `what()` includes:

1. A column indicator (1-based) pointing at the offending token.
2. The original source line.
3. A caret (`^`) under the exact column.
4. An optional `hint:` line suggesting a fix.

For example, the non-linear product
`(generator('G1').generation + 1) * (generator('G2').generation + 1) <= 100`
yields:

```text
Parse error at column 34: Non-linear product: both sides of '*' contain
decision variables; a product is linear only when at most one factor is a
variable (constants and params are coefficients)
  (generator('G1').generation + 1) * (generator('G2').generation + 1) <= 100
                                   ^
  hint: at least one operand of '*' must be a constant or a param (no
  decision variable)
```

Division by zero, division by a variable, unterminated string literals,
stray characters, missing attributes after `.`, unknown `for`-clause
dimensions, and malformed index sets are all reported with the same
caret + hint format.

The `ConstraintParseError` type also exposes its components programmatically:

```cpp
try {
  auto expr = ConstraintParser::parse(...);
} catch (const gtopt::ConstraintParseError& e) {
  std::cerr << e.what();       // formatted caret + hint
  e.message();                  // raw diagnostic text
  e.hint();                     // suggestion (may be empty)
  e.column();                   // 0-based byte offset into the source
}
```

Because `ConstraintParseError` inherits from `std::invalid_argument`,
existing `catch (const std::invalid_argument&)` handlers continue to
work unchanged.

### `constraint_mode` — runtime error policy

Some user-constraint errors only surface at LP-construction time, not
at parse time. Examples:

- Non-convex `abs(x) >= k` (wrong side of the inequality)
- Non-convex `c * max(…)` with a sign that violates convexity
- Nested `abs`/`min`/`max`/`if` inside another wrapper (v1 limit)
- Unknown user parameter name referenced from an expression

The `constraint_mode` option in `PlanningOptions` (alongside
`demand_fail_cost`, `scale_objective`, etc.) controls how these
runtime errors are treated:

| Value     | Behavior                                                            |
|-----------|---------------------------------------------------------------------|
| `normal`  | Log a warning/error and silently drop the offending constraint.     |
| `strict`  | **(Default.)** Abort the LP build with a diagnostic.                |
| `debug`   | Same as `strict`, plus verbose per-row lowering trace at `info`.    |

Example:

```json
"options": {
  "constraint_mode": "debug"
}
```

Running in `debug` mode is the recommended way to author a new
user constraint — it prints the lowered rows so you can sanity-check
which LP columns were picked up.

> **Tip.** Non-convex / unknown-parameter errors are only recoverable
> in `normal` mode because the constraint is dropped entirely. If you
> want a non-strict build *and* also want the author to notice the
> problem, grep the logs for `non-convex` or `unknown parameter`.

### Resolver-time source-location diagnostics

Resolver-time errors (e.g. `unknown generator name 'GX'`) also report
the offending token's source column, derived from
`ConstraintTerm::column` (parser-stamped, 1-based). Example for
`generator('g1').generation + generator('does_not_exist').generation
<= 100`:

```text
user_constraint 'X' at column 30: cannot resolve element reference
'generator(does_not_exist).generation' (block 1) — unknown generator
name 'does_not_exist' — did you mean: g1?
```

The `at column 30` clause indexes into the *expression string* (not a
file path) — column 30 points to the start of the second `generator`
token. For a long composite LHS the column lets you jump straight to
the bad ref without re-scanning the string by eye. Same shape as
the parse-time `Parse error at column N` reports above.

> **Note.** Today the column is populated for bare element refs,
> singleton scalars (`system.scale_objective`), and bare parameter
> names. Wrapper-shape terms (`sum(...)`, `abs(...)`, `min/max(...)`,
> `if-then-else`, `state(...)`) carry an *outer* term with `column = 0`
> (the "unset" sentinel); the inner element refs nested inside them
> DO get their own columns through recursive parsing, so failures
> inside a wrapper still surface a source location pointing at the
> exact inner ref.

### Limits and validation

PAMPL files and user-constraint expressions can come from third parties
(converters, shared cases, the GUI, the web service), so both parsers
treat them as untrusted input.  Every resource an input can make them
consume is bounded, and inputs that would parse into a wrong LP are
rejected with a diagnostic.

**Limits** (`options.sanity_options.pampl_limits`, all optional):

| Field                        | Default    | Bounds                                                     |
|------------------------------|------------|------------------------------------------------------------|
| `enable`                     | `true`     | master switch of the limits and checks below               |
| `max_file_bytes`             | 67108864   | size of a `.pampl` file (checked before it is read)        |
| `max_statements`             | 1000000    | constraints + params + sets + var names per file           |
| `max_expression_tokens`      | 1000000    | tokens of one constraint expression                        |
| `max_nesting_depth`          | 256        | parentheses, unary signs, `abs`/`min`/`max`/`if`/`sum` bodies, param value expressions (clamped to 1..1024) |
| `max_identifier_length`      | 256        | param, set, var, constraint and attribute names            |
| `max_string_length`          | 4096       | quoted element names and descriptions [bytes]              |
| `max_expansion_size`         | 1000000    | entries of an index range (`1..N`), an `if ... in {a..b}` set, a stage set, a coefficient profile `[...]` and an `rhs [...]` list (clamped to 10000000) |
| `max_abs_value`              | 1e15       | absolute value of a literal, a folded coefficient, an RHS or range bound, a param value or a penalty |
| `reject_reserved_names`      | `true`     | a param / set / var may not be named after a keyword (`sum`, `for`, `if`, `in`, `all`, `month`, ...), a PAMPL keyword (`param`, `penalty`, `rhs`, ...), an element type (`generator`, ...) or a singleton class (`stage`, `block`, `options`, `system`) |
| `reject_trivial_constraints` | `true`     | a constraint without any variable or param term (`0 >= 1`, always true or always false) and a range whose lower bound exceeds its upper bound |
| `require_utf8`               | `true`     | the whole file (strings, comments) must be valid UTF-8     |

A non-positive size value means the default.  `enable = false` restores
the unbounded pre-hardening behaviour, except for the guards whose
absence is a crash or a poisoned LP, which are always on:

- the nesting-depth cap (256, or `max_nesting_depth` up to 1024): the
  parsers are recursive and the stack must stay bounded;
- the expansion cap of 10000000 entries (`hard_max_expansion_size`):
  a range such as `0..2147483647` is a few bytes of input and must not
  allocate gigabytes;
- NaN and Inf: a product, quotient or param value that overflows
  (`1e200 * 1e200`), and a division by zero in a param value, are
  errors;
- input after a complete constraint (`x = 1 = 2`, `x <= 5 y`,
  `x <= 5, foo`) is an error instead of being dropped;
- a `;` inside a comment or a quoted name no longer ends a statement
  (`x <= 10 # old; y <= 3` used to turn the commented-out text into a
  live constraint);
- duplicate params (any kind), duplicate constraint names and a
  `constraint NAME: ;` without an expression are errors inside one file;
- comma-separated `[...]` lists (`rhs`, `[month]`) need their commas
  (`rhs [40 -10 60]` used to read as `[30, 60]`);
- a `penalty` is a finite cost `>= 0` (a negative one used to make the
  constraint hard silently);
- a bare `penalty 0` is an error: it used to make the constraint
  hard, but 0 always means 0 -- write `penalty soft 0` (free slack) or
  `penalty hard`.  `hard` and `soft` are reserved words;
- control characters (NUL, ESC, newline, ...) inside a quoted string are
  errors, and diagnostics never echo a raw control byte (no terminal
  escape injection through an error message);
- a UTF-8 byte-order mark at the start of a file is skipped.

With `enable = true` (the default) `load_user_constraints` also rejects
a param that a second PAMPL file (or the JSON `user_param_array`)
already defines: previously the LP silently read the last definition.

**Diagnostics.**  A PAMPL error is a `gtopt::PamplParseError` (derived
from `std::invalid_argument`) whose `what()` reads

```text
PAMPL error at cases/x/agreements.pampl:42:17: constraint 'c3': unexpected 'junk' after the end of the constraint (hint: ...)
```

with the 1-based line and column (bytes) of the offending token; the
parts are available as `line()`, `column()` and `message()`.  With
`enable = true` the expression of every *active* constraint is parsed
while the file is read, so an expression error carries the file
location too (inactive constraints are never built and are not
validated).

The Python checker `gtopt_check_pampl` applies the same limits with the
same defaults (check id `limits`), so a file it passes is not rejected
by gtopt for a limit.

Example (raise the file size cap, keep everything else):

```json
"options": {
  "sanity_options": {"pampl_limits": {"max_file_bytes": 268435456}}
}
```

---

## 12. Constraint Directives

A `directive` is typed metadata attached to a UserConstraint that
classifies its family and carries a policy payload (soft-penalty tier,
aggregation scope, gating, …). The directive is a JSON sibling field
on the UserConstraint, NOT part of the expression string — so the
expression stays pure math and the policy lives in one auditable place.

Directives replace the legacy practice of detecting constraint families
by name regex inside converters (`_RegRange_`, `Gas_MaxOpDay\d+_`,
…) and assigning soft-penalty tiers via Python constants. With a
directive present the JSON self-describes:

```json
{
  "uid": 1337,
  "name": "csflw_regrange_e1",
  "expression": "... commitment + reserve_provision ...",
  "directive": { "kind": "regrange", "penalty": 1000.0 }
}
```

The gtopt-side `UserConstraint::directive` picks it up;
`UserConstraintLP::effective_penalty()` makes the directive's
`penalty` win over the scalar `penalty` field at LP-build time, so
the directive is the single source of truth for soft-tier policy.

### 12.1 Discriminator (`kind`)

The `kind` string is the family discriminator — lowercase canonical
name, ASCII case-insensitive on read.

| `kind`              | Valid payload fields                | Implies                |
|---------------------|-------------------------------------|------------------------|
| `regrange`          | `penalty` (optional)                | —                      |
| `reserve_prov_sum`  | `penalty` (optional)                | —                      |
| `daily_budget`      | `penalty`, `scope` (both optional)  | `daily_sum = true`     |
| `hydro_floor`       | `scope` (optional gate-ref tag)     | —                      |
| `max_starts_window` | `window_hours` (required, > 0)      | `daily_sum = true` iff `window_hours == 24` |

Validation at JSON-load time: `ConstraintDirective::valid_for_kind()`
rejects payloads that populate fields outside the discriminator's
allowed set. See `include/gtopt/constraint_directive.hpp` for the C++
schema.

### 12.2 `regrange` — PLEXOS regulation-range UC

PLEXOS `*_RegRange_e1` / `_e2` constraints couple `commitment(g).status`
to `reserve_provision(g, .).{up|dn}`. Under LP-relax their tight
implied-bounds chain renders the LP structurally infeasible at
continuous status values; the directive's `penalty` (typically
`1000.0`) converts the infeasibility into a finite-cost slack that
LP-relax can absorb.

```json
{
  "name": "uc_regrange_e1",
  "expression": "alpha * commitment(\"uc_g\").status - reserve_provision(\"rp_g\").up - reserve_provision(\"rp_g\").dn >= 0",
  "directive": { "kind": "regrange", "penalty": 1000.0 }
}
```

Here `alpha` is a named param (the PLEXOS regulation-range coefficient)
and `rp_g` the reserve provision of unit `g`; a `reserve_provision`
reference takes one id and exposes `.up` and `.dn`.

### 12.3 `reserve_prov_sum` — pure reserve aggregator

`Σ reserve_provision(g, R).{up|dn} ≥ requirement` shape (3+
`reserve_provision` refs, no `commitment` / `generator` / `battery` /
`line`), plus the `*Calculation` definitional rows that define
per-zone requirements. Same soft-tier rationale as `regrange`.

```json
{
  "name": "csf_lw_minprov",
  "expression": "reserve_provision(\"p1\").up + reserve_provision(\"p2\").up + reserve_provision(\"p3\").up >= 10",
  "directive": { "kind": "reserve_prov_sum", "penalty": 1000.0 }
}
```

### 12.4 `daily_budget` — per-day cumulative cap

Per-day cumulative budget on a `Σ` aggregator (typical scope tags:
`fuel:GAS`, `owner:CSF`, `gas_maxopday:<suffix>`). The directive
implies `daily_sum = true` at LP-build time without requiring the
field to be set explicitly. For PLEXOS Gas_MaxOpDay the converter
stamps the directive on the consolidator's output so the JSON
self-describes which PLEXOS fuel-owner group the row consolidates.

```json
{
  "name": "Gas_MaxOpDay_Enel",
  "expression": "sum(generator(all: fuel=\"GAS\").generation) <= 800",
  "daily_sum": true,
  "constraint_type": "energy",
  "directive": { "kind": "daily_budget", "scope": "gas_maxopday:Enel" }
}
```

`fuel` filters on each generator's `Generator.fuel` reference (the Fuel
named `GAS`, or `fuel = <uid>`).  The filter keys are those of the
[§5 metadata table](#filtering-sumall-with-predicates); a predicate on
any other key is a build error.

### 12.5 `hydro_floor` — gated reservoir floor

Reserved for the P2 follow-up. A reservoir floor that should only
bind when a referenced commitment binary is active (e.g.
`reservoir.volume >= 50` only when the unit is on). The `scope` tag
carries the gating element ref. Step 1 honours the directive's
presence in the JSON schema; LP-build currently treats it as a
pass-through (no gate semantics yet — needs P2 ordered-time
primitives).

### 12.6 `max_starts_window` — rolling startup count cap

`Σ_{τ ∈ window(N h)} commitment(g).startup ≤ MaxStarts(g)` shape.
Required field `window_hours` carries the rolling-window length in
hours; `24` is the canonical daily alias (the directive implies
`daily_sum = true` in that case), `168` the canonical weekly window.

```json
{
  "name": "max_starts_per_day_G1",
  "expression": "sum(commitment(\"uc_G1\").startup) <= 5",
  "directive": { "kind": "max_starts_window", "window_hours": 24 }
}
```

Wider rolling windows (e.g. `window_hours: 48` for a 2-day rolling
cap) are wired in the schema but the LP-build path needs P2 to
emit the right shape — for now they fall through to the same
daily aggregator as the `24` case. Tagged for Step 4b v2 / P2.

### 12.7 Backwards compatibility

`directive` is OPTIONAL on every UserConstraint. JSON written before
the scaffold landed (`UserConstraint.directive == std::nullopt`) is
treated exactly as before — `UserConstraintLP` falls through to the
scalar `penalty` and explicit `daily_sum` fields. Converters can
add directives incrementally: any constraint without one keeps
behaving identically.

---

### Operating orders of other countries

`gtopt-daily build --instructions NAME` reads a template with the orders of a
system operator: `amm` (Guatemala), `coes` (Peru), `cammesa` (Argentina),
`ons` (Brazil), `cno` (Colombia), and `NAME_historial` for the expired ones.
These functions write the parts that depend on the case:

| Function | Text it writes |
|----------|----------------|
| `horas_uc(desde, hasta)` | Hours of the hourly week with unit commitments; every row with a `var x binary;` must use it |
| `unidades('PLANT')` | List of the units, for one row per unit |
| `unidades_con_reserva('AGC')` | List of the units that offer a reserve service |
| `potencia_minima('UNIT')` | `Commitment.pmin` of the case, a number [MW] |
| `consumo('D')`, `consumo_previo('D')` | Load of a demand, now and one hour before [MW] |
| `intercambio('NAME')` | Flow of a flowgate or of a line [MW] |
| `combustible('FUEL')`, `combustible_diario('FUEL')` | Fuel burnt in one hour, or in a day [fuel unit] |
| `tabla('name', 'LAKE', 'formula')` | Number by the useful volume `util` [%] at the start of the stage and the `month` (an operation table) |

A row is left out, with the reason as a comment, when the case lacks the
plant, the line or the fuel. Rules that the language refuses have a form
that works:

| Rule | Form that works |
|------|-----------------|
| Mean that skips some hours | A variable `w` with `w >= flow` only in the hours that count, and the limit on the sum of `w` |
| Sum of the changes of a day | `w >= x - x_prev` and `w >= x_prev - x`, and the limit on the sum of `w` (`abs` inside a sum is refused) |
| Operation table times a binary | Two rows: `x <= table` and `x - M * z <= 0` |
| Delay of more than one hour | `Waterway.travel_time`; `prev` looks one block back |

## 13. Comparison with AMPL

### AMPL equivalents

```ampl
# ── gtopt: simple capacity constraint ──
# generator('G1').generation <= 100
# AMPL:
subject to g1_cap:
  generation["G1"] <= 100;

# ── gtopt: sum over element group ──
# sum(generator('G1','G2','G3').generation) <= 500, for(block in 1..12)
# AMPL:
subject to thermal_limit {b in 1..12}:
  sum{g in {"G1","G2","G3"}} generation[g,b] <= 500;

# ── gtopt: budget constraint (sum over all) ──
# sum(generator(all).generation) <= 1000
# AMPL:
subject to budget_constraint:
  sum{g in GENERATORS} generation[g] <= 1000;

# ── gtopt: cross-element balance ──
# sum(generator(all).generation) - sum(demand(all).load) = 0
# AMPL:
subject to balance:
  sum{g in GENERATORS} generation[g] - sum{d in DEMANDS} load[d] = 0;

# ── gtopt: weighted sum with domain ──
# 0.8 * generator('G1').generation + 0.5 * generator('G2').generation <= 200,
#     for(stage in {4,5,6}, block in 1..30)
# AMPL:
subject to weighted_cap {s in STAGES, b in BLOCKS: s in {4,5,6} and b >= 1 and b <= 30}:
  0.8 * generation["G1",s,b] + 0.5 * generation["G2",s,b] <= 200;
```

### Key differences from AMPL

| Aspect | AMPL | GTOpt |
|--------|------|-------|
| Element access | `generation["G1",s,b]` | `generator('G1').generation` |
| Element by UID | Not applicable | `generator(3).generation` |
| Sum syntax | `sum{g in SET} expr` | `sum(element_type(list).attr)` |
| Index sets | `{s in STAGES: s >= 4}` | `for(stage in {4,5,6})` |
| Constraint name | `subject to name:` | `"name": "..."` field |
| Comments | `#` only | `#` and `//` |
| File format | `.mod` text file | JSON field or external file |
| Scope | Full modeling language | LP constraints only |
| Set definitions | Explicit `set GENERATORS;` | Implicit from system model |

### Design philosophy

The GTOpt constraint language is intentionally **narrower** than AMPL:

- **No set definitions needed**: Element sets are implicit from the system
  model. `sum(generator(all).generation)` automatically sums over all
  generators in the system, without requiring a `set GENERATORS;` declaration.

- **Element-centric**: Variables are accessed via element references
  (`generator('G1').generation`) rather than indexed arrays
  (`generation["G1",s,b]`). This is more natural for power system engineers.

- **JSON-native**: Constraints live in JSON files alongside the rest of the
  case definition, enabling programmatic generation from scripts and GUIs.

---

## 14. Best Practices

1. **Name constraints meaningfully**: use descriptive names like
   `gen_pair_limit` or `night_battery_reserve`, not `c1` or `test`.

2. **Start without domain restrictions**: let the constraint apply to all
   time steps first, then narrow with `for(...)` as needed.

3. **Use UIDs for stability**: `generator('uid:5')` or `generator(5)` is
   stable across name changes; `generator('TORO')` breaks if the generator
   is renamed.

4. **Prefer `sum()` over manual expansion**: use
   `sum(generator(all).generation)` instead of listing every generator
   individually — it's shorter, self-documenting, and auto-adapts when
   generators are added or removed.

5. **Use comments to document intent**: add `# ...` or `// ...` comments
   to explain *why* a constraint exists, not just what it does.

6. **Set `active: false` for debugging**: disable a constraint without
   removing it from the file.

7. **Use external files for large constraint sets**: when you have more than
   ~10 constraints, move them to a separate file referenced by
   `user_constraint_file`.

8. **Validate with `use_single_bus: true` first**: check that your
   constraints are feasible in a simple model before adding network
   constraints.

9. **Check LP feasibility**: if adding user constraints makes the problem
   infeasible (`status != 0`), check `output/Demand/fail_sol.csv` for
   unserved demand.

---

## 15. See Also

- **[Irrigation Agreements](irrigation-agreements.md)** — Laja and Maule
  agreement modeling, FlowRight/VolumeRight entities, PLP comparison
- **[Input Data Reference](input-data.md)** — Full JSON input format specification
  (§3.18 for UserConstraint fields)
- **[Mathematical Formulation](formulation/mathematical-formulation.md)**
  — LP/MIP formulation details
- **[Planning Guide](planning-guide.md)** — Step-by-step planning guide
- **[Usage Guide](usage.md)** — Command-line options and output interpretation
