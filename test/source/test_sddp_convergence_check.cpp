// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// The SDDP stop predicate on synthetic bound traces: the ΔUB-stationary
// stop is accepted only while the signed gap lies between
// stationary_gap_floor and stationary_gap_ceiling.  A lower bound far
// above the upper bound (cuts of another system, e.g. a hot start from
// a base without a new unit) must not be reported as converged.

#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>

using namespace gtopt;

namespace
{

/// One iteration with a flat UB (ΔUB = 0) and the given bounds.
[[nodiscard]] SDDPIterationResult stationary_iter(double lb, double ub)
{
  SDDPIterationResult ir;
  ir.lower_bound = lb;
  ir.upper_bound = ub;
  ir.gap = (ub - lb) / ub;
  ir.gap_change = 0.0;
  return ir;
}

[[nodiscard]] SDDPOptions stationary_opts()
{
  SDDPOptions o;
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = 2;
  o.stationary_gap_floor = -0.05;
  // These traces pin the gap floor / ceiling gates on the |ΔUB| signal
  // (`gap_change`); the default best-UB rule is covered in
  // test_sddp_bound_stall.cpp.
  o.stationary_bound = StationaryBound::ub;
  return o;
}

[[nodiscard]] ConvergenceCheck check(const SDDPIterationResult& ir,
                                     const SDDPOptions& o)
{
  return evaluate_convergence_check(ir,
                                    IterationIndex {5},
                                    IterationIndex {0},
                                    o,
                                    /*own_iterations=*/5,
                                    /*first_cut_iteration=*/0);
}

}  // namespace

TEST_CASE("stationary_gap_floor default is off (-1e30)")  // NOLINT
{
  const SDDPOptions o;
  CHECK(o.stationary_gap_floor <= -1e29);
  CHECK(static_cast<Real>(PlanningOptionsLP::default_sddp_stationary_gap_floor)
        <= -1e29);

  // Old behaviour by default: a -15 % stationary state converges, but
  // is flagged so the solver WARNs (LB above UB).
  auto def = o;
  def.min_iterations = 1;
  def.stationary_window = 2;
  SDDPIterationResult ir;
  ir.lower_bound = 216.4e6;
  ir.upper_bound = 188.2e6;
  ir.gap = (ir.upper_bound - ir.lower_bound) / ir.upper_bound;
  ir.gap_change = 0.0;
  ir.ub_best_change = 0.0;  // default stationary_bound = ub_best_lb:
  ir.lb_change = 0.0;  // the best UB and the LB both stalled
  const auto c = evaluate_convergence_check(
      ir, IterationIndex {5}, IterationIndex {0}, def, 5, 0);
  CHECK(c.converged());
  CHECK(c.lb_above_ub);
}

TEST_CASE("SDDP convergence check - LB above UB")  // NOLINT
{
  const auto o = stationary_opts();

  SUBCASE("hot start from foreign cuts: -15 % gap is NOT converged")
  {
    // The unit_study_demo trace: LB 216.4 M, UB 188.2 M, UB flat.
    const auto ir = stationary_iter(216.4e6, 188.2e6);
    REQUIRE(ir.gap < -0.14);
    const auto c = check(ir, o);
    CHECK(c.stationary_signal);
    CHECK(c.window_full);
    CHECK(c.below_ceiling);
    CHECK_FALSE(c.above_floor);
    CHECK(c.lb_above_ub);
    CHECK_FALSE(c.stationary_ok);
    CHECK_FALSE(c.converged());
    CHECK(c.stationary_blocked());
    CHECK(c.negative_gap_blocked());
  }

  SUBCASE("small overshoot (-1 %) still converges")
  {
    const auto c = check(stationary_iter(101.0, 100.0), o);
    CHECK(c.above_floor);
    CHECK_FALSE(c.lb_above_ub);
    CHECK(c.converged());
    CHECK_FALSE(c.negative_gap_blocked());
  }

  SUBCASE("gap exactly at the floor is refused")
  {
    auto ir = stationary_iter(105.0, 100.0);
    ir.gap = -0.05;
    CHECK_FALSE(check(ir, o).converged());
  }

  SUBCASE("a very low floor restores the signed one-sided test")
  {
    auto legacy = o;
    legacy.stationary_gap_floor = -1e30;
    const auto c = check(stationary_iter(216.4e6, 188.2e6), legacy);
    CHECK(c.above_floor);
    CHECK(c.converged());
    CHECK(c.lb_above_ub);  // still WARNed
  }

  SUBCASE("a positive gap is still governed by the ceiling only")
  {
    const auto c = check(stationary_iter(90.0, 100.0), o);
    CHECK(c.above_floor);
    CHECK_FALSE(c.below_ceiling);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.negative_gap_blocked());
  }

  SUBCASE("UB not stationary: nothing is blocked")
  {
    auto ir = stationary_iter(216.4e6, 188.2e6);
    ir.gap_change = 0.1;
    const auto c = check(ir, o);
    CHECK_FALSE(c.stationary_blocked());
    CHECK_FALSE(c.negative_gap_blocked());
  }

  SUBCASE("gap_only mode: the primary gap test refuses a negative gap")
  {
    auto g = o;
    g.convergence_mode = ConvergenceMode::gap_only;
    g.convergence_tol = 1e-3;
    const auto c = check(stationary_iter(216.4e6, 188.2e6), g);
    CHECK_FALSE(c.gap_ok);
    CHECK_FALSE(c.converged());
  }
}

TEST_CASE("SDDP convergence check - synthetic LB > UB trace")  // NOLINT
{
  // A hot-started run: LB starts above UB and stays there while UB
  // settles.  No iterate may be declared converged.
  const auto o = stationary_opts();
  const std::vector<std::pair<double, double>> trace {
      {216.0, 190.0},
      {216.3, 188.5},
      {216.4, 188.2},
      {216.4, 188.2},
      {216.4, 188.2},
  };
  std::size_t own = 0;
  for (const auto& [lb, ub] : trace) {
    auto ir = stationary_iter(lb, ub);
    const auto c = evaluate_convergence_check(ir,
                                              IterationIndex {
                                                  static_cast<int>(own),
                                              },
                                              IterationIndex {0},
                                              o,
                                              own,
                                              0);
    CHECK_FALSE(c.converged());
    ++own;
  }
}
