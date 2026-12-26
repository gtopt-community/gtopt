// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_backward_seed.cpp
 * @brief     Seed basis of the first solve of each backward aperture chain
 *            (`backward_seed_source`) and the backward warm guard
 *            (`backward_warm_fallback_ratio`)
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The apertures of a (scene, phase) cell are solved in series on one LP
 * clone; after the first solve the chain is warm.  The FIRST solve reads a
 * saved basis: the cell's forward basis of this iteration (`forward`), or
 * the previous iteration's first-aperture basis (`previous`; iteration 1
 * has none: barrier + primal crossover), or nothing (`none`).  `auto`
 * keeps the legacy rule.  Tiers:
 *   1. the pure helpers (`backward_seed_plan`, `select_backward_seed`,
 *      `aperture_warm_options`, `aperture_cold_anchor_options`,
 *      `backward_warm_guard_note`, the forward capture predicates);
 *   2. defaults and option plumbing (struct, conf, JSON, --set, merge);
 *   3. the first-aperture basis extended by later cut rows (slack basic);
 *   4. small SDDP runs on every basis-capable backend loaded (HiGHS,
 *      CPLEX): seed counts and first-solve methods per iteration, bounds
 *      equal to the unseeded run, a low_memory reload, the chunk modes and
 *      the guard.
 */

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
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
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// ── 1. Pure helpers ─────────────────────────────────────────────────────

TEST_CASE("backward_seed_plan: the auto rule")  // NOLINT
{
  constexpr auto src = BackwardSeedSource::automatic;

  SUBCASE("forward_to_backward / full_cross seed from the forward basis")
  {
    for (const auto mode :
         {BasisCrossMode::forward_to_backward, BasisCrossMode::full_cross})
    {
      for (const bool seed_basis : {false, true}) {
        const auto p =
            backward_seed_plan(src, mode, seed_basis, /*vertex_mode=*/true);
        CHECK(p.seed_from_forward);
        CHECK_FALSE(p.seed_from_previous);
        CHECK_FALSE(p.capture_first);
        CHECK(p.free_previous);
      }
    }
  }

  SUBCASE("other modes: aperture_seed_basis seeds from the previous basis")
  {
    for (const auto mode : {BasisCrossMode::off,
                            BasisCrossMode::warm,
                            BasisCrossMode::backward_to_forward})
    {
      const auto on = backward_seed_plan(
          src, mode, /*aperture_seed_basis=*/true, /*vertex_mode=*/true);
      CHECK_FALSE(on.seed_from_forward);
      CHECK(on.seed_from_previous);
      CHECK(on.capture_first);
      CHECK_FALSE(on.free_previous);

      // Nothing else asked for: the forward basis (default since
      // 2026-12-19; before, no seed).
      const auto off = backward_seed_plan(
          src, mode, /*aperture_seed_basis=*/false, /*vertex_mode=*/true);
      CHECK(off.seed_from_forward);
      CHECK_FALSE(off.seed_from_previous);
      CHECK_FALSE(off.capture_first);
      CHECK(off.free_previous);
    }
  }
}

TEST_CASE("backward_seed_plan: explicit sources ignore the mode")  // NOLINT
{
  for (const auto mode : {BasisCrossMode::off,
                          BasisCrossMode::warm,
                          BasisCrossMode::forward_to_backward,
                          BasisCrossMode::backward_to_forward,
                          BasisCrossMode::full_cross})
  {
    for (const bool seed_basis : {false, true}) {
      const auto fwd = backward_seed_plan(
          BackwardSeedSource::forward, mode, seed_basis, /*vertex_mode=*/true);
      CHECK(fwd.seed_from_forward);
      CHECK_FALSE(fwd.seed_from_previous);
      CHECK_FALSE(fwd.capture_first);
      CHECK(fwd.free_previous);

      const auto prev = backward_seed_plan(
          BackwardSeedSource::previous, mode, seed_basis, /*vertex_mode=*/true);
      CHECK_FALSE(prev.seed_from_forward);
      CHECK(prev.seed_from_previous);
      CHECK(prev.capture_first);
      CHECK_FALSE(prev.free_previous);

      const auto none = backward_seed_plan(
          BackwardSeedSource::none, mode, seed_basis, /*vertex_mode=*/true);
      CHECK_FALSE(none.seed_from_forward);
      CHECK_FALSE(none.seed_from_previous);
      CHECK_FALSE(none.capture_first);
      CHECK_FALSE(none.free_previous);
    }
  }
}

