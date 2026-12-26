// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Bound-stall stopping rule (`sddp_options.stationary_bound`).  Default
// `ub_lb` (2026-12-18): the current UB stopped moving AND the LB is
// moderately stationary (`stationary_lb_tol`); the UB-LB gap is no
// criterion.  `ub_best`: stop when the best (minimum) UB seen so far has
// not improved by more than `stationary_tol` over `stationary_window`
// iterations — robust to a noisy UB, blind to the LB and the gap sign.
// `ub` keeps the
// pre-2026-12 |ΔUB| rule, `lb` / `either` / `both` watch the LB alone /
// UB or LB / both, `ub_best_lb` needs the best UB not improving AND the
// LB stalled, `off` disables the stationary stop (the gap test
// decides).
//
// Motivating trace: a CEN daily cascade L0 whose LB froze at 3.146453e9
// from iteration 14 (LB above UB from foreign boundary cuts) while the UB
// still drifted ~0.4 % per window; the UB-only rule never fired.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_method.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// One (UB, LB) point of a synthetic bound history.
struct BoundPoint
{
  double ub;
  double lb;
};

/// The iteration result of the LAST point of @p history, with
/// `gap_change` / `lb_change` computed over the look-back exactly as the
/// solver does (`min(window, previous points)` back; 1.0 sentinel when
/// there is no previous point) and `ub_best_change` by the solver's own
/// `ub_best_improvement`.
[[nodiscard]] SDDPIterationResult stall_iter(
    const std::vector<BoundPoint>& history, int window)
{
  REQUIRE_FALSE(history.empty());
  const auto& now = history.back();
  SDDPIterationResult ir;
  ir.upper_bound = now.ub;
  ir.lower_bound = now.lb;
  ir.gap = compute_convergence_gap(now.ub, now.lb);
  const std::size_t avail = history.size() - 1;
  const std::size_t lookback =
      std::min(static_cast<std::size_t>(window), avail);
  if (lookback > 0) {
    const auto& old = history[avail - lookback];
    ir.gap_change = relative_bound_change(now.ub, old.ub);
    ir.lb_change = relative_bound_change(now.lb, old.lb);
  }
  std::vector<SDDPIterationResult> prior;
  for (std::size_t k = 0; k < avail; ++k) {
    SDDPIterationResult p;
    p.upper_bound = history[k].ub;
    p.lower_bound = history[k].lb;
    prior.push_back(p);
  }
  ir.ub_best_change =
      ub_best_improvement(prior, now.ub, static_cast<std::size_t>(window));
  return ir;
}

[[nodiscard]] SDDPOptions stall_opts(StationaryBound mode)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = 3;
  o.stationary_bound = mode;
  return o;
}

/// Evaluate the stop predicate on the last point of @p history; every
/// point counts as an own iteration with cuts (hot start).
[[nodiscard]] ConvergenceCheck check_history(
    const std::vector<BoundPoint>& history, const SDDPOptions& o)
{
  const auto ir = stall_iter(history, o.stationary_window);
  return evaluate_convergence_check(
      ir,
      IterationIndex {static_cast<int>(history.size()) - 1},
      IterationIndex {0},
      o,
      /*own_iterations=*/history.size() - 1,
      /*first_cut_iteration=*/0);
}

/// LB frozen, UB drifting ~1 % per iteration, gap negative (LB above UB:
/// foreign boundary cuts) and open.
[[nodiscard]] std::vector<BoundPoint> lb_flat_ub_moving()
{
  return {
      {.ub = 3.000e9, .lb = 3.146453e9},
      {.ub = 3.030e9, .lb = 3.146453e9},
      {.ub = 3.060e9, .lb = 3.146453e9},
      {.ub = 3.090e9, .lb = 3.146453e9},
      {.ub = 3.120e9, .lb = 3.146453e9},
  };
}

/// UB frozen, LB still climbing, small positive gap.
[[nodiscard]] std::vector<BoundPoint> ub_flat_lb_moving()
{
  return {
      {.ub = 100.0, .lb = 95.0},
      {.ub = 100.0, .lb = 96.0},
      {.ub = 100.0, .lb = 97.0},
      {.ub = 100.0, .lb = 98.0},
      {.ub = 100.0, .lb = 98.5},
  };
}

/// Both bounds moving by > tol per window, gap open.
[[nodiscard]] std::vector<BoundPoint> both_moving()
{
  return {
      {.ub = 110.0, .lb = 90.0},
      {.ub = 108.0, .lb = 92.0},
      {.ub = 106.0, .lb = 94.0},
      {.ub = 104.0, .lb = 96.0},
      {.ub = 102.0, .lb = 98.0},
  };
}

/// Both bounds flat, gap open (1 %).
[[nodiscard]] std::vector<BoundPoint> both_flat()
{
  return {
      {.ub = 100.0, .lb = 99.0},
      {.ub = 100.0, .lb = 99.0},
      {.ub = 100.0, .lb = 99.0},
      {.ub = 100.0, .lb = 99.0},
  };
}

}  // namespace

TEST_CASE("SDDP bound stall: option default and enum names")  // NOLINT
{
  // Default ub_lb since 2026-12-18 (owner rule: the current UB stops
  // improving, the LB moderately stationary, the gap is no criterion).
  const SDDPOptions o;
  CHECK(o.stationary_bound == StationaryBound::ub_lb);
  CHECK(o.stationarity_enabled());
  CHECK(static_cast<StationaryBound>(
            PlanningOptionsLP::default_sddp_stationary_bound)
        == StationaryBound::ub_lb);

  for (const auto& [name, value] :
       {
           std::pair {std::string_view {"ub_best"}, StationaryBound::ub_best},
           std::pair {std::string_view {"either"}, StationaryBound::either},
           std::pair {std::string_view {"ub"}, StationaryBound::ub},
           std::pair {std::string_view {"lb"}, StationaryBound::lb},
           std::pair {std::string_view {"both"}, StationaryBound::both},
           std::pair {std::string_view {"off"}, StationaryBound::off},
           std::pair {std::string_view {"ub_best_lb"},
                      StationaryBound::ub_best_lb},
           std::pair {std::string_view {"ub_lb"}, StationaryBound::ub_lb},
       })
  {
    CHECK(enum_from_name<StationaryBound>(name) == value);
    CHECK(enum_name(value) == name);
  }
  CHECK_FALSE(enum_from_name<StationaryBound>("lower").has_value());
  // Alias: parses, but the canonical name is printed.
  CHECK(enum_from_name<StationaryBound>("ub_best_and_lb")
        == StationaryBound::ub_best_lb);
  CHECK(enum_name(StationaryBound::ub_best_lb) == "ub_best_lb");

  CHECK(std::string_view {stalled_bound_label(StationaryBound::ub_best)}
        == "UB best not improving");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::ub)}
        == "UB stationary");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::lb)}
        == "LB stationary");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::both)}
        == "UB and LB stationary");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::off)}
        == "no bound stationary");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::ub_best_lb)}
        == "UB best not improving and LB stationary");
  CHECK(std::string_view {stalled_bound_label(StationaryBound::ub_lb)}
        == "UB not improving and LB moderately stationary");
}

TEST_CASE("SDDP bound stall: relative_bound_change")  // NOLINT
{
  CHECK(relative_bound_change(101.0, 100.0) == doctest::Approx(0.01));
  CHECK(relative_bound_change(99.0, 100.0) == doctest::Approx(0.01));
  CHECK(relative_bound_change(-99.0, -100.0) == doctest::Approx(0.01));
  CHECK(relative_bound_change(5.0, 5.0) == doctest::Approx(0.0));
  // |old| floored at 1e-10: a zero old bound does not divide by zero.
  CHECK(relative_bound_change(0.0, 0.0) == doctest::Approx(0.0));
  CHECK(relative_bound_change(1e-12, 0.0) == doctest::Approx(1e-2));
}

TEST_CASE("SDDP bound stall: LB flat while UB moves")  // NOLINT
{
  const auto history = lb_flat_ub_moving();
  REQUIRE(stall_iter(history, 3).gap < 0.0);  // LB above UB

  SUBCASE("either stops and names the LB")
  {
    const auto o = stall_opts(StationaryBound::either);
    const auto c = check_history(history, o);
    CHECK(c.lb_stalled);
    CHECK_FALSE(c.ub_stalled);
    CHECK(c.stationary_signal);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::lb);
    CHECK(c.above_floor);  // no gap test: the negative gap passes
  }
  SUBCASE("lb stops")
  {
    const auto o = stall_opts(StationaryBound::lb);
    const auto c = check_history(history, o);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::lb);
  }
  SUBCASE("ub (pre-2026-12 rule) keeps iterating")
  {
    const auto o = stall_opts(StationaryBound::ub);
    const auto c = check_history(history, o);
    CHECK(c.lb_stalled);  // computed, but not watched
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stationary_blocked());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::off);
  }
  SUBCASE("both keeps iterating")
  {
    const auto c = check_history(history, stall_opts(StationaryBound::both));
    CHECK_FALSE(c.converged());
  }
  SUBCASE("off: the gap test decides, the gap is open")
  {
    const auto o = stall_opts(StationaryBound::off);
    CHECK_FALSE(o.stationarity_enabled());
    const auto c = check_history(history, o);
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.gap_ok);
    CHECK_FALSE(c.converged());
  }
  SUBCASE("the opt-in gap floor still refuses a far negative gap")
  {
    auto o = stall_opts(StationaryBound::either);
    o.stationary_gap_floor = -0.01;
    auto deep = history;
    deep.back().ub = 2.9e9;  // gap ~ -8.5 %
    const auto c = check_history(deep, o);
    CHECK(c.lb_stalled);
    CHECK_FALSE(c.above_floor);
    CHECK_FALSE(c.converged());
    CHECK(c.negative_gap_blocked());
  }
}

