# Output checks at every level

Every gtopt run started with `run_gtopt` is checked after the solve, and
a cascade is checked at **every level**, not only at the last one.  The
checks read the written output (Parquet / CSV, sealed outputs decrypted
in memory with the operator key) and never change it; they live in the
Python tools `gtopt_check_output` and `run_gtopt`, so gtopt itself keeps
no check code and no option for them.

## Contents

- [Tiers](#tiers)
- [What is checked](#what-is-checked)
  - [Negative prices](#negative-prices)
  - [Fictitious losses](#fictitious-losses)
- [Cascade levels](#cascade-levels)
- [Reports](#reports)
- [Standalone use](#standalone-use)

## Tiers

`run_gtopt --output-checks cheap|full|off` (default `cheap`):

| Tier | Runs | Adds to the gtopt command |
|------|------|---------------------------|
| `cheap` | every check below except the impacts | a cascade: `--set cascade_options.write_level_outputs=true` |
| `full` | `cheap` + the negative-price impacts | also `--write-out sol,dual,rc,extras:Line` (for `Line/loss_sol`) |
| `off` | nothing (logs a warning) | nothing |

run_gtopt adds a gtopt argument only when neither the case
(`options.cascade_options.write_level_outputs`, `options.write_out`) nor
the gtopt arguments after `--` set it.  `write_level_outputs` costs one
simulation pass plus the write-out per intermediate level; turn it off
with `-- --set cascade_options.write_level_outputs=false` (then only the
last level is checked).  `--disable-check check_output` and
`--skip-all-checks` keep working as before and also turn the checks off.

## What is checked

Every output stream is read once and shared by all the checks; none
re-solves anything.  Values that are schedules (inline, or a table of the
input directory: `gcost`, `pmin`, `emin`, `emax`, the line limits) are
read for the scenario, stage and block of each output row.  A table that
is not found is named in the INFO line `inputs`, and what depends on it is
not checked.

A sum in MWh or USD over several scenarios is the **expected value**
(the probabilities normalised to 1), and the text says so.  USD are not
discounted.

| Check | Warns when | Units | Usual cause and action |
|-------|------------|-------|------------------------|
| `expected_files` | (CRITICAL) a file every run writes is missing | | the run stopped, or `write_out` leaves it out |
| `load_shedding` | demand is not served; "not available" without a `Demand` output | MW, MWh | not enough capacity or energy, or a limit: see the congestion ranking |
| `gen_vs_demand` | generation is below the demand served | MWh | storage that empties, or a missing output |
| `energy_by_type`, `cost_breakdown` | (INFO) | MWh, USD | the cost line adds the dispatch, unserved and capacity cost it can compute, with the objective of the run next to it; they differ by the terms it does not list, the discount and the future cost |
| `renewable_curtailment` | (INFO) | MWh | |
| `congestion` | a line or a flowgate passes 90 % of the limit of its direction in that block (a flowgate with a required flow counts as full where it is at that limit) | %, MW | an unset `tmax_ba` means no limit from b to a |
| `lmp_stats` | the spread of the prices is above 100 USD/MWh | USD/MWh | congestion, unserved demand or another penalty |
| `negative_duals` | a bus price is negative, with one line per cause | USD/MWh, bus-hours | see [Negative prices](#negative-prices) |
| `fictitious_losses` | negative prices pay for losses that are not physical | MWh, USD | see [Fictitious losses](#fictitious-losses) |
| `battery_soc` | stored energy outside `emin` / `emax` (beyond 1e-3 MWh and 1e-5 of the bound) in a block; `emax` is not tested for a battery with expansion | MWh | tolerance of the solver, or a wrong bound |
| `battery_simultaneity` | a battery charges and discharges at once at a negative price (INFO: a tie at another price) | MW, MWh | the negative price: fix its cause |
| `hydro_negative_lmp` | a turbine generates or its water is spilled at a negative price | MWh, hm3 | minimum flows, or an area without an exit |
| `reservoir_levels` | a volume is negative beyond 1e-3 hm3 | hm3 | `emin` / `emax` are not tested: inside a stage the volume of a block may pass them by design (typical days, periodic storage) |
| `spill_below_vmax` | a large reservoir spills while it is not full | hm3, m3/s | the spill sets the price of water: minimum flows or a wrong `emax`; a binding limit on the rise of the volume (`ReservoirDischargeLimit`, `net_rise`) is named apart |
| `seepage_floor` | a seepage row holds the volume up, or the seepage is above its curve | hm3, m3/s | the seepage segments |
| `losses` | the balance does not close with the losses the run books and the round trip of the batteries | MWh | an output that is missing, or a model that is not a balance |
| `level_bounds` | a level did not converge; LB > UB is INFO (expected with inherited or boundary cuts) | | |
| `aperture_repeats` | a phase of the backward pass repeats a hydrology | | the case: use different hydrologies, or explicit probabilities |

`full` adds `negative_lmp_impacts`: the groups of connected negative buses
per time cell, the generators that produce below their own cost
(`gcost > λ`) with the money they lose, and the loss of the lines with a
negative end.

### Negative prices

**When a price counts as negative.**  A price below zero is in one of
three classes, and none is hidden:

- *solver noise*: within the dual tolerance of the solver.  The price of
  one cell is known to `optimal_eps x scale_objective / (duration x
  discount x probability)` USD/MWh (at most 0.1);
- *small*: below that band but above -0.01 USD/MWh: a real price, too
  small to move a result;
- *negative*: the rest.  Only this class warns.

One INFO line has the count and the minimum of the first two, and the
band that was used.  `optimal_eps` is the option of the run, else the
default of gtopt.  When a solver parameter file may set it, the band is
not known: the line says so, and all the prices above -0.01 are counted
as small.  `--neg-dual-tol TOL` replaces all this by one fixed limit.

**Cause.**  In a DC network the angle rows tie the prices of a cell to the
duals of the rows on the line flows, so each price is a sum:

```text
price of the bus = system price (load-weighted mean)
                 + one term per binding row
                 + residual
```

The cause of a negative price is its most negative term:

| Cause | Row | Action |
|-------|-----|--------|
| `line limit` | the limit of a line on a loop, or the line that isolates an area | open or reinforce the line, or review its limit |
| `user constraint` | a constraint with line flows (transfer limits, security constraints) | review the data of the constraint: limit, lines, signs |
| `flowgate` | the limit of a flowgate, hard or with a penalty; the same limit written as a user constraint gives the same split | review its limit, lines and signs, or reinforce its lines |
| `line overload` | the penalty above the normal rating | reinforce the line, or review its normal rating |
| `marginal losses` | the losses of all the lines together | the price without losses is near zero: see the lossless level |
| `energy surplus` | none: the system price itself is negative | review minimum outputs, must-run, reserve and water rules (`--full` lists the forced outputs) |
| `unexplained` | the written duals do not give the price | review the case; nothing is guessed |

Each cause is one line: bus-hours, MWh produced at those prices and what
they are worth in USD, the lowest price with its bus, scenario, stage and
block, and the action.  The residual (median, 95 %, maximum) is always
printed.  A cell is `unexplained` when its residual is above 0.1 USD/MWh
and above 10 % of the cause.  Without losses the split is exact; with a
piecewise loss model the marginal loss is approximate and leaves a
residual of the order of 1 USD/MWh.  A network without angle rows has no
sum: the price areas are found by joining the lines without a price
difference, and the cause is the full line around the area.

A negative price from angular coupling is not a result to accept: it goes
away when the line is opened or reinforced.

The older classes A (angular coupling) / B (other) are printed as detail,
and take the place of the causes when the split is not available (no
`Line/flow_sol`, or confidential mode).  In B, `must-run / pmin` is a
generator at its minimum output; a generator above it that loses money is
`forced output`: another row holds it.
`reserve-driven must-run` is a generator that gives reserve to a zone
whose requirement binds, or that the `output_min` of its reserve holds up.
Upper limits of fuel (`max_offtake`, daily caps, fuel groups) and of the
daily discharge can only reduce an output, so they are never named as the
cause of a negative price; a limit on the rise of a volume forces water
out and shows as `forced output` or `energy surplus`.

### Fictitious losses

Negative prices make fictitious losses profitable, never the reverse:
where both ends of a line pay to take energy, the LP books as much loss as
the loss model allows.  One finding gives the amount:

```text
fictitious losses: 74150 MWh on 105 line(s), paid 9178 USD by the
negative prices; worst line X 19162 MWh; 2946 line-block(s) priced below
what loss_thermal_cost guards; main cause of the negative prices: ...
```

- *MWh*: loss above the loss model of the line, where the sum of the two
  prices is negative.  The model is the one of the case: quadratic or
  linear, centered or not, per piece; `lossless` runs and lines have none.
- *USD*: that energy times minus the mean price of the two ends.
- *line-blocks priced below what `loss_thermal_cost` guards*: the cost of
  each MWh lost no longer makes a fictitious loss a bad deal.
- *cause*: that of the negative prices, read in the last lossless level of
  the cascade when there is one, because no loss hides it there.  Fix that
  cause first; a larger `loss_thermal_cost` only hides it.

The checks `loss_arbitrage`, `loss_thermal_cost` and
`loss_thermal_cost_exposure` follow as INFO detail, per line and per bus.

## Cascade levels

With `write_level_outputs` the cascade writes every intermediate level to
`<output>/<level name>/` and its `level_summary.json` there last (see
[cascade Section 2.6](methods/cascade.md#26-per-level-outputs)); the last
level writes to `<output>`.  While gtopt runs, run_gtopt polls `<output>`
every 2 s for new `level_summary.json` files and checks each new level at
once in a background thread, so a problem of level 0 shows up while
level 1 is still solving (one line per level: `output checks [<level>]
| negative LMP ... | gap ... | ...`).  The checks have no timeout; at the
end of the run the running check finishes, the levels still missing and
the final output are checked, and the final-validation block lists every
level.

Each level is checked with the model options it was solved with: the
cascade's `level_array[i].model_options` merged into the base options
(cumulative, or only level `i` with `model_options_inherit: base`), so
for example a single-bus level does not get a KVL attribution, and a
lossless level has no loss to compare.  A level with its own
`system_file` is checked with that network, when the file is still
there.  A level directory checked alone gets the options of its level
too.

## Reports

| File | Content |
|------|---------|
| `<output>/check_output_summary.json` | the final output's full summary (as before) |
| `<output>/checks/<level>.json` | one per cascade level: finding counts, per-check status, indicators, `level_bounds` |
| `<output>/checks/summary.json` | `{"ok", "levels": [...]}`: one compact entry per level (negative-LMP count and minimum, hydro, battery, fictitious losses, spill below the maximum level, impacts, bounds, the checks that warned) |

A monolithic or SDDP run writes only `check_output_summary.json`, as
before.  With `encrypt_outputs` and the key, the per-level reports are
sealed like the summary.

## Standalone use

```bash
gtopt_check_output -r <output> -j <case.json> --all-levels   # every level
gtopt_check_output -r <output> -j <case.json> --all-levels --full
```

`--all-levels` prints the findings of each level and the compact table,
writes the reports above and exits 1 when any level has a CRITICAL
finding.  Without it, `gtopt_check_output` checks one output directory as
before; `--full` works in both modes.
