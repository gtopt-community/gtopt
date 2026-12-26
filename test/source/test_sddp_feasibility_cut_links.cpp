// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_feasibility_cut_links.cpp
 * @brief     Forward-pass feasibility cut with several coupled reservoirs
 *            (`feasibility_cut_links`)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `build_feasibility_cut_physical` builds the aggregated forward-pass
 * feasibility cut  Σ πᵢ xᵢ ≥ Σ πᵢ (v̂ᵢ + Δᵢ)  from the elastic Phase-1
 * clone.  The PLP rule (osicallsc.cpp) drops every link whose slack Δᵢ
 * barely moved.  With one reservoir that is harmless; with several
 * coupled reservoirs the dropped term πⱼ(xⱼ − v̂ⱼ) is what lets a larger
 * xⱼ compensate a smaller xᵢ, and dropping it removes feasible states.
 *
 * Fixture: N reservoirs feeding one shared demand,
 *   vfinᵢ = yᵢ + fᵢ − gᵢ,  vfinᵢ ≥ efin,  Σ wᵢ gᵢ ≥ D,
 * so the state set accepted by the LP is
 *   yᵢ ≥ efin − fᵢ  and  Σ wᵢ (yᵢ + fᵢ − efin) ≥ D.
 * With w = (2, 1) the Phase-1 repair of the trial (40, 40) is UNIQUE and
 * goes only through reservoir 1 (each unit of y₁ is worth two units of
 * demand) while the dual still prices reservoir 2 — a solver-independent
 * reproducer of the invalid PLP cut  x₁ ≥ 70, which removes the feasible
 * state (40, 100).
 *
 * Coverage:
 *  1. Validity of the default cut on brute-force grids (2 and 3 coupled
 *     reservoirs, unique and degenerate repairs, several trials).
 *  2. The PLP rule stays reachable and is provably invalid here.
 *  3. Single reservoir: both rules give the identical cut row.
 *  4. Option plumbing (enum, JSON, merge, PlanningOptionsLP, runtime).
 *  5. Two-reservoir SDDP with forward-pass feasibility cuts:
 *     LB ≤ UB, LB ≤ monolithic optimum, both rules reachable.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kFclEps = 1e-8;
constexpr double kFclTol = 1e-6;

/// N reservoirs, one shared demand  Σ wᵢ gᵢ ≥ D  (see the file header).
struct FclReservoirs
{
  static constexpr double efin = 50.0;
  static constexpr double upp = 200.0;

  LinearInterface li {};
  std::vector<ColIndex> ys {};
  std::vector<ColIndex> sources {};
  std::vector<StateVariable> svars {};
  std::vector<StateVarLink> links {};
  std::vector<double> trial_phys {};

