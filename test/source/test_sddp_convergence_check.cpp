// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// The SDDP stop predicate on synthetic bound traces.  Owner rule
// (2026-12-18): the stationary stop is "the UB stops improving and the
// LB is moderately stationary"; the UB-LB gap (either sign) is NOT a
// convergence criterion.  Only the opt-in stationary_gap_floor (off by
// default) reads the gap: with it set, a lower bound far above the upper
// bound (cuts of another system, e.g. a hot start from a base without a
// new unit) is not reported as converged.

#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>

#include "sddp_engine_test_options.hpp"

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
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = 2;
  o.stationary_gap_floor = -0.05;
  // These traces pin the opt-in gap floor on the |ΔUB| signal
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
  ir.ub_best_change = 0.0;  // default stationary_bound = ub_lb:
  ir.lb_change = 0.0;  // the current UB and the LB both stalled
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
    CHECK(c.lb_nonzero);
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

  SUBCASE("a positive gap (10 %) never blocks the stationary stop")
  {
    const auto c = check(stationary_iter(90.0, 100.0), o);
    CHECK(c.above_floor);
    CHECK(c.converged());
    CHECK_FALSE(c.stationary_blocked());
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

// ─── Owner rule 2026-12-18: the gap is not a convergence criterion ─────────
//
// Default options (`stationary_bound = ub_lb`): the CURRENT UB stops
// moving (|ΔUB| < stationary_tol) and the LB is moderately stationary
// (ΔLB < max(stationary_tol, stationary_lb_tol)).

namespace
{

/// Default options with a short window, so a trace needs few iterations.
[[nodiscard]] SDDPOptions default_rule_opts()
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_window = 3;
  return o;
}

/// One iteration of a default-rule trace: ΔUB, ΔLB and Δbest_UB given.
[[nodiscard]] SDDPIterationResult rule_iter(double lb,
                                            double ub,
                                            double ub_change,
                                            double lb_change,
                                            double ub_best_change = 0.0)
{
  SDDPIterationResult ir;
  ir.lower_bound = lb;
  ir.upper_bound = ub;
  ir.gap = ub == 0.0 ? 0.0 : (ub - lb) / ub;
  ir.gap_change = ub_change;
  ir.lb_change = lb_change;
  ir.ub_best_change = ub_best_change;
  return ir;
}

[[nodiscard]] ConvergenceCheck check_at(const SDDPIterationResult& ir,
                                        const SDDPOptions& o,
                                        std::size_t own,
                                        std::size_t first_cut = 1)
{
  return evaluate_convergence_check(ir,
                                    IterationIndex {static_cast<int>(own)},
                                    IterationIndex {0},
                                    o,
                                    own,
                                    first_cut);
}

}  // namespace

TEST_CASE("stationary stop - defaults follow the owner rule")  // NOLINT
{
  const SDDPOptions o;
  CHECK(o.stationary_bound == StationaryBound::ub_lb);
  CHECK(o.stationary_lb_tol == doctest::Approx(0.02));
  CHECK(o.stationary_lb_tol > o.stationary_tol);
  CHECK(static_cast<Real>(PlanningOptionsLP::default_sddp_stationary_lb_tol)
        == doctest::Approx(o.stationary_lb_tol));
  CHECK(PlanningOptionsLP::default_sddp_stationary_bound
        == StationaryBound::ub_lb);
}

TEST_CASE(  // NOLINT
    "stationary stop - constant positive gap of 5 % converges after the "
    "window")
{
  const auto o = default_rule_opts();
  // LB 95, UB 100 (gap 5 %), both flat: stationary from the start.
  SUBCASE("window not full yet: keeps iterating")
  {
    // Cold start (first_cut_iteration = 1): 3 prior own iterations are
    // one short of window + 1.
    const auto c = check_at(rule_iter(95.0, 100.0, 0.0, 0.0), o, 3);
    CHECK(c.stationary_signal);
    CHECK_FALSE(c.window_full);
    CHECK_FALSE(c.converged());
  }
  SUBCASE("window full: converged, the 5 % gap plays no part")
  {
    const auto c = check_at(rule_iter(95.0, 100.0, 0.0, 0.0), o, 4);
    CHECK(c.window_full);
    CHECK(c.lb_nonzero);
    CHECK(c.stationary_ok);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_lb);
    CHECK(convergence_stop(c, false, false) == ConvergenceStop::stationary);
  }
  SUBCASE("the daily-case trace: window-mean gap 5.36 % converges")
  {
    // i25 of the daily case: ΔUB 0.48 %, ΔLB 0.33 %, gap 5.36 %.
    const auto c = check_at(rule_iter(94.64, 100.0, 0.004830, 0.003339), o, 24);
    CHECK(c.converged());
  }
}

