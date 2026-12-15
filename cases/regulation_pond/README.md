# Regulation pond of a run-of-river plant (hand-solved)

One day, 24 hourly blocks, one stage.  A run-of-river plant `ror`
(built-in turbine on junction `intake`, production factor 2 MW/(m³/s))
receives a constant 20 m³/s (40 MW).  The load is 30 MW, except a
60 MW peak in hours 18-21.  A thermal unit costs 100 USD/MWh.  The plant
carries a regulation pond of 0.1 hm³ (`Turbine.regulation_volume`).

| Case | Model | Thermal [MWh] | Objective [USD] |
|------|-------|---------------|-----------------|
| `pond_off` | `regulation_ponds` unset (off): run-of-river, 10 MW spilled off-peak | 80 | 8000 |
| `pond_cyclic` | `regulation_ponds = cyclic`: pond energy 0.1 · 2 / 0.0036 = 55.56 MWh shifted to the peak | 24.44 | 2444.44 |
| `pond_below_threshold` | `regulation_pond_min_mwh = 100` > 55.56 MWh: stays run-of-river | 80 | 8000 |
| `pond_cyclic_sddp` | `pond_cyclic` under `method = sddp`: the daily-cycle pond has no cross-phase state | 24.44 | 2444.44 |

The pond is an ordinary Reservoir `ror_pond` on the intake junction
(System::expand_regulation_ponds), so its balance, bounds and daily
close come from the storage base (StorageLP).  Off-peak there are 200 MWh
of surplus and the peak needs 80 MWh, so the pond volume is the binding
limit.

The cases with a spill (`pond_cyclic*`) set
`model_options.spill_om_cost = 0` so the hand-solved objectives do not
carry the default spill O&M cost of the drain (spill_om_cost.hpp).