  /// @p scales: per-reservoir LP column scale of the state column
  /// (physical = LP × scale; empty = all 1).  The physical problem, and
  /// so the feasible state set, does not depend on it.
  FclReservoirs(const std::vector<double>& weights,
                double inflow,
                double demand,
                const std::vector<double>& trial,
                const std::vector<double>& scales = {})
      : trial_phys(trial)
  {
    const auto n = weights.size();
    const auto scale_of = [&scales](std::size_t i)
    { return scales.empty() ? 1.0 : scales[i]; };
    svars.reserve(n);
    SparseRow dem;
    for (std::size_t i = 0; i < n; ++i) {
      // Structural columns and rows of a bare LinearInterface are
      // LP-raw: the state column y_LP = y / s carries the raw bound
      // upp / s and the raw coefficient −s in the balance row; `.scale`
      // records s so the physical setters and the cut builders see it.
      const double s = scale_of(i);
      const auto y = li.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = upp / s,
          .scale = s,
      });
      const auto f = li.add_col(SparseCol {
          .lowb = inflow,
          .uppb = inflow,
      });
      const auto g = li.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 1000.0,
          .cost = 1.0,
      });
      const auto vfin = li.add_col(SparseCol {
          .lowb = efin,
          .uppb = 1000.0,
      });
      SparseRow balance;  // vfin − y − f + g = 0
      balance[vfin] = 1.0;
      balance[y] = -s;
      balance[f] = -1.0;
      balance[g] = 1.0;
      balance.lowb = 0.0;
      balance.uppb = 0.0;
      (void)li.add_row(balance);  // NOLINT
      dem[g] = weights[i];
      ys.push_back(y);
      sources.emplace_back(static_cast<int>(500 + i));
      svars.emplace_back(
          StateVariable::LPKey {
              .scene_index = first_scene_index(),
              .phase_index = PhaseIndex {0},
          },
          sources.back(),
          /*var_scale=*/scale_of(i),
          LpContext {});
    }
    dem.lowb = demand;
    dem.uppb = LinearProblem::DblMax;
    (void)li.add_row(dem);  // NOLINT

    for (const auto y : ys) {
      li.set_col(y, upp);
    }
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());

    for (std::size_t i = 0; i < n; ++i) {
      // The link trial and the state's col_sol are LP-raw values.
      const double trial_raw = trial[i] / scale_of(i);
      li.set_col(ys[i], trial[i]);
      svars[i].set_col_sol(trial_raw);
      links.push_back(StateVarLink {
          .source_col = sources[i],
          .dependent_col = ys[i],
          .target_phase_index = PhaseIndex {1},
          .trial_value = trial_raw,
          .source_low = 0.0,
          .source_upp = upp,
          .state_var = &svars[i],
      });
    }
  }

  /// Whether the LP accepts the incoming state @p v (restores the trial).
  [[nodiscard]] bool feasible_at(const std::vector<double>& v)
  {
    for (std::size_t i = 0; i < ys.size(); ++i) {
      li.set_col(ys[i], v[i]);
    }
    const auto r = li.resolve(SolverOptions {});
    const bool ok = r.has_value() && li.is_optimal();
    for (std::size_t i = 0; i < ys.size(); ++i) {
      li.set_col(ys[i], trial_phys[i]);
    }
    return ok;
  }

  [[nodiscard]] double lhs(const SparseRow& cut,
                           const std::vector<double>& v) const
  {
    double s = 0.0;
    for (std::size_t i = 0; i < sources.size(); ++i) {
      if (const auto it = cut.cmap.find(sources[i]); it != cut.cmap.end()) {
        s += it->second * v[i];
      }
    }
    return s;
  }

  [[nodiscard]] bool keeps(const SparseRow& cut,
                           const std::vector<double>& v) const
  {
    return lhs(cut, v) >= cut.lowb - (kFclTol * (1.0 + std::abs(cut.lowb)));
  }

  /// Elastic Phase-1 clone + aggregated forward-pass cut (default rule).
  [[nodiscard]] SparseRow default_cut()
  {
    auto elastic = elastic_filter_solve(li, links, 1.0, SolverOptions {});
    auto& res = test_support::require_value(elastic);
    REQUIRE(res.solved);
    return build_feasibility_cut_physical(
        links, res.link_infos, res.clone, kFclEps, 0);
  }
};

/// Count the grid states (step 10, box [0, 200]²) the LP accepts and the
/// cut removes.
[[nodiscard]] std::pair<int, int> grid2(FclReservoirs& fx, const SparseRow& cut)
{
  int feasible = 0;
  int removed = 0;
  for (int k1 = 0; k1 <= 20; ++k1) {
    for (int k2 = 0; k2 <= 20; ++k2) {
      const std::vector<double> v {10.0 * k1, 10.0 * k2};
      if (!fx.feasible_at(v)) {
        continue;
      }
      ++feasible;
      if (!fx.keeps(cut, v)) {
        ++removed;
      }
    }
  }
  return {feasible, removed};
}

}  // namespace

// ─── 1. Reproducer ─────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "Forward fcut - 2 coupled reservoirs: default cut keeps every "
    "feasible state")
{
  // w = (2, 1), f = 10, D = 60: feasible iff yᵢ ≥ 40 and
  // 2 (y₁ − 40) + (y₂ − 40) ≥ 60.  Trial (40, 40) is infeasible and its
  // unique Phase-1 repair lifts y₁ alone to 70.
  FclReservoirs fx {{2.0, 1.0}, 10.0, 60.0, {40.0, 40.0}};
  REQUIRE_FALSE(fx.feasible_at({40.0, 40.0}));
  REQUIRE(fx.feasible_at({40.0, 100.0}));

  const auto cut = fx.default_cut();
  CAPTURE(cut.lowb);
  CHECK_FALSE(fx.keeps(cut, {40.0, 40.0}));
  CHECK(fx.keeps(cut, {40.0, 100.0}));  // removed by the PLP rule
  CHECK(fx.keeps(cut, {70.0, 40.0}));

  const auto [feasible, removed] = grid2(fx, cut);
  CHECK(feasible > 0);
  CHECK(removed == 0);
}

