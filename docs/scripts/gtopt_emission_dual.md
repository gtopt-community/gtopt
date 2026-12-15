# gtopt_emission_dual — carbon value of stored water, energy and LNG

`gtopt_emission_dual` solves a case with the emissions objective
(`model_options.objective_mode = emissions`) and writes the storage
duals of that run in tCO₂-eq per stored unit.  By LP duality these are
the emissions avoided, now or later, by one more unit in storage, with
cascades, battery cycling and emission caps included.  The model and
the units are explained in
[Emissions: minimum-emission dispatch and the carbon value of storage](../emissions.md#minimum-emission-dispatch-and-the-carbon-value-of-storage).

## Installation

```bash
pip install ./scripts
gtopt_emission_dual --help
```

The tool runs the compiled `gtopt` binary (`--gtopt`, else
`GTOPT_BIN`, `PATH`, the build tree), unless `--emissions-output`
reuses an existing run.

## Options

| Option | Meaning |
|--------|---------|
| `planning` | Planning JSON of the case |
| `--out DIR` | Directory for `<Class>/emission_value_dual.parquet` (required) |
| `--emissions-output DIR` | Reuse this emissions-objective output directory (no solve) |
| `--cost-output DIR` | Cost-mode output directory: adds its dual as `cost_value` |
| `--slack-zone NAME` | `model_options.emission_slack_zone` of the emissions solve |
| `--gtopt BIN` | gtopt binary |
| `--gtopt-arg ARG` | Extra argument passed to gtopt (repeatable) |
| `-v`, `--verbose` | INFO logging |

## Outputs

| File | Value | Unit |
|------|-------|------|
| `<out>/Reservoir/emission_value_dual.parquet` | `Reservoir/water_value_dual` of the emissions run | tCO₂-eq/hm³ |
| `<out>/Battery/emission_value_dual.parquet` | `Battery/energy_dual` of the emissions run | tCO₂-eq/MWh |
| `<out>/LngTerminal/emission_value_dual.parquet` | `LngTerminal/energy_dual` of the emissions run: emission value of the stored LNG (the flare CO₂ + CH₄ slip is counted in that run) | tCO₂-eq/m³_LNG (`unit` column `tCO2e/m3`) |
| `<out>/GasNode/emission_value_dual.parquet` | `GasNode/balance_dual` of the emissions run | tCO₂-eq/km³ (gtopt km³ = 1 000 m³; `unit` column `tCO2e/dam3`) |

Each table has the columns `scenario, stage, block, uid, value` plus
`unit`, `objective_mode` and, with `--cost-output`, `cost_value`.

## Example

```bash
gtopt case.json -d out_cost                     # cost run (optional)
gtopt_emission_dual case.json --out em_dual/ --cost-output out_cost
```
