# cuOpt / HiGHS crossover A/B on saved PDLP points

Analysis helpers for an internal design note section 9 (not
built by CMake).

- `pdlp_dump.c`: solves an LP with cuOpt PDLP through the C API and writes
  an `XOV1` instance (problem in ranged form + PDLP `x, y, z`). Build
  against the upstream wheel, e.g.
  `gcc -O2 -I$S/libcuopt_mathopt/include -I$S/libcuopt_client/include
  pdlp_dump.c -L$S/libcuopt_mathopt/lib64 -lcuopt_mathopt -lm`
  (`S` = the venv's `site-packages`); run
  `pdlp_dump <in.mps> <out.xov|-> <tol> <crossover 0|1> [time_limit]`.
- `xover_probe.cpp` + `xov_io.hpp`: calls the HiGHS-dse crossover C ABI
  (`highs_xover_compute_v2`, revision 2) on an `XOV1` file: no clean-up,
  automatic / dual / primal simplex clean-up, and a HiGHS dual simplex
  reference. Build with `-I<HiGHS src>/highs -I<HiGHS build>` and link
  `libhighs`.
- The cuOpt side runs in cuOpt's `NUMOPT_HOST_TEST`
  (`--gtest_filter='*xover_bench*'`, `CUOPT_XOVER_BENCH_FILES`).