TEST_CASE(
    "stationary stop - LB above UB by 2 % converges (floor off)")  // NOLINT
{
  const auto o = default_rule_opts();
  REQUIRE(o.stationary_gap_floor <= -1e29);
  const auto ir = rule_iter(102.0, 100.0, 0.0, 0.0);
  REQUIRE(ir.gap == doctest::Approx(-0.02));
  const auto c = check_at(ir, o, 4);
  CHECK(c.above_floor);
  CHECK_FALSE(c.lb_above_ub);  // -2 % is above the -5 % INFO note level
  CHECK(c.converged());
  CHECK_FALSE(c.negative_gap_blocked());
}

TEST_CASE(  // NOLINT
    "stationary stop - UB flat, LB still creeping slowly: converged")
{
  const auto o = default_rule_opts();
  SUBCASE("LB rose 1 % over the window: moderately stationary")
  {
    const auto c = check_at(rule_iter(90.0, 100.0, 0.001, 0.01), o, 4);
    CHECK(c.lb_stalled);
    CHECK(c.converged());
  }
  SUBCASE("LB rose 5 % over the window: keeps iterating")
  {
    const auto c = check_at(rule_iter(90.0, 100.0, 0.001, 0.05), o, 4);
    CHECK(c.ub_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK_FALSE(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub);
  }
  SUBCASE("other modes keep the LB at stationary_tol")
  {
    auto both = o;
    both.stationary_bound = StationaryBound::both;
    CHECK_FALSE(
        check_at(rule_iter(90.0, 100.0, 0.001, 0.01), both, 4).converged());
    auto best = o;
    best.stationary_bound = StationaryBound::ub_best_lb;
    CHECK_FALSE(
        check_at(rule_iter(90.0, 100.0, 0.001, 0.01), best, 4).converged());
  }
  SUBCASE("stationary_lb_tol below stationary_tol never tightens it")
  {
    auto tight = o;
    tight.stationary_lb_tol = 0.0;
    const auto c = check_at(rule_iter(90.0, 100.0, 0.001, 0.004), tight, 4);
    CHECK(c.converged());
  }
}

TEST_CASE(  // NOLINT
    "stationary stop - the current UB counts, not a past best UB")
{
  const auto o = default_rule_opts();
  // The best UB of the window has not improved (Δbest_UB = 0) but the
  // current UB drifted 3 % away from it: the last iteration's policy is
  // the one the run saves, so this is not converged.
  const auto drifting = rule_iter(95.0, 103.0, 0.03, 0.0, 0.0);
  const auto c = check_at(drifting, o, 6);
  CHECK(c.ub_best_stalled);
  CHECK_FALSE(c.ub_stalled);
  CHECK_FALSE(c.converged());
  // ...while the former `ub_best_lb` rule would have stopped.
  auto best = o;
  best.stationary_bound = StationaryBound::ub_best_lb;
  CHECK(check_at(drifting, best, 6).converged());
}

TEST_CASE("stationary stop - an LB frozen at zero blocks the stop")  // NOLINT
{
  const auto o = default_rule_opts();
  // gap = 1 flat, ΔUB = ΔLB = 0: the cuts never bound the future cost.
  const auto frozen = rule_iter(0.0, 100.0, 0.0, 0.0);
  const auto c = check_at(frozen, o, 6);
  CHECK(c.stationary_signal);
  CHECK(c.window_full);
  CHECK_FALSE(c.lb_nonzero);
  CHECK_FALSE(c.converged());
  CHECK(c.stationary_blocked());
  CHECK_FALSE(c.negative_gap_blocked());
  // Both bounds at zero (a zero-cost system) is converged.
  CHECK(check_at(rule_iter(0.0, 0.0, 0.0, 0.0), o, 6).converged());
  // A non-zero LB passes whatever its side of the UB.
  CHECK(check_at(rule_iter(-5.0, 100.0, 0.0, 0.0), o, 6).lb_nonzero);
}