TEST_CASE("backward_seed_plan: reduced_cost has no basis")  // NOLINT
{
  for (const auto src : {BackwardSeedSource::automatic,
                         BackwardSeedSource::forward,
                         BackwardSeedSource::previous,
                         BackwardSeedSource::none})
  {
    const auto p = backward_seed_plan(src,
                                      BasisCrossMode::full_cross,
                                      /*aperture_seed_basis=*/true,
                                      /*vertex_mode=*/false);
    CHECK_FALSE(p.seed_from_forward);
    CHECK_FALSE(p.seed_from_previous);
    CHECK_FALSE(p.capture_first);
    CHECK_FALSE(p.free_previous);
  }
}

TEST_CASE("forward basis capture follows the backward seed source")  // NOLINT
{
  // Modes that capture anyway, vertex forward or not.
  for (const auto mode : {BasisCrossMode::warm,
                          BasisCrossMode::forward_to_backward,
                          BasisCrossMode::full_cross})
  {
    for (const bool sb : {false, true}) {
      for (const bool vertex : {false, true}) {
        CHECK(forward_basis_captured(
            mode, BackwardSeedSource::automatic, sb, vertex));
        CHECK(
            forward_basis_captured(mode, BackwardSeedSource::none, sb, vertex));
      }
    }
    for (const auto src : {BackwardSeedSource::automatic,
                           BackwardSeedSource::forward,
                           BackwardSeedSource::previous,
                           BackwardSeedSource::none})
    {
      CHECK(forward_capture_mode(mode, src) == mode);
    }
  }
  // Modes that do not capture.
  for (const auto mode :
       {BasisCrossMode::off, BasisCrossMode::backward_to_forward})
  {
    for (const bool sb : {false, true}) {
      for (const bool vertex : {false, true}) {
        CHECK_FALSE(forward_basis_captured(
            mode, BackwardSeedSource::previous, sb, vertex));
        CHECK_FALSE(
            forward_basis_captured(mode, BackwardSeedSource::none, sb, vertex));
        // Explicit `forward`: always, the forward crosses over for it.
        CHECK(forward_basis_captured(
            mode, BackwardSeedSource::forward, sb, vertex));
      }
    }
    CHECK(forward_capture_mode(mode, BackwardSeedSource::forward)
          == BasisCrossMode::forward_to_backward);
    // `auto`: only off a vertex forward, and never under
    // aperture_seed_basis (its plan seeds from `previous`) ...
    CHECK(forward_basis_captured(mode,
                                 BackwardSeedSource::automatic,
                                 /*aperture_seed_basis=*/false,
                                 /*forward_vertex=*/true));
    CHECK_FALSE(forward_basis_captured(mode,
                                       BackwardSeedSource::automatic,
                                       /*aperture_seed_basis=*/false,
                                       /*forward_vertex=*/false));
    CHECK_FALSE(forward_basis_captured(mode,
                                       BackwardSeedSource::automatic,
                                       /*aperture_seed_basis=*/true,
                                       /*forward_vertex=*/true));
    // ... and it never changes the forward crossover policy
    // (see test_warm_solver_params).
    for (const auto src : {BackwardSeedSource::automatic,
                           BackwardSeedSource::previous,
                           BackwardSeedSource::none})
    {
      CHECK(forward_capture_mode(mode, src) == mode);
    }
  }

  // The forward crossover rule: explicit `forward` asks for a vertex,
  // `auto` keeps the interior forward of an opted-out simulation vertex.
  SolverOptions barrier;
  barrier.algorithm = LPAlgo::barrier;
  const auto resolved = [&](BackwardSeedSource src, bool simulation)
  {
    return resolve_forward_solver_options(
        barrier,
        /*explicit_options=*/false,
        /*duals_feed_cuts=*/false,
        forward_capture_mode(BasisCrossMode::off, src),
        /*simulation_pass=*/simulation);
  };
  CHECK(resolved(BackwardSeedSource::automatic, false).crossover
        == CrossoverMode::none);
  CHECK(resolved(BackwardSeedSource::none, false).crossover
        == CrossoverMode::none);
  CHECK(resolved(BackwardSeedSource::forward, false).crossover
        == CrossoverMode::automatic);
  // Defaults: the simulation pass keeps the forward a vertex, so `auto`
  // seeds from it (the measured CPLEX backward speed-up).
  CHECK(resolved(BackwardSeedSource::automatic, true).crossover
        == CrossoverMode::automatic);
  CHECK(forward_crossover_reason(
            resolved(BackwardSeedSource::automatic, true),
            /*explicit_options=*/false,
            /*duals_feed_cuts=*/false,
            forward_capture_mode(BasisCrossMode::off,
                                 BackwardSeedSource::automatic),
            /*simulation_pass=*/true)
        == "forward crossover on: forward_crossover_with_simulation");
}

