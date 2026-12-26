// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_relax.cpp
 * @brief     Repeated aperture feasibility cuts (`aperture_fcut_eps`,
 *            `aperture_fcut_max_repeats`) and the infeasible-aperture
 *            convergence tolerance (`aperture_drop_tolerance`)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coverage:
 *  1. Pure helpers: the margin k·eps·max(1, |r|) (linear in k, no
 *     repair term, off at eps = 0), the repeat cap (auto = 2·N,
 *     explicit, 0), the dump threshold (auto = floor(N/2) + 1 at
 *     N = 1, 2, odd, even) and its window [T, cap], the normalised cut
 *     distance and the repeat tolerance at its boundary, the
 *     convergence tolerance gate.
 *  2. The repetition counter of `ApertureDropTracker` (starts at 0,
 *     counts every proven-infeasible solve, cut or dropped, never a
 *     failed one; per (scene, phase, aperture); reset).
 *  3. `try_build_aperture_feasibility_cut` with a margin: off = the
 *     unchanged cut, k = 0 adds the repair distance, k > 0 grows
 *     linearly, the cut moves outward and never inward.
 *  4. `evaluate_convergence_check` with dropped / cut apertures at the
 *     tolerance boundary; default 0 = the strict rule.  The stationary
 *     stop and `stationary_stop_with_fcuts`: cut only, dropped only,
 *     both, old rule, gap / CI / stateless criteria, sampled pass.
 *  5. Option plumbing (JSON, merge, accessors, runtime defaults) and the
 *     aperture-failure dump (split caps, trial state in the sidecar).
 *  6. SDDP on the hard-efin 4-aperture fixture: default off is
 *     identical to an explicit eps = 0; eps > 0 relaxes every cut and
 *     respects the cap; cap 0 drops every infeasible aperture; the
 *     tolerance never stops later than the strict rule.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "fault_injection.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// ─── 1. Pure helpers ────────────────────────────────────────────────────────