TEST_CASE("SDDP bound stall: UB flat while LB moves")  // NOLINT
{
  const auto history = ub_flat_lb_moving();
  SUBCASE("either stops and names the UB")
  {
    const auto o = stall_opts(StationaryBound::either);
    const auto c = check_history(history, o);
    CHECK(c.ub_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub);
  }
  SUBCASE("ub_best stops")
  {
    const auto o = stall_opts(StationaryBound::ub_best);
    const auto c = check_history(history, o);
    CHECK(c.ub_best_stalled);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_best);
  }
  SUBCASE("ub stops")
  {
    CHECK(check_history(history, stall_opts(StationaryBound::ub)).converged());
  }
  SUBCASE("lb keeps iterating")
  {
    CHECK_FALSE(
        check_history(history, stall_opts(StationaryBound::lb)).converged());
  }
  SUBCASE("both keeps iterating")
  {
    CHECK_FALSE(
        check_history(history, stall_opts(StationaryBound::both)).converged());
  }
  SUBCASE("ub_lb keeps iterating while the LB still rises 2.6 %")
  {
    const auto o = stall_opts(StationaryBound::ub_lb);
    const auto c = check_history(history, o);
    CHECK(c.ub_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK_FALSE(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub);
  }
  SUBCASE("ub_lb stops once the LB only creeps (0.7 % over the window)")
  {
    auto creeping = history;
    creeping.push_back({.ub = 100.0, .lb = 98.8});
    creeping.push_back({.ub = 100.0, .lb = 99.0});
    creeping.push_back({.ub = 100.0, .lb = 99.2});
    const auto o = stall_opts(StationaryBound::ub_lb);
    const auto c = check_history(creeping, o);
    CHECK(c.ub_stalled);
    CHECK(c.lb_stalled);
    CHECK(c.converged());
    // `both` keeps the LB at stationary_tol (0.5 %) and keeps iterating.
    CHECK_FALSE(
        check_history(creeping, stall_opts(StationaryBound::both)).converged());
  }
}

TEST_CASE("SDDP bound stall: both bounds moving continue")  // NOLINT
{
  const auto history = both_moving();
  for (const auto mode : {StationaryBound::ub_best,
                          StationaryBound::either,
                          StationaryBound::ub,
                          StationaryBound::lb,
                          StationaryBound::both,
                          StationaryBound::ub_best_lb,
                          StationaryBound::ub_lb})
  {
    CAPTURE(enum_name(mode));
    const auto c = check_history(history, stall_opts(mode));
    CHECK_FALSE(c.ub_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stationary_blocked());
  }
}

TEST_CASE("SDDP bound stall: both bounds flat")  // NOLINT
{
  const auto history = both_flat();
  for (const auto mode : {StationaryBound::ub_best,
                          StationaryBound::either,
                          StationaryBound::ub,
                          StationaryBound::lb,
                          StationaryBound::both,
                          StationaryBound::ub_best_lb,
                          StationaryBound::ub_lb})
  {
    CAPTURE(enum_name(mode));
    const auto o = stall_opts(mode);
    const auto c = check_history(history, o);
    CHECK(c.converged());
    const auto expected =
        (mode == StationaryBound::ub || mode == StationaryBound::lb
         || mode == StationaryBound::ub_best
         || mode == StationaryBound::ub_best_lb
         || mode == StationaryBound::ub_lb)
        ? mode
        : StationaryBound::both;
    CHECK(c.stalled_bound(o.stationary_bound) == expected);
  }
}

TEST_CASE("SDDP bound stall: gap closed")  // NOLINT
{
  // Bounds met at 100 and stay there.
  const std::vector<BoundPoint> history {
      {.ub = 120.0, .lb = 80.0},
      {.ub = 105.0, .lb = 95.0},
      {.ub = 100.0, .lb = 100.0},
      {.ub = 100.0, .lb = 100.0},
      {.ub = 100.0, .lb = 100.0},
      {.ub = 100.0, .lb = 100.0},
  };
  SUBCASE("gap_only: the normal gap convergence")
  {
    auto o = stall_opts(StationaryBound::either);
    o.convergence_mode = ConvergenceMode::gap_only;
    const auto c = check_history(history, o);
    CHECK(c.gap_ok);
    CHECK_FALSE(c.stationary_signal);
    CHECK(c.converged());
  }
  SUBCASE("off: the normal gap convergence")
  {
    const auto c = check_history(history, stall_opts(StationaryBound::off));
    CHECK(c.gap_ok);
    CHECK(c.converged());
  }
  SUBCASE("stationarity on: a closed gap with flat bounds stops")
  {
    const auto c = check_history(history, stall_opts(StationaryBound::either));
    CHECK(c.converged());
  }
  SUBCASE("gap closed but bounds still converging inside the window")
  {
    // Only 3 points: the window (3) is not full of own iterations.
    const std::vector<BoundPoint> early {history.begin(), history.begin() + 3};
    const auto c = check_history(early, stall_opts(StationaryBound::either));
    CHECK_FALSE(c.converged());
  }
}

TEST_CASE("SDDP bound stall: a large positive gap never blocks")  // NOLINT
{
  // LB flat at half a flat UB (gap 50 %).  The gap is no criterion
  // (owner rule 2026-12-18; `stationary_gap_ceiling` removed): the
  // stalled bounds stop the run.
  const std::vector<BoundPoint> history {
      {.ub = 100.0, .lb = 50.0},
      {.ub = 100.1, .lb = 50.0},
      {.ub = 100.2, .lb = 50.0},
      {.ub = 100.3, .lb = 50.0},
  };
  for (const auto mode :
       {StationaryBound::either, StationaryBound::both, StationaryBound::ub_lb})
  {
    CAPTURE(enum_name(mode));
    const auto c = check_history(history, stall_opts(mode));
    CHECK(c.lb_stalled);
    CHECK(c.lb_nonzero);
    CHECK(c.converged());
    CHECK_FALSE(c.stationary_blocked());
  }
}

TEST_CASE("SDDP bound stall: negative gap never blocks on its sign")  // NOLINT
{
  // LB above UB by ~10 %, both flat.  With the default (off) floor the
  // stop fires and is flagged LB-above-UB; the relative bound changes do
  // not depend on the sign of the gap.
  const std::vector<BoundPoint> history {
      {.ub = 100.0, .lb = 110.0},
      {.ub = 100.2, .lb = 110.0},
      {.ub = 100.1, .lb = 110.0},
      {.ub = 100.3, .lb = 110.0},
  };
  for (const auto mode : {StationaryBound::ub_best,
                          StationaryBound::either,
                          StationaryBound::ub,
                          StationaryBound::lb,
                          StationaryBound::both,
                          StationaryBound::ub_lb})
  {
    CAPTURE(enum_name(mode));
    const auto c = check_history(history, stall_opts(mode));
    CHECK(c.above_floor);
    CHECK(c.lb_above_ub);
    CHECK(c.converged());
  }

  SUBCASE("negative bounds (net-revenue systems)")
  {
    const std::vector<BoundPoint> neg {
        {.ub = -100.0, .lb = -90.0},
        {.ub = -95.0, .lb = -90.0},
        {.ub = -92.0, .lb = -90.0},
        {.ub = -91.0, .lb = -90.0},
    };
    const auto o = stall_opts(StationaryBound::either);
    const auto c = check_history(neg, o);
    CHECK(c.lb_stalled);
    CHECK_FALSE(c.ub_stalled);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::lb);
  }
}

TEST_CASE("SDDP bound stall: window longer than the history")  // NOLINT
{
  // Window 10 over 4 points: the look-back reaches the first point and the
  // bounds are flat, but the own-iteration window is not full.
  auto o = stall_opts(StationaryBound::either);
  o.stationary_window = 10;
  const auto history = both_flat();
  const auto ir = stall_iter(history, o.stationary_window);
  CHECK(ir.gap_change == doctest::Approx(0.0));
  CHECK(ir.lb_change == doctest::Approx(0.0));
  const auto c = check_history(history, o);
  CHECK(c.stationary_signal);
  CHECK_FALSE(c.window_full);
  CHECK_FALSE(c.converged());
  CHECK(c.stationary_blocked());

  SUBCASE("single point: sentinels, nothing stalls")
  {
    const std::vector<BoundPoint> one {{.ub = 100.0, .lb = 99.0}};
    const auto ir1 = stall_iter(one, 3);
    CHECK(ir1.gap_change == doctest::Approx(1.0));
    CHECK(ir1.lb_change == doctest::Approx(1.0));
    const auto c1 = check_history(one, stall_opts(StationaryBound::either));
    CHECK_FALSE(c1.ub_stalled);
    CHECK_FALSE(c1.lb_stalled);
    CHECK_FALSE(c1.converged());
  }
}

TEST_CASE("SDDP bound stall: min_iterations still gates")  // NOLINT
{
  auto o = stall_opts(StationaryBound::either);
  o.min_iterations = 50;
  const auto c = check_history(lb_flat_ub_moving(), o);
  CHECK(c.lb_stalled);
  CHECK_FALSE(c.past_min_iterations);
  CHECK_FALSE(c.converged());
}

