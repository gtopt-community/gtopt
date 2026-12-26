// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_forward_seed_usable.cpp
 * @brief     Forward seed bases that the forward method never reads
 *            (internal #1108)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `basis_cross_mode` warm / backward_to_forward / full_cross install a
 * seed basis before every forward solve, but under
 * `forward_param_profile = main` the seeded forward keeps the pass
 * method, and the SDDP pass default is barrier, which never reads a
 * basis.  The seeds were silently ignored and the warm-start summary
 * still counted them as "seeded".  Three tiers:
 *   1. the pure helpers of sddp_forward_crossover.hpp;
 *   2. the warm-start counters (`note_forward_seed`);
 *   3. small SDDP runs (HiGHS when available): the solve warns once and
 *      the summary counts the unused seeds; the warm profile does not.
 */

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SolverOptions fwd_seed_opts(LPAlgo algo)
{
  SolverOptions so;
  so.algorithm = algo;
  return so;
}

constexpr std::string_view k_fwd_seed_warning =
    "seeds the forward pass, but the seeded forward solves";

}  // namespace

TEST_CASE("forward_seed_usable: only barrier ignores the seed")  // NOLINT
{
  CHECK(forward_seed_usable(fwd_seed_opts(LPAlgo::primal)));
  CHECK(forward_seed_usable(fwd_seed_opts(LPAlgo::dual)));
  // The solver's own choice: HiGHS `choose` / CPLEX automatic take the
  // simplex when a basis is resident.
  CHECK(forward_seed_usable(fwd_seed_opts(LPAlgo::default_algo)));
  CHECK_FALSE(forward_seed_usable(fwd_seed_opts(LPAlgo::barrier)));

  // An advanced-basis request makes the backend take its warm simplex
  // path even when the pass method says barrier.
  auto warm = fwd_seed_opts(LPAlgo::barrier);
  warm.advanced_basis = true;
  CHECK(forward_seed_usable(warm));

  // The warm profile turns a barrier pass into a usable seeded solve.
  CHECK(forward_seed_usable(seeded_forward_options(
      fwd_seed_opts(LPAlgo::barrier), ForwardParamProfile::warm)));
  CHECK_FALSE(forward_seed_usable(seeded_forward_options(
      fwd_seed_opts(LPAlgo::barrier), ForwardParamProfile::main)));
}

TEST_CASE(  // NOLINT
    "seeded_forward_options: the main profile pins dual for a solver's choice")
{
  // A method left to the solver becomes dual simplex: CPLEX automatic with
  // threads > 1 is the concurrent optimizer, whose winner (and so the
  // objective bits and the next seed) depends on the machine load in the
  // default opportunistic parallel mode.
  const auto chosen = seeded_forward_options(
      fwd_seed_opts(LPAlgo::default_algo), ForwardParamProfile::main);
  CHECK(chosen.algorithm == LPAlgo::dual);
  CHECK_FALSE(chosen.advanced_basis);
  CHECK(forward_seed_usable(chosen));

  // A param file keeps its method (it may pin one).
  auto with_prm = fwd_seed_opts(LPAlgo::default_algo);
  with_prm.param_file = "solvers/cplex.prm";
  CHECK(seeded_forward_options(with_prm, ForwardParamProfile::main).algorithm
        == LPAlgo::default_algo);

  // An explicit method is kept, barrier included.
  for (const auto algo : {LPAlgo::primal, LPAlgo::dual, LPAlgo::barrier}) {
    CAPTURE(static_cast<int>(algo));
    CHECK(seeded_forward_options(fwd_seed_opts(algo), ForwardParamProfile::main)
              .algorithm
          == algo);
  }
}

TEST_CASE("basis_cross_mode_seeds_forward")  // NOLINT
{
  CHECK_FALSE(basis_cross_mode_seeds_forward(BasisCrossMode::off));
  CHECK(basis_cross_mode_seeds_forward(BasisCrossMode::warm));
  CHECK_FALSE(
      basis_cross_mode_seeds_forward(BasisCrossMode::forward_to_backward));
  CHECK(basis_cross_mode_seeds_forward(BasisCrossMode::backward_to_forward));
  CHECK(basis_cross_mode_seeds_forward(BasisCrossMode::full_cross));
}

TEST_CASE("solver_defaults_to_full_cross")  // NOLINT
{
  // The backends with basis save/restore get full_cross when unset.
  CHECK(solver_defaults_to_full_cross("highs"));
  CHECK(solver_defaults_to_full_cross("cplex"));
  // Every other backend (and no backend at all) keeps off.
  for (const std::string_view solver :
       {"", "clp", "cbc", "gurobi", "mindopt", "scip", "cuopt", "osi"})
  {
    CAPTURE(solver);
    CHECK_FALSE(solver_defaults_to_full_cross(solver));
  }
  // Exact names only: no prefix or case folding.
  CHECK_FALSE(solver_defaults_to_full_cross("CPLEX"));
  CHECK_FALSE(solver_defaults_to_full_cross("cplex "));
  static_assert(solver_defaults_to_full_cross("cplex"));
}