TEST_CASE(  // NOLINT
    "Forward fcut - PLP rule stays reachable and removes feasible "
    "states")
{
  FclReservoirs fx {{2.0, 1.0}, 10.0, 60.0, {40.0, 40.0}};
  auto elastic = elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
  auto& res = test_support::require_value(elastic);
  REQUIRE(res.solved);

  const auto plp = build_feasibility_cut_physical(fx.links,
                                                  res.link_infos,
                                                  res.clone,
                                                  kFclEps,
                                                  0,
                                                  FeasibilityCutLinks::plp);
  const auto all = build_feasibility_cut_physical(fx.links,
                                                  res.link_infos,
                                                  res.clone,
                                                  kFclEps,
                                                  0,
                                                  FeasibilityCutLinks::all);

  // The unique repair moves only reservoir 1: the PLP rule keeps
  // x₁ ≥ 70 and loses reservoir 2, which the dual still prices.
  REQUIRE(plp.cmap.size() == 1);
  REQUIRE(plp.cmap.contains(fx.sources[0]));
  const double pi1 = plp.cmap.at(fx.sources[0]);
  REQUIRE(pi1 > 0.0);
  CHECK(plp.lowb / pi1 == doctest::Approx(70.0));
  CHECK_FALSE(fx.keeps(plp, {40.0, 100.0}));  // feasible, yet cut off
  const auto [feasible, removed] = grid2(fx, plp);
  CHECK(feasible > 0);
  CHECK(removed > 0);

  // The full cut shares the PLP coefficient of reservoir 1 and adds
  // reservoir 2: π₂ > 0 and π₂/π₁ ≥ 1/2 (the demand weight ratio).
  REQUIRE(all.cmap.size() == 2);
  CHECK(all.cmap.at(fx.sources[0]) == doctest::Approx(pi1));
  const double pi2 = all.cmap.at(fx.sources[1]);
  CHECK(pi2 / pi1 >= 0.5 - 1e-9);
  CHECK(all.lowb == doctest::Approx(plp.lowb + (pi2 * 40.0)));
  CHECK(grid2(fx, all).second == 0);
}

TEST_CASE(  // NOLINT
    "Forward fcut - default cut: valid on the grid, removes the trial")
{
  struct Case
  {
    std::vector<double> w;
    double demand;
    std::vector<double> trial;
  };
  // Unique and degenerate repairs (w = (1, 1) ties both reservoirs), trials
  // below each individual floor, on one floor and inside the box.
  const std::vector<Case> cases {
      {.w = {2.0, 1.0}, .demand = 60.0, .trial = {40.0, 40.0}},
      {.w = {2.0, 1.0}, .demand = 60.0, .trial = {0.0, 0.0}},
      {.w = {2.0, 1.0}, .demand = 60.0, .trial = {40.0, 10.0}},
      {.w = {1.0, 2.0}, .demand = 90.0, .trial = {60.0, 50.0}},
      {.w = {1.0, 1.0}, .demand = 60.0, .trial = {40.0, 40.0}},
      {.w = {1.0, 1.0}, .demand = 60.0, .trial = {10.0, 150.0}},
      {.w = {1.0, 1.0}, .demand = 60.0, .trial = {150.0, 10.0}},
      {.w = {3.0, 1.0}, .demand = 100.0, .trial = {50.0, 80.0}},
  };
  for (const auto& c : cases) {
    CAPTURE(c.w[0]);
    CAPTURE(c.w[1]);
    CAPTURE(c.demand);
    CAPTURE(c.trial[0]);
    CAPTURE(c.trial[1]);
    FclReservoirs fx {c.w, 10.0, c.demand, c.trial};
    REQUIRE_FALSE(fx.feasible_at(c.trial));
    const auto cut = fx.default_cut();
    CHECK_FALSE(cut.cmap.empty());
    CHECK(cut.uppb >= LinearProblem::DblMax);
    CHECK_FALSE(fx.keeps(cut, c.trial));
    const auto [feasible, removed] = grid2(fx, cut);
    CHECK(feasible > 0);
    CHECK(removed == 0);
  }
}

TEST_CASE(  // NOLINT
    "Forward fcut - 3 coupled reservoirs: default cut valid on the grid")
{
  for (const auto& trial : {std::vector<double> {40.0, 40.0, 40.0},
                            std::vector<double> {40.0, 80.0, 40.0},
                            std::vector<double> {0.0, 60.0, 40.0}})
  {
    CAPTURE(trial[0]);
    CAPTURE(trial[1]);
    CAPTURE(trial[2]);
    FclReservoirs fx {{3.0, 2.0, 1.0}, 10.0, 150.0, trial};
    REQUIRE_FALSE(fx.feasible_at(trial));
    const auto cut = fx.default_cut();
    CHECK_FALSE(fx.keeps(cut, trial));
    int feasible = 0;
    int removed = 0;
    for (int k1 = 0; k1 <= 10; ++k1) {
      for (int k2 = 0; k2 <= 10; ++k2) {
        for (int k3 = 0; k3 <= 10; ++k3) {
          const std::vector<double> v {20.0 * k1, 20.0 * k2, 20.0 * k3};
          if (!fx.feasible_at(v)) {
            continue;
          }
          ++feasible;
          if (!fx.keeps(cut, v)) {
            ++removed;
          }
        }
      }
    }
    CHECK(feasible > 0);
    CHECK(removed == 0);
  }
}

