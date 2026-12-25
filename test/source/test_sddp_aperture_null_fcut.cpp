// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_null_fcut.cpp
 * @brief     Null aperture feasibility cut at the box edge → optimality
 *            cut from the same elastic solve's value and duals
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Owner rule (2026-12-13): when the elastic feasibility cut of a
 * proven-infeasible backward aperture comes out null (no state variation
 * left for the previous phase, typically the trial already at the edge
 * of its box), no feasibility cut can be built; the optimality cut of
 * the SAME elastic solve (its value V₁ and the fixing-row duals) is
 * exported instead and values the aperture at its full probability.
 *
 * Two-phase reservoir: the source column x of phase s-1 feeds the
 * aperture LP of phase s
 *     vfin = y + f − g,  g ≥ 30,  vfin ≥ 50,  y ∈ [0, 200] pinned at x̂,
 * feasible iff y ≥ 80 − f.
 *
 * Coverage:
 *  1. trial at vmin (x̂ = 0), need y ≥ δ: the fcut is null (degenerate),
 *     the value cut of the PRICED elastic solve is returned (operating
 *     cost 30 kept), no feasibility cut; valid (≤ 30 at every feasible
 *     state).  1b. δ = 1e-12, within the tolerance floor: the aperture
 *     is `numerically_feasible` and valued at its true cost.
 *  2. no α column / no floor L: no value cut (unchanged behaviour).
 *  3. non-degenerate case unchanged: the fcut y ≥ 70 is built, no value
 *     cut.
 *  4. trial at vmax with a need beyond the box: elastic_not_optimal, no
 *     value cut (the aperture is still handled as before).
 *  5. the valued aperture counts as FEASIBLE (`feasible_elastic`): its
 *     own full probability in the expected cut, no `wettest` transfer,
 *     the wetter neighbour's weight unchanged, weights sum to 1.
 */

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

namespace null_fcut_test
{
namespace
{

constexpr ColIndex nf_source {99};  ///< x on phase s-1
constexpr ColIndex nf_alpha {98};  ///< α of phase s-1

[[nodiscard]] StateVariable nf_state_var()
{
  return StateVariable {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      nf_source,
      /*var_scale=*/1.0,
      LpContext {},
  };
}

/// Aperture LP of phase s, y pinned at @p trial, inflow f = @p inflow.
struct NullFcutAperture
{
  LinearInterface li {};
  ColIndex y {unknown_index};
  StateVariable svar {nf_state_var()};
  std::vector<StateVarLink> links {};

