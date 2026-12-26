// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_forward_warm_guard.cpp
 * @brief     Warm SDDP forward pass: barrier + crossover once, then a dual
 *            simplex off the saved basis, with a per-cell slow-warm guard
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Default since 2026-12-18: `forward_param_profile = warm`, so a forward
 * solve that gets a seed basis (`basis_cross_mode` warm /
 * backward_to_forward / full_cross) is a dual simplex off it, and the
 * first forward solve of each cell (no seed yet) stays cold (barrier +
 * crossover).  `forward_warm_fallback_ratio` (off by default since
 * 2026-12-19: it decides on wall seconds, so a run with it on is not
 * reproducible bit for bit) makes a cell whose warm solves were twice in
 * a row slower than ratio x its cold solve solve its next forward cold.  Tiers:
 *   1. the pure guard helpers (`forward_warm_guard_note`, ...);
 *   2. defaults and option plumbing (struct, conf, JSON, --set, merge);
 *   3. the basis extension for appended cut rows (slack basic);
 *   4. small SDDP runs (HiGHS when available): seeds are read by default,
 *      survive a low_memory reload, the guard trips with a tiny ratio and
 *      stays silent when off, and the bounds match the cold forward.
 */

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basis.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// ── 1. Pure guard helpers ───────────────────────────────────────────────

TEST_CASE("forward_warm_guard: a cold solve records the reference")  // NOLINT
{
  ForwardWarmGuard g;
  CHECK(g.cold_solve_s < 0.0);
  CHECK(forward_warm_guard_allows_seed(g));

  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/false, 1.5, 2.0));
  CHECK(g.cold_solve_s == doctest::Approx(1.5));
  CHECK(g.slow_warm_streak == 0);
  CHECK_FALSE(g.force_cold_next);
  CHECK(g.forced_cold_count == 0);
  CHECK(forward_warm_guard_allows_seed(g));
}

TEST_CASE("forward_warm_guard: one slow warm solve never trips")  // NOLINT
{
  ForwardWarmGuard g;
  std::ignore = forward_warm_guard_note(g, /*warm=*/false, 1.0, 2.0);
  // Slower than 2 x cold, but only once.
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 5.0, 2.0));
  CHECK(g.slow_warm_streak == 1);
  CHECK(forward_warm_guard_allows_seed(g));
  // A fast warm solve resets the streak.
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 0.2, 2.0));
  CHECK(g.slow_warm_streak == 0);
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 5.0, 2.0));
  CHECK(g.slow_warm_streak == 1);
  CHECK(forward_warm_guard_allows_seed(g));
}

TEST_CASE(  // NOLINT
    "forward_warm_guard: two slow warm solves in a row force a cold one")
{
  ForwardWarmGuard g;
  std::ignore = forward_warm_guard_note(g, /*warm=*/false, 1.0, 2.0);
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 2.5, 2.0));
  CHECK(forward_warm_guard_note(g, /*warm=*/true, 3.0, 2.0));
  CHECK(g.force_cold_next);
  CHECK(g.slow_warm_streak == 0);
  CHECK_FALSE(forward_warm_guard_allows_seed(g));

  // The forced cold solve: counted, re-arms the seed, new reference.
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/false, 0.8, 2.0));
  CHECK(g.forced_cold_count == 1);
  CHECK_FALSE(g.force_cold_next);
  CHECK(g.cold_solve_s == doctest::Approx(0.8));
  CHECK(forward_warm_guard_allows_seed(g));

  // The ratio is strict: exactly ratio x cold is not slow.
  CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 1.6, 2.0));
  CHECK(g.slow_warm_streak == 0);
}

TEST_CASE("forward_warm_guard: off, or no cold reference yet")  // NOLINT
{
  SUBCASE("ratio <= 0 is off but still records the cold reference")
  {
    for (const double ratio : {0.0, -1.0}) {
      ForwardWarmGuard g;
      std::ignore = forward_warm_guard_note(g, /*warm=*/false, 1.0, ratio);
      CHECK(g.cold_solve_s == doctest::Approx(1.0));
      for (int i = 0; i < 5; ++i) {
        CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 100.0, ratio));
      }
      CHECK(g.slow_warm_streak == 0);
      CHECK(forward_warm_guard_allows_seed(g));
    }
  }

  SUBCASE("warm solves before any cold one never trip")
  {
    ForwardWarmGuard g;
    for (int i = 0; i < 5; ++i) {
      CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 100.0, 2.0));
    }
    CHECK(forward_warm_guard_allows_seed(g));
  }

  SUBCASE("a zero-time cold reference does not divide the world")
  {
    ForwardWarmGuard g;
    std::ignore = forward_warm_guard_note(g, /*warm=*/false, 0.0, 2.0);
    CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 1.0, 2.0));
    CHECK_FALSE(forward_warm_guard_note(g, /*warm=*/true, 1.0, 2.0));
    CHECK(forward_warm_guard_allows_seed(g));
  }
}