namespace
{
[[nodiscard]] Basis bs_basis(std::size_t ncols, std::size_t nrows)
{
  Basis b;
  b.col_status.assign(ncols, BasisStatus::at_lower);
  b.row_status.assign(nrows, BasisStatus::basic);
  return b;
}
}  // namespace

TEST_CASE("select_backward_seed: precedence, fallback and guard")  // NOLINT
{
  const auto fwd = bs_basis(3, 2);
  const auto prev = bs_basis(3, 4);
  const Basis empty;

  const BackwardSeedPlan from_fwd {
      .seed_from_forward = true,
      .free_previous = true,
  };
  const BackwardSeedPlan from_prev {
      .seed_from_previous = true,
      .capture_first = true,
  };
  const BackwardSeedPlan both {
      .seed_from_forward = true,
      .seed_from_previous = true,
  };

  CHECK(select_backward_seed(from_fwd, fwd, prev, true) == &fwd);
  CHECK(select_backward_seed(from_prev, fwd, prev, true) == &prev);
  // The forward basis wins when both are allowed; an empty one falls back.
  CHECK(select_backward_seed(both, fwd, prev, true) == &fwd);
  CHECK(select_backward_seed(both, empty, prev, true) == &prev);
  // Nothing captured yet (iteration 1 under `previous`): cold start.
  CHECK(select_backward_seed(from_prev, fwd, empty, true) == nullptr);
  CHECK(select_backward_seed(from_fwd, empty, prev, true) == nullptr);
  // No plan, or the guard forces a cold start.
  CHECK(select_backward_seed(BackwardSeedPlan {}, fwd, prev, true) == nullptr);
  CHECK(select_backward_seed(from_fwd, fwd, prev, false) == nullptr);
  CHECK(select_backward_seed(from_prev, fwd, prev, false) == nullptr);
}

TEST_CASE("aperture warm / cold-anchor solver options")  // NOLINT
{
  SolverOptions base;
  base.algorithm = LPAlgo::barrier;
  base.crossover = CrossoverMode::automatic;
  base.threads = 3;
  base.presolve = true;
  base.time_limit = 12.5;

  SUBCASE("warm: advanced basis, dual simplex, presolve as asked")
  {
    const auto off = aperture_warm_options(base, /*warm_presolve=*/false);
    CHECK(off.advanced_basis);
    CHECK(off.algorithm == LPAlgo::dual);
    CHECK_FALSE(off.presolve);
    CHECK_FALSE(off.force_barrier_crossover);
    // Everything else is the pass's.
    CHECK(off.threads == 3);
    CHECK(off.time_limit.value_or(-1.0) == doctest::Approx(12.5));

    const auto on = aperture_warm_options(base, /*warm_presolve=*/true);
    CHECK(on.presolve);
    CHECK(on.algorithm == LPAlgo::dual);
    CHECK(on.advanced_basis);
    // A warm re-solve reads the installed seed.
    CHECK(forward_seed_usable(on));
  }

  SUBCASE("cold anchor: barrier + primal crossover, forced over a .prm")
  {
    SolverOptions dual = base;
    dual.algorithm = LPAlgo::dual;
    const auto anchor = aperture_cold_anchor_options(dual);
    CHECK(anchor.algorithm == LPAlgo::barrier);
    CHECK(anchor.crossover == CrossoverMode::primal);
    CHECK(anchor.force_barrier_crossover);
    CHECK_FALSE(anchor.advanced_basis);
    CHECK(anchor.threads == 3);
    CHECK(anchor.presolve);
    // A barrier start never reads a basis.
    CHECK_FALSE(forward_seed_usable(anchor));
  }
}

