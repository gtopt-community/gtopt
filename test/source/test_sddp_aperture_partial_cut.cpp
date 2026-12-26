// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_partial_cut.cpp
 * @brief     Probability-preserving expected cut of a cell with failed
 *            apertures (`aperture_drop_weighting = lower_bound`,
 *            `aperture_fcut_cell_cut`): known-truth oracle + SDDP runs
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sparse_row.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr ColIndex apc_alpha {0};
constexpr ColIndex apc_x {1};
constexpr double apc_inf = std::numeric_limits<double>::infinity();

/// One aperture of the known-truth tree: Qₖ(x) = max(c, a − b·x) for
/// x ≥ lo, +∞ below lo (infeasible).  Convex, piecewise linear.
struct ApcAperture
{
  double p;  ///< probability
  double a;
  double b;
  double c;
  double lo;  ///< infeasible for x < lo

  [[nodiscard]] bool feasible(double x) const { return x >= lo - 1e-12; }
  [[nodiscard]] double q(double x) const
  {
    return feasible(x) ? std::max(c, a - (b * x)) : apc_inf;
  }
  /// A subgradient of Q at x (feasible x).
  [[nodiscard]] double g(double x) const
  {
    return (a - (b * x) > c) ? -b : 0.0;
  }
};

/// The tree, computed independently of gtopt: three apertures with
/// probabilities 0.5 / 0.3 / 0.2 on the state x ∈ [0, 10].  Every
/// Qₖ ≥ 0, so L = 0 is a valid floor (alpha_floor_mode = auto proves it
/// on a non-negative-cost LP).
constexpr std::array<ApcAperture, 3> apc_tree {{
    {.p = 0.5, .a = 10.0, .b = 1.0, .c = 0.0, .lo = 0.0},
    {.p = 0.3, .a = 6.0, .b = 2.0, .c = 0.0, .lo = 1.0},  // dry: x ≥ 1
    {.p = 0.2, .a = 8.0, .b = 1.0, .c = 1.0, .lo = 0.0},
}};

/// Exact expected cost-to-go Q(x) = Σ pₖ Qₖ(x) (+∞ if any is).
[[nodiscard]] double apc_q(double x)
{
  double q = 0.0;
  for (const auto& ap : apc_tree) {
    q += ap.p * ap.q(x);
  }
  return q;
}

/// Benders cut of aperture k at x̂ in gtopt's row form
/// α + coef·x ≥ rhs:  α ≥ Q(x̂) + g (x − x̂).
[[nodiscard]] SparseRow apc_cut(const ApcAperture& ap, double x_hat)
{
  const double g = ap.g(x_hat);
  SparseRow r {
      .lowb = ap.q(x_hat) - (g * x_hat),
      .uppb = LinearProblem::DblMax,
  };
  r[apc_alpha] = 1.0;
  r[apc_x] = -g;
  return r;
}

/// α implied by a cut row at x.
[[nodiscard]] double apc_alpha_at(const SparseRow& r, double x)
{
  return (r.lowb - (r.get_coeff(apc_x) * x)) / r.get_coeff(apc_alpha);
}

/// Why an aperture failed at the trial point.
enum class ApcFail : std::uint8_t
{
  none,
  infeasible,  ///< dropped or with a feasibility cut: no optimality cut
  timed_out,  ///< feasible but no result in time
};

/// Assemble the cell's cut at x̂: the feasible apertures' Benders cuts
/// at their ORIGINAL probabilities, the failed mass at @p floor.
[[nodiscard]] SparseRow apc_assemble(double x_hat,
                                     const std::array<ApcFail, 3>& fail,
                                     double floor)
{
  std::vector<SparseRow> cuts;
  std::vector<double> weights;
  double failed = 0.0;
  for (std::size_t k = 0; k < apc_tree.size(); ++k) {
    if (fail[k] != ApcFail::none) {
      failed += apc_tree[k].p;
    } else {
      cuts.push_back(apc_cut(apc_tree[k], x_hat));
      weights.push_back(apc_tree[k].p);
    }
  }
  return probability_preserving_aperture_cut(
      std::move(cuts), std::move(weights), failed, floor, apc_alpha);
}