TEST_CASE(  // NOLINT
    "Forward fcut - single reservoir: both rules give the same row")
{
  // One reservoir: the repaired link is the only priced one, so the PLP
  // filter never fires and the rows are identical (coefficients and RHS).
  int compared = 0;
  for (const double inflow : {0.0, 10.0, 25.0}) {
    for (const double trial : {0.0, 20.0, 40.0, 60.0}) {
      CAPTURE(inflow);
      CAPTURE(trial);
      FclReservoirs fx {{1.0}, inflow, 30.0, {trial}};
      if (fx.feasible_at({trial})) {
        continue;
      }
      auto elastic =
          elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
      auto& res = test_support::require_value(elastic);
      REQUIRE(res.solved);
      const auto all = build_feasibility_cut_physical(
          fx.links, res.link_infos, res.clone, kFclEps, 0);
      const auto plp = build_feasibility_cut_physical(fx.links,
                                                      res.link_infos,
                                                      res.clone,
                                                      kFclEps,
                                                      0,
                                                      FeasibilityCutLinks::plp);
      CHECK(all.cmap == plp.cmap);
      CHECK(all.lowb == plp.lowb);
      CHECK(all.uppb == plp.uppb);
      REQUIRE(all.cmap.size() == 1);
      // x ≥ efin + demand − inflow, exactly.
      const double pi = all.cmap.at(fx.sources[0]);
      CHECK(all.lowb / pi
            == doctest::Approx(FclReservoirs::efin + 30.0 - inflow));
      ++compared;
    }
  }
  CHECK(compared > 0);
}

TEST_CASE(  // NOLINT
    "Forward fcut - zero-slack priced link is dropped only by plp")
{
  // Trial (40, 40) with w = (2, 1): reservoir 2 has Δ₂ = 0 but π₂ > 0.
  // The cut_coeff_eps threshold still drops genuinely unpriced links in
  // both rules: with a huge eps nothing survives.
  FclReservoirs fx {{2.0, 1.0}, 10.0, 60.0, {40.0, 40.0}};
  auto elastic = elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
  auto& res = test_support::require_value(elastic);
  REQUIRE(res.solved);
  for (const auto rule : {FeasibilityCutLinks::all, FeasibilityCutLinks::plp}) {
    const auto huge = build_feasibility_cut_physical(
        fx.links, res.link_infos, res.clone, 1e9, 0, rule);
    CHECK(huge.cmap.empty());
  }
  const auto all = build_feasibility_cut_physical(fx.links,
                                                  res.link_infos,
                                                  res.clone,
                                                  kFclEps,
                                                  0,
                                                  FeasibilityCutLinks::all);
  CHECK(all.cmap.contains(fx.sources[1]));
  const auto plp = build_feasibility_cut_physical(fx.links,
                                                  res.link_infos,
                                                  res.clone,
                                                  kFclEps,
                                                  0,
                                                  FeasibilityCutLinks::plp);
  CHECK_FALSE(plp.cmap.contains(fx.sources[1]));
}

// ─── 3b. Hand-derived elastic-filter certificates
// ───────────────────────────────────
//
// Fixture (penalty 1, unit slack cost per PHYSICAL unit): the Phase-1 LP
//   w(v̂) = min Σᵢ (supᵢ + sdnᵢ)
//          s.t. yᵢ + supᵢ − sdnᵢ = v̂ᵢ           (fixing rows, dual −πᵢ)
//               yᵢ + f − gᵢ ≥ efin              (vfinᵢ ≥ efin)
//               Σ wᵢ gᵢ ≥ D                     (demand, dual μ ≥ 0)
// At a trial with every yᵢ strictly above its floor efin − f = 40, the
// floors are slack, so the cheapest repair lifts the reservoir with the
// largest wᵢ: sdn₁ = (D − Σ wᵢ (v̂ᵢ − 40)) / w₁.  Dual feasibility of
// sdn₁ (basic) gives μ = 1 / w₁, and the fixing-row multipliers are
// πᵢ = wᵢ μ = wᵢ / w₁ — the elastic-filter certificate of the infeasible trial.
// The cut  Σ πᵢ xᵢ ≥ Σ πᵢ v̂ᵢ + w(v̂)  is, after multiplying by w₁,
// exactly the facet  Σ wᵢ xᵢ ≥ D + 40 Σ wᵢ  of the feasible state set.