TEST_CASE("backward_warm_guard_note: cold reference and fallback")  // NOLINT
{
  SUBCASE("own cold start records the reference")
  {
    ForwardWarmGuard g;
    CHECK_FALSE(backward_warm_guard_note(g, false, 2.0, 2.0, 0.5));
    CHECK(g.cold_solve_s == doctest::Approx(2.0));
    // Two slow seeded starts trip it.
    CHECK_FALSE(backward_warm_guard_note(g, true, 5.0, 2.0, 0.5));
    CHECK(backward_warm_guard_note(g, true, 5.0, 2.0, 0.5));
    CHECK_FALSE(forward_warm_guard_allows_seed(g));
    // The forced cold start resets the guard and counts.
    CHECK_FALSE(backward_warm_guard_note(g, false, 1.0, 2.0, 0.5));
    CHECK(forward_warm_guard_allows_seed(g));
    CHECK(g.forced_cold_count == 1);
    CHECK(g.cold_solve_s == doctest::Approx(1.0));
  }

  SUBCASE("always seeded: the cold forward solve stands in")
  {
    ForwardWarmGuard g;
    // Seeded from iteration 1 (forward basis): no own cold start.
    CHECK_FALSE(backward_warm_guard_note(g, true, 3.0, 2.0, 1.0));
    CHECK(g.cold_solve_s == doctest::Approx(1.0));
    CHECK(backward_warm_guard_note(g, true, 3.0, 2.0, 1.0));
    CHECK_FALSE(forward_warm_guard_allows_seed(g));
  }

  SUBCASE("fast seeded starts never trip")
  {
    ForwardWarmGuard g;
    for (int i = 0; i < 6; ++i) {
      CHECK_FALSE(backward_warm_guard_note(g, true, 0.5, 2.0, 1.0));
    }
    CHECK(forward_warm_guard_allows_seed(g));
  }

  SUBCASE("no reference at all, or ratio 0: off")
  {
    ForwardWarmGuard g;
    for (int i = 0; i < 4; ++i) {
      CHECK_FALSE(backward_warm_guard_note(g, true, 100.0, 2.0, -1.0));
    }
    ForwardWarmGuard h;
    for (int i = 0; i < 4; ++i) {
      CHECK_FALSE(backward_warm_guard_note(h, true, 100.0, 0.0, 1.0));
    }
    CHECK(forward_warm_guard_allows_seed(g));
    CHECK(forward_warm_guard_allows_seed(h));
  }

  SUBCASE("an own cold reference is not overwritten by the fallback")
  {
    ForwardWarmGuard g;
    std::ignore = backward_warm_guard_note(g, /*warm=*/false, 4.0, 2.0, 0.1);
    CHECK_FALSE(backward_warm_guard_note(g, true, 5.0, 2.0, 0.1));
    CHECK(g.cold_solve_s == doctest::Approx(4.0));
    CHECK(g.slow_warm_streak == 0);
  }
}

// ── 2. Defaults and plumbing ────────────────────────────────────────────

TEST_CASE("backward seed defaults: struct, conf, accessors")  // NOLINT
{
  const SDDPOptions opts;
  CHECK(opts.backward_seed_source == BackwardSeedSource::automatic);
  CHECK(opts.backward_warm_fallback_ratio == doctest::Approx(0.0));

  const PhaseStateInfo state;
  CHECK(state.backward_warm_guard.cold_solve_s < 0.0);
  CHECK(forward_warm_guard_allows_seed(state.backward_warm_guard));

  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  const PlanningOptionsLP def_opts {defaults.options};
  CHECK(def_opts.sddp_backward_seed_source() == BackwardSeedSource::automatic);
  CHECK(def_opts.sddp_backward_warm_fallback_ratio() == doctest::Approx(0.0));

  CHECK(enum_name(BackwardSeedSource::automatic) == "auto");
  CHECK(enum_name(BackwardSeedSource::forward) == "forward");
  CHECK(enum_name(BackwardSeedSource::previous) == "previous");
  CHECK(enum_name(BackwardSeedSource::none) == "none");
}