TEST_CASE("SDDP bound stall: ub_best on a noisy UB")  // NOLINT
{
  // LB climbs 0.2 per iteration (0.6 % per window: never stalled at
  // stationary_tol).
  const auto with_lb = [](const std::vector<double>& ubs)
  {
    std::vector<BoundPoint> h;
    double lb = 98.0;
    for (const double ub : ubs) {
      h.push_back({.ub = ub, .lb = lb});
      lb += 0.2;
    }
    return h;
  };

  SUBCASE("UB oscillating +-0.4 % with no new minimum stops")
  {
    const auto history =
        with_lb({100.4, 99.6, 100.4, 99.6, 100.4, 99.6, 100.4});
    const auto ir = stall_iter(history, 3);
    CHECK(ir.gap_change > 0.005);  // |ΔUB| = 0.8 %: the ub rule misses it
    CHECK(ir.ub_best_change == doctest::Approx(0.0));

    const auto o = stall_opts(StationaryBound::ub_best);
    const auto c = check_history(history, o);
    CHECK(c.ub_best_stalled);
    CHECK_FALSE(c.ub_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_best);

    CHECK_FALSE(
        check_history(history, stall_opts(StationaryBound::ub)).converged());
    CHECK_FALSE(check_history(history, stall_opts(StationaryBound::either))
                    .converged());
  }

  SUBCASE("UB steadily decreasing by more than tol per window continues")
  {
    const auto history = with_lb({100.0, 99.7, 99.4, 99.1, 98.8});
    const auto ir = stall_iter(history, 3);
    CHECK(ir.ub_best_change > 0.005);
    const auto c = check_history(history, stall_opts(StationaryBound::ub_best));
    CHECK_FALSE(c.ub_best_stalled);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stationary_blocked());
  }

  SUBCASE("a new minimum inside the window continues")
  {
    const auto history =
        with_lb({100.0, 99.6, 100.4, 99.6, 100.4, 99.0, 100.4});
    const auto ir = stall_iter(history, 3);
    CHECK(ir.ub_best_change
          == doctest::Approx((99.6 - 99.0) / 99.6));  // 0.6 % > tol
    CHECK_FALSE(check_history(history, stall_opts(StationaryBound::ub_best))
                    .converged());
  }

  SUBCASE("a small new minimum (below tol) still stops")
  {
    const auto history =
        with_lb({100.0, 99.6, 100.4, 99.6, 100.4, 99.5, 100.4});
    CHECK(check_history(history, stall_opts(StationaryBound::ub_best))
              .converged());
  }

  SUBCASE("ub_best_improvement sentinel and window")
  {
    std::vector<SDDPIterationResult> prior(2);
    prior[0].upper_bound = 10.0;
    prior[1].upper_bound = 9.0;
    // fewer prior iterations than the window, or window 0: sentinel
    CHECK(ub_best_improvement(prior, 8.0, 3) == doctest::Approx(1.0));
    CHECK(ub_best_improvement(prior, 8.0, 0) == doctest::Approx(1.0));
    // window 2: best_ub[i-2] = 10, best_ub[i] = 8 -> 20 %
    CHECK(ub_best_improvement(prior, 8.0, 2) == doctest::Approx(0.2));
    // window 1: best_ub[i-1] = 9, best_ub[i] = 9 (current 12 is worse)
    CHECK(ub_best_improvement(prior, 12.0, 1) == doctest::Approx(0.0));
  }
}

TEST_CASE("SDDP bound stall: ub_best ignores a frozen LB")  // NOLINT
{
  // LB frozen ABOVE UB (foreign boundary cuts), UB still improving by
  // ~0.9 % per window: ub_best continues, either / lb stop on the LB.
  const std::vector<BoundPoint> history {
      {.ub = 3.100e9, .lb = 3.146453e9},
      {.ub = 3.090e9, .lb = 3.146453e9},
      {.ub = 3.080e9, .lb = 3.146453e9},
      {.ub = 3.070e9, .lb = 3.146453e9},
      {.ub = 3.060e9, .lb = 3.146453e9},
  };
  const auto c = check_history(history, stall_opts(StationaryBound::ub_best));
  CHECK(c.lb_stalled);
  CHECK_FALSE(c.ub_best_stalled);
  CHECK_FALSE(c.converged());
  CHECK(
      check_history(history, stall_opts(StationaryBound::either)).converged());
  CHECK(check_history(history, stall_opts(StationaryBound::lb)).converged());

  SUBCASE("once the UB stops improving, ub_best stops (negative gap)")
  {
    auto flat = history;
    for (int k = 0; k < 3; ++k) {
      flat.push_back({.ub = 3.065e9, .lb = 3.146453e9});
    }
    const auto o = stall_opts(StationaryBound::ub_best);
    const auto cf = check_history(flat, o);
    CHECK(cf.ub_best_stalled);
    CHECK(cf.converged());
    CHECK(cf.stalled_bound(o.stationary_bound) == StationaryBound::ub_best);
  }
}

TEST_CASE("SDDP bound stall: option plumbing")  // NOLINT
{
  SUBCASE("SddpOptions JSON round-trip")
  {
    const auto so = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_bound":"lb"})"});
    CHECK(so.stationary_bound == StationaryBound::lb);
    const auto back = daw::json::from_json<SddpOptions>(daw::json::to_json(so));
    CHECK(back.stationary_bound == StationaryBound::lb);
    const auto unset =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(unset.stationary_bound.has_value());
  }
  SUBCASE("SddpOptions merge: overlay wins, unset keeps")
  {
    SddpOptions base {.stationary_bound = StationaryBound::ub};
    base.merge(SddpOptions {});
    CHECK(base.stationary_bound == StationaryBound::ub);
    base.merge(SddpOptions {.stationary_bound = StationaryBound::both});
    CHECK(base.stationary_bound == StationaryBound::both);
  }
  SUBCASE("PlanningOptionsLP accessor: default ub_lb, explicit wins")
  {
    PlanningOptions po;
    CHECK(PlanningOptionsLP {po}.sddp_stationary_bound()
          == StationaryBound::ub_lb);
    po.sddp_options.stationary_bound = StationaryBound::ub;
    CHECK(PlanningOptionsLP {po}.sddp_stationary_bound()
          == StationaryBound::ub);
  }
  SUBCASE("CascadeLevelMethod JSON and merge")
  {
    const auto m = daw::json::from_json<CascadeLevelMethod>(
        std::string_view {R"({"stationary_bound":"ub"})"});
    CHECK(m.stationary_bound.value_or("") == "ub");
    CascadeLevelMethod base {.stationary_bound = OptName {"lb"}};
    base.merge(CascadeLevelMethod {});
    CHECK(base.stationary_bound.value_or("") == "lb");
    base.merge(m);
    CHECK(base.stationary_bound.value_or("") == "ub");
  }
}

namespace
{

/// Exposes the protected level-options builder.
class BoundStallCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  [[nodiscard]] auto level_opts(
      const std::optional<CascadeLevelMethod>& level) const -> SDDPOptions
  {
    return build_level_sddp_opts(level, -1);
  }
};

}  // namespace

TEST_CASE("SDDP bound stall: cascade global and per-level override")  // NOLINT
{
  SDDPOptions base = gtopt::test::engine_sddp_options();
  REQUIRE(base.stationary_bound == StationaryBound::ub_lb);

  SUBCASE("inherit the base")
  {
    const BoundStallCascade solver(base, CascadeOptions {});
    CHECK(solver.level_opts(std::nullopt).stationary_bound
          == StationaryBound::ub_lb);
    CHECK(solver.level_opts(CascadeLevelMethod {}).stationary_bound
          == StationaryBound::ub_lb);
  }
  SUBCASE("cascade-global sddp_options, then the level wins")
  {
    CascadeOptions cascade;
    cascade.sddp_options.stationary_bound = StationaryBound::ub;
    const BoundStallCascade solver(base, std::move(cascade));
    CHECK(solver.level_opts(std::nullopt).stationary_bound
          == StationaryBound::ub);
    CHECK(solver
              .level_opts(CascadeLevelMethod {
                  .stationary_bound = OptName {"both"},
              })
              .stationary_bound
          == StationaryBound::both);
  }
  SUBCASE("an unknown level value is rejected")
  {
    const BoundStallCascade solver(base, CascadeOptions {});
    CHECK_THROWS(static_cast<void>(solver.level_opts(CascadeLevelMethod {
        .stationary_bound = OptName {"lower"},
    })));
  }
}

namespace
{

// clang-format off
constexpr auto bound_stall_set_json = R"({
  "options": { "output_compression": "uncompressed" },
  "simulation": {
    "block_array": [ { "uid": 1, "duration": 1 } ],
    "stage_array": [ { "uid": 1, "first_block": 0, "count_block": 1 } ],
    "scenario_array": [ { "uid": 1 } ]
  },
  "system": {
    "name": "bound_stall_set",
    "bus_array": [ { "uid": 1, "name": "b1" } ]
  }
})";
// clang-format on

}  // namespace

TEST_CASE("SDDP bound stall: --set paths")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {bound_stall_set_json});
  REQUIRE(apply_set_options(
      planning,
      {
          "sddp_options.stationary_bound=lb",
          "cascade_options.sddp_options.stationary_bound=ub",
          "cascade_options.level_array.0.sddp_options.stationary_bound=both",
      }));
  CHECK(planning.options.sddp_options.stationary_bound == StationaryBound::lb);
  CHECK(planning.options.cascade_options.sddp_options.stationary_bound
        == StationaryBound::ub);
  const auto& levels = planning.options.cascade_options.level_array;
  REQUIRE_FALSE(levels.empty());
  CHECK(levels.front()
            .sddp_options.value_or(CascadeLevelMethod {})
            .stationary_bound.value_or("")
        == "both");

  // An unknown value is rejected (the enum parse throws).
  // A bad enum name is an input error (exit code 2), reported, not thrown.
  CHECK_FALSE(
      apply_set_options(planning, {"sddp_options.stationary_bound=lower"}));
}

