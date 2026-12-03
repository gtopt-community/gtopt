# `bat_4b_24_eps` — `bat_4b_24` with the battery throughput cost

The [`bat_4b_24`](../bat_4b_24/) system (four buses, 24 hourly blocks,
one 200 MWh / 60 MW battery) with `model_options.battery_cost_eps =
0.1` (\$/MWh) set explicitly: a throughput cost on the battery's charge
(`finp`) and discharge (`fout`) columns.  The option is
off by default (0), which is what `bat_4b_24` runs, so the two cases
differ only in this cost.

The cost adds `0.1 · (charged + discharged MWh)` to the objective and
shifts the battery-related duals and costs slightly.  It also adds one
decade below the energy costs to the objective coefficient range, so
`test_numerical_stability.cpp` gives this case its own 4.1-decade
objective limit.

## Running

```bash
cd cases/bat_4b_24_eps
gtopt bat_4b_24_eps.json --output-directory results --write-out all
```

As for `bat_4b_24`, always pass `--output-directory`: `output/` holds
the reference results, and `output_<solver>/` (HiGHS, CPLEX with
deterministic parallel mode, CLP, MindOpt) the per-solver ones,
selected with `GTOPT_SOLVER=<solver>`.