  NullFcutAperture(double inflow, double trial)
  {
    y = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    const auto f = li.add_col(SparseCol {
        .lowb = 10.0,
        .uppb = 10.0,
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
    SparseRow balance;  // vfin − y − f + g = 0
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
    li.set_col(f, inflow);
    li.set_col(y, trial);
    svar.set_col_sol(trial);

    links = {
        {
            .source_col = nf_source,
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

/// Implied α bound of an optimality cut α − g·x ≥ r at state x.
[[nodiscard]] double nf_implied_alpha(const SparseRow& cut, double x)
{
  return cut.lowb - (cut.get_coeff(nf_source) * x);
}

}  // namespace
}  // namespace null_fcut_test

TEST_CASE(  // NOLINT
    "aperture null fcut - trial at vmin: value cut from the priced elastic "
    "solve, no fcut")
{
  namespace t = null_fcut_test;
  // Need y ≥ δ with the trial at the lower edge x̂ = 0: the elastic
  // repair is δ, its separation p·δ = 5e-3 is below the cut eps 1e-2, so
  // no feasibility cut can be built (null cut).  The aperture is valued
  // by the PRICED elastic solve (original objective kept): its operating
  // cost is g = 30 at every feasible state, so the cut gives α ≥ 30 at
  // the trial (plus the priced repair), never the floor L + V₁ of the
  // Phase-1 clone (≤ 7.005 here).
  constexpr double delta = 1e-3;
  constexpr double p = 5.0;
  constexpr double eps = 1e-2;
  constexpr double cost = 30.0;  // min g at every feasible state
  for (const double floor : {0.0, 7.0}) {
    CAPTURE(floor);
    t::NullFcutAperture fx {/*inflow=*/80.0 - delta, /*trial=*/0.0};
    ApertureFcutRelaxOut out;
    const auto built =
        try_build_aperture_feasibility_cut(fx.li,
                                           fx.links,
                                           p,
                                           SolverOptions {},
                                           eps,
                                           ApertureFcutRelax {
                                               .alpha_col = t::nf_alpha,
                                               .value_floor = floor,
                                           },
                                           &out);
    // No feasibility cut is installed.
    REQUIRE_FALSE(built.has_value());
    CHECK(built.error() == ApertureFcutFailure::degenerate);
    REQUIRE(out.null_value_cut.has_value());
    // Tolerance factors 0: never classified numerically feasible.
    CHECK_FALSE(out.numerically_feasible);
    const SparseRow cut = out.null_value_cut.value_or(SparseRow {});
    CHECK(cut.get_coeff(t::nf_alpha) == doctest::Approx(1.0));
    CHECK(cut.uppb >= LinearProblem::DblMax);
    // At the trial: the operating cost, at least.
    CHECK(t::nf_implied_alpha(cut, 0.0) >= cost - 1e-6);
    // Valid: ≤ the true cost-to-go (30) at every feasible state x ≥ δ.
    for (const double x : {delta, 1.0, 70.0, 200.0}) {
      CAPTURE(x);
      CHECK(t::nf_implied_alpha(cut, x) <= cost + 1e-6);
    }
  }
}

TEST_CASE(  // NOLINT
    "aperture null fcut - numerically feasible aperture valued at its true "
    "cost (NUMERICAL_ACCEPT)")
{
  namespace t = null_fcut_test;
  // Tiny box mismatch: the trial x̂ = 0 is 1e-12 short of the feasible
  // set y ≥ δ.  The repair V is within the tolerance floor
  // k·feasible_eps, so the aperture is feasible to tolerance: it must
  // enter the expected cut at its operating cost (30), not at the α
  // floor L (+ V₁ ≈ 0) of the Phase-1 clone.
  constexpr double delta = 1e-12;
  constexpr double floor = 0.0;
  constexpr double cost = 30.0;
  t::NullFcutAperture fx {/*inflow=*/80.0 - delta, /*trial=*/0.0};
  ApertureFcutRelaxOut out;
  const auto built =
      try_build_aperture_feasibility_cut(fx.li,
                                         fx.links,
                                         5.0,
                                         SolverOptions {},
                                         1e-2,
                                         ApertureFcutRelax {
                                             .alpha_col = t::nf_alpha,
                                             .value_floor = floor,
                                             .tolerance_factor = 10.0,
                                             .feasible_eps = 1e-6,
                                         },
                                         &out);
  REQUIRE_FALSE(built.has_value());  // null fcut, never a real one
  REQUIRE(out.null_value_cut.has_value());
  CHECK(out.numerically_feasible);
  const SparseRow cut = out.null_value_cut.value_or(SparseRow {});
  CHECK(t::nf_implied_alpha(cut, 0.0) == doctest::Approx(cost).epsilon(1e-6));
  CHECK(t::nf_implied_alpha(cut, 0.0) > floor + 1.0);
  for (const double x : {1.0, 70.0, 200.0}) {
    CAPTURE(x);
    CHECK(t::nf_implied_alpha(cut, x) <= cost + 1e-6);
  }
}

TEST_CASE(  // NOLINT
    "aperture null fcut - no alpha column or no floor: no value cut")
{
  namespace t = null_fcut_test;
  constexpr double delta = 1e-3;
  SUBCASE("no alpha column")
  {
    t::NullFcutAperture fx {80.0 - delta, 0.0};
    ApertureFcutRelaxOut out;
    const auto built = try_build_aperture_feasibility_cut(
        fx.li,
        fx.links,
        5.0,
        SolverOptions {},
        1e-2,
        ApertureFcutRelax {.value_floor = 0.0},
        &out);
    REQUIRE_FALSE(built.has_value());
    CHECK(built.error() == ApertureFcutFailure::degenerate);
    CHECK_FALSE(out.null_value_cut.has_value());
  }
  SUBCASE("no floor L (no per-aperture lower bound known)")
  {
    t::NullFcutAperture fx {80.0 - delta, 0.0};
    ApertureFcutRelaxOut out;
    const auto built = try_build_aperture_feasibility_cut(
        fx.li,
        fx.links,
        5.0,
        SolverOptions {},
        1e-2,
        ApertureFcutRelax {.alpha_col = t::nf_alpha},
        &out);
    REQUIRE_FALSE(built.has_value());
    CHECK_FALSE(out.null_value_cut.has_value());
  }
}

TEST_CASE(  // NOLINT
    "aperture null fcut - non-degenerate case unchanged: fcut built")
{
  namespace t = null_fcut_test;
  // Dry aperture f = 10 at x̂ = 40: feasible iff x ≥ 70.
  t::NullFcutAperture fx {/*inflow=*/10.0, /*trial=*/40.0};
  ApertureFcutRelaxOut out;
  const auto built =
      try_build_aperture_feasibility_cut(fx.li,
                                         fx.links,
                                         1.0,
                                         SolverOptions {},
                                         1e-8,
                                         ApertureFcutRelax {
                                             .alpha_col = t::nf_alpha,
                                             .value_floor = 0.0,
                                         },
                                         &out);
  REQUIRE(built.has_value());
  const SparseRow fcut = built.value_or(SparseRow {});
  const double pi = fcut.get_coeff(t::nf_source);
  REQUIRE(pi > 0.0);
  CHECK(fcut.lowb / pi == doctest::Approx(70.0));
  CHECK(fcut.get_coeff(t::nf_alpha) == 0.0);
  CHECK_FALSE(out.null_value_cut.has_value());
  CHECK_FALSE(out.numerically_feasible);  // a real fcut, truly infeasible
}

TEST_CASE(  // NOLINT
    "aperture null fcut - trial at vmax beyond the box: "
    "elastic_not_optimal, no value cut")
{
  namespace t = null_fcut_test;
  // f = −150: feasible iff y ≥ 230 > vmax = 200.  The trial already sits
  // at vmax and the clone's slacks stop at the box: the elastic clone is
  // infeasible, there are no duals, so nothing is exported.
  t::NullFcutAperture fx {/*inflow=*/-150.0, /*trial=*/200.0};
  ApertureFcutRelaxOut out;
  const auto built =
      try_build_aperture_feasibility_cut(fx.li,
                                         fx.links,
                                         1.0,
                                         SolverOptions {},
                                         1e-8,
                                         ApertureFcutRelax {
                                             .alpha_col = t::nf_alpha,
                                             .value_floor = 0.0,
                                         },
                                         &out);
  REQUIRE_FALSE(built.has_value());
  CHECK(built.error() == ApertureFcutFailure::elastic_not_optimal);
  CHECK_FALSE(out.null_value_cut.has_value());
}

TEST_CASE(  // NOLINT
    "aperture null fcut - valued as feasible: own weight, wetter "
    "neighbour unchanged, weights sum to 1")
{
  namespace t = null_fcut_test;
  // Wetness a1 (rank 0, solved), a2 (rank 1, null fcut → value cut),
  // a3 (rank 2, solved).  Each at probability 1/3.
  SparseRow value_cut;
  value_cut[t::nf_alpha] = 1.0;
  value_cut[t::nf_source] = 5.0;
  value_cut.lowb = 3.0;
  const auto valued = sddp_aperture_null_fcut_as_feasible(
      make_uid<Scenario>(Uid {2}), 1.0 / 3.0, 0.1, value_cut);
  // A FEASIBLE result: no failure, no fcut, no transfer candidate.
  CHECK(valued.feasible);
  CHECK(valued.status == 0);
  CHECK(valued.failure_kind == aperture_feasible_elastic_kind);
  CHECK_FALSE(valued.fcut_attempted);
  CHECK_FALSE(valued.fcut.has_value());
  CHECK_FALSE(valued.fcut_failure.has_value());
  REQUIRE(valued.cut.has_value());
  CHECK(valued.cut.value_or(SparseRow {}).lowb == doctest::Approx(3.0));
  CHECK(valued.weight == doctest::Approx(1.0 / 3.0));

  // The collector adds a feasible result's cut at its own weight; with
  // no failure left the `wettest` fill has nothing to transfer, so the
  // wetter neighbour a1 keeps exactly its own probability.
  const std::array<Uid, 3> wetness {Uid {1}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {0, 1, 2};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 0, .uid = make_uid<Scenario>(Uid {1})},
      {.cut_index = 1, .uid = make_uid<Scenario>(Uid {2})},
      {.cut_index = 2, .uid = make_uid<Scenario>(Uid {3})},
  };
  std::vector<double> weights {1.0 / 3.0, valued.weight, 1.0 / 3.0};
  int n_calls = 0;
  std::vector<ApertureCutResult> deferred;  // nothing failed
  sddp_aperture_fill_wettest(
      deferred,
      wetness,
      {},
      positions,
      feasible,
      IterationIndex {1},
      make_uid<Scene>(1),
      make_uid<Phase>(1),
      [&](ApertureCutResult& /*r*/, std::optional<std::size_t> /*t*/)
      { ++n_calls; });
  CHECK(n_calls == 0);
  CHECK(weights.at(0) == doctest::Approx(1.0 / 3.0));
  CHECK(weights.at(1) == doctest::Approx(1.0 / 3.0));
  CHECK(weights.at(0) + weights.at(1) + weights.at(2) == doctest::Approx(1.0));

  // The cell's expected cut: every aperture at its own probability, no
  // failed mass at the floor, α coefficient exactly 1.
  SparseRow c1;
  c1[t::nf_alpha] = 1.0;
  c1.lowb = 0.0;
  SparseRow c3;
  c3[t::nf_alpha] = 1.0;
  c3.lowb = 6.0;
  const auto cell = probability_preserving_aperture_cut(
      {c1, valued.cut.value_or(SparseRow {}), c3},
      weights,
      /*failed_weight=*/0.0,
      /*floor=*/0.0,
      t::nf_alpha);
  CHECK(cell.get_coeff(t::nf_alpha) == doctest::Approx(1.0));
  CHECK(cell.get_coeff(t::nf_source) == doctest::Approx(5.0 / 3.0));
  CHECK(cell.lowb == doctest::Approx((0.0 + 3.0 + 6.0) / 3.0));
}