TEST_CASE(  // NOLINT
    "Forward fcut - 2 reservoirs: coefficients equal the hand-derived "
    "elastic-filter certificate")
{
  // w = (2, 1), D = 60, trial (50, 50): deficit 60 − (20 + 10) = 30 →
  // sdn₁ = 15, w(v̂) = 15, μ = 1/2, π = (1, 1/2),
  // RHS = 1·50 + ½·50 + 15 = 90  ⇔  2 x₁ + x₂ ≥ 180.
  // The LP column scales must not change the PHYSICAL cut (the
  // fixing-row dual is per LP unit and has to be divided by col_scale).
  for (const auto& scales : {std::vector<double> {1.0, 1.0},
                             std::vector<double> {10.0, 1.0},
                             std::vector<double> {1.0, 100.0},
                             std::vector<double> {0.1, 1000.0}})
  {
    CAPTURE(scales[0]);
    CAPTURE(scales[1]);
    FclReservoirs fx {{2.0, 1.0}, 10.0, 60.0, {50.0, 50.0}, scales};
    REQUIRE_FALSE(fx.feasible_at({50.0, 50.0}));
    REQUIRE(fx.feasible_at({65.0, 50.0}));
    REQUIRE(fx.feasible_at({40.0, 100.0}));
    const auto cut = fx.default_cut();
    REQUIRE(cut.cmap.size() == 2);
    CHECK(cut.cmap.at(fx.sources[0]) == doctest::Approx(1.0));
    CHECK(cut.cmap.at(fx.sources[1]) == doctest::Approx(0.5));
    CHECK(cut.lowb == doctest::Approx(90.0));
    CHECK(cut.uppb >= LinearProblem::DblMax);
    // The facet: both extreme feasible states sit ON the cut.
    CHECK(fx.lhs(cut, {65.0, 50.0}) == doctest::Approx(cut.lowb));
    CHECK(fx.lhs(cut, {40.0, 100.0}) == doctest::Approx(cut.lowb));
    const auto [feasible, removed] = grid2(fx, cut);
    // yᵢ = 40 + 10 kᵢ (kᵢ = 0..16) with 2 k₁ + k₂ ≥ 6: 17² − 12 = 277
    // grid states, the same under every scaling.
    CHECK(feasible == 277);
    CHECK(removed == 0);
  }
}

TEST_CASE(  // NOLINT
    "Forward fcut - 3 reservoirs: coefficients equal the hand-derived "
    "elastic-filter certificate")
{
  // w = (3, 2, 1), D = 150, trial (60, 60, 60): deficit 150 − 120 = 30 →
  // sdn₁ = 10, μ = 1/3, π = (1, 2/3, 1/3),
  // RHS = 60 + 40 + 20 + 10 = 130  ⇔  3 x₁ + 2 x₂ + x₃ ≥ 390.
  for (const auto& scales : {std::vector<double> {1.0, 1.0, 1.0},
                             std::vector<double> {100.0, 1.0, 0.1}})
  {
    CAPTURE(scales[0]);
    FclReservoirs fx {{3.0, 2.0, 1.0}, 10.0, 150.0, {60.0, 60.0, 60.0}, scales};
    REQUIRE_FALSE(fx.feasible_at({60.0, 60.0, 60.0}));
    const auto cut = fx.default_cut();
    REQUIRE(cut.cmap.size() == 3);
    CHECK(cut.cmap.at(fx.sources[0]) == doctest::Approx(1.0));
    CHECK(cut.cmap.at(fx.sources[1]) == doctest::Approx(2.0 / 3.0));
    CHECK(cut.cmap.at(fx.sources[2]) == doctest::Approx(1.0 / 3.0));
    CHECK(cut.lowb == doctest::Approx(130.0));
    // Feasible states on the facet are kept, with any mix of reservoirs.
    for (const auto& v : {std::vector<double> {70.0, 60.0, 60.0},
                          std::vector<double> {40.0, 100.0, 70.0},
                          std::vector<double> {40.0, 40.0, 190.0}})
    {
      REQUIRE(fx.feasible_at(v));
      CHECK(fx.keeps(cut, v));
      CHECK(fx.lhs(cut, v) == doctest::Approx(cut.lowb));
    }
  }
}

