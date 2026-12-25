# mip_uc_daily_breaks

MIP, solved through gtopt (plugin path). Issues: cuopt-mip-defects.

## Origin

cases/uc_daily_breaks (unit commitment with daily breaks)

## Symptom

cuOpt MIP with the plugin's knapsack-cuts-off default must match HiGHS
(validation case of the knapsack-cuts fix).

## Reference

Status `optimal`, objective 389789.6570953141 (rel_tol 1e-06, abs_tol 0.001).

Source: HiGHS 1.16.1 389789.6570953141, CPLEX 22.1.1 389789.65709528327, CBC
2.10.12 389789.6570953429 (gtopt 1.4.0, 2026-12-14); cuOpt 26.10.1
389789.6570953

## Run

Problem: `cases/uc_daily_breaks/uc_daily_breaks.json` (checked-in case, not
copied).

```bash
gtopt_check_solvers --corpus --case mip_uc_daily_breaks --solver all
```
