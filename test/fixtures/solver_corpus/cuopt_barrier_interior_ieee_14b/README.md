# cuopt_barrier_interior_ieee_14b

LP, solved through gtopt (plugin path). Issues: cuopt-barrier-interior-point.

## Origin

cases/ieee_14b (IEEE 14-bus, constrained lines, binding KVL duals)

## Symptom

cuOpt lone barrier with crossover reports the barrier interior iterate
(primal, duals and objective) instead of the crossover vertex: +1.45 USD
(7.2e-6 relative) on cuOpt 26.10.1.

## Reference

Status `optimal`, objective 201124.39683564668 (rel_tol 1e-09, abs_tol
0.0001).

Source: HiGHS 1.16.1 201124.39683564668, CPLEX 22.1.1 201124.39683565934,
CBC/CLP agree to 1e-10 (gtopt 1.4.0, 2026-12-14)

## Known failures

- cuopt (26.10): `wrong_obj`. GTOPT_CUOPT_METHOD=barrier only; gtopt's
  default (concurrent) returns the vertex. Measured 201125.8494 USD earlier
  and 201124.6022 USD (+0.205 USD, rel 1.0e-6) with the 1.4.0 batch build
  5f91acebdc on an NVIDIA A40, 2026-12-14.

## Run

Problem: `cases/ieee_14b/ieee_14b.json` (checked-in case, not copied).

```bash
gtopt_check_solvers --corpus --case cuopt_barrier_interior_ieee_14b --solver all
```