TEST_CASE("aperture_fcut_margin - off, k from 0, linear in k")  // NOLINT
{
  SUBCASE("eps = 0 is off whatever k")
  {
    CHECK(aperture_fcut_margin(0.0, 0, 70.0) == 0.0);
    CHECK(aperture_fcut_margin(0.0, 5, 70.0) == 0.0);
    CHECK(aperture_fcut_margin(-1e-3, 5, 70.0) == 0.0);
  }
  SUBCASE("k = 0: no margin (the rhs already holds the repair)")
  {
    CHECK(aperture_fcut_margin(1e-3, 0, 70.0) == 0.0);
    CHECK(aperture_fcut_margin(1e-3, 0, -70.0) == 0.0);
  }
  SUBCASE("k·eps·max(1, |r|) accumulates linearly")
  {
    const double eps = 1e-3;
    const double r = 500.0;
    for (int k = 1; k <= 6; ++k) {
      CAPTURE(k);
      const double m = aperture_fcut_margin(eps, k, r);
      CHECK(m == doctest::Approx(k * eps * r));
      // Each repetition adds exactly one eps·|r| step.
      CHECK(m - aperture_fcut_margin(eps, k - 1, r)
            == doctest::Approx(eps * r));
    }
  }
  SUBCASE("|r| < 1 uses the unit floor, negative rhs its magnitude")
  {
    CHECK(aperture_fcut_margin(1e-2, 3, 0.0) == doctest::Approx(3e-2));
    CHECK(aperture_fcut_margin(1e-2, 3, 0.25) == doctest::Approx(3e-2));
    CHECK(aperture_fcut_margin(1e-2, 3, -400.0) == doctest::Approx(12.0));
  }
  SUBCASE("negative k clamps to 0; non-finite inputs give no margin")
  {
    CHECK(aperture_fcut_margin(1e-2, -4, 100.0) == 0.0);
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(aperture_fcut_margin(1e-2, 2, inf) == 0.0);
    CHECK(aperture_fcut_margin(1e-2, 2, nan) == 0.0);
  }
  SUBCASE("the margin is never negative")
  {
    for (const double r : {-1e6, -1.0, 0.0, 1.0, 1e6}) {
      for (int k = 0; k < 4; ++k) {
        CHECK(aperture_fcut_margin(1e-4, k, r) >= 0.0);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "aperture_cut_intercept - an interior aperture solve is guarded like "
    "the Benders cut")
{
  constexpr double z = 1.0e6;
  SolverOptions vertex;
  vertex.algorithm = LPAlgo::dual;
  vertex.crossover = CrossoverMode::none;
  CHECK(aperture_cut_intercept(z, vertex) == z);

  SolverOptions crossed;
  crossed.algorithm = LPAlgo::barrier;
  crossed.crossover = CrossoverMode::automatic;
  CHECK(aperture_cut_intercept(z, crossed) == z);

  // Barrier (or the default algorithm) without crossover: the clone's
  // value sits above Q_a(v̂) by up to the barrier gap, so the intercept
  // is lowered by interior_cut_rel_gap·max(1, |z|) — never above Q_a.
  for (const auto algo : {LPAlgo::barrier, LPAlgo::default_algo}) {
    SolverOptions interior;
    interior.algorithm = algo;
    interior.crossover = CrossoverMode::none;
    CHECK(aperture_cut_intercept(z, interior) < z);
    CHECK(aperture_cut_intercept(z, interior)
          == doctest::Approx(z - (interior_cut_rel_gap * z)));
    CHECK(aperture_cut_intercept(z, interior)
          == guarded_cut_intercept(z, /*interior=*/true));
    // |z| < 1: the unit floor (an absolute 1e-8 shift).
    CHECK(aperture_cut_intercept(0.5, interior)
          == guarded_cut_intercept(0.5, /*interior=*/true));
    CHECK(aperture_cut_intercept(0.5, interior) < 0.5);
  }
}

TEST_CASE("aperture_fcut_repeat_cap - auto = 2·(state variables)")  // NOLINT
{
  CHECK(aperture_fcut_repeat_cap(-1, 0) == 0);
  CHECK(aperture_fcut_repeat_cap(-1, 1) == 2);
  CHECK(aperture_fcut_repeat_cap(-1, 2) == 4);
  CHECK(aperture_fcut_repeat_cap(-1, 3) == 6);
  CHECK(aperture_fcut_repeat_cap(-1, 34) == 68);
  CHECK(aperture_fcut_repeat_cap(-7, 3) == 6);  // any negative = auto
  CHECK(aperture_fcut_repeat_cap(0, 34) == 0);  // explicit 0: never cut
  CHECK(aperture_fcut_repeat_cap(5, 34) == 5);  // explicit wins
}

TEST_CASE(  // NOLINT
    "aperture_fcut_dump_threshold - auto = floor(N/2) + 1, N = 1, 2, odd, "
    "even")
{
  // N = 1 → 1, N = 2 → 2, odd 3 → 2, odd 35 → 18, even 4 → 3, even 34 → 18
  CHECK(aperture_fcut_dump_threshold(-1, 0) == 1);
  CHECK(aperture_fcut_dump_threshold(-1, 1) == 1);
  CHECK(aperture_fcut_dump_threshold(-1, 2) == 2);
  CHECK(aperture_fcut_dump_threshold(-1, 3) == 2);
  CHECK(aperture_fcut_dump_threshold(-1, 4) == 3);
  CHECK(aperture_fcut_dump_threshold(-1, 34) == 18);
  CHECK(aperture_fcut_dump_threshold(-1, 35) == 18);
  CHECK(aperture_fcut_dump_threshold(-3, 35) == 18);  // any negative = auto
  CHECK(aperture_fcut_dump_threshold(0, 34) == 0);  // explicit 0: off
  CHECK(aperture_fcut_dump_threshold(34, 4) == 34);  // explicit wins (= N)
  SUBCASE("auto threshold never exceeds the auto cap for N >= 1")
  {
    for (std::size_t n = 1; n <= 64; ++n) {
      CAPTURE(n);
      CHECK(aperture_fcut_dump_threshold(-1, n)
            <= aperture_fcut_repeat_cap(-1, n));
    }
  }
}

TEST_CASE("aperture_fcut_repeat_dump_due - window [threshold, cap]")  // NOLINT
{
  // Auto at N = 1, 2, 3 (odd), 4 (even): occurrences T..2N are dumped.
  const auto window = [](std::size_t n)
  {
    const int t = aperture_fcut_dump_threshold(-1, n);
    const int cap = aperture_fcut_repeat_cap(-1, n);
    std::vector<int> due;
    for (int occ = 1; occ <= cap + 3; ++occ) {
      if (aperture_fcut_repeat_dump_due(occ, t, cap)) {
        due.push_back(occ);
      }
    }
    return due;
  };
  CHECK(window(1) == std::vector<int> {1, 2});
  CHECK(window(2) == std::vector<int> {2, 3, 4});
  CHECK(window(3) == std::vector<int> {2, 3, 4, 5, 6});
  CHECK(window(4) == std::vector<int> {3, 4, 5, 6, 7, 8});
  CHECK(window(0).empty());  // N = 0: cap 0, nothing
  SUBCASE("boundaries")
  {
    CHECK_FALSE(aperture_fcut_repeat_dump_due(17, 18, 68));
    CHECK(aperture_fcut_repeat_dump_due(18, 18, 68));
    CHECK(aperture_fcut_repeat_dump_due(68, 18, 68));
    CHECK_FALSE(aperture_fcut_repeat_dump_due(69, 18, 68));
    CHECK_FALSE(aperture_fcut_repeat_dump_due(5, 0, 68));  // off
    CHECK_FALSE(aperture_fcut_repeat_dump_due(5, 6, 4));  // T > cap
  }
}

namespace
{
[[nodiscard]] SparseRow relax_test_cut(std::vector<double> coeffs, double rhs)
{
  SparseRow row {
      .lowb = rhs,
      .uppb = LinearProblem::DblMax,
  };
  for (std::size_t i = 0; i < coeffs.size(); ++i) {
    if (coeffs[i] != 0.0) {
      row[ColIndex {static_cast<int>(i)}] = coeffs[i];
    }
  }
  return row;
}
}  // namespace

TEST_CASE("aperture_fcut_distance / aperture_fcut_same")  // NOLINT
{
  const auto a = relax_test_cut({2.0, 1.0}, 100.0);
  SUBCASE("identical and positively scaled cuts: distance 0")
  {
    CHECK(aperture_fcut_distance(a, a) == 0.0);
    CHECK(aperture_fcut_distance(a, relax_test_cut({4.0, 2.0}, 200.0))
          == doctest::Approx(0.0));
    CHECK(aperture_fcut_same(a, relax_test_cut({4.0, 2.0}, 200.0), 0.0));
  }
  SUBCASE("coefficient difference, normalised by the largest |coef|")
  {
    // b̂ = (1, 0.6) vs â = (1, 0.5): 0.1.
    const auto b = relax_test_cut({2.0, 1.2}, 100.0);
    CHECK(aperture_fcut_distance(a, b) == doctest::Approx(0.1));
    // Symmetric.
    CHECK(aperture_fcut_distance(b, a) == doctest::Approx(0.1));
  }
  SUBCASE("rhs difference, relative to max(1, |r̂|)")
  {
    // r̂ = 50 vs 50.5: |0.5| / 50.5.
    const auto b = relax_test_cut({2.0, 1.0}, 101.0);
    CHECK(aperture_fcut_distance(a, b) == doctest::Approx(0.5 / 50.5));
    // Small rhs: absolute (max(1, ...) = 1).
    const auto c = relax_test_cut({1.0}, 0.1);
    const auto d = relax_test_cut({1.0}, 0.3);
    CHECK(aperture_fcut_distance(c, d) == doctest::Approx(0.2));
  }
  SUBCASE("a column only in one row counts as a 0 coefficient")
  {
    const auto b = relax_test_cut({2.0, 1.0, 0.4}, 100.0);
    CHECK(aperture_fcut_distance(a, b) == doctest::Approx(0.2));
    CHECK(aperture_fcut_distance(b, a) == doctest::Approx(0.2));
  }
  SUBCASE("empty or non-finite rows are never the same")
  {
    const SparseRow empty {};
    CHECK(std::isinf(aperture_fcut_distance(a, empty)));
    CHECK(std::isinf(aperture_fcut_distance(empty, a)));
    CHECK(std::isinf(aperture_fcut_distance(
        a,
        relax_test_cut({2.0, 1.0}, std::numeric_limits<double>::quiet_NaN()))));
    CHECK_FALSE(aperture_fcut_same(a, empty, 1e9));
  }
  SUBCASE("tolerance boundary: <= tol is a repeat, above is a new cut")
  {
    const auto b = relax_test_cut({2.0, 1.2}, 100.0);  // distance 0.1
    const double d = aperture_fcut_distance(a, b);
    CHECK(aperture_fcut_same(a, b, d));
    CHECK(aperture_fcut_same(a, b, 0.2));
    CHECK_FALSE(aperture_fcut_same(a, b, std::nextafter(d, 0.0)));
    CHECK_FALSE(aperture_fcut_same(a, b, 0.05));
    // Negative tol = exact repeats only.
    CHECK(aperture_fcut_same(a, a, -1.0));
    CHECK_FALSE(aperture_fcut_same(a, b, -1.0));
  }
  SUBCASE("default tolerance absorbs small moves, not a vertex change")
  {
    const double tol = SDDPOptions {}.aperture_fcut_repeat_tol;
    CHECK(tol == doctest::Approx(1e-4));
    const auto noisy = relax_test_cut({2.0 * (1 + 1e-9), 1.0}, 100.0 + 1e-3);
    CHECK(aperture_fcut_same(a, noisy, tol));
    const auto moved = relax_test_cut({2.0, 1.01}, 100.0);  // 5e-3
    CHECK_FALSE(aperture_fcut_same(a, moved, tol));
  }
}

TEST_CASE("ApertureFeasibilityCuts - relax switches and k lookup")  // NOLINT
{
  ApertureFeasibilityCuts fc;
  CHECK_FALSE(fc.relax_enabled());
  CHECK(fc.relax_max_repeats == -1);
  CHECK(fc.repeat_count(7) == 0);
  fc.relax_eps = 1e-6;
  fc.repeats = {{3, 2}, {7, 5}};
  CHECK(fc.relax_enabled());
  CHECK(fc.repeat_count(7) == 5);
  CHECK(fc.repeat_count(3) == 2);
  CHECK(fc.repeat_count(4) == 0);
}

TEST_CASE(  // NOLINT
    "ApertureDropTracker - valued soft-window infeasibility reaches the "
    "fcut switch")
{
  const auto s = make_uid<Scene>(1);
  const auto ph = make_uid<Phase>(2);
  SUBCASE("valued (elastic / stale) proven infeasibilities count")
  {
    ApertureDropTracker t;
    t.set_hard_after_drops(2);
    // Memo duplicates of one aperture in one record count once.
    const std::vector<ApertureDrop> first {
        {.aperture_uid = 4, .infeasible = true, .valued_elastic = true},
        {.aperture_uid = 4, .infeasible = true, .valued_elastic = true},
        // A valued time-out is not a proven infeasibility.
        {.aperture_uid = 5, .infeasible = false, .valued_elastic = true},
    };
    auto rec = t.record(s, ph, IterationIndex {0}, 4, first);
    CHECK(rec.newly_hard.empty());
    CHECK(t.hard_apertures(s, ph).empty());
    CHECK(t.drops_in_iteration(IterationIndex {0}) == 0);  // not drops
    const std::vector<ApertureDrop> second {
        {.aperture_uid = 4, .infeasible = true, .valued_stale = true},
        {.aperture_uid = 5, .infeasible = false, .valued_elastic = true},
    };
    rec = t.record(s, ph, IterationIndex {1}, 4, second);
    REQUIRE(rec.newly_hard.size() == 1);
    CHECK(rec.newly_hard[0].aperture_uid == 4);
    CHECK(rec.newly_hard[0].drops == 2);
    const auto hard = t.hard_apertures(s, ph);
    CHECK(std::ranges::contains(hard, Uid {4}));
    CHECK_FALSE(std::ranges::contains(hard, Uid {5}));
    CHECK(t.drops_in_iteration(IterationIndex {1}) == 0);
    // The valued counters count every entry (the memo duplicates too):
    // 3 in the first record, 1 in the second.
    CHECK(t.summary().valued_elastic == 4);
    CHECK(t.summary().valued_stale == 1);
  }
  SUBCASE("drop mode (no switch configured): never hard")
  {
    ApertureDropTracker t;
    const std::vector<ApertureDrop> drops {
        {.aperture_uid = 4, .infeasible = true, .valued_elastic = true},
    };
    for (int i = 0; i < 4; ++i) {
      (void)t.record(s, ph, IterationIndex {i}, 1, drops);
    }
    CHECK(t.hard_apertures(s, ph).empty());
  }
}

TEST_CASE("aperture_infeasibility_within_tolerance - boundary")  // NOLINT
{
  // No infeasible solve always passes, also without solves.
  CHECK(aperture_infeasibility_within_tolerance(0, 0, 0.0));
  CHECK(aperture_infeasibility_within_tolerance(0, 1000, 0.0));
  // Default 0: strict.
  CHECK_FALSE(aperture_infeasibility_within_tolerance(1, 1000, 0.0));
  CHECK_FALSE(aperture_infeasibility_within_tolerance(1, 1'000'000, 0.0));
  // 0.1 %: 1 of 1000 passes (boundary included), 2 do not.
  CHECK(aperture_infeasibility_within_tolerance(1, 1000, 0.001));
  CHECK_FALSE(aperture_infeasibility_within_tolerance(2, 1000, 0.001));
  CHECK_FALSE(aperture_infeasibility_within_tolerance(1, 999, 0.001));
  // Colombia warmup: 34 of 229200 over the run = 0.0148 %; per iteration
  // 5 of 7640 = 0.065 %.
  CHECK(aperture_infeasibility_within_tolerance(5, 7640, 0.001));
  CHECK_FALSE(aperture_infeasibility_within_tolerance(8, 7640, 0.001));
  // A count without any recorded solve never passes.
  CHECK_FALSE(aperture_infeasibility_within_tolerance(1, 0, 0.5));
  // Negative / NaN tolerance = strict.
  CHECK_FALSE(aperture_infeasibility_within_tolerance(1, 10, -1.0));
  CHECK_FALSE(aperture_infeasibility_within_tolerance(
      1, 10, std::numeric_limits<double>::quiet_NaN()));
  CHECK(aperture_infeasibility_within_tolerance(10, 10, 1.0));
}

// ─── 2. Repetition counter of the drop tracker ─────────────────────────────

TEST_CASE("ApertureDropTracker - last feasibility cut per triple")  // NOLINT
{
  ApertureDropTracker t;
  const auto s = make_uid<Scene>(1);
  const auto ph = make_uid<Phase>(4);
  CHECK(t.last_fcuts(s, ph).empty());
  t.record_last_fcut(s,
                     ph,
                     9,
                     ApertureLastFcut {
                         .cut = relax_test_cut({1.0}, 5.0),
                         .streak = 0,
                     });
  t.record_last_fcut(s,
                     ph,
                     2,
                     ApertureLastFcut {
                         .cut = relax_test_cut({2.0}, 1.0),
                         .streak = 3,
                     });
  t.record_last_fcut(make_uid<Scene>(2), ph, 9, ApertureLastFcut {});
  // Replace: the newest cut of the triple wins.
  t.record_last_fcut(s,
                     ph,
                     9,
                     ApertureLastFcut {
                         .cut = relax_test_cut({1.0}, 6.0),
                         .streak = 1,
                     });
  const auto snap = t.last_fcuts(s, ph);
  REQUIRE(snap.size() == 2);
  CHECK(snap[0].first == 2);
  CHECK(snap[0].second.streak == 3);
  CHECK(snap[1].first == 9);
  CHECK(snap[1].second.streak == 1);
  CHECK(snap[1].second.cut.lowb == doctest::Approx(6.0));
  CHECK(t.last_fcuts(s, make_uid<Phase>(5)).empty());
  ApertureFeasibilityCuts fc;
  fc.last_cuts = snap;
  REQUIRE(fc.last_cut(9) != nullptr);
  CHECK(fc.last_cut(9)->streak == 1);
  CHECK(fc.last_cut(7) == nullptr);
  t.reset();
  CHECK(t.last_fcuts(s, ph).empty());
}

TEST_CASE("ApertureDropTracker - infeasible_repeats counter")  // NOLINT
{
  ApertureDropTracker t;
  const auto s = make_uid<Scene>(1);
  const auto p = make_uid<Phase>(4);
  CHECK(t.infeasible_repeats(s, p, 9) == 0);
  CHECK(t.infeasible_repeats(s, p).empty());

  const std::vector<ApertureDrop> cut {
      {.aperture_uid = 9, .infeasible = true, .feasibility_cut = true},
  };
  const std::vector<ApertureDrop> dropped {
      {.aperture_uid = 9, .infeasible = true, .fcut_fallback = true},
  };
  const std::vector<ApertureDrop> failed {
      {.aperture_uid = 9, .infeasible = false},
  };

  SUBCASE("cut and dropped infeasibilities both count, from 0")
  {
    (void)t.record(s, p, IterationIndex {0}, 4, cut);
    CHECK(t.infeasible_repeats(s, p, 9) == 1);
    (void)t.record(s, p, IterationIndex {1}, 4, dropped);
    CHECK(t.infeasible_repeats(s, p, 9) == 2);
    // Same iteration again (re-forward cycle): counted again.
    (void)t.record(s, p, IterationIndex {1}, 4, cut);
    CHECK(t.infeasible_repeats(s, p, 9) == 3);
  }
  SUBCASE("a time-out / abandoned solve proves nothing: not counted")
  {
    (void)t.record(s, p, IterationIndex {0}, 4, failed);
    CHECK(t.infeasible_repeats(s, p, 9) == 0);
  }
  SUBCASE("per (scene, phase, aperture), snapshot per cell")
  {
    (void)t.record(s, p, IterationIndex {0}, 4, cut);
    const std::vector<ApertureDrop> other {
        {.aperture_uid = 2, .infeasible = true, .feasibility_cut = true},
    };
    (void)t.record(s, p, IterationIndex {0}, 4, other);
    (void)t.record(s, p, IterationIndex {1}, 4, other);
    (void)t.record(make_uid<Scene>(2), p, IterationIndex {0}, 4, cut);
    (void)t.record(s, make_uid<Phase>(5), IterationIndex {0}, 4, cut);
    CHECK(t.infeasible_repeats(s, p, 9) == 1);
    CHECK(t.infeasible_repeats(s, p, 2) == 2);
    CHECK(t.infeasible_repeats(make_uid<Scene>(2), p, 9) == 1);
    const auto snap = t.infeasible_repeats(s, p);
    REQUIRE(snap.size() == 2);
    CHECK(snap[0] == std::pair<Uid, int> {2, 2});
    CHECK(snap[1] == std::pair<Uid, int> {9, 1});
  }
  SUBCASE("reset forgets the counters")
  {
    (void)t.record(s, p, IterationIndex {0}, 4, cut);
    t.reset();
    CHECK(t.infeasible_repeats(s, p, 9) == 0);
    CHECK(t.infeasible_repeats(s, p).empty());
  }
  SUBCASE("relaxed cuts and capped drops are counted per iteration")
  {
    const std::vector<ApertureDrop> mix {
        {.aperture_uid = 1,
         .infeasible = true,
         .feasibility_cut = true,
         .fcut_relaxed = true},
        {.aperture_uid = 2,
         .infeasible = true,
         .fcut_fallback = true,
         .relax_capped = true},
        {.aperture_uid = 3, .infeasible = true, .feasibility_cut = true},
    };
    (void)t.record(s, p, IterationIndex {3}, 10, mix);
    const auto c = t.iteration_counts(IterationIndex {3});
    CHECK(c.solves == 10);
    CHECK(c.fcuts == 2);
    CHECK(c.fcuts_relaxed == 1);
    CHECK(c.relax_capped == 1);
    CHECK(c.dropped() == 1);
    const auto sum = t.summary();
    CHECK(sum.fcuts_relaxed == 1);
    CHECK(sum.relax_capped == 1);
    ApertureSummary total;
    total.accumulate(sum);
    total.accumulate(sum);
    CHECK(total.fcuts_relaxed == 2);
    CHECK(total.relax_capped == 2);
  }
}

// ─── 3. The builder with a margin ──────────────────────────────────────────

namespace
{

constexpr double kRelaxEps = 1e-8;

[[nodiscard]] StateVariable relax_state_var(ColIndex source_col)
{
  return StateVariable {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      source_col,
      /*var_scale=*/1.0,
      LpContext {},
  };
}

/// vfin = y + f − g, g ≥ 30, vfin ≥ 50, y pinned at the trial: feasible
/// iff y ≥ 80 − f.  With f = 10 the exact cut is y ≥ 70.
struct RelaxAperture
{
  static constexpr ColIndex source {99};

  LinearInterface li {};
  ColIndex y {unknown_index};
  StateVariable svar {relax_state_var(source)};
  std::vector<StateVarLink> links {};

  RelaxAperture(double inflow, double trial)
  {
    y = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    const auto f = li.add_col(SparseCol {
        .lowb = inflow,
        .uppb = inflow,
    });
    const auto g = li.add_col(SparseCol {
        .lowb = 30.0,
        .uppb = 1000.0,
        .cost = 1.0,
    });
    const auto vfin = li.add_col(SparseCol {
        .lowb = 50.0,
        .uppb = 1000.0,
    });
    SparseRow balance;
    balance[vfin] = 1.0;
    balance[y] = -1.0;
    balance[f] = -1.0;
    balance[g] = 1.0;
    balance.lowb = 0.0;
    balance.uppb = 0.0;
    (void)li.add_row(balance);  // NOLINT
    li.set_col(y, 150.0);
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    li.set_col(y, trial);
    svar.set_col_sol(trial);
    links = {
        {
            .source_col = source,
            .dependent_col = y,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial,
            .source_low = 0.0,
            .source_upp = 200.0,
            .state_var = &svar,
        },
    };
  }
};

/// The state threshold the cut imposes: lowb / π.
[[nodiscard]] double relax_threshold(const SparseRow& cut)
{
  const double pi = cut.cmap.at(RelaxAperture::source);
  return cut.lowb / pi;
}

}  // namespace

TEST_CASE(  // NOLINT
    "try_build_aperture_feasibility_cut - margin only on a repeated cut")
{
  RelaxAperture fx {/*inflow=*/10.0, /*trial=*/40.0};

  const auto plain = try_build_aperture_feasibility_cut(
      fx.li, fx.links, 1.0, SolverOptions {}, kRelaxEps);
  REQUIRE(plain.has_value());
  const auto& p = *plain;
  CHECK(relax_threshold(p) == doctest::Approx(70.0));

  const auto build =
      [&](const ApertureFcutRelax& relax, ApertureFcutRelaxOut& out)
  {
    return try_build_aperture_feasibility_cut(
        fx.li, fx.links, 1.0, SolverOptions {}, kRelaxEps, relax, &out);
  };

  SUBCASE("eps = 0 gives exactly the default cut, margin 0, no base")
  {
    for (const int k : {0, 3, 50}) {
      ApertureFcutRelaxOut out {.margin = -1.0};
      const auto off = build(
          ApertureFcutRelax {
              .eps = 0.0,
              .previous = &p,
              .previous_streak = k,
          },
          out);
      REQUIRE(off.has_value());
      const auto& o = *off;
      CHECK(o.lowb == p.lowb);
      CHECK(o.cmap.at(RelaxAperture::source)
            == p.cmap.at(RelaxAperture::source));
      CHECK(out.margin == 0.0);
      CHECK_FALSE(out.same);
      CHECK_FALSE(out.base.has_value());
    }
  }
  SUBCASE("first cut of the aperture (no previous): not relaxed, k = 0")
  {
    ApertureFcutRelaxOut out;
    const auto c = build(ApertureFcutRelax {.eps = 1e-3}, out);
    REQUIRE(c.has_value());
    CHECK(c->lowb == p.lowb);
    CHECK(out.margin == 0.0);
    CHECK_FALSE(out.same);
    CHECK(out.streak == 0);
    REQUIRE(out.base.has_value());
    CHECK((out.base && out.base->lowb == p.lowb));
  }
  SUBCASE("same cut: k-th repeat adds k·eps·|r|, never the repair again")
  {
    const double eps = 1e-2;
    double prev = relax_threshold(p);
    for (int prev_streak = 0; prev_streak <= 4; ++prev_streak) {
      CAPTURE(prev_streak);
      ApertureFcutRelaxOut out;
      const auto rk = build(
          ApertureFcutRelax {
              .eps = eps,
              .previous = &p,
              .previous_streak = prev_streak,
          },
          out);
      REQUIRE(rk.has_value());
      const auto& c = *rk;
      const int k = prev_streak + 1;
      CHECK(out.same);
      CHECK(out.streak == k);
      const double pi = c.cmap.at(RelaxAperture::source);
      // Same direction as the plain cut, rhs raised by the margin.
      CHECK(pi == doctest::Approx(p.cmap.at(RelaxAperture::source)));
      CHECK(c.lowb == doctest::Approx(p.lowb + out.margin));
      // The rhs of the plain cut already holds the repair of the trial
      // (40 -> 70, i.e. 30·π): only the eps step is added, so the
      // threshold is 70·(1 + k·eps), not 70 + 30 + k·eps·70.
      CHECK(out.margin == doctest::Approx(k * eps * std::abs(p.lowb)));
      CHECK(relax_threshold(c) == doctest::Approx(70.0 * (1.0 + (k * eps))));
      // The stored base is the UN-margined row.
      REQUIRE(out.base.has_value());
      CHECK((out.base && out.base->lowb == doctest::Approx(p.lowb)));
      CHECK(relax_threshold(c) > prev - 1e-9);
      prev = relax_threshold(c);
      // Outward: still cuts off the trial, never admits a state the
      // plain cut removes.
      CHECK(relax_threshold(c) >= relax_threshold(p));
      CHECK(40.0 * pi < c.lowb);
    }
  }
  SUBCASE("changed cut above the tolerance: new cut, not relaxed, k = 0")
  {
    auto other = p;
    other.lowb *= 1.5;  // rhs differs by 1/3 relative
    ApertureFcutRelaxOut out;
    const auto c = build(
        ApertureFcutRelax {
            .eps = 1e-2,
            .previous = &other,
            .previous_streak = 7,
            .same_tol = 1e-6,
        },
        out);
    REQUIRE(c.has_value());
    CHECK_FALSE(out.same);
    CHECK(out.streak == 0);
    CHECK(out.margin == 0.0);
    CHECK(c->lowb == doctest::Approx(p.lowb));
  }
  SUBCASE("repeat tolerance boundary")
  {
    auto other = p;
    other.lowb *= (1.0 + 1e-3);
    const double d = aperture_fcut_distance(other, p);
    REQUIRE(d > 0.0);
    ApertureFcutRelaxOut at;
    const auto c_at = build(
        ApertureFcutRelax {
            .eps = 1e-2,
            .previous = &other,
            .same_tol = d,
        },
        at);
    REQUIRE(c_at.has_value());
    CHECK(at.same);
    CHECK(at.margin > 0.0);
    ApertureFcutRelaxOut below;
    const auto c_below = build(
        ApertureFcutRelax {
            .eps = 1e-2,
            .previous = &other,
            .same_tol = d * (1.0 - 1e-6),
        },
        below);
    REQUIRE(c_below.has_value());
    CHECK_FALSE(below.same);
    CHECK(below.margin == 0.0);
  }
}

TEST_CASE(  // NOLINT
    "build_aperture_elastic_value_cut - valid under-estimator of Q")
{
  // Q(y) = 30 (g at its floor) for y >= 70, +inf below.  At the
  // infeasible trial y = 40 the elastic value with slack price p is
  // V = 30 + 30p and dV/dy = -p, so the cut is α + p·x >= 30 + 70p.
  RelaxAperture fx {/*inflow=*/10.0, /*trial=*/40.0};
  constexpr ColIndex alpha {98};
  for (const double p : {1.0, 5.0, 50.0}) {
    CAPTURE(p);
    const auto cut = build_aperture_elastic_value_cut(
        fx.li, fx.links, alpha, p, SolverOptions {}, kRelaxEps);
    REQUIRE(cut.has_value());
    const SparseRow c = cut.value_or(SparseRow {});
    CHECK(c.get_coeff(alpha) == doctest::Approx(1.0));
    CHECK(c.get_coeff(RelaxAperture::source) == doctest::Approx(p));
    CHECK(c.lowb == doctest::Approx(30.0 + (70.0 * p)));
    // Validity: at every feasible state the implied α bound <= Q = 30.
    for (const double x : {70.0, 80.0, 150.0, 200.0}) {
      const double implied = c.lowb - (c.get_coeff(RelaxAperture::source) * x);
      CHECK(implied <= 30.0 + 1e-6);
    }
    // Tight at the boundary of the feasible set.
    CHECK(c.lowb - (p * 70.0) == doctest::Approx(30.0));
  }
  SUBCASE("the trial's own LP is untouched")
  {
    CHECK(fx.li.get_col_low()[fx.y] == doctest::Approx(40.0));
    CHECK(fx.li.get_col_upp()[fx.y] == doctest::Approx(40.0));
  }
}

TEST_CASE("ApertureDropTracker - valued failures and stale cuts")  // NOLINT
{
  ApertureDropTracker t;
  const auto s = make_uid<Scene>(1);
  const auto ph = make_uid<Phase>(2);
  const IterationIndex it {0};
  const std::vector<ApertureDrop> drops {
      {.aperture_uid = 4, .infeasible = true, .valued_elastic = true},
      {.aperture_uid = 5, .infeasible = false, .valued_stale = true},
      {.aperture_uid = 6, .infeasible = true},
  };
  (void)t.record(s, ph, it, 10, drops);
  const auto c = t.iteration_counts(it);
  CHECK(c.valued_elastic == 1);
  CHECK(c.valued_stale == 1);
  // Only the unvalued aperture is a drop.
  CHECK(t.drops_in_iteration(it) == 1);
  CHECK(c.infeasible == 1);
  CHECK(c.failed == 0);
  // A valued proven infeasibility still advances the repeat counter.
  CHECK(t.infeasible_repeats(s, ph, 4) == 1);
  CHECK(t.infeasible_repeats(s, ph, 5) == 0);
  CHECK(t.infeasible_repeats(s, ph, 6) == 1);
  const auto sum = t.summary();
  CHECK(sum.valued_elastic == 1);
  CHECK(sum.valued_stale == 1);

  CHECK(t.last_value_cuts(s, ph).empty());
  t.record_last_value_cut(s, ph, 7, relax_test_cut({1.0}, 3.0));
  t.record_last_value_cut(s, ph, 7, relax_test_cut({1.0}, 4.0));
  t.record_last_value_cut(s, make_uid<Phase>(3), 7, relax_test_cut({1.0}, 9.0));
  const auto snap = t.last_value_cuts(s, ph);
  REQUIRE(snap.size() == 1);
  CHECK(snap[0].first == 7);
  CHECK(snap[0].second.lowb == doctest::Approx(4.0));
  ApertureDropCutPolicy pol;
  CHECK_FALSE(pol.values_failures());
  pol.failure_value = ApertureFailureValue::stale;
  CHECK(pol.values_failures());
  pol.stale_cuts = snap;
  REQUIRE(pol.stale_cut(7) != nullptr);
  CHECK(pol.stale_cut(7)->lowb == doctest::Approx(4.0));
  CHECK(pol.stale_cut(8) == nullptr);
  t.reset();
  CHECK(t.last_value_cuts(s, ph).empty());
}

// ─── 4. The convergence gate ───────────────────────────────────────────────

namespace
{

[[nodiscard]] SDDPIterationResult relax_gap_iter(int dropped,
                                                 int fcuts,
                                                 int solves)
{
  SDDPIterationResult ir;
  ir.lower_bound = 100.0;
  ir.upper_bound = 100.0;
  ir.gap = 0.0;
  ir.apertures_dropped = dropped;
  ir.aperture_fcuts = fcuts;
  ir.aperture_solves = solves;
  return ir;
}

[[nodiscard]] SDDPOptions relax_gap_opts(double tolerance)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.0;  // stationarity off: the gap test decides
  o.convergence_tol = 1e-4;
  o.aperture_drop_tolerance = tolerance;
  return o;
}

[[nodiscard]] ConvergenceCheck relax_gate(const SDDPIterationResult& ir,
                                          const SDDPOptions& o)
{
  return evaluate_convergence_check(
      ir, IterationIndex {5}, IterationIndex {0}, o, 5, 0);
}

}  // namespace

TEST_CASE("evaluate_convergence_check - aperture_drop_tolerance")  // NOLINT
{
  SUBCASE("default 0: any dropped or cut aperture blocks the stop")
  {
    const SDDPOptions def;
    CHECK(def.aperture_drop_tolerance == 0.0);
    for (const auto& [d, f] : {std::pair {1, 0}, std::pair {0, 1}}) {
      const auto c =
          relax_gate(relax_gap_iter(d, f, 100000), relax_gap_opts(0));
      CHECK(c.gap_ok);
      CHECK_FALSE(c.apertures_ok);
      CHECK_FALSE(c.apertures_tolerated);
      CHECK_FALSE(c.converged());
      CHECK(c.apertures_blocked());
    }
    const auto clean =
        relax_gate(relax_gap_iter(0, 0, 1000), relax_gap_opts(0));
    CHECK(clean.converged());
    CHECK_FALSE(clean.apertures_tolerated);
  }
  SUBCASE("0.1 %: accepted at the boundary, refused one above")
  {
    const auto at =
        relax_gate(relax_gap_iter(1, 0, 1000), relax_gap_opts(1e-3));
    CHECK(at.converged());
    CHECK(at.apertures_tolerated);
    CHECK(at.apertures_infeasible == 1);
    CHECK(at.apertures_infeasible_fraction == doctest::Approx(1e-3));
    CHECK_FALSE(at.apertures_blocked());

    const auto above =
        relax_gate(relax_gap_iter(2, 0, 1000), relax_gap_opts(1e-3));
    CHECK_FALSE(above.converged());
    CHECK(above.apertures_blocked());
    CHECK_FALSE(above.apertures_tolerated);
  }
  SUBCASE("cut apertures count with the dropped ones")
  {
    const auto both =
        relax_gate(relax_gap_iter(1, 1, 1000), relax_gap_opts(1e-3));
    CHECK(both.apertures_infeasible == 2);
    CHECK_FALSE(both.converged());
    const auto wide =
        relax_gate(relax_gap_iter(1, 1, 1000), relax_gap_opts(2e-3));
    CHECK(wide.converged());
  }
  SUBCASE("the tolerance never makes an unconverged gap converge")
  {
    auto ir = relax_gap_iter(0, 0, 1000);
    ir.lower_bound = 50.0;
    ir.gap = 0.5;
    const auto c = relax_gate(ir, relax_gap_opts(1.0));
    CHECK_FALSE(c.converged());
    CHECK(c.apertures_ok);
  }
  SUBCASE("no aperture solve recorded: a drop count still blocks")
  {
    const auto c = relax_gate(relax_gap_iter(1, 0, 0), relax_gap_opts(0.5));
    CHECK_FALSE(c.converged());
  }
}

namespace
{

/// An iteration whose bounds have stalled (flat UB and LB, 5 % gap: no
/// gap criterion), with the given aperture counts.
[[nodiscard]] SDDPIterationResult relax_stalled_iter(int dropped,
                                                     int fcuts,
                                                     int solves)
{
  auto ir = relax_gap_iter(dropped, fcuts, solves);
  ir.lower_bound = 95.0;
  ir.gap = 0.05;
  ir.gap_change = 0.0;
  ir.lb_change = 0.0;
  ir.ub_best_change = 0.0;
  return ir;
}

[[nodiscard]] SDDPOptions relax_stationary_opts(bool with_fcuts,
                                                double tolerance = 0.0)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.aperture_drop_tolerance = tolerance;
  o.stationary_stop_with_fcuts = with_fcuts;
  return o;
}

}  // namespace

TEST_CASE("stationary stop with aperture feasibility cuts")  // NOLINT
{
  REQUIRE(SDDPOptions {}.stationary_stop_with_fcuts);
  REQUIRE(SDDPOptions {}.stationarity_enabled());

  SUBCASE("fcuts only: stops, the old rule refuses")
  {
    const auto ir = relax_stalled_iter(0, 6, 1000);
    const auto c = relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/true));
    CHECK(c.stationary_ok);
    CHECK_FALSE(c.apertures_ok);
    CHECK(c.stationary_apertures_ok);
    CHECK(c.converged());
    CHECK(c.stationary_past_fcuts());
    CHECK_FALSE(c.apertures_blocked());
    CHECK(convergence_stop(c, /*ci_applies=*/false, /*ci_ok=*/false)
          == ConvergenceStop::stationary);

    const auto old =
        relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/false));
    CHECK(old.stationary_ok);
    CHECK_FALSE(old.stationary_apertures_ok);
    CHECK_FALSE(old.converged());
    CHECK(old.apertures_blocked());
    CHECK_FALSE(old.stationary_past_fcuts());
    CHECK(convergence_stop(old, /*ci_applies=*/false, /*ci_ok=*/false)
          == ConvergenceStop::none);
  }
  SUBCASE("every aperture cut still stops")
  {
    CHECK(relax_gate(relax_stalled_iter(0, 1000, 1000),
                     relax_stationary_opts(/*with_fcuts=*/true))
              .converged());
  }
  SUBCASE("dropped only and dropped + cut: refused by both rules")
  {
    for (const bool rule : {true, false}) {
      for (const int fcuts : {0, 6}) {
        CAPTURE(rule);
        CAPTURE(fcuts);
        const auto c = relax_gate(relax_stalled_iter(1, fcuts, 1000),
                                  relax_stationary_opts(rule));
        CHECK(c.stationary_ok);
        CHECK_FALSE(c.converged());
        CHECK(c.apertures_blocked());
        CHECK_FALSE(c.stationary_past_fcuts());
      }
    }
  }
  SUBCASE("aperture_drop_tolerance counts the drops only")
  {
    // 1 dropped of 1000 is within 0.1 %; 1 + 6 is not.
    const auto ir = relax_stalled_iter(1, 6, 1000);
    const auto c =
        relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/true, 1e-3));
    CHECK(c.converged());
    CHECK(c.stationary_past_fcuts());
    CHECK_FALSE(c.apertures_tolerated);
    CHECK_FALSE(
        relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/false, 1e-3))
            .converged());
    CHECK_FALSE(relax_gate(relax_stalled_iter(2, 0, 1000),
                           relax_stationary_opts(/*with_fcuts=*/true, 1e-3))
                    .converged());
    // Within the tolerance together: accepted by it, as before.
    const auto tol =
        relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/true, 7e-3));
    CHECK(tol.converged());
    CHECK(tol.apertures_tolerated);
    CHECK_FALSE(tol.stationary_past_fcuts());
  }
  SUBCASE("no fcuts, no drops: plain stationary stop")
  {
    const auto c = relax_gate(relax_stalled_iter(0, 0, 1000),
                              relax_stationary_opts(/*with_fcuts=*/true));
    CHECK(c.converged());
    CHECK_FALSE(c.stationary_past_fcuts());
  }
  SUBCASE("a moving bound never stops, fcuts or not")
  {
    auto ir = relax_stalled_iter(0, 6, 1000);
    ir.gap_change = 0.1;
    const auto c = relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/true));
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.apertures_blocked());
  }
  SUBCASE("min_iterations still applies")
  {
    auto o = relax_stationary_opts(/*with_fcuts=*/true);
    o.min_iterations = 10;
    const auto c = relax_gate(relax_stalled_iter(0, 6, 1000), o);
    CHECK(c.stationary_ok);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stationary_past_fcuts());
  }
  SUBCASE("gap criterion: fcuts keep blocking")
  {
    auto o = relax_gap_opts(0.0);
    REQUIRE(o.stationary_stop_with_fcuts);
    const auto c = relax_gate(relax_gap_iter(0, 6, 1000), o);
    CHECK(c.gap_ok);
    CHECK_FALSE(c.converged());
    CHECK(c.apertures_blocked());
    // Async per-scene gap test: same gate.
    const auto scene = evaluate_scene_gap_check(
        0.0, IterationIndex {5}, IterationIndex {0}, o, 0, 6, 1000);
    CHECK(scene.gap_ok);
    CHECK_FALSE(scene.converged());
    CHECK(scene.apertures_blocked());
  }
  SUBCASE("stateless LB = UB: fcuts keep blocking")
  {
    const auto o = relax_stationary_opts(/*with_fcuts=*/true);
    auto ir = relax_gap_iter(0, 6, 1000);
    ir.gap_change = 1.0;  // nothing stalled
    const auto c = evaluate_convergence_check(ir,
                                              IterationIndex {5},
                                              IterationIndex {0},
                                              o,
                                              5,
                                              0,
                                              0,
                                              /*stateless=*/true);
    CHECK(c.stateless_gap_ok);
    CHECK_FALSE(c.converged());
  }
  SUBCASE("statistical CI: fcuts keep blocking")
  {
    auto o = relax_stationary_opts(/*with_fcuts=*/true);
    o.convergence_mode = ConvergenceMode::statistical;
    o.convergence_confidence = 0.95;
    auto ir = relax_stalled_iter(0, 6, 1000);
    ir.gap_change = 0.1;  // not stationary: the CI test alone
    CHECK_FALSE(statistical_ci_applies(relax_gate(ir, o), o, 2));
    ir.aperture_fcuts = 0;
    CHECK(statistical_ci_applies(relax_gate(ir, o), o, 2));
  }
  SUBCASE("sampled forward pass: same gate, the CI veto stays")
  {
    const auto sampled_check =
        [](const SDDPIterationResult& ir, bool rule, bool ci_ok)
    {
      const SampledStationaryInputs in {
          .window_mean_gap = 0.05,
          .ci_required = true,
          .ci_ok = ci_ok,
      };
      return evaluate_convergence_check(ir,
                                        IterationIndex {5},
                                        IterationIndex {0},
                                        relax_stationary_opts(rule),
                                        5,
                                        0,
                                        0,
                                        /*stateless=*/false,
                                        &in);
    };
    CHECK(
        sampled_check(relax_stalled_iter(0, 6, 1000), true, true).converged());
    CHECK_FALSE(
        sampled_check(relax_stalled_iter(0, 6, 1000), false, true).converged());
    CHECK_FALSE(
        sampled_check(relax_stalled_iter(1, 6, 1000), true, true).converged());
    const auto veto =
        sampled_check(relax_stalled_iter(0, 6, 1000), true, false);
    CHECK(veto.ci_vetoed);
    CHECK_FALSE(veto.converged());
  }
  SUBCASE("nested mean-CVaR: same gate")
  {
    for (const bool rule : {true, false}) {
      auto o = relax_stationary_opts(rule);
      o.risk_measure = RiskMeasure::cvar;
      o.cvar_weight = 0.5;
      const auto c = relax_gate(relax_stalled_iter(0, 6, 1000), o);
      CHECK(c.stationary_ok);
      CHECK(c.converged() == rule);
    }
  }
  SUBCASE("LB above UB never blocks the stop")
  {
    auto ir = relax_stalled_iter(0, 6, 1000);
    ir.lower_bound = 120.0;
    ir.gap = -0.2;
    CHECK(
        relax_gate(ir, relax_stationary_opts(/*with_fcuts=*/true)).converged());
  }
  SUBCASE("the result records the stop past the cuts")
  {
    auto ir = relax_stalled_iter(0, 6, 1000);
    const auto o = relax_stationary_opts(/*with_fcuts=*/true);
    const auto c = relax_gate(ir, o);
    apply_convergence_stop(
        ir,
        c,
        convergence_stop(c, /*ci_applies=*/false, /*ci_ok=*/false),
        o.stationary_bound);
    CHECK(ir.converged);
    CHECK(ir.stationary_converged);
    CHECK(ir.stationary_with_fcuts);
    CHECK(ir.stalled_bound == StationaryBound::ub_lb);
  }
}