TEST_CASE("forward_warm_guard: patience constant")  // NOLINT
{
  static_assert(kForwardWarmGuardPatience == 2);
  ForwardWarmGuard g;
  std::ignore = forward_warm_guard_note(g, /*warm=*/false, 1.0, 1.5);
  int trips = 0;
  for (int i = 0; i < 6; ++i) {
    trips += forward_warm_guard_note(g, /*warm=*/true, 10.0, 1.5) ? 1 : 0;
    if (g.force_cold_next) {
      std::ignore = forward_warm_guard_note(g, /*warm=*/false, 1.0, 1.5);
    }
  }
  // Six slow warm solves, a cold one after every second: three trips.
  CHECK(trips == 3);
  CHECK(g.forced_cold_count == 3);
}

// ── 2. Defaults and plumbing ────────────────────────────────────────────

TEST_CASE("warm forward defaults: struct, conf and the seed rules")  // NOLINT
{
  const SDDPOptions opts;
  CHECK(opts.forward_param_profile == ForwardParamProfile::warm);
  // Off by default: the guard times wall seconds, which would make two
  // runs of one case differ (test_sddp_run_determinism.cpp).
  CHECK(opts.forward_warm_fallback_ratio == doctest::Approx(0.0));

  // Under the defaults a barrier pass with a forward-seeding mode reads
  // the seed: no #1108 warning.
  SolverOptions barrier;
  barrier.algorithm = LPAlgo::barrier;
  CHECK_FALSE(forward_seeds_ignored(BasisCrossMode::full_cross,
                                    barrier,
                                    opts.forward_param_profile,
                                    opts.algorithm_switch_iteration));
  const auto seeded =
      seeded_forward_options(barrier, opts.forward_param_profile);
  CHECK(seeded.algorithm == LPAlgo::dual);
  CHECK(seeded.advanced_basis);
  CHECK_FALSE(seeded.presolve);
  CHECK(forward_seed_usable(seeded));

  // The unseeded first solve keeps the pass method (barrier): the
  // forward crossover rule asks for a vertex because the basis is
  // captured.
  const auto fwd = resolve_forward_solver_options(barrier,
                                                  /*explicit_options=*/false,
                                                  /*duals_feed_cuts=*/false,
                                                  BasisCrossMode::full_cross,
                                                  /*simulation_pass=*/false);
  CHECK(fwd.algorithm == LPAlgo::barrier);
  CHECK(fwd.crossover == CrossoverMode::automatic);
}

TEST_CASE("forward_warm_fallback_ratio plumbing")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"sddp_options":{)"
                        R"("forward_warm_fallback_ratio":3.5}}})"});
  CHECK(planning.options.sddp_options.forward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(3.5));
  const PlanningOptionsLP lp_opts {planning.options};
  CHECK(lp_opts.sddp_forward_warm_fallback_ratio() == doctest::Approx(3.5));

  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  const PlanningOptionsLP def_opts {defaults.options};
  CHECK(def_opts.sddp_forward_warm_fallback_ratio() == doctest::Approx(0.0));
  CHECK(def_opts.sddp_forward_param_profile() == ForwardParamProfile::warm);

  REQUIRE(apply_set_options(defaults,
                            {
                                "sddp_options.forward_warm_fallback_ratio=2",
                                "sddp_options.forward_param_profile=main",
                            }));
  CHECK(defaults.options.sddp_options.forward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(2.0));
  CHECK(defaults.options.sddp_options.forward_param_profile
        == ForwardParamProfile::main);

  // merge: a later value wins, an unset one keeps the earlier.
  SddpOptions base;
  base.forward_warm_fallback_ratio = 4.0;
  SddpOptions unset;
  base.merge(std::move(unset));
  CHECK(base.forward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(4.0));
  SddpOptions later;
  later.forward_warm_fallback_ratio = 1.25;
  base.merge(std::move(later));
  CHECK(base.forward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(1.25));
}

// ── 3. Appended cut rows extend the saved basis with basic slacks ──────

TEST_CASE(
    "saved forward basis + new cut rows: slack-basic extension")  // NOLINT
{
  Basis b;
  b.col_status = {
      BasisStatus::basic,
      BasisStatus::at_lower,
      BasisStatus::at_upper,
  };
  b.row_status = {
      BasisStatus::at_lower,
      BasisStatus::basic,
  };
  // Two cuts were appended since the capture.
  reconcile_basis(b, 3, 4);
  REQUIRE(b.num_rows() == 4);
  CHECK(b.row_status[2] == BasisStatus::basic);
  CHECK(b.row_status[3] == BasisStatus::basic);
  // The structural part is untouched; the basis stays square.
  CHECK(b.col_status[0] == BasisStatus::basic);
  CHECK(b.col_status[2] == BasisStatus::at_upper);
  const auto n_basic = std::ranges::count(b.col_status, BasisStatus::basic)
      + std::ranges::count(b.row_status, BasisStatus::basic);
  CHECK(static_cast<std::size_t>(n_basic) == b.num_rows());
}

// ── 4. Small SDDP runs ──────────────────────────────────────────────────

