# gtopt_unit_study — market statistics of one added unit

`gtopt_unit_study` adds one unit (solar, wind, thermal, gas or BESS) at
a bus of a solved gtopt base case, re-solves the case with SDDP and
reports what the unit earns and what it changes:

- per hydrology and aggregated (mean, P10 / P50 / P90): generation,
  capacity factor, bus LMP, discounted revenue, capture price,
  curtailment, BESS arbitrage and cycles;
- cost recovery, NPV and IRR from the economics options (these are not
  in the LP: the unit is a decided, fixed capacity);
- the system impact: total cost change, LMP changes around the bus,
  displaced dispatch.

The statistics come from a **cold** SDDP run of the case with the unit.
`--hot` also runs SDDP hot-started from the base cuts, for comparison
only: with added capacity the base cuts overestimate the future cost.
The full walk-through, including why the hot run is biased, is
[How to: add a new unit to a solved base](../examples/new-unit-hot-start.md).

## Installation

```bash
pip install ./scripts
gtopt_unit_study --help
```

`run` calls the compiled `gtopt` binary (discovered, or `--gtopt`).

## Sub-commands

| Sub-command | What it does |
|-------------|--------------|
| `derive BASE.json -o DIR` | Write the derived case(s) only |
| `run BASE.json -w DIR` | Base solve (unless `--base-results`) → derive → cold [+ hot] SDDP → report |
| `stats CASE.json RUN_OUT --unit NAME -o DIR` | Report of an already solved run |

## Options

New unit (`derive`, `run`):

| Option | Meaning |
|--------|---------|
| `--kind {solar,wind,thermal,gas,bess}` | Unit technology |
| `--bus BUS` | Bus uid or name |
| `--capacity MW` | Power |
| `--energy MWH` | BESS energy |
| `--name NAME` | Unit name (default `NEW_<KIND>_<bus>_<MW>MW`) |
| `--gcost X` | Variable cost [$/MWh] |
| `--efficiency X` | BESS one-way efficiency |
| `--profile-from GEN` | Donor generator (uid or name) of the solar / wind profile |
| `--cf X` | Constant capacity factor placeholder instead of a donor |
| `--candidates CSV` | One study per row (`bus`, `power_mw`, `energy_mwh`, `type`, ...) |
| `--duration-h H` | BESS hours when a candidate row has no energy |

Economics (`derive`, `run`, `stats`):

| Option | Meaning |
|--------|---------|
| `--capex X` | Overnight cost [$/MW] |
| `--energy-capex X` | BESS energy cost [$/MWh] |
| `--fixed-om X` | Fixed O&M [$/MW-year] |
| `--life Y` | Economic life [years] |
| `--wacc X` | Discount rate |

Run control (`run`):

| Option | Meaning |
|--------|---------|
| `-w`, `--workdir DIR` | Study directory (required) |
| `--base-results DIR` | Solved base output directory (skips the base run) |
| `--gtopt BIN` | gtopt binary |
| `--solver NAME` | LP solver plugin |
| `--set KEY=VALUE` | `gtopt --set` for every run (repeatable) |
| `--gtopt-arg ARG` | Extra raw gtopt argument (repeatable) |
| `--hot` | Also run SDDP hot-started from the base cuts |
| `--hot-mode {keep,append,replace}` | `cut_recovery_mode` of the hot run (default `keep`) |
| `--no-cold` | Skip the cold run (needs `--hot`) |
| `--stats-from {hot,cold}` | Run that feeds the statistics (default cold) |
| `--tol X` | Gap tolerance |
| `--dry-run` | Print the commands only |

`derive` and `stats` take `-o`, `--out DIR`; `stats` also takes
`--base-results DIR` (for the impact section) and `--tol`.  Every
sub-command takes `-v, --verbose` for INFO logs.

## Outputs

`run` writes `DIR/base/out`, then per unit
`DIR/<unit>/{case,cold,hot,report}`, with the gtopt log of each run next
to it.  The report directory holds `unit_study.xlsx`, `unit_study.md`
and charts.

## Example

```bash
gtopt_unit_study run base.json -w study --solver highs \
  --kind solar --bus B12 --capacity 200 \
  --capex 700000 --fixed-om 12000 --life 25 --wacc 0.07
```

## See also

- [gtopt_cost_recovery](gtopt_cost_recovery.md) and
  [gtopt_private_eval](gtopt_private_eval.md) — cost recovery and
  private-investor evaluation of expansion runs.