TEST_CASE("SddpOptions - stationary_stop_with_fcuts plumbing")  // NOLINT
{
  const auto off = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"stationary_stop_with_fcuts": false})"});
  CHECK_FALSE(off.stationary_stop_with_fcuts.value_or(true));
  const auto back = daw::json::from_json<SddpOptions>(daw::json::to_json(off));
  CHECK_FALSE(back.stationary_stop_with_fcuts.value_or(true));
  const auto none = daw::json::from_json<SddpOptions>(std::string_view {"{}"});
  CHECK_FALSE(none.stationary_stop_with_fcuts.has_value());

  SddpOptions base;
  base.stationary_stop_with_fcuts = false;
  base.merge(SddpOptions {});
  CHECK_FALSE(base.stationary_stop_with_fcuts.value_or(true));
  SddpOptions overlay;
  overlay.stationary_stop_with_fcuts = true;
  base.merge(std::move(overlay));
  CHECK(base.stationary_stop_with_fcuts.value_or(false));

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  CHECK(PlanningOptionsLP {planning.options}.sddp_stationary_stop_with_fcuts());
  planning.options.sddp_options.stationary_stop_with_fcuts = false;
  CHECK_FALSE(
      PlanningOptionsLP {planning.options}.sddp_stationary_stop_with_fcuts());
}

