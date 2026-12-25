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

All the cheap checks stream the output one (scene, phase) partition at a
time; none re-solves anything.

| Check | What it reports | Cost |
|-------|-----------------|------|
| `negative_duals` | negative bus LMPs: count, share of bus-hours, minimum with its bus and time, worst buses, A (KVL angular coupling) / B (binding element) attribution | one pass over `Bus/balance_dual` (+ the limit / generation streams of the negative cells) |
| `load_shedding` | unserved demand (MW, MWh) | one pass over `Demand/fail_sol` |
| `loss_thermal_cost_exposure` | lines where `loss_thermal_cost` does not stop the loss sink; realised fictitious loss (loss above `(R/V²)·f²`, MWh) when `Line/loss_sol` is written; phantom bidirectional flow when `Line/flown_sol` is written | one pass over duals, flow, loss |
| `loss_arbitrage`, `transmission_losses` | phantom circulation (both directional flows positive), loss inflation, idle-line loss | flow / loss streams |
| `battery_simultaneity` | simultaneous charge and discharge, burned MWh, at a negative price or a tie | one pass over `Battery/finp_sol`, `fout_sol`, duals |
| `hydro_negative_lmp` | turbines whose bus price is negative: MWh generated and hm³ spilled (junction + reservoir drain upstream) in those blocks | one pass over the turbine-bus duals, generation, drains |
| `seepage_floor` | seepage rows that hold the volume up, and seepage above its curve (fictitious seepage under `max_of_lines`) | seepage, `efin`, `eini` columns |
| `level_bounds` | LB, UB, gap, iterations per cascade level: not converged is a WARNING; LB > UB is INFO (expected with inherited or boundary cuts) | reads `level_summary.json` / `cascade_levels.csv` |
| `aperture_repeats` | SDDP phases whose backward aperture list repeats a hydrology (N apertures, fewer distinct ones), and those where every aperture is the same hydrology: a WARNING, because repeating a hydrology is a modelling problem of the case (apertures must be distinct hydrologies or carry explicit probabilities) | reads `aperture_repeats.json`, written by gtopt (`sddp_options.aperture_dedup`) only when a phase repeats |
| other | expected files, generation vs demand, curtailment, congestion ranking, LMP statistics, cost breakdown, battery SoC, reservoir levels | as before |

`full` adds `negative_lmp_impacts`:

- **pockets**: per time cell, the connected groups of negative buses
  (line graph), their size and lowest price, the worst ones listed;
- **drivers**: a negative `(cell, bus)` is `forced` when a generator
  there produces below its own cost (`gcost > λ`: must-run, `pmin`,
  forced water, a binding user row), else `network` (set through the KVL
  coupling of a congested loop, or by an injection elsewhere in the
  pocket); the forced injections are listed with their MWh and the money
  they lose, `(gcost − λ)·MWh`;
- **losses**: on the lossy lines with a negative end, the loss energy,
  its physical part `(R/V²)·f²` and the excess (fictitious loss), MWh.

Negative LMPs are never clipped and never treated as harmless: they buy
fictitious losses and push inflexible injections, so every one is
reported.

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
for example a single-bus level does not get a KVL attribution.

## Reports

| File | Content |
|------|---------|
| `<output>/check_output_summary.json` | the final output's full summary (as before) |
| `<output>/checks/<level>.json` | one per cascade level: finding counts, per-check status, indicators, `level_bounds` |
| `<output>/checks/summary.json` | `{"ok", "levels": [...]}`: one compact entry per level (negative-LMP count and minimum, hydro, battery, loss exposure, impacts, bounds, the checks that warned) |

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
