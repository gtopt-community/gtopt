// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Bound-stall stopping rule (`sddp_options.stationary_bound`).  Default
// `ub_best`: stop when the best (minimum) UB seen so far has not improved
// by more than `stationary_tol` over `stationary_window` iterations —
// robust to a noisy UB, blind to the LB and the gap sign.  `ub` keeps the
// pre-2026-12 |ΔUB| rule, `lb` / `either` / `both` watch the LB alone /
// UB or LB / both, `off` disables the stationary stop (the gap test
// decides).
//
// Motivating trace: a CEN daily cascade L0 whose LB froze at 3.146453e9
// from iteration 14 (LB above UB from foreign boundary cuts) while the UB
// still drifted ~0.4 % per window; the UB-only rule never fired.

#include <algorithm>
#include <cstddef>
#include <optional>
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
  SDDPOptions o;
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

/// UB frozen, LB still climbing, small positive gap below the ceiling.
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
  const SDDPOptions o;
  CHECK(o.stationary_bound == StationaryBound::ub_best);
  CHECK(o.stationarity_enabled());
  CHECK(static_cast<StationaryBound>(
            PlanningOptionsLP::default_sddp_stationary_bound)
        == StationaryBound::ub_best);

  for (const auto& [name, value] :
       {
           std::pair {std::string_view {"ub_best"}, StationaryBound::ub_best},
           std::pair {std::string_view {"either"}, StationaryBound::either},
           std::pair {std::string_view {"ub"}, StationaryBound::ub},
           std::pair {std::string_view {"lb"}, StationaryBound::lb},
           std::pair {std::string_view {"both"}, StationaryBound::both},
           std::pair {std::string_view {"off"}, StationaryBound::off},
       })
  {
    CHECK(enum_from_name<StationaryBound>(name) == value);
    CHECK(enum_name(value) == name);
  }
  CHECK_FALSE(enum_from_name<StationaryBound>("lower").has_value());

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
    CHECK(c.below_ceiling);  // negative gap passes the ceiling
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
}

TEST_CASE("SDDP bound stall: both bounds moving continue")  // NOLINT
{
  const auto history = both_moving();
  for (const auto mode : {StationaryBound::ub_best,
                          StationaryBound::either,
                          StationaryBound::ub,
                          StationaryBound::lb,
                          StationaryBound::both})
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
                          StationaryBound::both})
  {
    CAPTURE(enum_name(mode));
    const auto o = stall_opts(mode);
    const auto c = check_history(history, o);
    CHECK(c.converged());
    const auto expected =
        (mode == StationaryBound::ub || mode == StationaryBound::lb
         || mode == StationaryBound::ub_best)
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

TEST_CASE("SDDP bound stall: gap ceiling still refuses a large gap")  // NOLINT
{
  // LB frozen far below a flat-ish UB: cuts not yet informative.  The
  // stall is seen, the 2 % ceiling refuses the stop.
  const std::vector<BoundPoint> history {
      {.ub = 100.0, .lb = 50.0},
      {.ub = 101.0, .lb = 50.0},
      {.ub = 102.0, .lb = 50.0},
      {.ub = 103.0, .lb = 50.0},
  };
  const auto o = stall_opts(StationaryBound::either);
  const auto c = check_history(history, o);
  CHECK(c.lb_stalled);
  CHECK_FALSE(c.below_ceiling);
  CHECK_FALSE(c.converged());
  CHECK(c.stationary_blocked());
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
                          StationaryBound::both})
  {
    CAPTURE(enum_name(mode));
    const auto c = check_history(history, stall_opts(mode));
    CHECK(c.below_ceiling);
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
  // LB climbs 0.2 per iteration (0.6 % per window: never stalled), gap
  // stays below the 2 % ceiling.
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
  SUBCASE("PlanningOptionsLP accessor: default ub_best, explicit wins")
  {
    PlanningOptions po;
    CHECK(PlanningOptionsLP {po}.sddp_stationary_bound()
          == StationaryBound::ub_best);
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
  SDDPOptions base;
  REQUIRE(base.stationary_bound == StationaryBound::ub_best);

  SUBCASE("inherit the base")
  {
    const BoundStallCascade solver(base, CascadeOptions {});
    CHECK(solver.level_opts(std::nullopt).stationary_bound
          == StationaryBound::ub_best);
    CHECK(solver.level_opts(CascadeLevelMethod {}).stationary_bound
          == StationaryBound::ub_best);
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
  auto planning = daw::json::from_json<Planning>(
      std::string_view {bound_stall_set_json}, StrictParsePolicy);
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
  CHECK_THROWS(static_cast<void>(
      apply_set_options(planning, {"sddp_options.stationary_bound=lower"})));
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
  base.merge(parse_planning_json(std::string {bound_stall_case_json}));
  PlanningLP plp(std::move(base));
  SDDPOptions opts;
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
                          StationaryBound::both})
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
    }
    CHECK(c->lb_change < 1.0);  // the LB look-back was computed
    CHECK(c->gap < 0.02);  // default stationary_gap_ceiling
    CHECK(c->upper_bound == doctest::Approx(5000.0));
    if (mode != StationaryBound::ub_best) {
      // ub_best ignores the LB: it may stop once the gap is below the
      // ceiling, before the LB has fully met the UB.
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
