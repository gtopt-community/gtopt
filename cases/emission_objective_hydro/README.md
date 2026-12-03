# `emission_objective_hydro` — minimum-emission dispatch, carbon value of water

The two-block hydro-thermal pair of
[`fast_hydro_thermal`](../fast_hydro_thermal/) solved with
`model_options.objective_mode = "emissions"`: the LP minimizes CO₂
instead of cost.  The thermal unit emits 0.5 tCO₂/MWh; the zone price
(35 $/t) only converts tonnes to money, and unserved demand is written
in tCO₂-eq (4.286 tCO₂-eq/MWh), as the converters' `--only-emissions`
option does.  Linear program.

## Source

Written for GTOpt.  The unit test
[`test/source/test_emission_objective.cpp`](../../test/source/test_emission_objective.cpp)
checks the same system in both objectives; the
`gtopt_emission_dual` tests (`scripts/gtopt_emission_dual/tests/`) run
it end to end.

## System

| Element | Data |
|---|---|
| `d` | 6 MW in both 1 h blocks, unserved 4.286 tCO₂-eq/MWh |
| `rsv` | 0–8 volume units, empty at start, 4 m³/s inflow, `flow_conversion_rate` 3.6 |
| `g_hydro` | turbine `t`, production factor 1 MW per m³/s |
| `g_thermal` | 5 $/MWh (ignored here), 0.5 tCO₂/MWh |
| zone `z` | CO₂, `price` 35 $/t (reference zone) |

## Results

The inflow gives 8 MWh of hydro over the two blocks; the thermal unit
covers the other 4 MWh: objective **2 tCO₂-eq** (70 $ at the zone
price).  The thermal unit is marginal, so the water value of the last
block is 0.5 tCO₂/MWh per MW of turbine output, i.e. 0.5 / 3.6 tCO₂ per
stored unit (0.1389, `Reservoir/water_value_dual`).  In cost mode the
same dual is (5 + 0.5 · 35) / 3.6 = 6.25 $ per unit: generation cost plus
the carbon charge.

## Run

```bash
cd cases/emission_objective_hydro
gtopt emission_objective_hydro.json --output-directory results --write-out all
gtopt_emission_dual emission_objective_hydro.json --out em_dual/
```