// ─── 5. Options and the failure dump ───────────────────────────────────────

TEST_CASE(
    "SddpOptions - aperture_fcut_eps / max_repeats / tolerance")  // NOLINT
{
  SUBCASE("JSON")
  {
    const auto opts = daw::json::from_json<SddpOptions>(std::string_view {
        R"({"aperture_fcut_eps": 1e-6, "aperture_fcut_max_repeats": 4,
            "aperture_fcut_repeat_tol": 1e-4, "aperture_fcut_dump_after": 34,
            "aperture_drop_tolerance": 0.001})"});
    CHECK(opts.aperture_fcut_repeat_tol.value_or(-1.0)
          == doctest::Approx(1e-4));
    CHECK(opts.aperture_fcut_dump_after.value_or(-9) == 34);
    const auto fv = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_failure_value": "elastic"})"});
    CHECK(
        fv.aperture_failure_value.value_or(ApertureFailureValue::drop_weighting)
        == ApertureFailureValue::elastic);
    CHECK(daw::json::to_json(fv).contains(
        R"("aperture_failure_value":"elastic")"));
    CHECK(opts.aperture_fcut_eps.value_or(-1.0) == doctest::Approx(1e-6));
    CHECK(opts.aperture_fcut_max_repeats.value_or(-9) == 4);
    CHECK(opts.aperture_drop_tolerance.value_or(-1.0)
          == doctest::Approx(0.001));
    const auto none =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(none.aperture_fcut_eps.has_value());
    CHECK_FALSE(none.aperture_fcut_max_repeats.has_value());
    CHECK_FALSE(none.aperture_drop_tolerance.has_value());
    // Round trip.
    const auto text = daw::json::to_json(opts);
    const auto back = daw::json::from_json<SddpOptions>(text);
    CHECK(back.aperture_fcut_max_repeats.value_or(-9) == 4);
    CHECK(back.aperture_fcut_dump_after.value_or(-9) == 34);
    CHECK(back.aperture_fcut_repeat_tol.value_or(-1.0)
          == doctest::Approx(1e-4));
    CHECK_FALSE(none.aperture_fcut_repeat_tol.has_value());
    CHECK_FALSE(none.aperture_fcut_dump_after.has_value());
    CHECK(back.aperture_drop_tolerance.value_or(-1.0)
          == doctest::Approx(0.001));
  }
  SUBCASE("merge: the overlay wins, unset keeps the base")
  {
    SddpOptions base;
    base.aperture_fcut_eps = 1e-6;
    base.aperture_fcut_max_repeats = 3;
    SddpOptions overlay;
    overlay.aperture_drop_tolerance = 0.002;
    overlay.aperture_fcut_max_repeats = -1;
    base.merge(std::move(overlay));
    CHECK(base.aperture_fcut_eps.value_or(0.0) == doctest::Approx(1e-6));
    CHECK(base.aperture_fcut_max_repeats.value_or(0) == -1);
    CHECK(base.aperture_drop_tolerance.value_or(0.0) == doctest::Approx(0.002));
  }
  SUBCASE("defaults: off, auto, strict")
  {
    const SDDPOptions rt;
    CHECK(rt.aperture_fcut_eps == 0.0);
    CHECK(rt.aperture_fcut_max_repeats == -1);
    CHECK(rt.aperture_fcut_repeat_tol == doctest::Approx(1e-4));
    CHECK(rt.aperture_fcut_dump_after == -1);
    CHECK(rt.aperture_failure_value == ApertureFailureValue::wettest);
    CHECK(rt.aperture_drop_tolerance == 0.0);
    {
      const PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
      CHECK(plp.options().sddp_aperture_fcut_eps() == 0.0);
      CHECK(plp.options().sddp_aperture_fcut_max_repeats() == -1);
      CHECK(plp.options().sddp_aperture_fcut_repeat_tol()
            == doctest::Approx(1e-4));
      CHECK(plp.options().sddp_aperture_fcut_dump_after() == -1);
      CHECK(plp.options().sddp_aperture_drop_tolerance() == 0.0);
    }
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_fcut_eps = 1e-5;
    planning.options.sddp_options.aperture_fcut_max_repeats = 2;
    planning.options.sddp_options.aperture_fcut_repeat_tol = 1e-3;
    planning.options.sddp_options.aperture_fcut_dump_after = 17;
    planning.options.sddp_options.aperture_drop_tolerance = 0.01;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_fcut_eps() == doctest::Approx(1e-5));
    CHECK(plp.options().sddp_aperture_fcut_max_repeats() == 2);
    CHECK(plp.options().sddp_aperture_fcut_repeat_tol()
          == doctest::Approx(1e-3));
    CHECK(plp.options().sddp_aperture_fcut_dump_after() == 17);
    CHECK(plp.options().sddp_aperture_drop_tolerance()
          == doctest::Approx(0.01));
  }
}