namespace
{

struct WarmFwdRun
{
  double lower_bound {0.0};
  double upper_bound {0.0};
  /// Sum over iterations of the forward "seeded N" of the summary line.
  std::uint64_t seeded {0};
  /// Sum over iterations of "seed unused by barrier N".
  std::uint64_t unused {0};
  /// Warm forward guard summary lines.
  int guard_lines {0};
};

[[nodiscard]] std::uint64_t warm_fwd_number_after(std::string_view line,
                                                  std::string_view key)
{
  const auto pos = line.find(key);
  if (pos == std::string_view::npos) {
    return 0;
  }
  const auto rest = line.substr(pos + key.size());
  std::uint64_t value = 0;
  std::ignore = std::from_chars(rest.data(), rest.data() + rest.size(), value);
  return value;
}

struct WarmFwdConfig
{
  ForwardParamProfile profile {ForwardParamProfile::warm};
  /// Wall-clock guard off, as by default: an armed one trips on a loaded
  /// host and changes the number of seeded solves.
  double ratio {0.0};
  LowMemoryMode low_memory {LowMemoryMode::off};
  int iterations {4};
};

[[nodiscard]] auto run_warm_fwd_sddp(const WarmFwdConfig& cfg) -> WarmFwdRun
{
  auto planning = make_5phase_reservoir_planning();
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (reg.has_solver("highs")) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = cfg.iterations;
  opts.min_iterations = cfg.iterations;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.basis_cross_mode = BasisCrossMode::full_cross;
  opts.forward_param_profile = cfg.profile;
  opts.forward_warm_fallback_ratio = cfg.ratio;
  opts.low_memory_mode = cfg.low_memory;
  SolverOptions barrier;
  barrier.algorithm = LPAlgo::barrier;
  opts.forward_solver_options = barrier;

  const gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  const auto res = sddp.solve();
  REQUIRE(res.has_value());
  REQUIRE_FALSE(res->empty());

  WarmFwdRun out;
  out.lower_bound = res->back().lower_bound;
  out.upper_bound = res->back().upper_bound;
  for (const auto& m : logs.messages()) {
    const auto fwd = m.find("forward solves ");
    if (fwd != std::string::npos) {
      const std::string_view tail = std::string_view {m}.substr(fwd);
      out.seeded += warm_fwd_number_after(tail, "(seeded ");
      out.unused += warm_fwd_number_after(tail, "seed unused by barrier ");
    }
    if (m.contains("warm forward guard:")) {
      ++out.guard_lines;
    }
  }
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP warm forward (default profile): seeds are read, bounds match the "
    "cold forward")
{
  const auto cold = run_warm_fwd_sddp({.profile = ForwardParamProfile::main});
  const auto warm = run_warm_fwd_sddp({.profile = ForwardParamProfile::warm});

  // Iteration 1 has no seed; iterations 2..4 seed every cell.
  CHECK(warm.seeded > 0);
  CHECK(warm.unused == 0);
  CHECK(cold.seeded == 0);
  CHECK(cold.unused > 0);

  // A seed basis never changes an optimum: same bounds.
  CHECK(warm.lower_bound == doctest::Approx(cold.lower_bound).epsilon(1e-6));
  CHECK(warm.upper_bound == doctest::Approx(cold.upper_bound).epsilon(1e-6));
  // Nothing on this small case is slow enough to trip the guard.
  CHECK(warm.guard_lines == 0);
}

TEST_CASE(  // NOLINT
    "SDDP warm forward survives a low_memory reload (seed held per cell)")
{
  const auto resident = run_warm_fwd_sddp({});
  const auto reloaded =
      run_warm_fwd_sddp({.low_memory = LowMemoryMode::compress});

  // The bases live in PhaseStateInfo, not on the released backend: the
  // reloaded LPs are seeded as often as the resident ones.
  CHECK(reloaded.seeded > 0);
  CHECK(reloaded.seeded == resident.seeded);
  CHECK(reloaded.lower_bound
        == doctest::Approx(resident.lower_bound).epsilon(1e-6));
  CHECK(reloaded.upper_bound
        == doctest::Approx(resident.upper_bound).epsilon(1e-6));
}

TEST_CASE(  // NOLINT
    "SDDP warm forward guard: a tiny ratio forces cold solves, 0 is off")
{
  // Armed, but no solve is 1e12 x slower than the cold one: never trips.
  const auto warm = run_warm_fwd_sddp({.ratio = 1e12, .iterations = 6});
  // Every warm solve is "slower" than 1e-12 x the cold one: each cell
  // trips after two warm solves and solves its next forward cold.
  const auto tripped = run_warm_fwd_sddp({.ratio = 1e-12, .iterations = 6});
  const auto off = run_warm_fwd_sddp({.ratio = 0.0, .iterations = 6});

  CHECK(tripped.guard_lines > 0);
  CHECK(tripped.seeded > 0);
  CHECK(tripped.seeded < warm.seeded);
  CHECK(off.guard_lines == 0);
  CHECK(off.seeded == warm.seeded);

  // Cold or warm, the optimum is the same.
  CHECK(tripped.lower_bound == doctest::Approx(warm.lower_bound).epsilon(1e-6));
  CHECK(tripped.upper_bound == doctest::Approx(warm.upper_bound).epsilon(1e-6));
}