TEST_CASE("forward_seeds_ignored: the #1108 combination")  // NOLINT
{
  const auto barrier = fwd_seed_opts(LPAlgo::barrier);
  const auto dual = fwd_seed_opts(LPAlgo::dual);

  SUBCASE("main profile + barrier forward + a forward-seeding mode")
  {
    for (const auto mode : {BasisCrossMode::warm,
                            BasisCrossMode::backward_to_forward,
                            BasisCrossMode::full_cross})
    {
      CAPTURE(enum_name(mode));
      CHECK(forward_seeds_ignored(mode, barrier, ForwardParamProfile::main, 0));
    }
  }

  SUBCASE("modes that never seed the forward pass")
  {
    CHECK_FALSE(forward_seeds_ignored(
        BasisCrossMode::off, barrier, ForwardParamProfile::main, 0));
    CHECK_FALSE(forward_seeds_ignored(BasisCrossMode::forward_to_backward,
                                      barrier,
                                      ForwardParamProfile::main,
                                      0));
  }

  SUBCASE("the warm profile reads the seed")
  {
    CHECK_FALSE(forward_seeds_ignored(
        BasisCrossMode::full_cross, barrier, ForwardParamProfile::warm, 0));
  }

  SUBCASE("a simplex forward reads the seed")
  {
    CHECK_FALSE(forward_seeds_ignored(
        BasisCrossMode::full_cross, dual, ForwardParamProfile::main, 0));
    CHECK_FALSE(forward_seeds_ignored(BasisCrossMode::full_cross,
                                      fwd_seed_opts(LPAlgo::default_algo),
                                      ForwardParamProfile::main,
                                      0));
  }

  SUBCASE("an algorithm switch moves the forward to a simplex later")
  {
    CHECK_FALSE(forward_seeds_ignored(
        BasisCrossMode::full_cross, barrier, ForwardParamProfile::main, 3));
    // A non-positive switch iteration means "no switch".
    CHECK(forward_seeds_ignored(
        BasisCrossMode::full_cross, barrier, ForwardParamProfile::main, -1));
  }
}

TEST_CASE("note_forward_seed: a seed the method never reads is unused")
{
  std::ignore = take_sddp_warm_start_stats();  // start from zero

  note_forward_seed(/*seed_given=*/true, /*seeded=*/true, /*usable=*/true);
  note_forward_seed(/*seed_given=*/true, /*seeded=*/true, /*usable=*/false);
  note_forward_seed(/*seed_given=*/true, /*seeded=*/true, /*usable=*/false);
  note_forward_seed(/*seed_given=*/true, /*seeded=*/false, /*usable=*/true);
  note_forward_seed(/*seed_given=*/false, /*seeded=*/false, /*usable=*/false);

  const auto ws = take_sddp_warm_start_stats();
  CHECK(ws.forward_solves == 5);
  CHECK(ws.forward_seeded == 1);
  CHECK(ws.forward_seed_unused == 2);
  CHECK(ws.forward_seed_rejected == 1);

  // Taken: the counters restart at zero.
  const auto again = take_sddp_warm_start_stats();
  CHECK(again.forward_solves == 0);
  CHECK(again.forward_seed_unused == 0);
}

namespace
{

struct FwdSeedRun
{
  int warnings {0};
  /// Sum over iterations of "seed unused by barrier N" in the summary.
  std::uint64_t unused {0};
  /// Sum over iterations of the forward "seeded N".
  std::uint64_t seeded {0};
};

/// The number right after @p key in @p line (0 when absent).
[[nodiscard]] std::uint64_t fwd_seed_number_after(std::string_view line,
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

[[nodiscard]] auto run_fwd_seed_sddp(ForwardParamProfile profile) -> FwdSeedRun
{
  auto planning = make_5phase_reservoir_planning();
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (reg.has_solver("highs")) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  opts.min_iterations = 3;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.basis_cross_mode = BasisCrossMode::full_cross;
  opts.forward_param_profile = profile;
  opts.forward_solver_options = fwd_seed_opts(LPAlgo::barrier);

  const gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  const auto res = sddp.solve();
  REQUIRE(res.has_value());

  FwdSeedRun out;
  for (const auto& m : logs.messages()) {
    if (m.contains(k_fwd_seed_warning)) {
      ++out.warnings;
    }
    const auto fwd = m.find("forward solves ");
    if (fwd != std::string::npos) {
      const std::string_view tail = std::string_view {m}.substr(fwd);
      out.unused += fwd_seed_number_after(tail, "seed unused by barrier ");
      out.seeded += fwd_seed_number_after(tail, "(seeded ");
    }
  }
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP full_cross + barrier forward under the main profile warns and "
    "counts the unused forward seeds (#1108)")
{
  const auto run = run_fwd_seed_sddp(ForwardParamProfile::main);
  CHECK(run.warnings == 1);
  // Iterations 2 and 3 install the backward basis of the previous
  // iteration; barrier never reads it, so none counts as seeded.
  CHECK(run.unused > 0);
  CHECK(run.seeded == 0);
}

TEST_CASE(  // NOLINT
    "SDDP full_cross + barrier forward under the warm profile reads the "
    "forward seeds and does not warn (#1108)")
{
  const auto run = run_fwd_seed_sddp(ForwardParamProfile::warm);
  CHECK(run.warnings == 0);
  CHECK(run.unused == 0);
  CHECK(run.seeded > 0);
}

TEST_CASE(
    "forward_seeds_ignored_warns: the default full_cross only notes it")  // NOLINT
{
  // #1108 follow-up: full_cross + barrier forward + main profile is
  // the default HiGHS configuration, and its backward half still works.
  CHECK_FALSE(forward_seeds_ignored_warns(BasisCrossMode::full_cross));
  // Modes whose only effect is the forward seed: ignoring it is a WARN.
  CHECK(forward_seeds_ignored_warns(BasisCrossMode::warm));
  CHECK(forward_seeds_ignored_warns(BasisCrossMode::backward_to_forward));
}
