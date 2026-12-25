# mip_uc_small

MIP, solved through gtopt (plugin path). Issues: cuopt-mip-baseline.

## Origin

cases/uc_small (single-bus unit commitment, 78 cols x 88 rows, 54 integers)

## Symptom

Baseline MIP: every MIP solver must reach 11060 USD. Guards the cuOpt MIP
path, which solver_matrix does not sweep.

## Reference

Status `optimal`, objective 11060.0 (rel_tol 1e-06, abs_tol 0.001).

Source: HiGHS 1.16.1 11060, CPLEX 22.1.1 11060.000000000002, CBC 2.10.12
11059.999999999718 (gtopt 1.4.0, 2026-12-14); cuOpt 26.10.1 11060

## Run

Problem: `cases/uc_small/uc_small.json` (checked-in case, not copied).

```bash
gtopt_check_solvers --corpus --case mip_uc_small --solver all
```