TEST_CASE(  // NOLINT
    "Forward fcut - per-LP-unit duals on mixed scales remove feasible "
    "states")
{
  // Reproduces the scale half: with the raw (per-LP-unit) fixing
  // row dual π_LP = π_phys · s, the 2-reservoir row on scales (10, 1)
  // would read  10 x₁ + ½ x₂ ≥ 675, which cuts off the feasible state
  // (40, 100) (LHS 450).  The physical row  x₁ + ½ x₂ ≥ 90  keeps it.
  FclReservoirs fx {{2.0, 1.0}, 10.0, 60.0, {50.0, 50.0}, {10.0, 1.0}};
  REQUIRE(fx.feasible_at({40.0, 100.0}));
  SparseRow per_lp_unit;
  per_lp_unit.lowb = 0.0;
  const auto cut = fx.default_cut();
  for (std::size_t i = 0; i < fx.sources.size(); ++i) {
    const double s = fx.li.get_col_scale(fx.ys[i]);
    const double pi_lp = cut.cmap.at(fx.sources[i]) * s;
    per_lp_unit[fx.sources[i]] = pi_lp;
    // Repaired physical state: y₁ lifted to 65, y₂ untouched at 50.
    const double repaired = (i == 0) ? 65.0 : 50.0;
    per_lp_unit.lowb += pi_lp * repaired;
  }
  CHECK(per_lp_unit.lowb == doctest::Approx(675.0));
  CHECK_FALSE(fx.keeps(per_lp_unit, {40.0, 100.0}));
  CHECK(fx.keeps(cut, {40.0, 100.0}));
  CHECK(grid2(fx, per_lp_unit).second > 0);
  CHECK(grid2(fx, cut).second == 0);
}

// ─── 4. Option plumbing ─────────────────────────────────────────────────────

TEST_CASE("FeasibilityCutLinks - names, default, JSON, merge")  // NOLINT
{
  CHECK(enum_name(FeasibilityCutLinks::all) == "all");
  CHECK(enum_name(FeasibilityCutLinks::plp) == "plp");
  CHECK(enum_from_name<FeasibilityCutLinks>("all") == FeasibilityCutLinks::all);
  CHECK(enum_from_name<FeasibilityCutLinks>("plp") == FeasibilityCutLinks::plp);
  CHECK_FALSE(enum_from_name<FeasibilityCutLinks>("reduced").has_value());
  CHECK(default_feasibility_cut_links == FeasibilityCutLinks::all);
  CHECK(SDDPOptions {}.feasibility_cut_links == FeasibilityCutLinks::all);

  SUBCASE("parse and round-trip")
  {
    const auto opts = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"feasibility_cut_links": "plp"})"});
    CHECK(opts.feasibility_cut_links == FeasibilityCutLinks::plp);
    const auto json = daw::json::to_json(opts);
    CHECK(json.find(R"("feasibility_cut_links":"plp")") != std::string::npos);
    const auto back = daw::json::from_json<SddpOptions>(json);
    CHECK(back.feasibility_cut_links == FeasibilityCutLinks::plp);
  }
  SUBCASE("absent stays unset")
  {
    const auto opts =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(opts.feasibility_cut_links.has_value());
  }
  SUBCASE("unknown name is rejected")
  {
    CHECK_THROWS((void)daw::json::from_json<SddpOptions>(
        std::string_view {R"({"feasibility_cut_links": "some"})"}));
  }
  SUBCASE("merge: overlay wins, unset keeps the base")
  {
    SddpOptions base {};
    SddpOptions overlay {};
    overlay.feasibility_cut_links = FeasibilityCutLinks::plp;
    base.merge(std::move(overlay));
    CHECK(base.feasibility_cut_links == FeasibilityCutLinks::plp);
    base.merge(SddpOptions {});
    CHECK(base.feasibility_cut_links == FeasibilityCutLinks::plp);
  }
  SUBCASE("PlanningOptionsLP accessor")
  {
    CHECK(PlanningOptionsLP {}.sddp_feasibility_cut_links()
          == FeasibilityCutLinks::all);
    PlanningOptions popts;
    popts.sddp_options.feasibility_cut_links = FeasibilityCutLinks::plp;
    CHECK(PlanningOptionsLP {popts}.sddp_feasibility_cut_links()
          == FeasibilityCutLinks::plp);
  }
}

// ─── 5. SDDP with forward-pass feasibility cuts ─────────────────────────────

