# hydro_flow_ramp — hydro outflow ramp / daily band (`flow_ramp`)

Hand-solved cases of `Turbine.flow_ramp` (`include/gtopt/flow_ramp.hpp`).
One bus; a free built-in turbine `RALCO` (production factor 1, so the
turbined flow [m³/s] equals its output [MW]) at a lake with ample inflow
and a drain, a 100 $/MWh thermal unit, and a prescribed load (`lmax`).
Every MWh the ramp keeps the turbine from following the load costs
100 $.  Four chronological 1 h stages linked in one monolithic LP (the
first block of a stage ramps from the last block of the previous one).

| Case | Data | Objective [$] | Why |
|------|------|---------------|-----|
| `ramp_none` | no `flow_ramp`, load 0/100/0/100 MW | 0 | the turbine follows the load |
| `ramp_hard` | `ramp_up` 30 m³/s/h | 14 000 | q = 0, 30, 0, 30; thermal 70 + 70 MWh |
| `ramp_off` | as `ramp_hard`, `model_options.use_flow_ramp = false` | 0 | data kept, no row |
| `ramp_soft` | `ramp_up` 30, `penalty` 10 $/(m³/s·h) | 1 400 | two 70 m³/s violations of 1 h |
| `ramp_initial` | flat 100 MW, `ramp_up` 30, `initial_flow` 0 | 12 000 | q = 30, 60, 90, 100 |
| `band_hard` | one 4 h stage, `daily_band` 40 m³/s | 12 000 | q = 0, 40, 0, 40 |

Registered in `integration_test/CMakeLists.txt` (`flow_ramp_*`), checked
by `tools/check_expected_values.py` against `expected.json`.
