# gtopt-marginal-units — marginal units and marginal emissions

`gtopt-marginal-units` reads a solved gtopt case (or a canonical feed of
real operation data) and identifies, for every bus and block, the
marginal unit(s) that set the price.  It uses the LP duals, the line
saturation and the network zones (buses joined by unsaturated lines
share a marginal unit), and writes a Parquet dataset with:

- the marginal emission factor per bus and block (tCO₂-eq/MWh);
- the price recipe of each bus price (which units and lines set it);
- a merit ladder of the units just above and below the marginal one.

The method, the output tables and the Python consumer API
(`MarginalUnitDataset`) are described in
[Emissions: marginal emissions per bus and hour](../emissions.md#marginal-emissions-per-bus-and-hour).

## Installation

```bash
pip install ./scripts
gtopt-marginal-units --help
```

No solver is needed: the tool reads an output directory.  The source
run should write the streams the tool consumes:

```bash
gtopt case.json --write-out 'sol,dual,rc:Generator,Line' -d out
```

## Negative LMPs

Negative bus prices are **kept by default** and written as they are:
they are real signals (KVL coupling, penalties in soft constraints).
The recipe column `negative_lmp_kind` labels those cells so they can be
filtered.  `--clamp-negative-lmp` floors negative zone / bus LMPs at 0
in the reconstructed prices and the recipe rows.  Up to 1.2.0 the tool
always clamped; pass `--clamp-negative-lmp` to reproduce that output.

The emission factor of a negative-LMP cell is set separately, by
`--neg-lmp-emissions`: `walk_up` (default, normal attribution: a
storage marginal walks up to the backfill thermal), `zero` (spilled
renewable at the margin, factor 0) or `sensitivity` (PTDF
participation-factor LME on those buses).

## Options

| Option | Meaning |
|--------|---------|
| `--input-kind {gtopt-dir,feed-parquet,auto}` | Source kind (`auto`: from `--planning` / `--feed`) |
| `--mode {simulated,real,real-reconstruct,compare}` | Classification mode; `simulated` needs a gtopt directory, `real` / `real-reconstruct` a feed |
| `--planning JSON` | Planning JSON (gtopt directory input) |
| `--output DIR` | gtopt output directory (gtopt directory input) |
| `--feed FILE` | Canonical feed Parquet (feed input) |
| `--out DIR` | Output dataset directory (default `./marginal_units.parquet`) |
| `--csv` | Also write CSV views |
| `--scenes`, `--stages`, `--blocks` | Comma or range lists of UIDs to process |
| `--tol-price`, `--tol-flow`, `--tol-mu`, `--tol-load-mw`, `--eps` | Tolerances |
| `--loss-factor-warn X` | Warn when a bus LMP / reference ratio exceeds X (default 2.0) |
| `--loss-factor-error X` | Abort when the ratio exceeds X (default 5.0) |
| `--single-bus` | Collapse the zones to one (copper plate) |
| `--zone-mode {congestion,physical,both}` | How zones are formed; accepted but not used yet (zones are always congestion zones) |
| `--merit-ladder-depth K` | ±K rungs around the marginal unit (default 3; 0 disables) |
| `--require-cdc-restriction` | Refuse to infer line saturation; needs declared restriction data |
| `--require-regime-data` | Refuse to run without commitment-regime feed columns |
| `--emission-attribute NAME` | Emission column of the generator topology (`co2`) |
| `--moer-compare CSV` | MOER table to back-test against |
| `--demand-fail-cost X` | Rationing cap [$/MWh] |
| `--carbon-price X` | Carbon price [USD/tCO₂-eq], stored in the manifest and applied when the dataset is read (the saved recipes are unchanged) |
| `--clamp-negative-lmp` | Floor negative LMPs at 0 (default off) |
| `--neg-lmp-emissions {walk_up,zero,sensitivity}` | Emission factor of a negative-LMP cell (default `walk_up`) |
| `--lme-method {zone,sensitivity}` | Marginal emission method on every bus (default `zone`); `sensitivity` needs `Line/flow_cost` and `Generator/generation_cost` |
| `--lng-emission-value DIR` | λ of LNG tanks [tCO₂-eq/m³] from an emissions-objective run (default: from the cost run's `LngTerminal/energy_dual` outlet); tank-fed plants take `e_own + h/(1−α)(e_regas − λ)` ([emissions](../emissions.md#lng-tank-fed-plants)) |
| `--lng-reroute-boundary {national,global}` | Boundary of a rerouted cargo (default `national`: λ = 0; `global`: 1.268 tCO₂/m³) |
| `--lng-regas-own-use A`, `--lng-regas-rate E` | Regasifier own use α [p.u.] and emissions [tCO₂-eq/m³_LNG] (default 0) |
| `--report FILE` | Write a Markdown report |
| `--report-top-marginal N`, `--report-top-lines N`, `--report-top-reasons N` | Table sizes of the report (10, 10, 5) |
| `--require-reduced-cost` / `--no-require-reduced-cost` | Require `Generator/generation_cost` under `--output` (default on), or fall back to the declared marginal cost |
| `-v`, `--verbose` / `-q`, `--quiet` | Log level |

## Sub-commands

| Sub-command | Purpose |
|-------------|---------|
| `storage-impact --project-output DIR --mer DIR [--baseline-output DIR]` | Emission impact of storage dispatch valued at the marginal emission rate of its bus: project, baseline and reduction (`--planning`, `--csv`, `--json`) |
| `bess-screen` | Rank buses for stand-alone batteries by price spread and arbitrage value; options `--gtopt-output`, `--hourly-prices`, `--cen-cmg`, `--planning`, `--block-hour-map`, `--source-weight`, `--power-mw`, `--durations`, `--rte`, `--cycles`, `--solar-hours`, `--night-hours`, `--zero-price`, `--min-kv`, `--exclude-bus`, `--weights`, `--extra-batteries`, `--top`, `--diversify`, `--annex`, `--jobs`, `--no-excel`, `-o`; `bess-screen fetch-cen --months YYMM,...` downloads CEN real marginal costs; see [BESS siting screen](bess_siting_screen.md#options) |

Run `gtopt-marginal-units <sub-command> --help` for their options.

## Example

```bash
gtopt case.json --write-out 'sol,dual,rc:Generator,Line' -d out
gtopt-marginal-units --planning case.json --output out \
  --out marginal/ --report marginal/report.md
```
