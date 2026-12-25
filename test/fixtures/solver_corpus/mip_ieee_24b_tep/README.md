# mip_ieee_24b_tep

MIP, solved through gtopt (plugin path). Issues: cuopt-mip-defects.

## Origin

cases/ieee_24b_tep (IEEE RTS 24-bus transmission expansion, 125 cols x 111
rows, 14 integers)

## Symptom

cuOpt 26.10.1 prints 'Post-solve status: Post solved solution violates
constraints' about 25 times on this MIP, yet reports the right objective.
Keeps that path honest.

## Reference

Status `optimal`, objective 16514.016760018574 (rel_tol 1e-06, abs_tol 0.001).

Source: HiGHS 1.16.1 16514.016760018574, CPLEX 22.1.1 16514.016760018538, CBC
2.10.12 16514.01676001877 (gtopt 1.4.0, 2026-12-14)

## Run

Problem: `cases/ieee_24b_tep/ieee_24b_tep.json` (checked-in case, not copied).

```bash
gtopt_check_solvers --corpus --case mip_ieee_24b_tep --solver all
```