namespace
{

struct FclRun
{
  bool ok {false};
  int iterations {0};
  int fcuts {0};
  double max_lb_minus_ub {-std::numeric_limits<double>::infinity()};
  double last_lb {0.0};
  double last_ub {0.0};
  std::vector<std::pair<double, std::vector<std::pair<ColIndex, double>>>>
      fcut_rows {};
};

[[nodiscard]] FclRun fcl_run_sddp(Planning planning, FeasibilityCutLinks rule)
{
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 30;
  opts.convergence_tol = 1e-4;
  opts.min_iterations = 3;
  opts.convergence_mode = ConvergenceMode::gap_only;
  opts.elastic_filter_mode = ElasticFilterMode::single_cut;
  opts.multi_cut_threshold = -1;
  opts.forward_max_attempts = 200;
  opts.forward_fail_stop = false;
  opts.enable_api = false;
  opts.cut_coeff_eps = 1e-6;
  opts.elastic_penalty = 1e2;
  opts.feasibility_cut_links = rule;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  FclRun run;
  if (!results.has_value() || results->empty()) {
    return run;
  }
  run.ok = true;
  run.iterations = static_cast<int>(results->size());
  for (const auto& it : *results) {
    run.max_lb_minus_ub =
        std::max(run.max_lb_minus_ub,
                 (it.lower_bound - it.upper_bound)
                     / std::max(1.0, std::abs(it.upper_bound)));
  }
  run.last_lb = results->back().lower_bound;
  run.last_ub = results->back().upper_bound;
  for (const auto& c : sddp.stored_cuts()) {
    if (c.type == CutType::Feasibility) {
      ++run.fcuts;
      run.fcut_rows.emplace_back(c.rhs, c.coefficients);
    }
  }
  return run;
}

/// Global optimum of @p planning: every stage merged into ONE phase, so
/// the whole horizon is a single LP with no state hand-off.
[[nodiscard]] double fcl_global_optimum(Planning planning)
{
  planning.simulation.phase_array = {
      Phase {
          .uid = Uid {1},
          .first_stage = 0,
          .count_stage = planning.simulation.stage_array.size(),
      },
  };
  PlanningLP plp(std::move(planning));
  const auto r = plp.resolve();
  REQUIRE(r.has_value());
  return plp.system(first_scene_index(), PhaseIndex {0})
      .linear_interface()
      .get_obj_value();
}

/// Two reservoirs in a hydro CASCADE (e2e reproducer):
///
///   inflow → [rsv_up] --ww_up/tur_up--> [rsv_dn] --ww_dn/tur_dn--> drain
///
/// rsv_up has flow_conversion_rate 0.5, so one hm³ stored upstream
/// releases two flow units that pass BOTH turbines; rsv_dn converts 1:1.
/// ww_dn has a mandatory discharge fmin = 2 flow/h (8 per 4-block phase),
/// so a phase is feasible only when  2 v_up + v_dn + inflow_dn ≥ 8:  the
/// feasible set of the incoming state couples both reservoirs with
/// weights (2, 1).  Iteration 0 drains both reservoirs in phase 0 (cheap
/// hydro, no future cost yet), the phase-1 trial (0, 0) is infeasible
/// and its UNIQUE cheapest repair lifts rsv_up alone while the dual still
/// prices rsv_dn at ½ — the case where the PLP link filter writes the
/// invalid  x_up ≥ v̂_up + Δ.
///
/// @p up_energy_scale puts rsv_up's energy on its own LP scale
/// (`variable_scales`), so the two links of one cut live on different
/// LP units (the scale half).
[[nodiscard]] Planning make_cascade_fcut_planning(double up_energy_scale)
{
  constexpr std::size_t num_phases = 3;
  constexpr std::size_t blocks_per_phase = 4;

  Simulation simulation = {
      .block_array = make_uniform_blocks(num_phases * blocks_per_phase, 1.0),
      .stage_array = make_uniform_stages(num_phases, blocks_per_phase),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array = make_single_stage_phases(num_phases),
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  if (up_energy_scale != 1.0) {
    options.variable_scales.push_back(VariableScale {
        .class_name = "Reservoir",
        .variable = "energy",
        .uid = Uid {1},
        .scale = up_energy_scale,
    });
  }

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_fcut_582_cascade",
              .bus_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "b1",
                      },
                  },
              .demand_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "load1",
                          .bus = Uid {1},
                          .capacity = 80.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "g_up",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "g_dn",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {3},
                          .name = "thermal",
                          .bus = Uid {1},
                          .gcost = 100.0,
                          .capacity = 500.0,
                      },
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_up",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_dn",
                      },
                      {
                          .uid = Uid {99},
                          .name = "j_drain",
                          .drain = true,
                      },
                  },
              .waterway_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "ww_up",
                          .junction_a = Uid {1},
                          .junction_b = Uid {2},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "ww_dn",
                          .junction_a = Uid {2},
                          .junction_b = Uid {99},
                          .fmin = 2.0,
                          .fmax = 100.0,
                      },
                  },
              .flow_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "inflow_dn",
                          .direction = 1,
                          .junction = Uid {2},
                          .discharge = 1.0,
                      },
                  },
              .reservoir_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "rsv_up",
                          .junction = Uid {1},
                          .capacity = 100.0,
                          .emin = 0.0,
                          .emax = 100.0,
                          .eini = 20.0,
                          .fmin = -1000.0,
                          .fmax = +1000.0,
                          .flow_conversion_rate = 0.5,
                      },
                      {
                          .uid = Uid {2},
                          .name = "rsv_dn",
                          .junction = Uid {2},
                          .capacity = 100.0,
                          .emin = 0.0,
                          .emax = 100.0,
                          .eini = 10.0,
                          .fmin = -1000.0,
                          .fmax = +1000.0,
                          .flow_conversion_rate = 1.0,
                      },
                  },
              .turbine_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "tur_up",
                          .waterway = Uid {1},
                          .generator = Uid {1},
                          .production_factor = 1.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "tur_dn",
                          .waterway = Uid {2},
                          .generator = Uid {2},
                          .production_factor = 1.0,
                      },
                  },
          },
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "Forward fcut - 2-reservoir SDDP: LB <= UB and LB <= optimum")
{
  const std::vector<std::pair<std::string, Planning>> fixtures {
      {"backtracking_recovery",
       make_backtracking_recovery_two_reservoir_planning(2.0)},
      {"forced_infeasibility",
       make_two_reservoir_forced_infeasibility_planning()},
  };
  int total_fcuts = 0;
  for (const auto& [name, planning] : fixtures) {
    CAPTURE(name);
    const double mono = fcl_global_optimum(Planning {planning});
    CAPTURE(mono);
    for (const auto rule : {FeasibilityCutLinks::all, FeasibilityCutLinks::plp})
    {
      CAPTURE(enum_name(rule));
      const auto run = fcl_run_sddp(Planning {planning}, rule);
      REQUIRE(run.ok);
      CAPTURE(run.iterations);
      CAPTURE(run.fcuts);
      CAPTURE(run.last_lb);
      CAPTURE(run.last_ub);
      CHECK(run.max_lb_minus_ub <= 1e-6);
      CHECK(std::isfinite(run.last_ub));
      if (rule == FeasibilityCutLinks::all) {
        // A valid cut set never lifts the lower bound above the optimum.
        CHECK(run.last_lb <= (mono * (1.0 + 1e-6)) + 1e-6);
      }
      total_fcuts += run.fcuts;
    }
  }
  CHECK(total_fcuts > 0);
}