/// cut(x) ≤ Q(x) on every grid state where Q is finite.
void apc_check_valid(const SparseRow& cut)
{
  for (int i = 0; i <= 200; ++i) {
    const double x = 0.05 * i;
    const double q = apc_q(x);
    if (!std::isfinite(q)) {
      continue;
    }
    CAPTURE(x);
    CHECK(apc_alpha_at(cut, x) <= q + 1e-9);
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "aperture cut oracle: valid on a grid for drops, fcuts and timeouts")
{
  REQUIRE(apc_tree[0].p + apc_tree[1].p + apc_tree[2].p
          == doctest::Approx(1.0));

  SUBCASE("infeasible aperture (dropped or fcut) at every trial below lo")
  {
    for (int t = 0; t < 10; ++t) {
      const double x_hat = 0.1 * t;  // < 1: aperture 2 infeasible
      CAPTURE(x_hat);
      const auto cut = apc_assemble(
          x_hat, {ApcFail::none, ApcFail::infeasible, ApcFail::none}, 0.0);
      CHECK(cut.get_coeff(apc_alpha) == doctest::Approx(1.0));
      apc_check_valid(cut);
    }
  }
  SUBCASE("timed-out aperture at every trial point")
  {
    for (int t = 10; t <= 100; t += 5) {
      const double x_hat = 0.1 * t;
      CAPTURE(x_hat);
      apc_check_valid(apc_assemble(
          x_hat, {ApcFail::none, ApcFail::none, ApcFail::timed_out}, 0.0));
      apc_check_valid(apc_assemble(
          x_hat, {ApcFail::timed_out, ApcFail::none, ApcFail::none}, 0.0));
    }
  }
  SUBCASE("infeasible and timed out together")
  {
    const auto cut = apc_assemble(
        0.5, {ApcFail::none, ApcFail::infeasible, ApcFail::timed_out}, 0.0);
    apc_check_valid(cut);
  }
  SUBCASE("a weaker floor stays valid, a floor above min Q_k does not")
  {
    apc_check_valid(apc_assemble(
        0.5, {ApcFail::none, ApcFail::infeasible, ApcFail::none}, -50.0));
    // L = 9 > Q₂(x) for x ≥ 1.5: the oracle catches the invalid floor.
    const auto bad = apc_assemble(
        0.5, {ApcFail::none, ApcFail::infeasible, ApcFail::none}, 9.0);
    bool violated = false;
    for (int i = 20; i <= 200; ++i) {
      const double x = 0.05 * i;
      violated = violated || apc_alpha_at(bad, x) > apc_q(x) + 1e-9;
    }
    CHECK(violated);
  }
  SUBCASE("the renormalised cut over-estimates Q (the invalid rule)")
  {
    std::vector<SparseRow> cuts {apc_cut(apc_tree[0], 0.5),
                                 apc_cut(apc_tree[2], 0.5)};
    std::vector<double> w {apc_tree[0].p / 0.7, apc_tree[2].p / 0.7};
    const auto renorm = weighted_average_benders_cut(cuts, w);
    bool violated = false;
    for (int i = 20; i <= 200; ++i) {
      const double x = 0.05 * i;
      violated = violated || apc_alpha_at(renorm, x) > apc_q(x) + 1e-9;
    }
    CHECK(violated);
  }
  SUBCASE("nothing failed: the plain expected cut, tight at the trial")
  {
    const auto cut =
        apc_assemble(4.0, {ApcFail::none, ApcFail::none, ApcFail::none}, 0.0);
    CHECK(apc_alpha_at(cut, 4.0) == doctest::Approx(apc_q(4.0)));
    apc_check_valid(cut);
  }
  SUBCASE("degenerate input gives an empty row")
  {
    CHECK(probability_preserving_aperture_cut({}, {}, 0.5, 0.0, apc_alpha)
              .cmap.empty());
  }
}

namespace
{

struct ApcRun
{
  std::vector<SDDPIterationResult> results;
  std::size_t stored_cuts {0};
  ApertureSummary summary {};
  bool proven {};  ///< future_cost_nonnegative(phase 1)
};

auto apc_run(ApertureFcutCellCut mode,
             CutSharingMode sharing = CutSharingMode::none,
             bool fcut_sharing = false,
             bool no_source_aperture = false,
             bool floor_opt_in = true,
             bool negative_cost = false) -> ApcRun
{
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  if (no_source_aperture) {
    // A fifth aperture whose source scenario does not exist (and no
    // aperture cache): it cannot be solved, but its probability is part
    // of Q(x) = sum_k p_k Q_k(x), so its mass must count as dropped.
    planning.simulation.aperture_array.push_back(Aperture {
        .uid = Uid {5},
        .source_scenario = Uid {99},
        .probability_factor = 0.25,
    });
    for (auto& phase : planning.simulation.phase_array) {
      phase.apertures.push_back(Uid {5});
    }
  }
  if (negative_cost) {
    // A unit with a negative cost: the future cost is no longer provably
    // non-negative, so `alpha_floor_mode = auto` gives no floor.
    planning.system.generator_array.push_back(Generator {
        .uid = Uid {99},
        .name = "negative_cost",
        .bus = Uid {1},
        .gcost = -5.0,
        .capacity = 1.0,
    });
  }
  if (floor_opt_in) {
    // A declared per-aperture floor (opt-in): every cost-to-go of this
    // toy is >= 0.
    planning.options.sddp_options.alpha_min = 0.0;
    planning.options.sddp_options.aperture_drop_floor_alpha_min = true;
  }
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 6;
  o.convergence_tol = 1e-6;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.aperture_drop_weighting = ApertureDropWeighting::lower_bound;
  o.aperture_fcut_cell_cut = mode;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  o.aperture_fcut_sharing = fcut_sharing;
  o.cut_sharing = sharing;
  // Isolate the cut rule: no rollback of an infeasible scene's cuts.
  o.forward_infeas_rollback = false;
  o.log_directory = "";
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  // Set by the solve's initialisation (prove_future_cost_nonnegative).
  const bool proven = plp.future_cost_nonnegative(PhaseIndex {0});
  return ApcRun {
      .results = std::move(*results),
      .stored_cuts = sddp.stored_cuts().size(),
      .summary = sddp.aperture_drop_tracker().summary(),
      .proven = proven,
  };
}

void apc_check_raw_monotone(const std::vector<SDDPIterationResult>& r)
{
  for (std::size_t i = 1; i < r.size(); ++i) {
    CAPTURE(i);
    const double prev = r[i - 1].lower_bound_raw;
    CHECK(r[i].lower_bound_raw
          >= prev - (1e-6 * std::max(1.0, std::abs(prev))));
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "aperture_fcut_cell_cut lower_bound: more cuts, LB never below skip")
{
  const auto skip = apc_run(ApertureFcutCellCut::skip);
  const auto lb = apc_run(ApertureFcutCellCut::lower_bound);
  REQUIRE_FALSE(skip.results.empty());
  REQUIRE_FALSE(lb.results.empty());
  const double lb_skip = skip.results.back().lower_bound_raw;
  const double lb_on = lb.results.back().lower_bound_raw;
  MESSAGE("LB skip=",
          lb_skip,
          " lower_bound=",
          lb_on,
          " cuts skip=",
          skip.stored_cuts,
          " lower_bound=",
          lb.stored_cuts);
  CHECK(lb.stored_cuts > skip.stored_cuts);
  CHECK(lb_on >= lb_skip - (1e-6 * std::max(1.0, std::abs(lb_skip))));
  apc_check_raw_monotone(lb.results);
}

TEST_CASE("aperture_fcut_cell_cut skip is reproducible")  // NOLINT
{
  const auto a = apc_run(ApertureFcutCellCut::skip);
  const auto b = apc_run(ApertureFcutCellCut::skip);
  REQUIRE(a.results.size() == b.results.size());
  CHECK(a.stored_cuts == b.stored_cuts);
  CHECK(a.results.back().lower_bound_raw
        == doctest::Approx(b.results.back().lower_bound_raw));
}

TEST_CASE(  // NOLINT
    "aperture_fcut_cell_cut: cut sharing and multicut stay monotone")
{
  for (const auto sharing : {CutSharingMode::none, CutSharingMode::multicut}) {
    for (const bool fcut_sharing : {false, true}) {
      CAPTURE(static_cast<int>(sharing));
      CAPTURE(fcut_sharing);
      const auto run =
          apc_run(ApertureFcutCellCut::lower_bound, sharing, fcut_sharing);
      REQUIRE_FALSE(run.results.empty());
      apc_check_raw_monotone(run.results);
      CHECK(std::isfinite(run.results.back().lower_bound_raw));
    }
  }
}

TEST_CASE("SddpOptions: aperture_fcut_cell_cut JSON and default")  // NOLINT
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_fcut_cell_cut": "skip"}},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_fcut_cell_cut() == ApertureFcutCellCut::skip);
  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_aperture_fcut_cell_cut() == ApertureFcutCellCut::lower_bound);
  CHECK_THROWS(std::ignore = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_fcut_cell_cut": "maybe"}},
    "system": {"name": "s"}
  })"));
}

