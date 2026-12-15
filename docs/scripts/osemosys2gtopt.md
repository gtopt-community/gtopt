# osemosys2gtopt — OSeMOSYS models → GTOpt

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`osemosys2gtopt` converts an [OSeMOSYS](https://osemosys.org) model
written as a GNU MathProg data file (the `utopia.txt` format of
[OSeMOSYS_GNU_MathProg](https://github.com/OSeMOSYS/OSeMOSYS_GNU_MathProg))
into a GTOpt planning case, and compares a GTOpt run with the OSeMOSYS
result tables.  Fuels become `CommodityNode`s (the electric fuel a
`Bus`), technologies `CarrierProcess`es, storages `CommodityStorage`s
and demands `CommodityDemand`s.  The element-by-element mapping, the
cost conventions and the open gaps are in
[docs/design/osemosys-mapping.md](../design/osemosys-mapping.md).

The data file is parsed with [amply](https://pypi.org/project/amply/)
(a GNU MathProg / AMPL data parser); the parameter dimensions and
defaults follow the OSeMOSYS model (`src/osemosys.txt`).

## Quick start

```bash
# convert (writes cases/osemosys_utopia/osemosys_utopia.json)
osemosys2gtopt convert cases/osemosys_utopia/source/utopia.txt \
    -o cases/osemosys_utopia

# solve
cd cases/osemosys_utopia && gtopt osemosys_utopia.json

# compare with the upstream UTOPIA tables (objective, NewCapacity,
# CapitalInvestment, activity, emissions); exit 1 on a difference
osemosys2gtopt compare output --data source/utopia.txt
# ... or with an OSeMOSYS results/ directory (glpsol CSV tables)
osemosys2gtopt compare output --data source/utopia.txt --reference reference
```

`osemosys2gtopt -v, --verbose` (before the sub-command) enables
verbose logs.

## `convert` options

| Option | Default | Effect |
|--------|---------|--------|
| `-o`, `--output` | required | Case directory; the JSON is `<dir>/<name>.json` |
| `--name` | directory name | Case (system) name |
| `--region` | the only region | Region to convert; multi-region trade is not mapped |
| `--electric-fuel F` | `ELC` | Fuel mapped to a `Bus` (repeatable) |
| `--no-reserve-margin` | off | Do not emit the `ReserveMargin` user constraints |
| `--no-free-disposal` | off | Do not add the zero-cost `<fuel>_dump` sinks: the balances become equalities (OSeMOSYS balances are `production ≥ demand + use`) |
| `--expmod X` | 10000 | Expansion bound per year [capacity unit] when OSeMOSYS gives none |
| `--unmet-cost-factor F` | 100 | Cap the VariableCost of penalty technologies (≥ 1e4, e.g. UTOPIA's 99999 unmet-demand backstops) at F × the largest real marginal cost (variable + annualised capital + fixed cost per activity unit); the optimum is unchanged (mapping §6) |
| `--no-unmet-cost-cap` | off | Keep the data's penalty VariableCost |
| `--allow-unsupported` | off | Warn instead of failing on an input GTOpt does not map yet |
| `--output-format` | `csv` | `csv` or `parquet` |

Units: the GTOpt power unit is the OSeMOSYS activity rate (e.g. PJ/yr),
a block lasts `YearSplit × 8760 h`, capacity stays in the OSeMOSYS unit
(GW) through `capacity_to_activity`.  Capital cost becomes an
annuity-due with retirement after `OperationalLife`, which reproduces
the OSeMOSYS lump sum minus salvage exactly (mapping §3).

## `compare`

Rebuilds the OSeMOSYS tables from the GTOpt output (`CarrierProcess/
activity*_sol`, `expmod_sol`, `capainst_sol`, `solution.csv`), read
through the shared output reader: CSV or Parquet, compressed or not,
one file or partitioned per (scene, phase), as a real run writes them.
A missing stream is an error (exit 2), never a table of zeros:
`TotalTechnologyModelPeriodActivity` [PJ], `NewCapacity` [GW],
`AccumulatedNewCapacity` (last year) [GW], `CapitalInvestment`
[M\$], `AnnualVariableOperatingCost` [M\$] and `AnnualEmissions` [Mt], each
summed over the years.  Technologies without a GTOpt capacity (capital
and fixed cost 0, e.g. imports) have a degenerate OSeMOSYS capacity and
their capacity rows are reported as skipped.  `--rtol` / `--atol`
(default 1e-3 / 1e-4) set the tolerance.

## Not mapped yet

`AvailabilityFactor` < 1, annual / model-period activity limits,
emission penalties and limits, RE targets, storage investment,
multi-region trade, activity ratios that change by year, and
`DepreciationMethod = 2` with a positive discount rate.  The converter
names each one it meets.
