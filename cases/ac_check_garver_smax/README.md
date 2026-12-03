# ac_check_garver_smax — Garver 6-bus with MVA ratings, AC check

The network of [`ac_check_garver`](../ac_check_garver/README.md) with
the stage-2 plan of that case **fixed** (no expansion) and every line
rated by `smax` (MVA) = `tmax_ab` = `tmax_ba` = its built capacity, so
the AC check measures overloads against the line ratings, not against
an expansion decision.  `ac_check = "report"`; two stages × three load
blocks.

```bash
gtopt ac_check_garver_smax.json --solver highs --output-directory out
gtopt ac_check_garver_smax.json --solver highs --output-directory out_derate \
  --set model_options.ac_check=derate
```

Results (CPLEX and HiGHS give the same LP optimum):

| Block (stage) | AC | Newton it. | min \|V\| | MVA overloads (worst loading) | Note |
|---|---|---:|---|---|---|
| 1 (1) | yes | 10 | 0.882 (b4) | 3 (l1_6, 1.09) | |
| 2 (1) | yes | 6 | 0.924 (b4) | 2 (l3_6, 1.09) | |
| 3 (1) | yes | 5 | 0.970 (b4) | 0 | |
| 4 (2) | **no** | 25 | 0.860 (b2)¹ | — | mismatch 28.9 MW/MVAr at b6¹ |
| 5 (2) | yes | 10 | 0.882 (b4) | 3 (l1_6, 1.09) | |
| 6 (2) | yes | 6 | 0.934 (b4) | 2 (l3_6, 1.08) | |

¹ Block 4 (peak load +20 %) has no AC solution with the units' Q
limits: it is reported AC-infeasible with the best Newton iterate's
largest mismatch and lowest \|V\| (`ac_check_blocks_s0_p0.csv` columns
`mismatch`, `mismatch_bus`, `vmin`, `vmin_bus`) and a warning in the
log.  AC losses 537,040 MWh vs DC 591,968 MWh (ratio 0.91).

`derate` converges in 8 re-solves (damping 0.5): overloaded blocks
2 of 5, objective +1.5 %, AC losses 502,207 MWh.  Block 4 stays
AC-infeasible: `derate` adjusts flow limits, not reactive support.

## Reactive candidates

```bash
gtopt ac_check_garver_smax.json --output-directory out \
  --set model_options.ac_check_reactive_candidates=true
gtopt ac_check_garver_smax.json out/ac_check_capacitors_s0_p0.json \
  --output-directory out_caps
```

The first run sizes 250 MVAr for block 4 (10 MVAr steps: b2 100, b5 80,
b4 70; `ac_check_reactive_s0_p0.csv`) and writes them as switched
`Capacitor` banks (band 0.95–1.05).  With them all 6 blocks are
AC-feasible, |V| ≥ 0.95 everywhere (block 4: 0.951 at b4), and
`derate` converges in 4 re-solves.