// ─── Review fixes (Fable cut oracle, feat/sddp-cut-oracle §6) ──────────

TEST_CASE(  // NOLINT
    "aperture_cut_floor — alpha_min bounds the expectation, not each "
    "aperture")
{
  // Two apertures at 0.5: Q_1 = 0 (dropped, the cheap one), Q_2 = 100
  // (solved, cut alpha >= 100).  Q = 50, so alpha_min = 50 is a valid
  // bound on alpha, the EXPECTED cost-to-go.
  constexpr double alpha_min = 50.0;
  constexpr double q_true = (0.5 * 0.0) + (0.5 * 100.0);
  auto cut_q2 = SparseRow {
      .lowb = 100.0,
      .uppb = LinearProblem::DblMax,
  };
  cut_q2[apc_alpha] = 1.0;
  const auto assemble = [&](double floor)
  {
    return probability_preserving_aperture_cut(
        {cut_q2}, {0.5}, /*failed_weight=*/0.5, floor, apc_alpha);
  };

  SUBCASE("alpha_min as the per-aperture floor gives 75 > Q = 50")
  {
    const auto bad = assemble(alpha_min);
    CHECK(apc_alpha_at(bad, 0.0) == doctest::Approx(75.0));
    CHECK(apc_alpha_at(bad, 0.0) > q_true + 1.0);
  }
  SUBCASE("alpha_min is never the floor without the opt-in")
  {
    CHECK_FALSE(aperture_cut_floor(/*future_cost_nonnegative=*/false,
                                   /*use_alpha_min=*/false,
                                   alpha_min)
                    .has_value());
    CHECK(aperture_cut_floor(/*future_cost_nonnegative=*/true,
                             /*use_alpha_min=*/false,
                             alpha_min)
              .value_or(-1.0)
          == doctest::Approx(0.0));
    // The opt-in takes the user's word for a per-aperture bound.
    CHECK(aperture_cut_floor(/*future_cost_nonnegative=*/false,
                             /*use_alpha_min=*/true,
                             alpha_min)
              .value_or(-1.0)
          == doctest::Approx(alpha_min));
    CHECK(aperture_cut_floor(/*future_cost_nonnegative=*/true,
                             /*use_alpha_min=*/true,
                             -5.0)
              .value_or(-1.0)
          == doctest::Approx(0.0));
  }
  SUBCASE("the proven floor 0 gives a valid cut")
  {
    const auto floor = aperture_cut_floor(/*future_cost_nonnegative=*/true,
                                          /*use_alpha_min=*/false,
                                          alpha_min);
    REQUIRE(floor.has_value());
    CHECK(apc_alpha_at(assemble(floor.value_or(0.0)), 0.0) <= q_true + 1e-9);
  }
}