namespace
{

namespace fs = std::filesystem;

/// x ≥ 2 with x ≤ 1: an infeasible one-column LP to dump.
auto relax_dump_lp() -> LinearInterface
{
  LinearProblem lp("relax_dump");
  const auto ctx = make_block_context(
      make_uid<Scenario>(0), make_uid<Stage>(0), make_uid<Block>(0));
  const auto x = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 1.0,
      .class_name = "Reservoir",
      .variable_name = "efin",
      .variable_uid = Uid {1},
      .context = ctx,
  });
  const auto row = lp.add_row(SparseRow {
      .lowb = 2.0,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "need",
      .variable_uid = Uid {1},
      .context = ctx,
  });
  lp.set_coeff(row, x, 1.0);
  const auto flat =
      lp.flatten(make_lp_matrix_options(/*enable_names=*/true, std::nullopt));
  LinearInterface li;
  li.load_flat(flat);
  return li;
}

struct RelaxRoomGuard
{
  RelaxRoomGuard()
  {
    sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
        .available_bytes = std::uint64_t {1} << 50U,
        .capacity_bytes = std::uint64_t {1} << 50U,
    });
  }
  RelaxRoomGuard(const RelaxRoomGuard&) = delete;
  RelaxRoomGuard& operator=(const RelaxRoomGuard&) = delete;
  RelaxRoomGuard(RelaxRoomGuard&&) = delete;
  RelaxRoomGuard& operator=(RelaxRoomGuard&&) = delete;
  ~RelaxRoomGuard() { sddp_dump_detail::set_disk_space_override(std::nullopt); }
};

}  // namespace

