# highs_mip_interrupt_inner_lp

MIP, solved through gtopt (plugin path). Issues: highs-mip-interrupt-latency.

## Origin

cases/vad_atd1_f1 (synthetic VAD area-typical feeder, LinDistFlow expansion
MIP, 72,646 rows x 91,561 cols, about 1.1k binaries; root LP about 30k simplex
iterations). Reproducer of the HiGHS
interrupt study (2026-12-14).

## Symptom

A stop request (gtopt's first SIGTERM, wired to the HiGHS interrupt callbacks)
raised while the MIP solves an LP on an inner Highs object
(HighsLpRelaxation::lpsolver: root LP, cut loop, randomizedRounding, IPM
fallback, sub-MIP LPs) is only honoured when that LP ends. HiGHS 1.16.1 and
HiGHS master d61f5fa: 11.7 to 39 s latency; fork gtopt/mip-fixes-1.16.1: 0.3
s; shipped fork HiGHS-dse gtopt-1.16.1-dse.3: 2.7 s (2026-12-14).
Interrupt latency only, no wrong result.

## Reference

Status `optimal`, objective 2144161.5393067547 (rel_tol 0.001, abs_tol 1e-06).

Source: cases/vad_atd1_f1/expected.json (mip_gap 1 %, HiGHS and CPLEX within
0.03 %); not checked in interrupt mode

## Interrupt check

The runner sends SIGTERM 8 s into the solve; the run must exit within 5 s. The
objective is not checked (outcome `ok` or `slow_interrupt`).

## Known failures

- cbc (all versions): `slow_interrupt`, highs-mip-interrupt-latency. Measured
  10.4 and 12.3 s after SIGTERM at 8 s (the root LP runs to its
  end); not analysed yet.

HiGHS has no known failure here: gtopt ships and tests against the
HiGHS-dse fork (gtopt-1.16.1-dse.3), which honours the interrupt (2.7 s
after SIGTERM). Upstream HiGHS 1.16.1 still fails this check (10.3 and
11.2 s); the corpus does not list it because upstream HiGHS is not the
shipped solver.

If this case flakes on CI (latency close to the 5 s limit on a loaded
runner), raise `interrupt.max_latency_seconds` in `meta.json`; do not
list the HiGHS failure again.

## Run

Problem: `cases/vad_atd1_f1/vad_atd1_f1.json` (checked-in case, not copied).

```bash
gtopt_check_solvers --corpus --case highs_mip_interrupt_inner_lp --solver all
```