namespace
{

// Small SDDP case (shared shape with test_sddp_stop_reasons.cpp): two
// one-stage phases, two scenes, an LNG cargo state; optimum 5000.
// clang-format off
constexpr std::string_view bound_stall_case_json = R"js({
  "options": {
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "output_directory": "output_bound_stall",
    "model_options": { "use_single_bus": true, "scale_objective": 1,
                       "demand_fail_cost": 10000 }
  },
  "simulation": {
    "block_array": [ { "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 } ],
    "stage_array": [
      { "uid": 1, "first_block": 0, "count_block": 1 },
      { "uid": 2, "first_block": 1, "count_block": 1 }
    ],
    "phase_array": [
      { "uid": 1, "first_stage": 0, "count_stage": 1 },
      { "uid": 2, "first_stage": 1, "count_stage": 1 }
    ],
    "scenario_array": [
      { "uid": 1, "probability_factor": 0.5 },
      { "uid": 2, "probability_factor": 0.5 }
    ],
    "scene_array": [
      { "uid": 1, "name": "wet", "first_scenario": 0, "count_scenario": 1 },
      { "uid": 2, "name": "dry", "first_scenario": 1, "count_scenario": 1 }
    ]
  },
  "system": {
    "name": "bound_stall",
    "bus_array": [ { "uid": 1, "name": "b1" } ],
    "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 100 } ],
    "generator_array": [
      { "uid": 1, "name": "solar", "bus": 1, "gcost": 0, "capacity": 100 },
      { "uid": 2, "name": "lng", "bus": 1, "gcost": 10, "capacity": 200 },
      { "uid": 3, "name": "peaker", "bus": 1, "gcost": 100, "capacity": 200 }
    ],
    "generator_profile_array": [
      { "uid": 1, "name": "solar_p", "generator": 1,
        "profile": [[[0.5], [0.5]], [[0.5], [0.2]]] }
    ],
    "decision_variable_array": [
      { "uid": 1, "name": "cargo", "lower_bound": 0, "upper_bound": 100,
        "cost": 50.0, "cost_type": "energy", "scope": "global",
        "nonanticipative": true }
    ],
    "user_constraint_array": [
      { "uid": 1, "name": "lng_cap",
        "expression":
          "generator('lng').generation <= decision_variable('cargo').value" }
    ]
  }
})js";
// clang-format on

[[nodiscard]] std::optional<SDDPIterationResult> solve_until_stop(
    StationaryBound mode)
{
  Planning base;
  base.merge(parse_planning_json(bound_stall_case_json));
  PlanningLP plp(std::move(base));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 30;
  opts.cut_sharing = CutSharingMode::none;
  opts.enable_api = false;
  opts.apertures = Array<Uid> {};
  opts.stationary_tol = 0.005;
  opts.stationary_window = 2;
  opts.stationary_bound = mode;
  SDDPMethod sddp(plp, opts);
  auto r = sddp.solve();
  REQUIRE(r.has_value());
  const auto it = std::ranges::find_if(
      *r, [](const SDDPIterationResult& x) { return x.converged; });
  if (it == r->end()) {
    return std::nullopt;
  }
  return *it;
}

}  // namespace

TEST_CASE("SDDP bound stall: e2e on a small SDDP case")  // NOLINT
{
  for (const auto mode : {StationaryBound::ub_best,
                          StationaryBound::either,
                          StationaryBound::ub,
                          StationaryBound::lb,
                          StationaryBound::both,
                          StationaryBound::ub_best_lb,
                          StationaryBound::ub_lb})
  {
    CAPTURE(enum_name(mode));
    const auto c = solve_until_stop(mode);
    REQUIRE(c.has_value());
    CHECK(c->stationary_converged);
    CHECK(c->stalled_bound != StationaryBound::off);
    if (mode == StationaryBound::ub_best) {
      CHECK(c->stalled_bound == StationaryBound::ub_best);
      CHECK(c->ub_best_change < 1.0);
    } else if (mode == StationaryBound::ub) {
      CHECK(c->stalled_bound == StationaryBound::ub);
    } else if (mode == StationaryBound::lb) {
      CHECK(c->stalled_bound == StationaryBound::lb);
    } else if (mode == StationaryBound::both) {
      CHECK(c->stalled_bound == StationaryBound::both);
    } else if (mode == StationaryBound::ub_best_lb) {
      CHECK(c->stalled_bound == StationaryBound::ub_best_lb);
      CHECK(c->ub_best_change < 1.0);
    } else if (mode == StationaryBound::ub_lb) {
      CHECK(c->stalled_bound == StationaryBound::ub_lb);
    }
    CHECK(c->lb_change < 1.0);  // the LB look-back was computed
    CHECK(c->upper_bound == doctest::Approx(5000.0));
    if (mode != StationaryBound::ub_best && mode != StationaryBound::either
        && mode != StationaryBound::ub)
    {
      // The modes that watch the LB stop once it has met the UB; ub_best,
      // ub and either may stop on the UB alone (the gap is no criterion).
      CHECK(c->lower_bound == doctest::Approx(5000.0));
    }
  }

  SUBCASE("off: the gap test stops the run")
  {
    const auto c = solve_until_stop(StationaryBound::off);
    REQUIRE(c.has_value());
    CHECK_FALSE(c->stationary_converged);
    CHECK(c->stalled_bound == StationaryBound::off);
    CHECK(c->gap < 0.01);
  }
}

// ─── stationary_bound = ub_best_lb ─────────────────────────────────────────
//
// Owner request 2026-12-07: stop only when the best UB has stopped
// improving AND the LB has stalled.  `ub_best` alone stopped a two-country
// hydrothermal case at iteration 6 although the best UB still improved
// 2.3 % at iteration 9 and the LB kept rising until iteration 12.

TEST_CASE("SDDP bound stall: ub_best_lb needs both signals")  // NOLINT
{
  const auto o = stall_opts(StationaryBound::ub_best_lb);

  SUBCASE("best UB flat, LB still rising: keeps iterating")
  {
    const auto history = ub_flat_lb_moving();
    const auto c = check_history(history, o);
    CHECK(c.ub_best_stalled);
    CHECK_FALSE(c.lb_stalled);
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stationary_blocked());
    // Only the stalled half is named.
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_best);
    // The default stops on the same history.
    CHECK(check_history(history, stall_opts(StationaryBound::ub_best))
              .converged());
  }
  SUBCASE("LB flat, best UB still improving: keeps iterating")
  {
    // UB falls ~1 % per iteration (each one a new best), LB frozen.
    const std::vector<BoundPoint> history {
        {.ub = 104.0, .lb = 99.0},
        {.ub = 103.0, .lb = 99.0},
        {.ub = 102.0, .lb = 99.0},
        {.ub = 101.0, .lb = 99.0},
        {.ub = 100.0, .lb = 99.0},
    };
    const auto c = check_history(history, o);
    CHECK(c.lb_stalled);
    CHECK_FALSE(c.ub_best_stalled);
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::lb);
    // `lb` alone would stop here.
    CHECK(check_history(history, stall_opts(StationaryBound::lb)).converged());
  }
  SUBCASE("both stalled, window full: stops")
  {
    const auto c = check_history(both_flat(), o);
    CHECK(c.ub_best_stalled);
    CHECK(c.lb_stalled);
    CHECK(c.stationary_signal);
    CHECK(c.window_full);
    CHECK(c.stationary_ok);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_best_lb);
    CHECK(std::string_view {
              stalled_bound_label(c.stalled_bound(o.stationary_bound))}
          == "UB best not improving and LB stationary");
  }
  SUBCASE("both stalled but window not full: blocked")
  {
    const auto history = both_flat();
    const auto ir = stall_iter(history, o.stationary_window);
    const auto c = evaluate_convergence_check(ir,
                                              IterationIndex {4},
                                              IterationIndex {0},
                                              o,
                                              /*own_iterations=*/2,
                                              /*first_cut_iteration=*/0);
    CHECK(c.stationary_signal);
    CHECK_FALSE(c.window_full);
    CHECK_FALSE(c.converged());
    CHECK(c.stationary_blocked());
  }
  SUBCASE("both stalled with a 10 % gap: stops (the gap is no criterion)")
  {
    const std::vector<BoundPoint> history {
        {.ub = 100.0, .lb = 90.0},
        {.ub = 100.0, .lb = 90.0},
        {.ub = 100.0, .lb = 90.0},
        {.ub = 100.0, .lb = 90.0},
    };
    const auto c = check_history(history, o);
    CHECK(c.stationary_signal);
    CHECK(c.converged());
    CHECK_FALSE(c.stationary_blocked());
  }
  SUBCASE("noisy UB: best UB, not raw |dUB| (unlike both)")
  {
    // UB oscillates by ~2 % without improving its minimum; LB flat.
    const std::vector<BoundPoint> history {
        {.ub = 100.0, .lb = 99.5},
        {.ub = 102.0, .lb = 99.5},
        {.ub = 100.5, .lb = 99.5},
        {.ub = 102.5, .lb = 99.5},
        {.ub = 100.2, .lb = 99.5},
    };
    const auto c = check_history(history, o);
    CHECK(c.ub_best_stalled);
    CHECK(c.lb_stalled);
    CHECK(c.converged());
    CHECK_FALSE(
        check_history(history, stall_opts(StationaryBound::both)).converged());
  }
}