TEST_CASE(  // NOLINT
    "backward_seed_source / backward_warm_fallback_ratio plumbing")
{
  auto planning = gtopt::test_json::planning_from_json_strict(std::string_view {
      R"({"options":{"sddp_options":{"backward_seed_source":"previous",)"
      R"("backward_warm_fallback_ratio":1.75}}})"});
  CHECK(planning.options.sddp_options.backward_seed_source
        == BackwardSeedSource::previous);
  CHECK(
      planning.options.sddp_options.backward_warm_fallback_ratio.value_or(-1.0)
      == doctest::Approx(1.75));
  const PlanningOptionsLP lp_opts {planning.options};
  CHECK(lp_opts.sddp_backward_seed_source() == BackwardSeedSource::previous);
  CHECK(lp_opts.sddp_backward_warm_fallback_ratio() == doctest::Approx(1.75));

  // --set
  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  REQUIRE(apply_set_options(defaults,
                            {
                                "sddp_options.backward_seed_source=forward",
                                "sddp_options.backward_warm_fallback_ratio=2",
                            }));
  CHECK(defaults.options.sddp_options.backward_seed_source
        == BackwardSeedSource::forward);
  CHECK(
      defaults.options.sddp_options.backward_warm_fallback_ratio.value_or(-1.0)
      == doctest::Approx(2.0));

  // JSON round trip.
  SddpOptions rt_in;
  rt_in.backward_seed_source = BackwardSeedSource::none;
  rt_in.backward_warm_fallback_ratio = 3.0;
  const auto json = daw::json::to_json(rt_in);
  CHECK(json.contains(R"("backward_seed_source":"none")"));
  const auto rt = daw::json::from_json<SddpOptions>(std::string_view {json});
  CHECK(rt.backward_seed_source == BackwardSeedSource::none);
  CHECK(rt.backward_warm_fallback_ratio.value_or(-1.0) == doctest::Approx(3.0));

  // merge: a later value wins, an unset one keeps the earlier.
  SddpOptions base;
  base.backward_seed_source = BackwardSeedSource::previous;
  base.backward_warm_fallback_ratio = 4.0;
  SddpOptions unset;
  base.merge(std::move(unset));
  CHECK(base.backward_seed_source == BackwardSeedSource::previous);
  CHECK(base.backward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(4.0));
  SddpOptions later;
  later.backward_seed_source = BackwardSeedSource::forward;
  later.backward_warm_fallback_ratio = 1.5;
  base.merge(std::move(later));
  CHECK(base.backward_seed_source == BackwardSeedSource::forward);
  CHECK(base.backward_warm_fallback_ratio.value_or(-1.0)
        == doctest::Approx(1.5));
}

TEST_CASE("backward_seed_source: unknown name is rejected")  // NOLINT
{
  CHECK_THROWS(std::ignore = gtopt::test_json::planning_from_json_strict(
                   std::string_view {R"({"options":{"sddp_options":{)"
                                     R"("backward_seed_source":"best"}}})"}));
}

// ── 3. The first-aperture basis meets this iteration's cut rows ─────────

TEST_CASE(  // NOLINT
    "previous first-aperture basis + new cut rows: slack-basic extension")
{
  // Captured last iteration on an LP with 3 cut rows; this iteration's
  // backward pass appended 2 more before the chain starts.
  Basis b;
  b.col_status = {BasisStatus::basic, BasisStatus::at_upper};
  b.row_status = {
      BasisStatus::at_lower,
      BasisStatus::basic,
      BasisStatus::at_lower,
  };
  reconcile_basis(b, 2, 5);
  REQUIRE(b.num_rows() == 5);
  CHECK(b.row_status[3] == BasisStatus::basic);
  CHECK(b.row_status[4] == BasisStatus::basic);
  CHECK(b.row_status[0] == BasisStatus::at_lower);
  CHECK(b.col_status[1] == BasisStatus::at_upper);
}

// ── 4. Small SDDP runs ──────────────────────────────────────────────────

namespace
{

/// One iteration's "aperture chains" summary line.
struct BsChainLine
{
  std::uint64_t chains {0};
  std::uint64_t seeded {0};
  std::uint64_t rejected {0};
  std::uint64_t no_seed {0};
  std::uint64_t barrier {0};
  std::uint64_t simplex {0};
  std::uint64_t forward_seeded {0};
};

struct BsRun
{
  double lower_bound {0.0};
  double upper_bound {0.0};
  std::vector<BsChainLine> lines;  ///< per iteration, in order
  std::vector<double> lower_bounds;  ///< per iteration, in order
  int guard_lines {0};
  int iterations {0};
  bool converged {false};

  /// Highest lower bound of any iteration: never above the optimum.
  [[nodiscard]] double max_lower_bound() const noexcept
  {
    double v = -std::numeric_limits<double>::infinity();
    for (const auto lb : lower_bounds) {
      v = std::max(v, lb);
    }
    return v;
  }

