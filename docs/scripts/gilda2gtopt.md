# gilda2gtopt

Converts a [gilda-opts](https://github.com/marcelomatus/gilda-opts)
home-energy management (HEMS) case JSON into a gtopt planning JSON, for
the subset of gilda elements that gtopt models today (issue #1050,
phase 1).  One scenario, one stage; the blocks are the gilda `blocks`
(or `block_durations`).

```bash
gilda2gtopt demand_grid_local_source.json -o out/ --drop-unsupported-costs
gtopt out/demand_grid_local_source.json --solver highs
```

gilda's kW / kWh / $ values are carried over numerically (as MW / MWh /
$), so the gtopt objective is directly comparable with gilda's.

## Mapping

| gilda | gtopt |
|---|---|
| `blocks` (`duration`, `discount`) or `block_durations` | `block_array`; every per-block cost is multiplied by the block `discount` |
| `buses` | `bus_array` |
| `demands` (`load_sched`, `cfail_sched`) | `Demand` with `lmax`; `forced: true` when every `cfail <= 0` (gilda default -1), else per-block `fcost`, plus `lmin = load` in the blocks with `cfail <= 0` |
| `grids` buy (`energy_buy_price_sched`, `withdrawn_profile_sched`, `emission_cost`, `emission_factor_sched`) | `Generator` `<grid>_grid_buy`, `gcost` = buy + emission cost × factor, `pmax` = capacity × withdrawn profile |
| `grids` sell (`energy_sell_price_sched`, `injection_profile_sched`) | sink `Demand` `<grid>_grid_sell` (`sink_price` = sell price, `lmax` = capacity × injection profile, 0 where the price is not positive) |
| `local_sources` (`generation_profile_sched`) | `Generator` `<source>_pv` + `GeneratorProfile` |
| `besss` | `Battery` (`emax`/`emin` = capacity × profile, `eini`, `efin`, flows, efficiencies, per-block `discharge_cost`, `annual_standing_loss: 0`) |

## Not converted

- `tssas`, `cesas`, `electric_cars`, `srtss`, `thermal_units`, `lines`:
  the converter raises `GildaUnsupported` naming every such element of
  the case (exit code 2 on the command line).
- `power_tariff` of a grid (peak-withdrawal demand charge, when some
  `power_factor_sched` value is positive) and `efin_price` of a battery
  (terminal stored-energy value): gtopt has no equivalent yet, so the
  converter raises unless `--drop-unsupported-costs` is given; then the
  term is dropped with a warning and the objective excludes it.

## Options

| Option | Default | Effect |
|--------|---------|--------|
| `case` | — | gilda case JSON file |
| `-o DIR`, `--output DIR` | the case's directory | the planning is written to `DIR/<case stem>.json` |
| `--drop-unsupported-costs` | off | drop `power_tariff` / `efin_price` with a warning instead of failing |
| `--check-options` | off | print the effective options as JSON and exit |

## Validation

The tests (`scripts/gilda2gtopt/tests`) convert the gilda-opts example
cases (copied with their EPL-1.0 licence in
`scripts/gilda2gtopt/cases/gilda_opts/`) and check, for every
convertible case, gilda-opts' own objective = a scipy-HiGHS mirror of
the gilda LP = the gtopt solve of the converted planning.  The case list
and the objective values are in the package
[README](../../scripts/gilda2gtopt/README.md).
