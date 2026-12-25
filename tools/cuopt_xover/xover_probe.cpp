// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// CPU-side probe of the HiGHS crossover C ABI on a saved PDLP point:
// v1 (no clean-up) vs v2 (simplex clean-up) vs HiGHS dual simplex reference.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Highs.h"
#include "lp_data/HighsCrossoverCApi.h"
#include "xov_io.hpp"
static double secs(std::chrono::steady_clock::time_point t0)
{
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
      .count();
}
int main(int argc, char** argv)
{
  const std::string mode = argc > 2 ? argv[2] : "all";
  const double tol = argc > 3 ? std::atof(argv[3]) : 1e-6;
  XovInstance I = read_xov(argv[1]);
  HighsXoverProblem p {};
  p.num_col = I.n;
  p.num_row = I.m;
  p.col_cost = I.c.data();
  p.col_lower = I.lb.data();
  p.col_upper = I.ub.data();
  p.row_lower = I.rl.data();
  p.row_upper = I.ru.data();
  p.a_start = I.cs.data();
  p.a_index = I.ri.data();
  p.a_value = I.val.data();
  p.sense = I.sense;
  p.offset = I.offset;
  HighsXoverPoint pt {};
  pt.primal = I.x.data();
  pt.dual = I.y.data();
  pt.reduced_cost = I.z.data();
  pt.primal_tol = tol;
  pt.dual_tol = tol;
  std::vector<double> xo(I.n), yo(I.m), zo(I.n);
  std::vector<int32_t> cso(I.n), rso(I.m);
  auto run = [&](const char* tag, int cleanup, int strategy)
  {
    HighsXoverResult out {};
    out.primal = xo.data();
    out.dual = yo.data();
    out.reduced_cost = zo.data();
    out.col_status = cso.data();
    out.row_status = rso.data();
    HighsXoverOptions o {};
    o.cleanup = cleanup;
    o.simplex_strategy = strategy;
    HighsXoverStats st {};
    char err[512] = {};
    auto t0 = std::chrono::steady_clock::now();
    int rc = highs_xover_compute_v2(&p, &pt, &o, &out, &st, err, sizeof err);
    double t = secs(t0);
    std::printf(
        "RES %s %s rc=%d obj=%.10f pviol=%.2e dviol=%.2e pushes=%d xiters=%d "
        "xstat=%d xobj=%.10f xpv=%.2e xdv=%.2e xtime=%.3f clean=%d strat=%d "
        "citers=%d ctime=%.3f total=%.3f err=%s\n",
        argv[1],
        tag,
        rc,
        out.objective,
        out.max_primal_violation,
        out.max_dual_violation,
        out.num_pushes,
        out.num_iterations,
        st.crossover_status,
        st.crossover_objective,
        st.crossover_max_primal_violation,
        st.crossover_max_dual_violation,
        st.crossover_time,
        st.cleanup_run,
        st.cleanup_strategy,
        st.cleanup_iterations,
        st.cleanup_time,
        t,
        err);
    std::fflush(stdout);
  };
  if (mode == "all" || mode == "v1")
    run("v1", 0, -1);
  if (mode == "all" || mode == "v2")
    run("v2auto", 1, -1);
  if (mode == "all" || mode == "v2dual")
    run("v2dual", 1, 1);
  if (mode == "v2primal")
    run("v2primal", 1, 4);
  if (mode == "all" || mode == "ref") {
    HighsLp lp;
    lp.num_col_ = I.n;
    lp.num_row_ = I.m;
    lp.offset_ = I.offset;
    lp.sense_ = I.sense > 0 ? ObjSense::kMinimize : ObjSense::kMaximize;
    lp.col_cost_ = I.c;
    lp.col_lower_ = I.lb;
    lp.col_upper_ = I.ub;
    lp.row_lower_ = I.rl;
    lp.row_upper_ = I.ru;
    lp.a_matrix_.format_ = MatrixFormat::kColwise;
    lp.a_matrix_.num_col_ = I.n;
    lp.a_matrix_.num_row_ = I.m;
    lp.a_matrix_.start_ = I.cs;
    lp.a_matrix_.index_ = I.ri;
    lp.a_matrix_.value_ = I.val;
    for (auto& v : lp.col_lower_)
      if (v == -INFINITY)
        v = -kHighsInf;
    Highs h;
    h.setOptionValue("output_flag", false);
    h.setOptionValue("solver", "simplex");
    h.setOptionValue("simplex_strategy", 1);
    h.passModel(lp);
    auto t0 = std::chrono::steady_clock::now();
    h.run();
    std::printf(
        "RES %s ref_dual_simplex status=%s obj=%.10f iters=%d time=%.3f\n",
        argv[1],
        h.modelStatusToString(h.getModelStatus()).c_str(),
        h.getInfo().objective_function_value,
        (int)h.getInfo().simplex_iteration_count,
        secs(t0));
  }
  return 0;
}