TEST_CASE(  // NOLINT
    "aperture_cut_floor — negative future cost: no floor, cut skipped")
{
  // Q_1 = -20 (a negative-cost unit after the source phase; dropped),
  // Q_2 = 30 (solved).  Q = 5.  alpha_floor_mode = auto cannot prove
  // non-negativity, so no floor is known and the cut is skipped.
  CHECK_FALSE(aperture_cut_floor(/*future_cost_nonnegative=*/false,
                                 /*use_alpha_min=*/false,
                                 std::nullopt)
                  .has_value());
  // Why: the floor 0 would over-estimate Q.
  auto cut_q2 = SparseRow {
      .lowb = 30.0,
      .uppb = LinearProblem::DblMax,
  };
  cut_q2[apc_alpha] = 1.0;
  const auto with_zero = probability_preserving_aperture_cut(
      {cut_q2}, {0.5}, /*failed_weight=*/0.5, /*floor=*/0.0, apc_alpha);
  constexpr double q_true = (0.5 * -20.0) + (0.5 * 30.0);
  CHECK(apc_alpha_at(with_zero, 0.0) == doctest::Approx(15.0));
  CHECK(apc_alpha_at(with_zero, 0.0) > q_true + 1.0);
}

TEST_CASE(  // NOLINT
    "aperture with no source scenario counts as dropped mass")
{
  const auto base = apc_run(ApertureFcutCellCut::lower_bound);
  const auto with_ghost = apc_run(ApertureFcutCellCut::lower_bound,
                                  CutSharingMode::none,
                                  /*fcut_sharing=*/false,
                                  /*no_source_aperture=*/true);
  // Every backward cell now has failed mass: it gets the
  // probability-preserving cut (floor = the opted-in alpha_min = 0),
  // never a cut silently renormalised over the four solvable apertures.
  CHECK(with_ghost.summary.renormalised_cuts == 0);
  CHECK(with_ghost.summary.lb_cuts > base.summary.lb_cuts);
  // The ghost's 1/5 of the mass sits at the floor 0 <= Q_k: the bound
  // can only be weaker than without the ghost.
  REQUIRE_FALSE(base.results.empty());
  REQUIRE_FALSE(with_ghost.results.empty());
  CHECK(with_ghost.results.front().lower_bound
        <= base.results.front().lower_bound + 1e-6);
}

