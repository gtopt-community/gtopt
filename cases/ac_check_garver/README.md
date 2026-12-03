# ac_check_garver — AC check of a DC Kirchhoff expansion plan

The Garver 6-bus expansion case of
[invest_garver_6b](../invest_garver_6b/README.md) (continuous circuits)
solved with the DC Kirchhoff model (`use_kirchhoff: true`) over two
stages (stage 2: load × 1.25), three blocks each, and every block of
the plan checked by an AC power flow (`model_options.ac_check =
"report"`, see
[docs/input-data.md](../../docs/input-data.md#ac-validation-of-the-dc-dispatch-ac_check)).

AC data added to the transport benchmark (assumed, not from Garver):

| Element | Field | Value |
|---------|-------|-------|
| Line, Bus | `voltage` | 230 kV; Garver's p.u. reactance × 529 Ω |
| Line | `resistance` | `reactance / 10` |
| Line | `shunt_q` | `10 · x` MVAr (x in p.u.) |
| Generator | `vset` | 1.05 (g1, g6), 1.04 (g3) |
| Generator | `qmin` / `qmax` / `smax` | −0.3 / 0.5 / 1.1 × capacity |
| Demand | `qload` | 0.33 × `lmax` (power factor ≈ 0.95) |
| Bus | `vmin_pu` / `vmax_pu` | 0.95 / 1.05 |

The lines have no `smax`, so the overload check uses the built
capacity (flagged `rating_from_tmax` in `ac_check_lines_*.csv`).

```bash
gtopt ac_check_garver.json --solver highs --output-directory output
```

Outputs besides the usual ones: `Bus/vac_sol.csv`, `Bus/thetaac_sol.csv`,
`Line/{iac,lossac,sac}_sol.csv`, `ac_check_blocks_s1_p1.csv` (one row
per block), `ac_check_lines_s1_p1.csv`, `ac_check_units_s1_p1.csv`,
`ac_check_s1_p1.csv` (summary; `s0_p0` without scene / phase
arrays).

Results (HiGHS 1.16 and CPLEX 22.1 give the same plan, objective
303,636,315 \$): the DC plan is not AC-feasible at the peaks.

| Stage | Block | AC converged | V min [p.u.] | AC / DC losses [MW] | MVA overloads |
|-------|-------|--------------|--------------|---------------------|---------------|
| 1 | 1 (peak) | yes | 0.884 (b4) | 39.7 / 131.7 | 7 |
| 1 | 2 | yes | 0.923 | 34.6 / 119.5 | 2 |
| 1 | 3 | yes | 0.970 | 19.9 / 101.3 | 0 |
| 2 | 4 (peak) | **no** (Newton diverges) | — | — | — |
| 2 | 5 | yes | 0.882 | 41.5 / 134.9 | 3 |
| 2 | 6 | yes | 0.931 | 33.6 / 115.7 | 3 |

Bus 4 has no generation; its voltage drops
below 0.95 p.u. whenever the load is above 80 %, and the 1.25 × peak of
stage 2 has no AC solution found.  The DC model books about three times the
AC losses: the case pins `loss_segments: 1`, a single piecewise secant
over the whole expandable range (up to 4 circuits), so it overstates
the loss of the light flows.  The overloads are against the built capacity as MVA
(no `smax`): the reactive flow of the long lines takes 5–15 % of it.

## `derate` on the expansion plan

`--set model_options.ac_check=derate --set model_options.ac_check_iterations=30`
converges in 11 re-solves with the default `ac_check_derate_strategy =
monotone` (overloaded blocks 4 → 1).  With `free` the derated capacity
rows re-route the expansion every iteration and it stops at the limit
(gap 8.6 MW, last solved plan kept, warning logged); `freeze` converges
in 10.  Block 4 has no AC solution (reported AC-infeasible: mismatch at
b6, lowest |V| at b4); see
[`ac_check_garver_smax`](../ac_check_garver_smax/README.md) for the
reactive candidates that fix such a block.

## Why `candidate_line_kvl_disjunctive = false` here

The expansion is continuous (no `integer_expmod`).  Under the
disjunctive candidate-line KVL (the default), a candidate built to a
fraction u of its capacity relaxes its voltage law by M·(1 − u), so the
LP flows need not follow the impedances.  The AC check sees it: the
disjunctive plan (objective 2.787e8, 20 % cheaper) is AC-infeasible in
5 of 6 blocks (Newton diverges, |V| down to 0.57 at b4), against 1 of 6
with the plain KVL used here.  Use `integer_expmod` with the disjunctive
form (as `ieee_24b_tep` does), or the plain KVL for a continuous
relaxation whose dispatch is meant to be physical.