TEST_CASE(  // NOLINT
    "SddpDumpWriter - dropped apertures keep their own dump budget")
{
  const RelaxRoomGuard room;
  const auto dir = test::unique_test_dir("relax_dump");
  auto li = relax_dump_lp();
  SddpDumpWriter w;
  w.configure({
      .log_directory = dir,
      .aperture_mode = ApertureFailureDump::all,
      .max_dumps = 2,
  });
  // Five cut infeasible apertures first (they used to eat the budget) ...
  for (int a = 0; a < 5; ++a) {
    (void)w.dump_aperture_failure(li,
                                  ApertureFailureRecord {
                                      .kind = "infeasible",
                                      .iteration = 1,
                                      .aperture = a,
                                  });
  }
  CHECK(w.aperture_dumps() == 2);
  // ... and the dropped ones are still saved, with their trial state.
  const auto d1 =
      w.dump_aperture_failure(li,
                              ApertureFailureRecord {
                                  .kind = "infeasible_no_fcut",
                                  .iteration = 9,
                                  .scene = 30,
                                  .phase = 186,
                                  .aperture = 26,
                                  .fcut_failure = "numerically degenerate cut",
                                  .trial_state = {{
                                      .name = "Reservoir.efin",
                                      .uid = 7,
                                      .value = 123.5,
                                      .low = 10.0,
                                      .upp = 900.0,
                                  }},
                                  .infeasible_repeats = 3,
                              });
  REQUIRE(d1.has_value());
  CHECK(w.aperture_dumps() == 3);
  (void)w.dump_aperture_failure(
      li, ApertureFailureRecord {.kind = "timed_out", .aperture = 27});
  CHECK(w.aperture_dumps() == 4);
  // Its own cap holds too.
  CHECK_FALSE(
      w.dump_aperture_failure(
           li, ApertureFailureRecord {.kind = "abandoned", .aperture = 28})
          .has_value());
  CHECK(w.aperture_dumps() == 4);

  const auto side = dir / "aperture_failures" / "i9_s30_p186_a26.json";
  REQUIRE(fs::exists(side));
  const auto text = test::fi_slurp(side);
  CHECK(text.contains("\"kind\":\"infeasible_no_fcut\""));
  CHECK(text.contains("\"trial_state\":["));
  CHECK(text.contains("\"Reservoir.efin\""));
  CHECK(text.contains("123.5"));
  CHECK(text.contains("\"infeasible_repeats\":3"));
  fs::remove_all(dir);
}

