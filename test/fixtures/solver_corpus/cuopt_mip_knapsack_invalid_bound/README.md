# cuopt_mip_knapsack_invalid_bound

MIP, solved natively from MPS (`--native`). Issues:
cuopt-mip-defects.

## Origin

CEN PCP 1-day unit commitment, 12-hour slice with 899 free integers (min899),
names anonymized; written by gtopt --lp-file and reduced.
100002 rows, 121442 cols, 38376 integers.

## Symptom

cuOpt 26.10.1 MIP with default cuts: knapsack cuts together with MIR /
flow-cover cuts give an invalid root dual bound, and cuOpt returns 'Optimal'
1447.05 (1.1 % above the optimum). --mip-knapsack-cuts 0 restores a valid
bound; the gtopt plugin sets that by default since the knapsack-cuts fix, so only the
native path (cuopt_cli) shows it.

## Reference

Status `optimal`, objective 1430.7228 (rel_tol 0.0002, abs_tol 0.001).

Source: CPLEX 22.1.1 1430.7228254 and HiGHS 1.16.1
1430.72277196, native CLIs,
2026-12-14; cuOpt with --mip-knapsack-cuts 0 reaches 1430.722772

## Known failures

- cuopt (26.10, path native): `wrong_obj / wrong_bound`. cuopt_cli
  defaults (knapsack cuts on). Wrong 'Optimal' 1447.05 in about 100 s
  on the A40. Run 2026-12-14 on an NVIDIA A40 (shared with another cuOpt job):
  objective 1430.723 (right, found by a dive before the cuts) but final best
  bound 1433.228 > optimum 1430.7228: the same invalid-bound defect, caught as
  wrong_bound.

## Run

Problem:
`$GTOPT_CASES_DIR/misc/solver_corpus/cuopt_mip_knapsack_invalid_bound/min899.mps.xz`
(the internal case repository; skipped without it).

```bash
gtopt_check_solvers --corpus --case cuopt_mip_knapsack_invalid_bound --solver all \
  --native
```