TEST_CASE("SDDP bound stall: ub_best_lb stops later than ub_best")  // NOLINT
{
  // Shape of the two-country trace (G USD): the best UB plateaus over
  // iterations 2..6, drops again at 9, and the LB rises until 12.  The
  // trace is far from closing; the gap is no criterion.
  const std::vector<BoundPoint> trace {
      {.ub = 2.80, .lb = 1.00},  // 0
      {.ub = 2.65, .lb = 1.15},  // 1
      {.ub = 2.5888, .lb = 1.25},  // 2
      {.ub = 2.60, .lb = 1.32},  // 3
      {.ub = 2.595, .lb = 1.37},  // 4
      {.ub = 2.61, .lb = 1.41},  // 5
      {.ub = 2.5890, .lb = 1.4340},  // 6
      {.ub = 2.60, .lb = 1.46},  // 7
      {.ub = 2.59, .lb = 1.49},  // 8
      {.ub = 2.53, .lb = 1.52},  // 9
      {.ub = 2.54, .lb = 1.55},  // 10
      {.ub = 2.535, .lb = 1.57},  // 11
      {.ub = 2.532, .lb = 1.58},  // 12
      {.ub = 2.534, .lb = 1.581},  // 13
      {.ub = 2.533, .lb = 1.582},  // 14
      {.ub = 2.535, .lb = 1.582},  // 15
      {.ub = 2.533, .lb = 1.583},  // 16
  };
  const auto first_stop = [&trace](StationaryBound mode) -> std::size_t
  {
    auto o = stall_opts(mode);
    o.stationary_window = 4;
    for (std::size_t n = 1; n <= trace.size(); ++n) {
      const std::vector<BoundPoint> prefix(
          trace.begin(), trace.begin() + static_cast<std::ptrdiff_t>(n));
      if (check_history(prefix, o).converged()) {
        return n - 1;
      }
    }
    return trace.size();
  };
  const auto stop_ub_best = first_stop(StationaryBound::ub_best);
  const auto stop_ub_best_lb = first_stop(StationaryBound::ub_best_lb);
  CHECK(stop_ub_best == 6);
  CHECK(stop_ub_best_lb > 12);
  CHECK(stop_ub_best_lb < trace.size());
}

TEST_CASE("SDDP bound stall: ub_best_lb JSON, --set and cascade")  // NOLINT
{
  SUBCASE("SddpOptions JSON round trip, alias accepted")
  {
    const auto so = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_bound":"ub_best_lb"})"});
    CHECK(so.stationary_bound == StationaryBound::ub_best_lb);
    const auto back = daw::json::from_json<SddpOptions>(daw::json::to_json(so));
    CHECK(back.stationary_bound == StationaryBound::ub_best_lb);
    const auto alias = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_bound":"ub_best_and_lb"})"});
    CHECK(alias.stationary_bound == StationaryBound::ub_best_lb);
    const auto ub_lb = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_bound":"ub_lb"})"});
    CHECK(ub_lb.stationary_bound == StationaryBound::ub_lb);
    CHECK(daw::json::from_json<SddpOptions>(daw::json::to_json(ub_lb))
              .stationary_bound
          == StationaryBound::ub_lb);
  }
  SUBCASE("--set global, cascade-global and per-level")
  {
    auto planning = gtopt::test_json::planning_from_json_strict(
        std::string_view {bound_stall_set_json});
    REQUIRE(apply_set_options(
        planning,
        {
            "sddp_options.stationary_bound=ub_best_lb",
            "cascade_options.sddp_options.stationary_bound=ub_best_lb",
            "cascade_options.level_array.1.sddp_options.stationary_bound="
            "ub_best_lb",
        }));
    CHECK(planning.options.sddp_options.stationary_bound
          == StationaryBound::ub_best_lb);
    CHECK(planning.options.cascade_options.sddp_options.stationary_bound
          == StationaryBound::ub_best_lb);
    const auto& levels = planning.options.cascade_options.level_array;
    REQUIRE(levels.size() >= 2);
    CHECK(levels[1]
              .sddp_options.value_or(CascadeLevelMethod {})
              .stationary_bound.value_or("")
          == "ub_best_lb");
    CHECK(PlanningOptionsLP {planning.options}.sddp_stationary_bound()
          == StationaryBound::ub_best_lb);
  }
  SUBCASE("cascade level override resolves to the enum")
  {
    const SDDPOptions base;
    const BoundStallCascade solver(base, CascadeOptions {});
    CHECK(solver
              .level_opts(CascadeLevelMethod {
                  .stationary_bound = OptName {"ub_best_lb"},
              })
              .stationary_bound
          == StationaryBound::ub_best_lb);
    CHECK(solver
              .level_opts(CascadeLevelMethod {
                  .stationary_bound = OptName {"ub_best_and_lb"},
              })
              .stationary_bound
          == StationaryBound::ub_best_lb);
  }
}

TEST_CASE("SDDP bound stall: ub_best_lb e2e never before ub_best")  // NOLINT
{
  const auto r_best = solve_until_stop(StationaryBound::ub_best);
  const auto r_both = solve_until_stop(StationaryBound::ub_best_lb);
  REQUIRE(r_best.has_value());
  REQUIRE(r_both.has_value());
  const auto c_best = r_best.value_or(SDDPIterationResult {});
  const auto c_both = r_both.value_or(SDDPIterationResult {});
  CHECK(c_both.stalled_bound == StationaryBound::ub_best_lb);
  CHECK(c_both.iteration_index >= c_best.iteration_index);
  CHECK(c_both.lb_change < 0.005);
  CHECK(c_both.lower_bound == doctest::Approx(5000.0));
}

// ─── stationary_ub_best_filter (#975 point 1) ──────────────────────────────
//
// `none` (default) is the raw minimum UB over every iteration; `clean`
// ranks only clean iterations (no lost scene, effective gap <=
// stationary_ub_best_max_gap, UB not below the current LB) on the
// effective UB, so one outlier iteration cannot freeze the best UB.

namespace
{

[[nodiscard]] SDDPIterationResult make_ir(double ub,
                                          double lb,
                                          double lost = 0.0)
{
  SDDPIterationResult r;
  r.upper_bound = ub;
  r.lower_bound = lb;
  r.gap = compute_convergence_gap(ub, lb);
  r.scene_probability_lost = lost;
  return r;
}

[[nodiscard]] SDDPOptions filter_opts(UbBestFilter filter,
                                      StationaryBound mode,
                                      int window)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = window;
  o.stationary_bound = mode;
  o.stationary_ub_best_filter = filter;
  return o;
}

struct FilteredStep
{
  UbBestSignal signal;
  SDDPIterationResult ir;
  ConvergenceCheck check;
};

/// The solver's computation for the LAST entry of @p history (the
/// earlier entries are the solve's own prior iterations): ΔUB / ΔLB over
/// `[seed ⧺ prior]` and the best-UB signal of `ub_best_signal`, then the
/// stop predicate.  Every own iteration counts as one with cuts.
[[nodiscard]] FilteredStep filtered_step(
    std::vector<SDDPIterationResult> history,
    const SDDPOptions& o,
    std::span<const SDDPPriorIterBounds> seed = {})
{
  REQUIRE_FALSE(history.empty());
  FilteredStep st;
  st.ir = history.back();
  history.pop_back();
  const auto window = static_cast<std::size_t>(o.stationary_window);
  const std::size_t seed_n = seed.size();
  const std::size_t avail = seed_n + history.size();
  const std::size_t lookback = std::min(window, avail);
  if (lookback > 0) {
    const std::size_t pos = avail - lookback;
    const SDDPPriorIterBounds old = (pos < seed_n)
        ? seed[pos]
        : SDDPPriorIterBounds {
              .upper_bound = history[pos - seed_n].upper_bound,
              .lower_bound = history[pos - seed_n].lower_bound,
          };
    st.ir.gap_change =
        relative_bound_change(st.ir.upper_bound, old.upper_bound);
    st.ir.lb_change = relative_bound_change(st.ir.lower_bound, old.lower_bound);
  }
  st.signal = ub_best_signal(seed, history, st.ir, window, o);
  st.ir.ub_best_change = st.signal.change;
  st.check = evaluate_convergence_check(
      st.ir,
      IterationIndex {static_cast<int>(history.size())},
      IterationIndex {0},
      o,
      /*own_iterations=*/history.size(),
      /*first_cut_iteration=*/0,
      /*seeded_iterations=*/seed_n);
  return st;
}

/// Colombia plp2gtopt cascade warm-up (CPLEX): the second
/// iteration reported UB 26.384e9 with LB -132.5e9 (gap ~600 %); later
/// iterations settle around UB 27.44e9.
[[nodiscard]] std::vector<SDDPIterationResult> colombia_replay()
{
  return {
      make_ir(40.000e9, -400.0e9),
      make_ir(26.384e9, -132.5e9),  // the outlier
      make_ir(29.000e9, 10.0e9),
      make_ir(28.200e9, 22.0e9),
      make_ir(27.900e9, 26.0e9),
      make_ir(27.700e9, 26.9e9),
      make_ir(27.550e9, 27.1e9),
      make_ir(27.440e9, 27.2e9),
      make_ir(27.450e9, 27.25e9),
      make_ir(27.440e9, 27.26e9),
      make_ir(27.460e9, 27.27e9),
  };
}

/// First index of @p history at which the stop predicate fires.
[[nodiscard]] int first_stop(const std::vector<SDDPIterationResult>& history,
                             const SDDPOptions& o)
{
  for (std::size_t k = 1; k <= history.size(); ++k) {
    const std::vector<SDDPIterationResult> prefix(
        history.begin(), history.begin() + static_cast<std::ptrdiff_t>(k));
    if (filtered_step(prefix, o).check.converged()) {
      return static_cast<int>(k) - 1;
    }
  }
  return -1;
}

[[nodiscard]] std::uint64_t bits(double x)
{
  return std::bit_cast<std::uint64_t>(x);
}

}  // namespace