  [[nodiscard]] std::uint64_t seeded_total() const noexcept
  {
    std::uint64_t n = 0;
    for (const auto& l : lines) {
      n += l.seeded;
    }
    return n;
  }
};

[[nodiscard]] std::uint64_t bs_number_after(std::string_view line,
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

struct BsConfig
{
  std::string solver;
  BackwardSeedSource source {BackwardSeedSource::automatic};
  BasisCrossMode mode {BasisCrossMode::off};
  double ratio {0.0};
  LowMemoryMode low_memory {LowMemoryMode::off};
  ApertureChunkMode chunk_mode {ApertureChunkMode::per_scene};
  int iterations {4};
  /// Run to a closed gap instead of a fixed iteration count.
  bool converge {false};
};

/// LB = UB of the soft-efin fixture at convergence, every backend and
/// aperture grouping (test_sddp_method.cpp).  A lower bound above it
/// means an invalid cut: a seeded solve that did not reach the optimum
/// of its LP.
constexpr double bs_fixture_optimum = 18220.0;

[[nodiscard]] auto run_bs_sddp(const BsConfig& cfg) -> BsRun
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = cfg.solver;
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  if (cfg.converge) {
    opts.max_iterations = 200;
    opts.convergence_tol = 1e-4;
  } else {
    opts.max_iterations = cfg.iterations;
    opts.min_iterations = cfg.iterations;
    opts.convergence_tol = 0.0;
  }
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.apertures = std::nullopt;  // per-phase aperture lists
  opts.aperture_solve_mode = ApertureSolveMode::warm;
  opts.aperture_chunk_mode = cfg.chunk_mode;
  if (cfg.chunk_mode == ApertureChunkMode::chunked) {
    opts.aperture_chunk_size = 2;
  }
  opts.basis_cross_mode = cfg.mode;
  opts.backward_seed_source = cfg.source;
  opts.backward_warm_fallback_ratio = cfg.ratio;
  opts.low_memory_mode = cfg.low_memory;
  // Vertex forward trial states: the same trajectory whatever the seed.
  opts.forward_crossover_with_simulation = true;

  const gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  const auto res = sddp.solve();
  REQUIRE(res.has_value());
  REQUIRE_FALSE(res->empty());

  BsRun out;
  out.lower_bound = res->back().lower_bound;
  out.upper_bound = res->back().upper_bound;
  out.converged = res->back().converged;
  out.iterations = static_cast<int>(res->size());
  for (const auto& r : *res) {
    out.lower_bounds.push_back(r.lower_bound);
  }
  for (const auto& m : logs.messages()) {
    const std::string_view line {m};
    const auto pos = line.find("aperture chains ");
    if (pos != std::string_view::npos) {
      const auto tail = line.substr(pos);
      BsChainLine l;
      l.chains = bs_number_after(tail, "aperture chains ");
      l.seeded = bs_number_after(tail, "(seeded ");
      l.rejected = bs_number_after(tail, "seed rejected ");
      l.no_seed = bs_number_after(tail, "no seed ");
      l.barrier = bs_number_after(tail, "first solve barrier ");
      l.simplex = bs_number_after(tail, "simplex ");
      const auto fwd = tail.find("forward solves ");
      if (fwd != std::string_view::npos) {
        l.forward_seeded = bs_number_after(tail.substr(fwd), "(seeded ");
      }
      out.lines.push_back(l);
    }
    if (line.contains("backward warm guard:")) {
      ++out.guard_lines;
    }
  }
  return out;
}

/// Basis-capable backends loaded in this build (CPLEX, HiGHS).
[[nodiscard]] std::vector<std::string> bs_basis_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> out;
  for (const auto* name : {"highs", "cplex"}) {
    if (reg.has_solver(name)) {
      out.emplace_back(name);
    }
  }
  return out;
}

/// Every lower bound of @p run is valid: at most the fixture optimum.
/// Seeds change the vertex of a degenerate LP (so the cut slopes and the
/// SDDP path), never the objective of a solve; an objective off the
/// optimum of its LP would build an invalid cut and lift the LB above it.
void check_bs_lower_bounds_valid(const BsRun& run)
{
  CAPTURE(run.max_lower_bound());
  CHECK(run.max_lower_bound() <= bs_fixture_optimum * (1.0 + 1e-6));
}

