// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_mode_predicates.cpp
 * @brief     The constexpr option predicates of the SDDP solve
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `forward_basis_needed` and every branch of `forward_crossover_reason`
 * (the once-per-run info line must name the rule that
 * `resolve_forward_solver_options` applied), `markov_active`,
 * `runs_input_exchangeability_check` and `storage_carries_state`.
 */

#include <optional>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/storage_state_defaults.hpp>

using namespace gtopt;

namespace sddp_mode_predicates_test
{
namespace
{

[[nodiscard]] SolverOptions opts_of(LPAlgo algo, CrossoverMode xover)
{
  SolverOptions o;
  o.algorithm = algo;
  o.crossover = xover;
  return o;
}

/// The reason `forward_crossover_reason` gives for the options that
/// `resolve_forward_solver_options` resolves from the same arguments.
[[nodiscard]] std::string_view reason_for(SolverOptions fwd,
                                          bool explicit_options,
                                          bool duals_feed_cuts,
                                          BasisCrossMode basis_mode,
                                          bool simulation_pass)
{
  const auto resolved = resolve_forward_solver_options(
      fwd, explicit_options, duals_feed_cuts, basis_mode, simulation_pass);
  return forward_crossover_reason(
      resolved, explicit_options, duals_feed_cuts, basis_mode, simulation_pass);
}

struct StateOnly
{
  std::optional<bool> use_state_variable {};
};

struct StateAndCycle
{
  std::optional<bool> use_state_variable {};
  std::optional<bool> daily_cycle {};
};

}  // namespace
}  // namespace sddp_mode_predicates_test

using namespace sddp_mode_predicates_test;

TEST_CASE(
    "forward_basis_needed: modes that capture the forward basis")  // NOLINT
{
  static_assert(!forward_basis_needed(BasisCrossMode::off));
  static_assert(forward_basis_needed(BasisCrossMode::warm));
  static_assert(forward_basis_needed(BasisCrossMode::forward_to_backward));
  static_assert(!forward_basis_needed(BasisCrossMode::backward_to_forward));
  static_assert(forward_basis_needed(BasisCrossMode::full_cross));
  CHECK(forward_basis_needed(BasisCrossMode::full_cross));
}

TEST_CASE("forward_crossover_reason names the rule applied")  // NOLINT
{
  const auto barrier = opts_of(LPAlgo::barrier, CrossoverMode::automatic);
  const auto off = BasisCrossMode::off;

  CHECK(
      reason_for(
          opts_of(LPAlgo::dual, CrossoverMode::none), false, false, off, false)
      == "simplex forward, a vertex anyway");
  CHECK(reason_for(opts_of(LPAlgo::barrier, CrossoverMode::primal),
                   true,
                   false,
                   off,
                   false)
        == "explicit forward_solver_options.crossover");
  // An explicit `none` overrides a consumer that needs the vertex.
  CHECK(
      reason_for(
          opts_of(LPAlgo::barrier, CrossoverMode::none), true, true, off, false)
      == "explicit forward_solver_options.crossover");
  CHECK(reason_for(barrier, false, true, off, false)
        == "forward crossover on: plain Benders, no apertures");
  CHECK(reason_for(barrier, false, false, BasisCrossMode::warm, false)
        == "forward crossover on: forward basis capture (basis_cross_mode)");
  CHECK(reason_for(barrier, false, false, off, true)
        == "forward crossover on: forward_crossover_with_simulation");
  CHECK(reason_for(barrier, false, false, off, false)
        == "forward crossover off: nothing consumes the forward vertex");
  // The default algorithm counts as barrier.
  CHECK(reason_for(opts_of(LPAlgo::default_algo, CrossoverMode::automatic),
                   false,
                   false,
                   off,
                   false)
        == "forward crossover off: nothing consumes the forward vertex");
}

TEST_CASE("markov_active needs the mode and a non-empty chain")  // NOLINT
{
  const MarkovChainConfig empty_chain {};
  const auto chain = make_markov_config({0, 1}, {0.5, 0.5, 0.5, 0.5});
  REQUIRE_FALSE(chain.empty());

  CHECK(markov_active(CutSharingMode::markov, &chain));
  CHECK_FALSE(markov_active(CutSharingMode::markov, &empty_chain));
  CHECK_FALSE(markov_active(CutSharingMode::markov, nullptr));
  CHECK_FALSE(markov_active(CutSharingMode::multicut, &chain));
  CHECK_FALSE(markov_active(CutSharingMode::none, &chain));
}

TEST_CASE("runs_input_exchangeability_check: input and both")  // NOLINT
{
  static_assert(!runs_input_exchangeability_check(ExchangeabilityCheck::full));
  static_assert(
      !runs_input_exchangeability_check(ExchangeabilityCheck::sample));
  static_assert(!runs_input_exchangeability_check(ExchangeabilityCheck::off));
  static_assert(runs_input_exchangeability_check(ExchangeabilityCheck::input));
  static_assert(runs_input_exchangeability_check(ExchangeabilityCheck::both));
  CHECK(runs_input_exchangeability_check(ExchangeabilityCheck::both));
}

TEST_CASE("storage_carries_state: daily_cycle wins over use_state")  // NOLINT
{
  constexpr StorageStateDefaults on {
      .use_state_variable = true,
      .daily_cycle = false,
  };
  constexpr StorageStateDefaults cyclic {
      .use_state_variable = true,
      .daily_cycle = true,
  };

  // No daily_cycle field: the class default decides the cycle.
  static_assert(storage_carries_state(StateOnly {}, on));
  static_assert(!storage_carries_state(StateOnly {}, cyclic));
  static_assert(
      !storage_carries_state(StateOnly {.use_state_variable = false}, on));

  // A daily_cycle field overrides the default either way.
  static_assert(
      !storage_carries_state(StateAndCycle {.daily_cycle = true}, on));
  static_assert(
      storage_carries_state(StateAndCycle {.daily_cycle = false}, cyclic));
  static_assert(!storage_carries_state(
      StateAndCycle {.use_state_variable = false, .daily_cycle = false},
      cyclic));
  CHECK(storage_carries_state(StateAndCycle {}, on));
}