TEST_CASE("SDDP ub_best filter: option default and enum names")  // NOLINT
{
  const SDDPOptions o;
  CHECK(o.stationary_ub_best_filter == UbBestFilter::none);
  CHECK(SDDPOptions {}.stationary_ub_best_filter == UbBestFilter::none);
  CHECK(o.stationary_ub_best_max_gap == doctest::Approx(0.10));
  CHECK(static_cast<UbBestFilter>(
            PlanningOptionsLP::default_sddp_stationary_ub_best_filter)
        == UbBestFilter::none);
  CHECK(static_cast<double>(
            PlanningOptionsLP::default_sddp_stationary_ub_best_max_gap)
        == doctest::Approx(0.10));
  CHECK(enum_from_name<UbBestFilter>("none") == UbBestFilter::none);
  CHECK(enum_from_name<UbBestFilter>("clean") == UbBestFilter::clean);
  CHECK_FALSE(enum_from_name<UbBestFilter>("robust").has_value());
  CHECK(enum_name(UbBestFilter::clean) == "clean");
}

TEST_CASE("SDDP ub_best filter: Colombia replay")  // NOLINT
{
  const auto history = colombia_replay();
  const auto none =
      filter_opts(UbBestFilter::none, StationaryBound::ub_best, 4);
  const auto clean =
      filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 4);

  SUBCASE("none: the outlier freezes the best UB")
  {
    // Iteration 7: the outlier (index 1) is inside the old part of the
    // window, so the best UB has "not improved" although the UB fell
    // 28.2e9 -> 27.44e9 over the window.
    const std::vector<SDDPIterationResult> prefix(history.begin(),
                                                  history.begin() + 8);
    const auto st = filtered_step(prefix, none);
    CHECK(st.signal.change == doctest::Approx(0.0));
    CHECK(st.check.ub_best_stalled);
    // It stops as soon as the window is full and the frozen best UB is
    // seen (iteration 5, gap 2.9 %: the gap is no criterion).
    CHECK(first_stop(history, none) == 5);
  }

  SUBCASE("clean: the outlier never enters the best UB")
  {
    for (std::size_t k = 5; k <= history.size(); ++k) {
      CAPTURE(k);
      const std::vector<SDDPIterationResult> prefix(
          history.begin(), history.begin() + static_cast<std::ptrdiff_t>(k));
      const auto st = filtered_step(prefix, clean);
      // The outlier is always counted as excluded (gap ~600 %).
      CHECK(st.signal.wide_gap >= 2);
      if (!st.signal.no_eligible) {
        // best_old >= 27.44e9: never pinned at 26.384e9.
        CHECK(st.signal.change >= 0.0);
      }
    }
    // Iteration 6 and 7: the old part of the window holds only wide-gap
    // iterations -> "not checked".
    const std::vector<SDDPIterationResult> p7(history.begin(),
                                              history.begin() + 8);
    const auto st7 = filtered_step(p7, clean);
    CHECK(st7.signal.no_eligible);
    CHECK(st7.signal.change == doctest::Approx(1.0));
    CHECK_FALSE(st7.check.converged());
    CHECK(ub_best_no_eligible_reason(st7.signal).find("gap above")
          != std::string::npos);
    // Iteration 8: best_old = 27.9e9, best_now = 27.44e9: still improving.
    const std::vector<SDDPIterationResult> p8(history.begin(),
                                              history.begin() + 9);
    const auto st8 = filtered_step(p8, clean);
    CHECK(st8.signal.change == doctest::Approx((27.9e9 - 27.44e9) / 27.9e9));
    CHECK_FALSE(st8.check.converged());
    // The plateau stops the run at iteration 10 (27.55e9 -> 27.44e9).
    CHECK(first_stop(history, clean) == 10);
    const auto st10 = filtered_step(history, clean);
    CHECK(st10.signal.change == doctest::Approx((27.55e9 - 27.44e9) / 27.55e9));
  }

  SUBCASE("max_gap <= 0 disables the gap clause")
  {
    auto o = clean;
    o.stationary_ub_best_max_gap = 0.0;
    // The LB-consistent eviction alone also removes the outlier
    // (26.384e9 < LB_now 27.2e9).
    const std::vector<SDDPIterationResult> p7(history.begin(),
                                              history.begin() + 8);
    const auto st = filtered_step(p7, o);
    CHECK(st.signal.eviction_applied);
    CHECK(st.signal.below_lb >= 1);
    CHECK(st.signal.wide_gap == 0);
  }
}

TEST_CASE("SDDP ub_best filter: lost scene")  // NOLINT
{
  // Iteration 1 lost 30 % of the probability mass: its UB sums a
  // sub-problem and is too low.
  const std::vector<SDDPIterationResult> history {
      make_ir(104.0, 103.0),
      make_ir(90.0, 89.6, 0.3),
      make_ir(102.0, 101.0),
      make_ir(101.0, 100.0),
      make_ir(100.0, 99.5),
  };
  const auto none = filtered_step(
      history, filter_opts(UbBestFilter::none, StationaryBound::ub_best, 3));
  CHECK(none.signal.change == doctest::Approx(0.0));
  CHECK(none.check.converged());

  const auto clean = filtered_step(
      history, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 3));
  CHECK(clean.signal.lost_scene == 1);
  CHECK(clean.signal.change == doctest::Approx((104.0 - 100.0) / 104.0));
  CHECK_FALSE(clean.check.converged());

  SUBCASE("a lost scene on every old iteration: not checked")
  {
    const std::vector<SDDPIterationResult> lossy {
        make_ir(100.0, 99.0, 0.1),
        make_ir(100.0, 99.0, 0.1),
        make_ir(100.0, 99.0),
    };
    const auto st = filtered_step(
        lossy, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 1));
    CHECK(st.signal.no_eligible);
    CHECK(st.signal.change == doctest::Approx(1.0));
    CHECK_FALSE(st.check.converged());
  }
}

TEST_CASE("SDDP ub_best filter: LB-consistent eviction")  // NOLINT
{
  // Iteration 0 has a tight gap but a UB that the LB later passes.
  const std::vector<SDDPIterationResult> history {
      make_ir(95.0, 94.9),
      make_ir(101.0, 98.0),
      make_ir(100.6, 99.0),
      make_ir(100.4, 99.5),
      make_ir(100.3, 99.9),
  };
  const auto clean_o =
      filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 3);

  SUBCASE("evicted: UB below the current LB")
  {
    const auto st = filtered_step(history, clean_o);
    CHECK(st.signal.eviction_applied);
    CHECK(st.signal.below_lb == 1);
    CHECK(st.signal.change == doctest::Approx((101.0 - 100.3) / 101.0));
    CHECK_FALSE(st.check.converged());
    // `none` is pinned at 95.
    const auto none = filtered_step(
        history, filter_opts(UbBestFilter::none, StationaryBound::ub_best, 3));
    CHECK(none.signal.change == doctest::Approx(0.0));
  }

  SUBCASE("skipped when the signed gap <= stationary_gap_floor")
  {
    auto o = clean_o;
    o.stationary_gap_floor = 0.01;  // current gap 0.4 % <= 1 %
    const auto st = filtered_step(history, o);
    CHECK_FALSE(st.signal.eviction_applied);
    CHECK(st.signal.below_lb == 0);
    CHECK(st.signal.change == doctest::Approx(0.0));
  }

  SUBCASE("skipped when the current UB is below the current LB")
  {
    // Foreign / hot-start cuts: LB above UB.  The LB is not a valid bound,
    // so it must not evict anything (nor block the stop).
    auto lb_above = history;
    lb_above.back() = make_ir(100.3, 101.0);
    const auto st = filtered_step(lb_above, clean_o);
    CHECK_FALSE(st.signal.eviction_applied);
    CHECK(st.signal.below_lb == 0);
    CHECK(st.signal.change == doctest::Approx(0.0));
  }

  SUBCASE("tolerance: a UB equal to the current LB stays")
  {
    std::vector<SDDPIterationResult> h {
        make_ir(100.0, 99.0),
        make_ir(100.2, 100.0),
    };
    const auto st = filtered_step(
        h, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 1));
    CHECK(st.signal.eviction_applied);
    CHECK(st.signal.below_lb == 0);
    CHECK(st.signal.change == doctest::Approx(0.0));
  }
}

