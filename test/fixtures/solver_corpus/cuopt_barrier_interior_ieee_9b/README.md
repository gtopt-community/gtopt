# cuopt_barrier_interior_ieee_9b

LP, solved through gtopt (plugin path). Issues: cuopt-barrier-interior-point.

## Origin

cases/ieee_9b (IEEE 9-bus, 24-hour dispatch with a solar profile)

## Symptom

cuOpt lone barrier with crossover reports the barrier interior iterate: +1.12
USD (1.4e-6 relative) on cuOpt 26.10.1.

## Reference

Status `optimal`, objective 794195.9999999992 (rel_tol 1e-09, abs_tol 0.0001).

Source: HiGHS 1.16.1 794195.9999999992, CPLEX 22.1.1 794196.0000000017,
CBC/CLP agree to 1e-10 (gtopt 1.4.0, 2026-12-14)

## Known failures

- cuopt (26.10): `wrong_obj`. GTOPT_CUOPT_METHOD=barrier only. Measured
  794197.1219 USD earlier and 794196.1122 USD (+0.112 USD, rel 1.4e-7) with
  the 1.4.0 batch build 5f91acebdc on an NVIDIA A40, 2026-12-14.

## Run

Problem: `cases/ieee_9b/ieee_9b.json` (checked-in case, not copied).

```bash
gtopt_check_solvers --corpus --case cuopt_barrier_interior_ieee_9b --solver all
```
