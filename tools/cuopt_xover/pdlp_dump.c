// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// Solve an LP with upstream cuOpt PDLP (GPU) and dump problem + PDLP point
// (x, y, z) to a binary "XOV1" instance file for CPU-side crossover A/B.
// usage: pdlp_dump <in.mps> <out.xov|-> <tol> <crossover 0|1> [time_limit]
#include <cuopt/mathematical_optimization/cuopt_c.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CK(x) \
  do { \
    cuopt_int_t rc_ = (x); \
    if (rc_) { \
      fprintf(stderr, "FAIL %s rc=%d\n", #x, (int)rc_); \
      exit(2); \
    } \
  } while (0)
static double now(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + 1e-9 * t.tv_nsec;
}
int main(int argc, char** argv)
{
  if (argc < 5) {
    fprintf(stderr, "usage\n");
    return 1;
  }
  const char* tol = argv[3];
  cuOptOptimizationProblem p;
  CK(cuOptReadProblem(argv[1], &p));
  cuopt_int_t n, m, nnz, sense;
  double off;
  CK(cuOptGetNumVariables(p, &n));
  CK(cuOptGetNumConstraints(p, &m));
  CK(cuOptGetNumNonZeros(p, &nnz));
  CK(cuOptGetObjectiveSense(p, &sense));
  CK(cuOptGetObjectiveOffset(p, &off));
  double *c = malloc(8 * n), *lb = malloc(8 * n), *ub = malloc(8 * n),
         *rl = malloc(8 * m), *ru = malloc(8 * m), *v = malloc(8 * nnz);
  int32_t *cs = malloc(4 * (n + 1)), *ri = malloc(4 * nnz);
  CK(cuOptGetObjectiveCoefficients(p, c));
  CK(cuOptGetVariableLowerBounds(p, lb));
  CK(cuOptGetVariableUpperBounds(p, ub));
  CK(cuOptGetConstraintMatrixCSC(p, cs, ri, v));
  if (cuOptGetConstraintLowerBounds(p, rl)
      || cuOptGetConstraintUpperBounds(p, ru))
  {
    char* s = malloc(m);
    double* rhs = malloc(8 * m);
    CK(cuOptGetConstraintSense(p, s));
    CK(cuOptGetConstraintRightHandSide(p, rhs));
    for (int i = 0; i < m; ++i) {
      rl[i] = (s[i] == 'L') ? -INFINITY : rhs[i];
      ru[i] = (s[i] == 'G') ? INFINITY : rhs[i];
    }
    fprintf(stderr, "row bounds from sense+rhs\n");
  }
  cuOptSolverSettings st;
  CK(cuOptCreateSolverSettings(&st));
  CK(cuOptSetParameter(st, "method", "1"));
  CK(cuOptSetParameter(st, "crossover", argv[4]));
  CK(cuOptSetParameter(st, "presolve", "0"));
  CK(cuOptSetParameter(st, "log_to_console", "1"));
  if (argc > 5)
    CK(cuOptSetParameter(st, "time_limit", argv[5]));
  const char* tk[] = {"absolute_dual_tolerance",
                      "relative_dual_tolerance",
                      "absolute_primal_tolerance",
                      "relative_primal_tolerance",
                      "absolute_gap_tolerance",
                      "relative_gap_tolerance"};
  for (int k = 0; k < 6; ++k)
    CK(cuOptSetParameter(st, tk[k], tol));
  cuOptSolution sol;
  double t0 = now();
  CK(cuOptSolve(p, st, &sol));
  double wall = now() - t0;
  cuopt_int_t status;
  double obj, stime;
  CK(cuOptGetTerminationStatus(sol, &status));
  CK(cuOptGetObjectiveValue(sol, &obj));
  CK(cuOptGetSolveTime(sol, &stime));
  printf(
      "RESULT file=%s tol=%s crossover=%s status=%d obj=%.10f solve_time=%.3f "
      "wall=%.3f n=%d m=%d nnz=%d sense=%d\n",
      argv[1],
      tol,
      argv[4],
      (int)status,
      obj,
      stime,
      wall,
      (int)n,
      (int)m,
      (int)nnz,
      (int)sense);
  if (strcmp(argv[2], "-") != 0) {
    double *x = malloc(8 * n), *y = malloc(8 * m), *z = malloc(8 * n);
    CK(cuOptGetPrimalSolution(sol, x));
    CK(cuOptGetDualSolution(sol, y));
    CK(cuOptGetReducedCosts(sol, z));
    FILE* f = fopen(argv[2], "wb");
    int32_t hdr[4] = {n, m, nnz, sense == CUOPT_MAXIMIZE ? -1 : 1};
    fwrite("XOV1", 1, 4, f);
    fwrite(hdr, 4, 4, f);
    fwrite(&off, 8, 1, f);
    fwrite(c, 8, n, f);
    fwrite(lb, 8, n, f);
    fwrite(ub, 8, n, f);
    fwrite(rl, 8, m, f);
    fwrite(ru, 8, m, f);
    fwrite(cs, 4, n + 1, f);
    fwrite(ri, 4, nnz, f);
    fwrite(v, 8, nnz, f);
    fwrite(x, 8, n, f);
    fwrite(y, 8, m, f);
    fwrite(z, 8, n, f);
    double meta[3] = {stime, obj, (double)status};
    fwrite(meta, 8, 3, f);
    fclose(f);
  }
  return 0;
}
