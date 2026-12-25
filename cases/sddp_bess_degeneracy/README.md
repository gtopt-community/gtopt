# `sddp_bess_degeneracy` — battery end-of-phase SoC face in SDDP

The battery analogue of the spilling-reservoir degeneracy: a battery
that carries its state of charge (SoC) across phases, charged from
solar that would otherwise be curtailed at zero cost.  Charging and
curtailing cost the same, so only the future-cost cuts price the
end-of-phase SoC, and the phase-1 problem has a face of equally optimal
end SoCs.

## Source

Written for GTOpt (synthetic reproducer).

## System

| Element | Data |
|---------|------|
| Time | 2 phases (one stage each): 6 morning blocks, then 3 afternoon + 9 evening blocks, all 1 h |
| Bus | single bus |
| Solar | `PV`: 200 MW, profile 1.0 in the morning and afternoon, 0 in the evening |
| Thermal | `COAL`: 60 MW, 40 USD/MWh; `GAS`: 150 MW, 95 USD/MWh |
| Demand | `d1`: 100 MW |
| Battery | `BESS`: 400 MWh, 100 MW charge / discharge, efficiencies 0.95 / 0.95, `eini` 0, `daily_cycle: false`, `use_state_variable: true` |
| SDDP | one scene, its own scenario as the only aperture |

The afternoon tops the battery up by 3 h x 100 MW x 0.95 = 285 MWh
against `emax` = 400 MWh, so the true future cost of the phase-1 end
SoC is flat above s* = 115 MWh and decreasing below it.  The training
forward pass solved by barrier without crossover lands in the middle of
the face (above s*) and every cut is flat in the SoC.

## Results

| Run | LB (USD) | UB (USD) | Sim UB (USD) | Phase-1 end SoC (MWh) |
|-----|---------:|---------:|-------------:|----------------------:|
| Training forward interior (`forward_crossover_with_simulation = false`), CPLEX | 20,803.99 | 20,803.99 | 21,264.99 (+2.22 %) | 102.9 |
| `model_options.battery_cost_eps = 0.1`, HiGHS / CPLEX | 20,884.09 | 20,884.09 | 20,884.09 | 115.0 |

(Measured with gtopt 1.4.0.  Its `simulation_state_mode = training`
re-run, which pinned the simulation to the training end SoC — sim UB
20,803.99 at 132.7 MWh under HiGHS, 123.1 MWh under CPLEX — was removed
in 1.5.0.)

The simulation (vertex) can stop on the low edge of the face, below
s*, where the flat cuts underestimate the cost: the run's
`simulation_ub_check` flags it.  That difference is structural and is
reported, not repaired.  A throughput
cost of 0.1 USD/MWh on charge and discharge collapses the face to s*.
At 0.001 USD/MWh it does not (sim UB +2.22 % again).

## Running

```bash
cd cases/sddp_bess_degeneracy
gtopt sddp_bess_degeneracy.json --set output_directory=results --solver highs
gtopt sddp_bess_degeneracy.json --set output_directory=results_interior \
  --set sddp_options.forward_crossover_with_simulation=false --solver cplex
```

## Tests

- `test/source/test_sddp_bess_degeneracy.cpp` (unit, solver sweep).
- `e2e_sddp_bess_degeneracy_sddp_{solve,validate}` and
  `e2e_sddp_bess_degeneracy_eps_sddp_{solve,validate}`
  (`integration_test/CMakeLists.txt`, goldens `golden.json`,
  `golden_eps.json`).