// ─── 6. SDDP on the hard-efin 4-aperture fixture ───────────────────────────

namespace
{

struct RelaxRun
{
  std::vector<SDDPIterationResult> results;
  ApertureSummary summary {};
  std::vector<double> afcut_rhs {};
  /// Σ over the (scene, phase, aperture) triples with k > 0 of the cap.
  int cap_budget {};
  int max_repeat {};
  /// Triples with a stored last cut (`aperture_fcut_eps > 0`).
  int cut_triples {};
  /// `infeasible_repeats` of every aperture-failure sidecar written.
  std::vector<int> dumped_repeats {};
};

auto run_relax(const std::string& solver,
               ApertureInfeasibilityMode mode,
               int max_iterations,
               const std::function<void(SDDPOptions&)>& edit = {}) -> RelaxRun
{
  // The dumps this driver counts are skipped when the TMPDIR volume is
  // short of room (`dump_disk_has_room`): pin ample space so the result
  // does not depend on the host's free disk.
  const RelaxRoomGuard room;
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = max_iterations;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.aperture_infeasibility = mode;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  const auto log_dir = test::unique_test_dir("relax_run");
  o.log_directory = log_dir.string();
  if (edit) {
    edit(o);
  }
  const int max_repeats = o.aperture_fcut_max_repeats;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  RelaxRun run {
      .results = std::move(*results),
      .summary = sddp.aperture_drop_tracker().summary(),
  };
  const auto& tracker = sddp.aperture_drop_tracker();
  for (const auto& sc : plp.simulation().scenes()) {
    for (const auto& ph : plp.simulation().phases()) {
      for (const auto& [ap, k] : tracker.infeasible_repeats(sc.uid(), ph.uid()))
      {
        // Explicit caps only (the auto cap depends on the link count).
        run.cap_budget += aperture_fcut_repeat_cap(max_repeats, 0);
        run.max_repeat = std::max(run.max_repeat, k);
      }
      run.cut_triples +=
          static_cast<int>(tracker.last_fcuts(sc.uid(), ph.uid()).size());
    }
  }
  const auto failures = log_dir / "aperture_failures";
  if (fs::exists(failures)) {
    for (const auto& e : fs::directory_iterator(failures)) {
      if (e.path().extension() != ".json") {
        continue;
      }
      const auto text = test::fi_slurp(e.path());
      constexpr std::string_view key {"\"infeasible_repeats\":"};
      if (const auto pos = text.find(key); pos != std::string::npos) {
        run.dumped_repeats.push_back(std::stoi(text.substr(pos + key.size())));
      }
    }
  }
  fs::remove_all(log_dir);
  for (const auto& sc : sddp.stored_cuts()) {
    if (sc.type == CutType::Feasibility && sc.extra >= sddp_afcut_extra_base) {
      run.afcut_rhs.push_back(sc.rhs);
    }
  }
  std::ranges::sort(run.afcut_rhs);
  return run;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_fcut_eps off by default (identical run)")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto def =
      run_relax(solver, ApertureInfeasibilityMode::feasibility_cut, 12);
  const auto off = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             12,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 0.0;
                               o.aperture_fcut_max_repeats = 0;  // ignored
                               o.aperture_drop_tolerance = 0.0;
                             });
  REQUIRE(def.results.size() == off.results.size());
  for (std::size_t i = 0; i < def.results.size(); ++i) {
    CAPTURE(i);
    // Two scenes solve in parallel: same trajectory up to row order.
    CHECK(def.results[i].lower_bound
          == doctest::Approx(off.results[i].lower_bound).epsilon(1e-9));
    CHECK(def.results[i].upper_bound
          == doctest::Approx(off.results[i].upper_bound).epsilon(1e-9));
    CHECK(def.results[i].aperture_fcuts == off.results[i].aperture_fcuts);
    CHECK(def.results[i].apertures_dropped == off.results[i].apertures_dropped);
    CHECK(def.results[i].aperture_solves == off.results[i].aperture_solves);
  }
  // A final forward-only (converged) iteration has no backward pass.
  CHECK(std::ranges::any_of(
      def.results, [](const auto& r) { return r.aperture_solves > 0; }));
  REQUIRE(def.afcut_rhs.size() == off.afcut_rhs.size());
  for (std::size_t i = 0; i < def.afcut_rhs.size(); ++i) {
    CHECK(def.afcut_rhs[i] == doctest::Approx(off.afcut_rhs[i]).epsilon(1e-9));
  }
  CHECK(def.summary.fcuts > 0);
  CHECK(def.summary.fcuts_relaxed == 0);
  CHECK(def.summary.relax_capped == 0);
  CHECK(def.cut_triples == 0);  // no last-cut bookkeeping when off
  CHECK(def.dumped_repeats.empty());  // no repeat dumps when off
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_fcut_eps relaxes repeated cuts, capped per "
    "aperture")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  SUBCASE("auto cap = 2·(state variables), default repeat tolerance")
  {
    const auto r =
        run_relax(solver,
                  ApertureInfeasibilityMode::feasibility_cut,
                  20,
                  [](SDDPOptions& o) { o.aperture_fcut_eps = 1e-4; });
    MESSAGE("relax auto: fcuts=",
            r.summary.fcuts,
            " relaxed=",
            r.summary.fcuts_relaxed,
            " capped=",
            r.summary.relax_capped,
            " max k=",
            r.max_repeat);
    CHECK(r.summary.fcuts > 0);
    // Only repeats are relaxed: the first cut of every triple is not.
    CHECK(r.summary.fcuts_relaxed <= r.summary.fcuts);
    CHECK(r.cut_triples > 0);
    CHECK(std::isfinite(r.results.back().lower_bound));
    // Repeat dumps start at T = floor(N/2) + 1 >= 2 (N >= 2 links: two
    // reservoirs); never before.
    for (const int n : r.dumped_repeats) {
      CHECK(n >= 2);
    }
  }
  SUBCASE("huge repeat tolerance: every cut after a triple's first relaxed")
  {
    const auto r = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             12,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 1e-4;
                               o.aperture_fcut_repeat_tol = 1e9;
                             });
    CHECK(r.summary.fcuts > 0);
    MESSAGE("relax huge tol: fcuts=",
            r.summary.fcuts,
            " relaxed=",
            r.summary.fcuts_relaxed,
            " triples=",
            r.cut_triples);
    CHECK(r.summary.fcuts_relaxed <= r.summary.fcuts);
    CHECK(r.summary.fcuts_relaxed >= r.summary.fcuts - r.cut_triples);
  }
  SUBCASE("explicit dump threshold 1, cap 2: dumps only at repeats 1..2")
  {
    const auto r = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             12,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 1e-4;
                               o.aperture_fcut_dump_after = 1;
                               o.aperture_fcut_max_repeats = 2;
                               o.aperture_failure_dump_max = 1000;
                             });
    CHECK_FALSE(r.dumped_repeats.empty());
    for (const int n : r.dumped_repeats) {
      CHECK(n >= 1);
      CHECK(n <= 2);
    }
  }
  SUBCASE("dump threshold 0: no repeat dumps")
  {
    const auto r = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             8,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 1e-4;
                               o.aperture_fcut_dump_after = 0;
                             });
    CHECK(r.dumped_repeats.empty());
  }
  SUBCASE("cap 0: never cut, every capped aperture valued elastic")
  {
    // Past the cap no feasibility cut can recover the aperture
    // (`sddp_aperture_unrecoverable`): it takes its real-cost elastic
    // value cut at full probability whatever `aperture_failure_value`
    // says (e35924095c), so it is not a drop.
    const auto r = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             8,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 1e-4;
                               o.aperture_fcut_max_repeats = 0;
                             });
    CHECK(r.summary.fcuts == 0);
    CHECK(r.afcut_rhs.empty());
    CHECK(r.summary.relax_capped > 0);
    CHECK(r.summary.relax_capped >= r.summary.fcut_fallbacks);
    CHECK(r.summary.valued_elastic > 0);
    // Each capped aperture is valued, or dropped only when its elastic
    // solve fails.
    CHECK(r.summary.valued_elastic + r.summary.infeasible
          >= r.summary.relax_capped);
  }
  SUBCASE("explicit cap 1: one cut per aperture")
  {
    const auto r = run_relax(solver,
                             ApertureInfeasibilityMode::feasibility_cut,
                             12,
                             [](SDDPOptions& o)
                             {
                               o.aperture_fcut_eps = 1e-4;
                               o.aperture_fcut_max_repeats = 1;
                             });
    CHECK(r.summary.fcuts > 0);
    CHECK(r.summary.fcuts <= r.cap_budget);
  }
  SUBCASE("re-forward mode terminates with relaxed cuts")
  {
    const auto r =
        run_relax(solver,
                  ApertureInfeasibilityMode::feasibility_cut_reforward,
                  6,
                  [](SDDPOptions& o)
                  {
                    o.aperture_fcut_eps = 1e-4;
                    o.aperture_fcut_max_repeats = 2;
                  });
    CHECK(r.summary.fcuts_relaxed <= r.summary.fcuts);
    CHECK(r.summary.fcuts <= r.cap_budget);
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_drop_tolerance never stops later than strict")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto strict = run_relax(solver, ApertureInfeasibilityMode::drop, 15);
  const auto loose =
      run_relax(solver,
                ApertureInfeasibilityMode::drop,
                15,
                [](SDDPOptions& o) { o.aperture_drop_tolerance = 1.0; });
  CHECK(loose.results.size() <= strict.results.size());
  // A final forward-only (converged) iteration has no backward pass.
  CHECK(std::ranges::any_of(
      strict.results, [](const auto& r) { return r.aperture_solves > 0; }));
  for (const auto& r : strict.results) {
    if (r.converged) {
      CHECK(r.apertures_dropped == 0);
      CHECK(r.aperture_fcuts == 0);
    }
  }
  for (const auto& r : loose.results) {
    CHECK(r.apertures_dropped + r.aperture_fcuts <= r.aperture_solves);
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_failure_value elastic / stale / drop_weighting")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto base = run_relax(solver, ApertureInfeasibilityMode::drop, 8);
  SUBCASE("explicit drop_weighting = the pinned base (identical run)")
  {
    const auto dw = run_relax(
        solver,
        ApertureInfeasibilityMode::drop,
        8,
        [](SDDPOptions& o)
        { o.aperture_failure_value = ApertureFailureValue::drop_weighting; });
    REQUIRE(dw.results.size() == base.results.size());
    for (std::size_t i = 0; i < dw.results.size(); ++i) {
      CAPTURE(i);
      CHECK(dw.results[i].lower_bound
            == doctest::Approx(base.results[i].lower_bound).epsilon(1e-9));
      CHECK(dw.results[i].apertures_dropped
            == base.results[i].apertures_dropped);
    }
    CHECK(dw.summary.valued_elastic == 0);
    CHECK(dw.summary.valued_stale == 0);
  }
  SUBCASE("elastic: failed apertures kept at full probability")
  {
    const auto el = run_relax(
        solver,
        ApertureInfeasibilityMode::drop,
        8,
        [](SDDPOptions& o)
        { o.aperture_failure_value = ApertureFailureValue::elastic; });
    MESSAGE("elastic: valued=",
            el.summary.valued_elastic,
            " stale=",
            el.summary.valued_stale,
            " dropped=",
            el.summary.infeasible + el.summary.failed,
            " (base dropped=",
            base.summary.infeasible + base.summary.failed,
            ")");
    CHECK(base.summary.infeasible > 0);  // the fixture does fail
    CHECK(el.summary.valued_elastic > 0);
    // Only the last fallback counts as dropped.
    CHECK(el.summary.infeasible + el.summary.failed
          < base.summary.infeasible + base.summary.failed);
    for (const auto& r : el.results) {
      CHECK(std::isfinite(r.lower_bound));
    }
    // Validity: the elastic values under-estimate Q, so the lower bound
    // never exceeds the converged upper bound of the same run.
    const auto& last = el.results.back();
    MESSAGE("elastic LB=",
            last.lower_bound,
            " UB=",
            last.upper_bound,
            " | drop_weighting LB=",
            base.results.back().lower_bound,
            " UB=",
            base.results.back().upper_bound);
    if (last.converged) {
      CHECK(last.lower_bound
            <= last.upper_bound + (1e-6 * std::abs(last.upper_bound)) + 1e-6);
    }
  }
  SUBCASE("stale: only stale values, finite bounds")
  {
    const auto st =
        run_relax(solver,
                  ApertureInfeasibilityMode::drop,
                  8,
                  [](SDDPOptions& o)
                  { o.aperture_failure_value = ApertureFailureValue::stale; });
    CHECK(st.summary.valued_elastic == 0);
    MESSAGE("stale: valued=", st.summary.valued_stale);
    for (const auto& r : st.results) {
      CHECK(std::isfinite(r.lower_bound));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_failure_value elastic: fcut first, valued at "
    "the give-up cap, never dropped")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  // Hard-efin fixture: apertures stay infeasible over the iterations.
  // Cap 1: each (scene, phase, aperture) gets ONE feasibility cut, then
  // gives up.
  const auto with = [](ApertureFailureValue fv, double eps)
  {
    return [fv, eps](SDDPOptions& o)
    {
      o.aperture_failure_value = fv;
      o.aperture_fcut_eps = eps;
      o.aperture_fcut_max_repeats = 1;
    };
  };
  const auto el = run_relax(solver,
                            ApertureInfeasibilityMode::feasibility_cut,
                            12,
                            with(ApertureFailureValue::elastic, 1e-4));
  MESSAGE("elastic cap 1: fcuts=",
          el.summary.fcuts,
          " capped=",
          el.summary.relax_capped,
          " valued=",
          el.summary.valued_elastic,
          " stale=",
          el.summary.valued_stale,
          " dropped=",
          el.summary.infeasible + el.summary.failed);

  SUBCASE("elastic: fcuts on the earlier attempts, valued past the cap")
  {
    // The earlier attempts emit feasibility cuts on phase s-1 ...
    CHECK(el.summary.fcuts > 0);
    CHECK(el.summary.fcuts <= el.cap_budget);
    CHECK(el.afcut_rhs.size() == static_cast<std::size_t>(el.summary.fcuts));
    // ... the first iteration with an infeasibility cuts, never values.
    REQUIRE(el.summary.first.has_value());
    CHECK((el.summary.first && el.summary.first->valued_elastic == 0));
    // Give-up at the cap, valued elastic: not dropped.
    CHECK(el.summary.relax_capped > 0);
    CHECK(el.summary.valued_elastic > 0);
    CHECK(el.summary.valued_elastic + el.summary.valued_stale
          >= el.summary.relax_capped);
    CHECK(el.summary.infeasible + el.summary.failed == 0);
    for (const auto& r : el.results) {
      CHECK(std::isfinite(r.lower_bound));
      CHECK(r.apertures_dropped == 0);
      // No aperture is both cut and valued (no double count).
      CHECK(r.aperture_fcuts + r.apertures_dropped <= r.aperture_solves);
    }
    const auto& last = el.results.back();
    if (last.converged) {
      CHECK(last.lower_bound
            <= last.upper_bound + (1e-6 * std::abs(last.upper_bound)) + 1e-6);
    }
  }
  SUBCASE("drop_weighting, eps > 0: valued elastic past the same cap")
  {
    // Unrecoverable past the cap: the real-cost elastic value cut
    // replaces the drop under every `aperture_failure_value`
    // (e35924095c); only the stale source stays unused.
    const auto dw = run_relax(solver,
                              ApertureInfeasibilityMode::feasibility_cut,
                              12,
                              with(ApertureFailureValue::drop_weighting, 1e-4));
    CHECK(dw.summary.fcuts > 0);
    CHECK(dw.summary.relax_capped > 0);
    CHECK(dw.summary.valued_elastic > 0);
    CHECK(dw.summary.valued_stale == 0);
    CHECK(dw.summary.valued_elastic + dw.summary.infeasible
          >= dw.summary.relax_capped);
  }
  SUBCASE("drop_weighting, eps = 0: the cap stays ignored (legacy)")
  {
    const auto dw0 = run_relax(solver,
                               ApertureInfeasibilityMode::feasibility_cut,
                               12,
                               with(ApertureFailureValue::drop_weighting, 0.0));
    CHECK(dw0.summary.relax_capped == 0);
    CHECK(dw0.summary.valued_elastic == 0);
    CHECK(dw0.summary.fcuts > 0);
  }
  SUBCASE("elastic in the re-forward mode: never dropped")
  {
    const auto rf =
        run_relax(solver,
                  ApertureInfeasibilityMode::feasibility_cut_reforward,
                  6,
                  with(ApertureFailureValue::elastic, 1e-4));
    CHECK(rf.summary.fcuts > 0);
    CHECK(rf.summary.fcuts <= rf.cap_budget);
    CHECK(rf.summary.infeasible + rf.summary.failed == 0);
    for (const auto& r : rf.results) {
      CHECK(std::isfinite(r.lower_bound));
    }
  }
  SUBCASE("elastic with a soft window: the switch to fcuts still happens")
  {
    const auto sw = run_relax(solver,
                              ApertureInfeasibilityMode::feasibility_cut,
                              12,
                              [](SDDPOptions& o)
                              {
                                o.aperture_failure_value =
                                    ApertureFailureValue::elastic;
                                o.aperture_fcut_after_drops = 1;
                              });
    CHECK(sw.summary.valued_elastic > 0);
    CHECK(sw.summary.switched_to_hard > 0);
    CHECK(sw.summary.fcuts > 0);
    CHECK(sw.summary.infeasible + sw.summary.failed == 0);
  }
}