TEST_CASE(  // NOLINT
    "Forward fcut - single-reservoir SDDP: both rules identical")
{
  const auto all = fcl_run_sddp(make_forced_infeasibility_planning(),
                                FeasibilityCutLinks::all);
  const auto plp = fcl_run_sddp(make_forced_infeasibility_planning(),
                                FeasibilityCutLinks::plp);
  REQUIRE(all.ok);
  REQUIRE(plp.ok);
  CHECK(all.fcuts > 0);
  CHECK(all.iterations == plp.iterations);
  CHECK(all.last_lb == doctest::Approx(plp.last_lb).epsilon(1e-12));
  CHECK(all.last_ub == doctest::Approx(plp.last_ub).epsilon(1e-12));
  CHECK(all.fcut_rows == plp.fcut_rows);
  CHECK(all.max_lb_minus_ub <= 1e-6);
}

TEST_CASE(  // NOLINT
    "Forward fcut - cascade SDDP: LB <= UB and bounds match the "
    "monolithic optimum")
{
  for (const double up_scale : {1.0, 10.0, 0.01}) {
    CAPTURE(up_scale);
    const auto planning = make_cascade_fcut_planning(up_scale);
    const double mono = fcl_global_optimum(Planning {planning});
    CAPTURE(mono);
    for (const auto rule : {FeasibilityCutLinks::all, FeasibilityCutLinks::plp})
    {
      CAPTURE(enum_name(rule));
      const auto run = fcl_run_sddp(Planning {planning}, rule);
      REQUIRE(run.ok);
      CAPTURE(run.iterations);
      CAPTURE(run.fcuts);
      CAPTURE(run.last_lb);
      CAPTURE(run.last_ub);
      if (rule == FeasibilityCutLinks::all) {
        CHECK(run.fcuts > 0);
        CHECK(run.max_lb_minus_ub <= 1e-6);
        const double tol = 1e-5 * std::max(1.0, std::abs(mono));
        CHECK(run.last_lb == doctest::Approx(mono).epsilon(1e-5));
        CHECK(run.last_ub == doctest::Approx(mono).epsilon(1e-5));
        CHECK(run.last_lb <= mono + tol);
      }
    }
  }
}