TEST_CASE(
    "SDDP ub_best filter: no eligible iteration and none == clean")  // NOLINT
{
  SUBCASE("every old iteration above max_gap: 1.0 sentinel")
  {
    const std::vector<SDDPIterationResult> wide {
        make_ir(100.0, 50.0),
        make_ir(100.0, 60.0),
        make_ir(100.0, 70.0),
    };
    const auto st = filtered_step(
        wide, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 2));
    CHECK(st.signal.no_eligible);
    CHECK(st.signal.wide_gap == 3);
    CHECK(st.signal.change == doctest::Approx(1.0));
    CHECK_FALSE(st.check.ub_best_stalled);
    // `none` stalls on the same trace.
    const auto none = filtered_step(
        wide, filter_opts(UbBestFilter::none, StationaryBound::ub_best, 2));
    CHECK(none.check.ub_best_stalled);
  }

  SUBCASE("window not full: sentinel, not 'no eligible'")
  {
    const std::vector<SDDPIterationResult> h {make_ir(100.0, 99.0)};
    const auto st = filtered_step(
        h, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 2));
    CHECK_FALSE(st.signal.no_eligible);
    CHECK(st.signal.change == doctest::Approx(1.0));
  }

  SUBCASE("monotone healthy sequence: none and clean agree bit for bit")
  {
    std::vector<SDDPIterationResult> h;
    for (const double ub : {110.0, 108.0, 106.0, 105.0, 104.5, 104.4, 104.3}) {
      h.push_back(make_ir(ub, 0.995 * ub));
    }
    for (const int window : {1, 2, 3, 4}) {
      for (std::size_t k = 1; k <= h.size(); ++k) {
        CAPTURE(window);
        CAPTURE(k);
        const std::vector<SDDPIterationResult> prefix(
            h.begin(), h.begin() + static_cast<std::ptrdiff_t>(k));
        const auto a = filtered_step(
            prefix,
            filter_opts(UbBestFilter::none, StationaryBound::ub_best, window));
        const auto b = filtered_step(
            prefix,
            filter_opts(UbBestFilter::clean, StationaryBound::ub_best, window));
        CHECK(bits(a.signal.change) == bits(b.signal.change));
        CHECK(a.check.converged() == b.check.converged());
      }
    }
  }

  SUBCASE("none is byte-identical to the pre-#975 ub_best_improvement")
  {
    // Includes the outlier, a lost scene, LB above UB and a boundary run:
    // `none` ignores all of it.
    auto h = colombia_replay();
    h[3].scene_probability_lost = 0.5;
    h[5].boundary.active = true;
    h[5].boundary.corrected_upper_bound = 1.0;
    for (const int window : {0, 1, 2, 4, 8}) {
      for (std::size_t k = 1; k <= h.size(); ++k) {
        CAPTURE(window);
        CAPTURE(k);
        const std::vector<SDDPIterationResult> prior(
            h.begin(), h.begin() + static_cast<std::ptrdiff_t>(k - 1));
        const auto& cur = h[k - 1];
        auto o = filter_opts(UbBestFilter::none, StationaryBound::ub_best, 4);
        o.stationary_window_scope = StationaryWindowScope::level;
        const auto w = static_cast<std::size_t>(window);
        const auto sig = ub_best_signal({}, prior, cur, w, o);
        CHECK(bits(sig.change)
              == bits(ub_best_improvement(prior, cur.upper_bound, w)));
        CHECK_FALSE(sig.no_eligible);
        // No seed: the cumulative scope changes nothing either.
        o.stationary_window_scope = StationaryWindowScope::cumulative;
        CHECK(bits(ub_best_signal({}, prior, cur, w, o).change)
              == bits(sig.change));
      }
    }
  }
}

TEST_CASE("SDDP ub_best filter: boundary cuts rank the effective UB")  // NOLINT
{
  // Raw UB order 100 < 103 < 105, effective (boundary-corrected) order
  // 103.9 < 104 < 110: the draining policy (raw 100) is not the best.
  auto with_boundary = [](double raw, double corrected, double lb)
  {
    auto r = make_ir(raw, lb);
    r.boundary.active = true;
    r.boundary.corrected_upper_bound = corrected;
    r.boundary.corrected_gap = compute_convergence_gap(corrected, lb);
    return r;
  };
  const std::vector<SDDPIterationResult> history {
      with_boundary(100.0, 110.0, 103.0),
      with_boundary(105.0, 104.0, 103.0),
      with_boundary(103.0, 103.9, 103.0),
  };
  const auto clean = filtered_step(
      history, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 1));
  CHECK(clean.signal.change == doctest::Approx((104.0 - 103.9) / 104.0));
  const auto none = filtered_step(
      history, filter_opts(UbBestFilter::none, StationaryBound::ub_best, 1));
  CHECK(none.signal.change == doctest::Approx(0.0));  // raw min 100

  SUBCASE("the effective gap decides max_gap")
  {
    // Raw gap 3 %, corrected gap 20 %: excluded under clean.
    std::vector<SDDPIterationResult> h {
        with_boundary(100.0, 125.0, 100.0),
        with_boundary(101.0, 101.5, 100.0),
    };
    const auto st = filtered_step(
        h, filter_opts(UbBestFilter::clean, StationaryBound::ub_best, 1));
    CHECK(st.signal.no_eligible);
    CHECK(st.signal.wide_gap == 1);
  }
}

TEST_CASE("SDDP ub_best filter: feeds ub_best_lb")  // NOLINT
{
  // LB flat, an early outlier UB pins `none`; under `clean` the best
  // eligible UB still improves 3.4 % over the window, so ub_best_lb keeps
  // iterating.
  const std::vector<SDDPIterationResult> history {
      make_ir(90.0, -500.0),  // outlier, gap ~650 %
      make_ir(104.0, 99.0),
      make_ir(102.0, 99.5),
      make_ir(100.5, 99.6),
  };
  auto none = filter_opts(UbBestFilter::none, StationaryBound::ub_best_lb, 2);
  auto clean = filter_opts(UbBestFilter::clean, StationaryBound::ub_best_lb, 2);
  none.stationary_tol = 0.01;
  clean.stationary_tol = 0.01;
  const auto a = filtered_step(history, none);
  CHECK(a.check.lb_stalled);
  CHECK(a.check.ub_best_stalled);
  CHECK(a.check.converged());
  const auto b = filtered_step(history, clean);
  CHECK(b.check.lb_stalled);
  CHECK(b.signal.change == doctest::Approx((104.0 - 100.5) / 104.0));
  CHECK_FALSE(b.check.ub_best_stalled);
  CHECK_FALSE(b.check.converged());
}

TEST_CASE("SDDP ub_best filter: JSON, --set and cascade")  // NOLINT
{
  SUBCASE("SddpOptions JSON round trip")
  {
    const auto so = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_ub_best_filter":"clean",)"
                          R"("stationary_ub_best_max_gap":0.25,)"
                          R"("stationary_window_scope":"level"})"});
    CHECK(so.stationary_ub_best_filter == UbBestFilter::clean);
    CHECK(so.stationary_ub_best_max_gap.value_or(0.0) == doctest::Approx(0.25));
    CHECK(so.stationary_window_scope == StationaryWindowScope::level);
    const auto back = daw::json::from_json<SddpOptions>(daw::json::to_json(so));
    CHECK(back.stationary_ub_best_filter == UbBestFilter::clean);
    CHECK(back.stationary_ub_best_max_gap.value_or(0.0)
          == doctest::Approx(0.25));
    CHECK(back.stationary_window_scope == StationaryWindowScope::level);
    CHECK_THROWS(static_cast<void>(daw::json::from_json<SddpOptions>(
        std::string_view {R"({"stationary_ub_best_filter":"robust"})"})));
  }
  SUBCASE("PlanningOptionsLP accessors")
  {
    PlanningOptions po;
    CHECK(PlanningOptionsLP {po}.sddp_stationary_ub_best_filter()
          == UbBestFilter::none);
    CHECK(PlanningOptionsLP {po}.sddp_stationary_ub_best_max_gap()
          == doctest::Approx(0.10));
    CHECK(PlanningOptionsLP {po}.sddp_stationary_window_scope()
          == StationaryWindowScope::cumulative);
    po.sddp_options.stationary_ub_best_filter = UbBestFilter::clean;
    po.sddp_options.stationary_ub_best_max_gap = 0.3;
    po.sddp_options.stationary_window_scope = StationaryWindowScope::level;
    CHECK(PlanningOptionsLP {po}.sddp_stationary_ub_best_filter()
          == UbBestFilter::clean);
    CHECK(PlanningOptionsLP {po}.sddp_stationary_ub_best_max_gap()
          == doctest::Approx(0.3));
    CHECK(PlanningOptionsLP {po}.sddp_stationary_window_scope()
          == StationaryWindowScope::level);
  }
  SUBCASE("--set global, cascade-global and per-level")
  {
    auto planning = gtopt::test_json::planning_from_json_strict(
        std::string_view {bound_stall_set_json});
    const std::string level0 = "cascade_options.level_array.0.sddp_options.";
    REQUIRE(apply_set_options(
        planning,
        {
            "sddp_options.stationary_ub_best_filter=clean",
            "sddp_options.stationary_ub_best_max_gap=0.2",
            "sddp_options.stationary_window_scope=level",
            "cascade_options.sddp_options.stationary_ub_best_filter=none",
            level0 + "stationary_ub_best_filter=clean",
            level0 + "stationary_ub_best_max_gap=0.05",
            level0 + "stationary_window_scope=cumulative",
        }));
    const auto& so = planning.options.sddp_options;
    CHECK(so.stationary_ub_best_filter == UbBestFilter::clean);
    CHECK(so.stationary_ub_best_max_gap.value_or(0.0) == doctest::Approx(0.2));
    CHECK(so.stationary_window_scope == StationaryWindowScope::level);
    CHECK(
        planning.options.cascade_options.sddp_options.stationary_ub_best_filter
        == UbBestFilter::none);
    const auto& levels = planning.options.cascade_options.level_array;
    REQUIRE_FALSE(levels.empty());
    const auto lm = levels.front().sddp_options.value_or(CascadeLevelMethod {});
    CHECK(lm.stationary_ub_best_filter.value_or("") == "clean");
    CHECK(lm.stationary_ub_best_max_gap.value_or(0.0) == doctest::Approx(0.05));
    CHECK(lm.stationary_window_scope.value_or("") == "cumulative");
    CHECK_FALSE(apply_set_options(
        planning, {"sddp_options.stationary_window_scope=global"}));
  }
  SUBCASE("cascade level options: inherit, global, level wins, merge")
  {
    const SDDPOptions base;
    const BoundStallCascade plain(base, CascadeOptions {});
    const auto inherited = plain.level_opts(CascadeLevelMethod {});
    CHECK(inherited.stationary_ub_best_filter == UbBestFilter::none);
    CHECK(inherited.stationary_window_scope
          == StationaryWindowScope::cumulative);

    CascadeOptions cascade;
    cascade.sddp_options.stationary_ub_best_filter = UbBestFilter::clean;
    cascade.sddp_options.stationary_ub_best_max_gap = 0.4;
    cascade.sddp_options.stationary_window_scope = StationaryWindowScope::level;
    const BoundStallCascade solver(base, std::move(cascade));
    const auto g = solver.level_opts(std::nullopt);
    CHECK(g.stationary_ub_best_filter == UbBestFilter::clean);
    CHECK(g.stationary_ub_best_max_gap == doctest::Approx(0.4));
    CHECK(g.stationary_window_scope == StationaryWindowScope::level);
    const auto l = solver.level_opts(CascadeLevelMethod {
        .stationary_ub_best_filter = OptName {"none"},
        .stationary_ub_best_max_gap = OptReal {0.07},
        .stationary_window_scope = OptName {"cumulative"},
    });
    CHECK(l.stationary_ub_best_filter == UbBestFilter::none);
    CHECK(l.stationary_ub_best_max_gap == doctest::Approx(0.07));
    CHECK(l.stationary_window_scope == StationaryWindowScope::cumulative);
    CHECK_THROWS(static_cast<void>(solver.level_opts(CascadeLevelMethod {
        .stationary_window_scope = OptName {"global"},
    })));

    CascadeLevelMethod m {.stationary_ub_best_filter = OptName {"clean"}};
    m.merge(CascadeLevelMethod {.stationary_window_scope = OptName {"level"}});
    CHECK(m.stationary_ub_best_filter.value_or("") == "clean");
    CHECK(m.stationary_window_scope.value_or("") == "level");
  }
}