/// @p run closed its gap at the fixture optimum.
void check_bs_converged(const BsRun& run)
{
  CAPTURE(run.iterations);
  CAPTURE(run.lower_bound);
  CAPTURE(run.upper_bound);
  CHECK(run.converged);
  CHECK(run.lower_bound == doctest::Approx(bs_fixture_optimum).epsilon(1e-3));
  CHECK(run.upper_bound == doctest::Approx(bs_fixture_optimum).epsilon(1e-3));
  check_bs_lower_bounds_valid(run);
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP backward seed: auto with basis_cross_mode off seeds from the "
    "forward basis (default), none is the old cold path")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    const auto dflt = run_bs_sddp({.solver = solver});
    const auto fwd =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::forward});
    const auto none =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::none});
    REQUIRE_FALSE(dflt.lines.empty());
    REQUIRE(dflt.lines.size() == fwd.lines.size());
    // auto == forward: same seeds, every iteration, iteration 1 included.
    for (std::size_t i = 0; i < dflt.lines.size(); ++i) {
      CAPTURE(i);
      CHECK(dflt.lines[i].seeded > 0);
      CHECK(dflt.lines[i].seeded == fwd.lines[i].seeded);
      CHECK(dflt.lines[i].forward_seeded == 0);
    }
    CHECK(dflt.lower_bound == doctest::Approx(fwd.lower_bound).epsilon(1e-9));
    CHECK(dflt.upper_bound == doctest::Approx(fwd.upper_bound).epsilon(1e-9));
    // none: every chain start unseeded (the pre-2026-12-19 CPLEX path).
    CHECK(none.seeded_total() == 0);
    for (const auto& l : none.lines) {
      CHECK(l.no_seed == l.chains);
    }
    // Different seeds may walk a different SDDP path on this degenerate
    // fixture (other vertices, other cuts): equal bounds after a fixed
    // iteration count are no invariant; valid lower bounds are.
    check_bs_lower_bounds_valid(dflt);
    check_bs_lower_bounds_valid(none);
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward seed previous: cold anchor in iteration 1, then the "
    "saved first-aperture basis + dual simplex")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    const auto cold =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::none});
    const auto prev =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::previous});
    REQUIRE(prev.lines.size() >= 2);

    // Iteration 1: nothing saved yet — every chain starts unseeded with
    // the cold anchor (barrier + primal crossover).
    const auto& it1 = prev.lines.front();
    CHECK(it1.chains > 0);
    CHECK(it1.seeded == 0);
    CHECK(it1.no_seed == it1.chains);
    CHECK(it1.barrier == it1.chains);

    // Later iterations: the saved basis is installed (never refused on a
    // basis-capable backend) and the first solve is a simplex.
    for (std::size_t i = 1; i < prev.lines.size(); ++i) {
      CAPTURE(i);
      const auto& l = prev.lines[i];
      CHECK(l.seeded > 0);
      CHECK(l.rejected == 0);
      CHECK(l.simplex >= l.seeded);
      // The forward pass is not seeded (basis_cross_mode off).
      CHECK(l.forward_seeded == 0);
    }

    // A seed basis never changes the optimum of a solve: every LB valid.
    check_bs_lower_bounds_valid(prev);
    check_bs_lower_bounds_valid(cold);
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward seed forward: the forward basis seeds every iteration, "
    "the forward pass itself stays unseeded")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    const auto cold =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::none});
    const auto fwd =
        run_bs_sddp({.solver = solver, .source = BackwardSeedSource::forward});
    REQUIRE_FALSE(fwd.lines.empty());
    for (std::size_t i = 0; i < fwd.lines.size(); ++i) {
      CAPTURE(i);
      const auto& l = fwd.lines[i];
      // Iteration 1 included: the forward basis is captured before.
      CHECK(l.seeded > 0);
      CHECK(l.rejected == 0);
      CHECK(l.forward_seeded == 0);
    }
    check_bs_lower_bounds_valid(fwd);
    check_bs_lower_bounds_valid(cold);
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward seed previous under full_cross: overrides the forward "
    "seed of auto")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    const auto fc = run_bs_sddp({
        .solver = solver,
        .mode = BasisCrossMode::full_cross,
    });
    const auto prev = run_bs_sddp({
        .solver = solver,
        .source = BackwardSeedSource::previous,
        .mode = BasisCrossMode::full_cross,
    });
    REQUIRE_FALSE(fc.lines.empty());
    REQUIRE_FALSE(prev.lines.empty());
    // auto + full_cross: the forward basis seeds iteration 1 already.
    CHECK(fc.lines.front().seeded > 0);
    // previous: iteration 1 has no saved first-aperture basis.
    CHECK(prev.lines.front().seeded == 0);
    CHECK(prev.lines.front().barrier == prev.lines.front().chains);
    CHECK(prev.seeded_total() > 0);
    // Under full_cross the forward is seeded from the chain's last basis,
    // so another chain seed means other forward vertices and another SDDP
    // path: the 4-iteration bounds legitimately differ (batch 11 gate:
    // LB 11071 vs 2398, both below the optimum 18220).  Valid at every
    // iteration, and the same optimum once converged.
    check_bs_lower_bounds_valid(fc);
    check_bs_lower_bounds_valid(prev);
    for (const auto src :
         {BackwardSeedSource::automatic, BackwardSeedSource::previous})
    {
      CAPTURE(enum_name(src));
      check_bs_converged(run_bs_sddp({
          .solver = solver,
          .source = src,
          .mode = BasisCrossMode::full_cross,
          .converge = true,
      }));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward seed survives a low_memory reload (bases held per cell)")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    for (const auto src :
         {BackwardSeedSource::previous, BackwardSeedSource::forward})
    {
      CAPTURE(enum_name(src));
      const auto resident = run_bs_sddp({.solver = solver, .source = src});
      const auto reloaded = run_bs_sddp({
          .solver = solver,
          .source = src,
          .low_memory = LowMemoryMode::compress,
      });
      // The bases live in PhaseStateInfo: a reload seeds as many chain
      // starts as the resident run.
      CHECK(reloaded.seeded_total() > 0);
      CHECK(reloaded.seeded_total() == resident.seeded_total());
      // A resident HiGHS LP also carries its solver's own last basis into
      // native clones and warm re-solves; a reloaded one starts from the
      // stored seeds only.  Other vertices, other path: the 4-iteration
      // bounds may differ (batch 11 gate, HiGHS: LB 3421 vs 1713, both
      // below 18220).  Valid at every iteration, same optimum converged.
      check_bs_lower_bounds_valid(resident);
      check_bs_lower_bounds_valid(reloaded);
      check_bs_converged(run_bs_sddp({
          .solver = solver,
          .source = src,
          .low_memory = LowMemoryMode::compress,
          .converge = true,
      }));
      check_bs_converged(run_bs_sddp({
          .solver = solver,
          .source = src,
          .converge = true,
      }));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward seed previous: every chain of per_aperture / chunked is "
    "seeded")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    const auto scene = run_bs_sddp({
        .solver = solver,
        .source = BackwardSeedSource::previous,
    });
    for (const auto mode :
         {ApertureChunkMode::per_aperture, ApertureChunkMode::chunked})
    {
      CAPTURE(enum_name(mode));
      const auto run = run_bs_sddp({
          .solver = solver,
          .source = BackwardSeedSource::previous,
          .chunk_mode = mode,
      });
      REQUIRE(run.lines.size() >= 2);
      // More chains than per_scene (4 apertures per cell: 4 or 2 chains).
      CHECK(run.lines.front().chains > scene.lines.front().chains);
      CHECK(run.lines.front().seeded == 0);
      // The one saved basis of the cell seeds every chain of the cell.
      CHECK(run.lines.back().seeded > scene.lines.back().seeded);
      CHECK(run.lower_bound
            == doctest::Approx(scene.lower_bound).epsilon(1e-6));
      CHECK(run.upper_bound
            == doctest::Approx(scene.upper_bound).epsilon(1e-6));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP backward warm guard: a tiny ratio forces cold starts, 0 is off")
{
  for (const auto& solver : bs_basis_solvers()) {
    CAPTURE(solver);
    for (const auto src :
         {BackwardSeedSource::previous, BackwardSeedSource::forward})
    {
      CAPTURE(enum_name(src));
      const auto off = run_bs_sddp({
          .solver = solver,
          .source = src,
          .iterations = 6,
      });
      // Every seeded start is "slower" than 1e-12 x the cold one: each
      // cell trips after two seeded starts and starts its next chain cold.
      const auto tripped = run_bs_sddp({
          .solver = solver,
          .source = src,
          .ratio = 1e-12,
          .iterations = 6,
      });
      CHECK(off.guard_lines == 0);
      CHECK(tripped.guard_lines > 0);
      CHECK(tripped.seeded_total() > 0);
      CHECK(tripped.seeded_total() < off.seeded_total());
      CHECK(tripped.lower_bound
            == doctest::Approx(off.lower_bound).epsilon(1e-6));
      CHECK(tripped.upper_bound
            == doctest::Approx(off.upper_bound).epsilon(1e-6));
    }
  }
}
