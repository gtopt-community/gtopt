# gtopt-net hydro: hydro-network hygiene

`gtopt-net hydro-check`, `hydro-reduce` and `hydro-recover` are the hydro
counterpart of the electrical hygiene of `gtopt-net` (leaf elimination,
exact reduction).  They find what lets water be dumped, circulate,
appear or vanish at no cost. These defects make the water value 0 or
negative for no physical reason, and through it the nodal prices.
The tools then remove the network elements that carry no information,
without changing the optimum.

- Checks are cheap and on by default: one pass over the water graph plus
  one small table read per file-backed field.
- Every transformation is opt-in.
- A transformation is either **exact** (same objective, removed columns
  recovered) or a **model change** that is listed in the mapping and in
  the log.

Code: `scripts/gtopt_reduce_network/_hydro_check.py`,
`_hydro_reduce.py`, `_hydro_recover.py`.  The water graph is shared in
`scripts/gtopt_shared/hydro_graph.py`.

## The water graph

Nodes are junctions.  Every LP column that moves water is an arc:

| Arc | From → to | Cost the check uses |
|-----|-----------|---------------------|
| waterway | `junction_a` → `junction_b`, or out of the system when `junction_b` is unset | `fcost` (+ spill O&M on a reservoir's spill waterway: `_ver`, `Vert_`, `type = "spill"`) |
| turbine (built-in mode) | `junction_a` → `junction_b`, or to the sea | generates (never free), unless `drain = true` |
| junction drain | out | `drain_cost` (+ spill O&M on a reservoir's junction) |
| storage drain | reservoir → `spill_junction`, or out (`spillway_cost` set, `spillway_capacity` ≠ 0) | `spillway_cost` + spill O&M |
| flow right | return `junction_a` → `junction_b`, or withdrawal out | bounded by `fmax` |
| bypass | `FlowRight.use_bypass` | `bypass_cost` |
| outflow Flow | `direction = -1` | forced |

Scheduled fields (inline arrays or `<input_directory>/<Class>/<name>`
tables) are reduced to their extreme over the horizon.  Costs and floors
use the minimum and capacities use the maximum.  `--no-schedules` skips
the table reads.  The spill O&M cost is `Reservoir.spill_om_cost`, else
`model_options.spill_om_cost`, else the built-in default (1 USD/hm³).

## Checks (`gtopt-net hydro-check CASE.json`)

| Check | Kind | Severity | What it means |
|-------|------|----------|---------------|
| `cycles` | `energy` | warning | A cycle crosses a generating turbine with no losses. Water can be turbined again and again, bounded only by capacities. |
| | `free` | info (warning if lossy) | Zero-cost circulation: degenerate. With a lossy arc it is a free dump. |
| | `costed` | info | The circulation is priced: harmless. |
| `free_exits` | `dump` | warning | A zero-cost exit that a reservoir reaches through free, non-generating columns. The reservoir can be emptied for free, bypassing its spill O&M cost. |
| | `ror` | info | The free spill of a run-of-river junction. No reservoir reaches it for free. |
| `reservoir_spill` | `no_spill` | warning | A reservoir with no spill route and no `efin_cost`. A full reservoir must turbine, so the water value can turn negative. |
| | `no_spill_efin_cost` | info | The same, but with a soft end target. |
| `dangling` | `bad_ref` | error | A reference to a missing junction or generator. |
| | `dead_end` | warning | Water arrives and nothing leaves. |
| | `stranded_turbine` | warning | The discharge reaches neither an exit nor storage. |
| | `dry`, `isolated` | info | No water source; connected to nothing. |
| `direction` | `reversible_one_way` | warning | `fmin < 0` on a waterway whose direction is physically fixed: a spill, generation, filtration or extraction role, a turbine on it, an outflow, or `type` river / tailrace / penstock. |
| | `reversible_canal` | info | `fmin < 0` on a plain canal. |
| `fmin_spill` | `fictitious_spill` | warning | A flow floor (waterway `fmin`, flow-right `fmin` / `target`) that a reservoir upstream can meet by spilling below its crest (`spill_mode = free`). The reach stops at reservoirs. Fix the floor (cap it by the reachable water, or use a state rule) or use `spill_mode = overflow`. Never change the spill routes to meet a floor. |
| `ror_chains` | `collapsible`, `series_with_spill` | info | Run-of-river series turbine → junction → turbine, with the reason when the collapse is not exact. |

| Flag | Default | Description |
|------|---------|-------------|
| `--skip CHECK` | none | skip a check (repeatable) |
| `--no-schedules` | off | do not read file-backed schedules |
| `--json FILE` | none | full report (findings, counts, reduction preview) |
| `--fail-on {never,error,warning}` | `never` | exit 1 on findings of this severity or worse |
| `--show {warning,info,none}` | `warning` | findings printed to stderr |

The summary on stdout gives counts per check and severity. It also
gives the `reduction_preview`: how many exact reductions `hydro-reduce`
would make.

## Transformations (`gtopt-net hydro-reduce CASE.json`)

| Flag | Kind | Effect |
|------|------|--------|
| `--pass-through` | exact | Folds a junction with one inlet and one outlet. The junction has no storage, no inflow, no flow right and no user constraint. Either the outlet is a plain waterway (lossless, no travel time, `fmin = 0`, scalar `fcost` / `fmax`), or the inlet is one and the outlet is a turbine, or the only outlet is the junction's drain. The kept column takes the far end, the summed cost and the smaller bound. A turbine never takes a cost. |
| `--ror-series` | exact | `T1 → J → T2` with `J` fed only by `T1` and drained only by `T2`. `T1` now discharges where `T2` did, `T1.capacity` becomes `min(cap1, cap2)`, and `T2` and `J` are removed. |
| `--ror-mode coupled` (default) | exact on any network | Keeps `T2`'s generator, tied to `T1`'s by one user constraint per block, `g2 = (pf2 η2 / pf1 η1) g1`. |
| `--ror-mode merged` | exact on one bus | One turbine with the cumulative production factor `pf1 η1 + pf2 η2` and one generator. Bounds are per unit of flow (`q ≤ min(pmax_i / rate_i)`) and the cost is rate-weighted. Pairs on different buses, or with generator fields other than `pmax` / `pmin` / `gcost` / `capacity`, are skipped. |
| `--fix-direction` | model change | Clips a negative `fmin` of a physically one-way waterway at 0. It is exact only if the reverse flow was not used. A file-backed `fmin` is listed and left alone. |
| `--cut-arc WATERWAY` | model change | Removes a waterway, for example to break a cycle. |
| `--protect-junction J` | – | Never removes `J`. |
| `--dry-run` | – | Counts and mapping only. |

A series is left alone, and listed under `skipped` in the result, when it
has any of:

- an intermediate spill, inflow or drain;
- a drain turbine;
- a scheduled or head-dependent production factor
  (`ReservoirProductionFactor`, `main_reservoir`);
- a travel time or a regulation pond;
- a user constraint naming the junction, the downstream turbine or its
  generator.

Inline user constraints are parsed. A `user_constraint_file` blocks every
removal.

The mapping (`<output>.hydromap.json`) records every action and every
model change.

## Recovery (`gtopt-net hydro-recover OUT_DIR --mapping MAP -o DIR`)

Reads `Generator/generation_sol`, `Turbine/flow_sol` and
`Waterway/flow_sol` of the reduced run (any output layout) and writes
`hydro_recovered.parquet`, with columns scenario / stage / block, class,
name, uid, attribute and value:

- the flow of each removed waterway, or the drain of each removed
  junction: the flow of the column that absorbed it;
- the flow of each removed turbine: the head turbine's flow;
- `merged`: the generation of each plant, `g_i = rate_i / rate_cum · g`.

The certificate on stderr gives the largest `coupled` residual
`|g2 − r g1|` in MW.

## Exactness

`gtopt_reduce_network/tests/test_hydro_equivalence.py`, with `GTOPT_BIN`
set, runs HiGHS on one thread.  The case is a reservoir feeding
`T0 → J1 → W1 → J2 → T1 → J3 → T2 → J4 (drain)`, on two buses joined by
a 40 MW line, with block-varying demand and three thermal units.  All
four junctions are removed: 2 pass-through and 2 series.  The original
and reduced cases solve to the same objective, 1300 USD, in each case:

- `coupled` on two buses;
- `coupled` on one bus;
- `merged` on one bus.

The recovered per-plant generation differs from the original by at most
6e-14 MW, the recovered turbine flows by at most 4e-14 m³/s, and the
coupling residual is 0 MW.  The test was run with the master Release
binary of 2026-12-10.

## Proposed gtopt C++ follow-ups

- A cheap pre-solve validation of the same graph (free reservoir dumps,
  reservoirs without a spill route and without `efin_cost`, energy
  cycles) next to `summarize_spill_om`.  The C++ water graph already
  exists in `HydroChain` (energy_equivalent_factor.cpp).
- A post-solve fictitious-spill check: spill > 0 while the volume is
  below `vmax − ε`, per block, at every cascade level.
