# cuopt_mip_hang_bound_strengthening

MIP, solved natively from MPS (`--native`). Issues:
cuopt-mip-defects.

## Origin

CEN PCP 1-day unit commitment, 12-hour slice (hang_q2), names anonymized;
reduced.

## Symptom

cuOpt 26.10.1 MIP never terminates after 'Bound strengthening detected
infeasibility' at the root (after 'Updated N integer bounds using reduced cost
strengthening'); two threads spin, no more log lines. About 30 s in, 2 of 2
runs. --mip-reduced-cost-strengthening 0 avoids it.

## Reference

Status `optimal`, objective 1430.722772 (rel_tol 0.0002, abs_tol 0.001).

Source: CPLEX 22.1.1 1430.7227720 and HiGHS 1.16.1
1430.72277196, native CLIs, 2026-12-14

## Known failures

- cuopt (26.10): `stall` (hangs). cuopt_cli defaults; hangs about 30 s
  in. Reproduced 2026-12-14 on an NVIDIA A40 (cuOpt 26.10.1): last lines
  'Updated 704 integer bounds using reduced cost strengthening' / 'Bound
  strengthening detected infeasibility', killed by --kill-after 400. Run with
  --kill-after to include it. Through the gtopt plugin (--solve-mps) not run
  yet: recorded for both paths, so a plugin run that ends shows as XPASS.

## Run

Problem:
`$GTOPT_CASES_DIR/misc/solver_corpus/cuopt_mip_hang_bound_strengthening/hang_q2.mps.xz`
(the internal case repository; skipped without it).

```bash
gtopt_check_solvers --corpus --case cuopt_mip_hang_bound_strengthening --solver all \
  --native --kill-after 600
```