// ─── stationary_window_scope (owner decision 2026-12-07) ───────────────────
//
// `cumulative` (default): at a cascade level the `stationary_window`
// minimum counts the (UB, LB) pairs seeded from the previous levels;
// `level`: only the level's own iterations (pre-2026-12-07).

TEST_CASE("SDDP window scope: option default and enum names")  // NOLINT
{
  const SDDPOptions o;
  CHECK(o.stationary_window_scope == StationaryWindowScope::cumulative);
  CHECK(o.stationary_window == 4);
  CHECK(static_cast<StationaryWindowScope>(
            PlanningOptionsLP::default_sddp_stationary_window_scope)
        == StationaryWindowScope::cumulative);
  CHECK(enum_from_name<StationaryWindowScope>("cumulative")
        == StationaryWindowScope::cumulative);
  CHECK(enum_from_name<StationaryWindowScope>("level")
        == StationaryWindowScope::level);
  CHECK(enum_name(StationaryWindowScope::level) == "level");
}

TEST_CASE("SDDP window scope: seeded previous-level iterations")  // NOLINT
{
  // Previous level's tail: converged at 100 / 99.8.
  const std::vector<SDDPPriorIterBounds> seed(
      6, SDDPPriorIterBounds {.upper_bound = 100.0, .lower_bound = 99.8});
  auto cumulative =
      filter_opts(UbBestFilter::none, StationaryBound::ub_best_lb, 4);
  auto level = cumulative;
  level.stationary_window_scope = StationaryWindowScope::level;

  SUBCASE("same bounds: cumulative stops at the level's first iteration")
  {
    const std::vector<SDDPIterationResult> h {make_ir(100.1, 99.85)};
    const auto c = filtered_step(h, cumulative, seed);
    CHECK(c.check.window_full);
    CHECK(c.signal.cross_level);
    CHECK(c.signal.change == doctest::Approx(0.001));
    CHECK(c.check.ub_best_stalled);
    CHECK(c.check.lb_stalled);
    CHECK(c.check.converged());

    const auto l = filtered_step(h, level, seed);
    CHECK_FALSE(l.check.window_full);
    CHECK_FALSE(l.signal.cross_level);
    CHECK(l.signal.change == doctest::Approx(1.0));
    CHECK_FALSE(l.check.converged());
  }

  SUBCASE("a cheaper previous model does not pin the best UB")
  {
    // This level is 5 % costlier (finer network): two-sided comparison.
    const std::vector<SDDPIterationResult> h {
        make_ir(105.0, 104.8),
        make_ir(105.0, 104.9),
    };
    const auto c = filtered_step(h, cumulative, seed);
    CHECK(c.check.window_full);
    CHECK(c.signal.cross_level);
    CHECK(c.signal.change == doctest::Approx(0.05));
    CHECK_FALSE(c.check.ub_best_stalled);
    CHECK_FALSE(c.check.converged());
  }

  SUBCASE("a better policy than the previous level is not a stall")
  {
    const std::vector<SDDPIterationResult> h {make_ir(97.0, 96.9)};
    const auto c = filtered_step(h, cumulative, seed);
    CHECK(c.signal.change == doctest::Approx(0.03));
    CHECK_FALSE(c.check.converged());
  }

  SUBCASE("own window full: the usual own-iteration signal")
  {
    const std::vector<SDDPIterationResult> h {
        make_ir(110.0, 99.0),
        make_ir(100.2, 99.9),
        make_ir(100.1, 99.95),
        make_ir(100.0, 99.96),
        make_ir(100.0, 99.97),
    };
    const auto c = filtered_step(h, cumulative, seed);
    CHECK_FALSE(c.signal.cross_level);
    const auto l = filtered_step(h, level, seed);
    CHECK(bits(c.signal.change) == bits(l.signal.change));
    CHECK(c.check.converged() == l.check.converged());
  }

  SUBCASE("a short seed: the window needs seed + own >= window")
  {
    const std::vector<SDDPPriorIterBounds> short_seed(
        2, SDDPPriorIterBounds {.upper_bound = 100.0, .lower_bound = 99.8});
    const std::vector<SDDPIterationResult> h1 {make_ir(100.0, 99.8)};
    CHECK_FALSE(filtered_step(h1, cumulative, short_seed).check.window_full);
    const std::vector<SDDPIterationResult> h3 {
        make_ir(100.0, 99.8),
        make_ir(100.0, 99.8),
        make_ir(100.0, 99.8),
    };
    const auto c = filtered_step(h3, cumulative, short_seed);
    CHECK(c.check.window_full);
    CHECK(c.signal.cross_level);
    CHECK(c.check.converged());
  }

  SUBCASE("a 40 % gap does not refuse a level whose bounds match the seed")
  {
    // The gap is no criterion (stationary_gap_ceiling removed
    // 2026-12-18): identical bounds over the cumulative window stop.
    const std::vector<SDDPIterationResult> h {make_ir(100.0, 60.0)};
    const std::vector<SDDPPriorIterBounds> cold(
        6, SDDPPriorIterBounds {.upper_bound = 100.0, .lower_bound = 60.0});
    const auto c = filtered_step(h, cumulative, cold);
    CHECK(c.check.window_full);
    CHECK(c.check.stationary_signal);
    CHECK(c.check.converged());
    // A level whose first bounds differ from the seed is not stationary.
    const std::vector<SDDPIterationResult> moved {make_ir(100.0, 70.0)};
    CHECK_FALSE(filtered_step(moved, cumulative, cold).check.converged());
  }

  SUBCASE("clean filter on the seed: wide seeded gaps are not eligible")
  {
    auto o = cumulative;
    o.stationary_ub_best_filter = UbBestFilter::clean;
    const std::vector<SDDPPriorIterBounds> wide(
        6, SDDPPriorIterBounds {.upper_bound = 100.0, .lower_bound = 50.0});
    const std::vector<SDDPIterationResult> h {make_ir(100.0, 99.9)};
    const auto c = filtered_step(h, o, wide);
    CHECK(c.signal.cross_level);
    CHECK(c.signal.no_eligible);
    CHECK(c.signal.change == doctest::Approx(1.0));
  }
}

TEST_CASE("SDDP window scope: 2-level cascade, inherited cuts")  // NOLINT
{
  // Same model at both levels, the second inherits every cut: its first
  // iterations repeat the first level's converged bounds.  `cumulative`
  // counts the seeded tail of level 0 and stops level 1 before it has
  // done stationary_window (4) iterations of its own; `level` needs them.
  auto run = [](StationaryWindowScope scope) -> std::vector<CascadeLevelStats>
  {
    auto planning = make_3phase_hydro_planning();
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 40;
    sddp_opts.enable_api = false;
    sddp_opts.stationary_window_scope = scope;
    CascadeOptions cascade_opts;
    cascade_opts.level_array = {
        CascadeLevel {
            .name = OptName {"l0"},
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {15},
                },
        },
        CascadeLevel {
            .name = OptName {"l1"},
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {15},
                },
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = OptInt {-1},
                },
        },
    };
    CascadePlanningMethod solver(std::move(sddp_opts), std::move(cascade_opts));
    const SolverOptions lp_opts;
    auto result = solver.solve(planning_lp, lp_opts);
    REQUIRE(result.has_value());
    return solver.level_stats();
  };

  const auto cumulative = run(StationaryWindowScope::cumulative);
  const auto level = run(StationaryWindowScope::level);
  REQUIRE(cumulative.size() == 2);
  REQUIRE(level.size() == 2);
  // Level 0 has no seed: both scopes identical.
  CHECK(cumulative[0].iterations == level[0].iterations);
  CHECK(cumulative[0].converged);
  CHECK(level[0].converged);
  // Level 1: the seeded tail counts under `cumulative`.
  CHECK(cumulative[1].converged);
  CHECK(level[1].converged);
  CHECK(cumulative[1].iterations < level[1].iterations);
  CHECK(cumulative[1].iterations < 4);
  CHECK(level[1].iterations >= 4);
  CHECK(cumulative[1].upper_bound
        == doctest::Approx(level[1].upper_bound).epsilon(1e-6));
}