TEST_CASE(  // NOLINT
    "no-source aperture, default floor: the alpha_floor_mode = auto proof")
{
  // No opt-in: the floor is 0 only through the non-negativity proof.
  const auto base = apc_run(ApertureFcutCellCut::lower_bound,
                            CutSharingMode::none,
                            /*fcut_sharing=*/false,
                            /*no_source_aperture=*/false,
                            /*floor_opt_in=*/false);
  const auto ghost = apc_run(ApertureFcutCellCut::lower_bound,
                             CutSharingMode::none,
                             /*fcut_sharing=*/false,
                             /*no_source_aperture=*/true,
                             /*floor_opt_in=*/false);
  REQUIRE(ghost.proven);  // every cost of this toy is >= 0
  CHECK(ghost.summary.renormalised_cuts == 0);
  CHECK(ghost.summary.lb_cuts > base.summary.lb_cuts);
  REQUIRE_FALSE(base.results.empty());
  REQUIRE_FALSE(ghost.results.empty());
  CHECK(ghost.results.front().lower_bound
        <= base.results.front().lower_bound + 1e-6);
}

TEST_CASE(  // NOLINT
    "negative future cost, default floor: dropped mass skips the cut")
{
  // A negative-cost unit defeats the proof and alpha_min is not opted
  // in: no floor, so every cell with dropped mass installs no cut.
  const auto run = apc_run(ApertureFcutCellCut::lower_bound,
                           CutSharingMode::none,
                           /*fcut_sharing=*/false,
                           /*no_source_aperture=*/true,
                           /*floor_opt_in=*/false,
                           /*negative_cost=*/true);
  CHECK_FALSE(run.proven);
  CHECK(run.summary.lb_cuts == 0);
  CHECK(run.summary.renormalised_cuts == 0);
  CHECK(run.summary.skipped_cuts > 0);
}

TEST_CASE(  // NOLINT
    "SddpOptions: aperture_drop_floor_alpha_min JSON and default")
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_drop_floor_alpha_min": true}},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_drop_floor_alpha_min());
  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK_FALSE(d.sddp_aperture_drop_floor_alpha_min());
}
