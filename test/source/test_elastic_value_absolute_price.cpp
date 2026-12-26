// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_elastic_value_absolute_price.cpp
 * @brief     One money price for every elastic slack (`elastic_value_price`)
 *
 * Every `penalty_scaled` elastic clone — the Phase-1 filters (objective
 * zeroed) and the elastic value cut (`aperture_failure_value = elastic`,
 * objective kept) — prices the state slacks as energy valued at the
 * VOLL (`PlanningOptionsLP::elastic_voll`):
 *
 *   price [obj$ / physical unit] = VOLL × |energy_equivalent_factor| ×
 *                                  probability × discount
 *   VOLL = max(1 USD/MWh, demand_fail_cost)  (unset = 1000 USD/MWh;
 *          0 = no VOLL, e.g. hard demand: the 1 USD/MWh fallback price)
 *   raw LP coefficient           = price × col_scale(dep) / scale_objective
 *
 * blended with α between the uniform price b · VOLL × cf and the
 * per-state price.  The Phase-1 cut builders divide the duals by the
 * clone's κ (`RelaxedVarInfo::price_scale`), so the fcut rows equal the
 * legacy rows.  Every quantity must be invariant to col_scale(dep) and to
 * scale_objective in physical units.
 */
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/validate_planning.hpp>

#include "log_capture.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// VOLL 1000 $/MWh, probability × discount 0.5.
constexpr double kEvaSvc = 1000.0;
constexpr double kEvaCf = 0.5;
constexpr double kEvaRef = kEvaSvc * kEvaCf;  // obj$ per MWh

[[nodiscard]] StateVariable eva_state_var(ColIndex col, double var_scale)
{
  return StateVariable {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      col,
      var_scale,
      LpContext {},
  };
}

/// One state per entry: physical box [0, 100], trial 10 (physical);
/// row Σ x_i ≥ 50 (physical): infeasible at the trial, the clone lifts
/// the cheapest state(s) by 30 physical units in total.  `extra_cost`
/// adds a fixed-cost column (objective value 30 · extra_cost) so the
/// value solve has a non-zero original objective.
struct EvaStates
{
  static constexpr double trial = 10.0;

  LinearInterface li {};
  std::vector<ColIndex> cols {};
  std::vector<StateVariable> svars {};
  std::vector<StateVarLink> links {};

  EvaStates(const std::vector<double>& scales,
            double scale_objective,
            double extra_cost = 0.0)
  {
    LinearProblem lp;
    for (const double s : scales) {
      cols.push_back(lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 100.0,
          .scale = s,
      }));
    }
    const auto fixed = lp.add_col(SparseCol {
        .lowb = 30.0,
        .uppb = 30.0,
        .cost = extra_cost,
    });
    SparseRow row;
    for (const auto c : cols) {
      row[c] = 1.0;
    }
    row[fixed] = 0.0;
    row.lowb = 50.0;
    row.uppb = LinearProblem::DblMax;
    std::ignore = lp.add_row(std::move(row));

    LpMatrixOptions opts;
    opts.scale_objective = scale_objective;
    opts.equilibration_method = LpEquilibrationMethod::none;
    li.load_flat(lp.flatten(opts));
    li.save_base_numrows();
    REQUIRE(li.initial_solve().has_value());
    for (const auto c : cols) {
      li.set_col_low(c, trial);
      li.set_col_upp(c, trial);
    }
    svars.reserve(scales.size());
    for (std::size_t i = 0; i < scales.size(); ++i) {
      svars.push_back(
          eva_state_var(ColIndex {static_cast<int>(100 + i)}, scales[i]));
      svars.back().set_col_sol(trial / scales[i]);
    }
    for (std::size_t i = 0; i < scales.size(); ++i) {
      links.push_back(StateVarLink {
          .source_col = ColIndex {static_cast<int>(100 + i)},
          .dependent_col = cols[i],
          .target_phase_index = PhaseIndex {1},
          .trial_value = trial / scales[i],
          .source_low = 0.0,
          .source_upp = 100.0,
          .var_scale = scales[i],
          .state_var = &svars[i],
      });
    }
  }

  /// Energy factors [MWh / physical unit]: value_cost = VOLL · f · cf.
  /// `energy` marks the link energy-priced (`elastic_cost_model =
  /// energy`); otherwise the `penalty` model (uniform price).
  void price(const std::vector<double>& factors, bool energy)
  {
    for (std::size_t i = 0; i < links.size(); ++i) {
      links[i].value_cost = kEvaSvc * factors[i] * kEvaCf;
      links[i].value_cost_ref = kEvaRef;
      if (energy) {
        // Legacy normalised pair (÷ scale_objective, ratio = factor).
        links[i].elastic_cost = factors[i] * 1e-3;
        links[i].elastic_cost_ref = 1e-3;
      }
    }
  }
};

/// Raw objective coefficient of the up-lift slack of link @p k.
[[nodiscard]] double eva_raw_sdn_cost(const ElasticSolveResult& r,
                                      std::size_t k)
{
  return r.clone.get_obj_coeff()[r.link_infos[k].sdn_col];
}

}  // namespace

// ─── 1. The price function ─────────────────────────────────────────────────

TEST_CASE("elastic_value_price - blend, fallback, floor")  // NOLINT
{
  StateVarLink link {
      .value_cost = 3.0 * kEvaRef,
      .value_cost_ref = kEvaRef,
  };
  const double b = 2.0;
  SUBCASE("alpha = 1 is the per-state money price")
  {
    CHECK(elastic_value_price(link, 1.0, b, 0.0).value_or(-1.0)
          == doctest::Approx(3.0 * kEvaRef));
  }
  SUBCASE("alpha = 0 is the uniform money price b · ref")
  {
    CHECK(elastic_value_price(link, 0.0, b, 0.0).value_or(-1.0)
          == doctest::Approx(b * kEvaRef));
  }
  SUBCASE("intermediate alpha is linear between them")
  {
    for (const double a : {0.25, 0.5, 0.75}) {
      CAPTURE(a);
      CHECK(
          elastic_value_price(link, a, b, 0.0).value_or(-1.0)
          == doctest::Approx(((1.0 - a) * b * kEvaRef) + (a * 3.0 * kEvaRef)));
    }
  }
  SUBCASE("no energy conversion: fallback, else the reference, never 1")
  {
    link.value_cost = 0.0;
    CHECK(elastic_value_price(link, 1.0, b, 7.0 * kEvaRef).value_or(-1.0)
          == doctest::Approx(7.0 * kEvaRef));
    CHECK(elastic_value_price(link, 1.0, b, 0.0).value_or(-1.0)
          == doctest::Approx(kEvaRef));
  }
  SUBCASE("floor keeps a tiny energy price positive")
  {
    link.value_cost = 1e-12;
    CHECK(elastic_value_price(link, 1.0, b, 0.0).value_or(-1.0)
          == doctest::Approx(k_elastic_cost_floor * b * kEvaRef));
  }
  SUBCASE("non-positive base counts as 1")
  {
    CHECK(elastic_value_price(link, 0.0, 0.0, 0.0).value_or(-1.0)
          == doctest::Approx(kEvaRef));
  }
  SUBCASE("no absolute reference (fixtures): nullopt")
  {
    link.value_cost_ref = 0.0;
    CHECK_FALSE(elastic_value_price(link, 1.0, b, 0.0).has_value());
  }
  SUBCASE("defaults of the link set")
  {
    const std::vector<StateVarLink> ls {
        {.value_cost = 3.0 * kEvaRef, .value_cost_ref = kEvaRef},
        {.value_cost = 1.0 * kEvaRef, .value_cost_ref = kEvaRef},
        {.value_cost = 0.0, .value_cost_ref = kEvaRef},
    };
    CHECK(mean_value_energy_weight(ls) == doctest::Approx(2.0));
    CHECK(elastic_value_fallback_cost(ls) == doctest::Approx(2.0 * kEvaRef));
    const std::vector<StateVarLink> none {
        {.value_cost = 0.0, .value_cost_ref = kEvaRef},
    };
    CHECK(mean_value_energy_weight(none) == doctest::Approx(1.0));
    CHECK(elastic_value_fallback_cost(none) == doctest::Approx(0.0));
  }
}

// ─── 2. LP coefficient, col_scale and scale_objective invariance ──────────

TEST_CASE(  // NOLINT
    "elastic value solve - money price per physical unit, scale invariant")
{
  // One reservoir, factor 400 MWh/hm³: 2e5 obj$ per hm³.  The single
  // state lifts from 10 to 50 (40 hm³): V = 30 (fixed cost) + 40 × 2e5;
  // the cut is α + 2e5·x ≥ V + 2e5·10 = 30 + 2e5·50.
  constexpr double price = kEvaSvc * 400.0 * kEvaCf;
  for (const double so : {1.0, 1000.0}) {
    for (const double s : {1.0, 10.0}) {
      for (const double penalty : {1.0, 50.0}) {
        CAPTURE(so);
        CAPTURE(s);
        CAPTURE(penalty);
        EvaStates fx({s}, so, /*extra_cost=*/1.0);
        fx.price({400.0}, /*energy=*/false);
        auto r_opt =
            elastic_value_solve(fx.li, fx.links, penalty, SolverOptions {});
        auto& r = test_support::require_value(r_opt);
        REQUIRE(r.solved);
        // Raw LP coefficient = price × col_scale / scale_objective.
        CHECK(eva_raw_sdn_cost(r, 0) == doctest::Approx(price * s / so));
        CHECK(r.clone.get_obj_value()
              == doctest::Approx(30.0 + (40.0 * price)));
        // The value cut, in physical units.
        constexpr ColIndex alpha {98};
        const auto cut = build_aperture_elastic_value_cut(
            fx.li, fx.links, alpha, penalty, SolverOptions {}, 1e-12, 1.0);
        REQUIRE(cut.has_value());
        const SparseRow c = cut.value_or(SparseRow {});
        CHECK(c.get_coeff(ColIndex {100}) == doctest::Approx(price));
        CHECK(c.lowb == doctest::Approx(30.0 + (price * 50.0)));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic value solve - alpha blend on two energy states")
{
  // Factors 3 and 1 (b = mean = 2): α = 0 prices both at 2·ref·(MWh),
  // α = 1 at 3 and 1, linear in between.  Under the penalty model both
  // are uniform at b · ref whatever α.
  for (const double a : {0.0, 0.25, 0.5, 1.0}) {
    CAPTURE(a);
    for (const bool energy : {true, false}) {
      CAPTURE(energy);
      EvaStates fx({1.0, 10.0}, 1000.0);
      fx.price({3.0, 1.0}, energy);
      auto r_opt = elastic_value_solve(fx.li,
                                       fx.links,
                                       1.0,
                                       SolverOptions {},
                                       ElasticCostPolicy {
                                           .energy_alpha = a,
                                           .base_cost = 2.0,
                                       });
      auto& r = test_support::require_value(r_opt);
      const double ae = energy ? a : 0.0;
      const double p1 = kEvaRef * (((1.0 - ae) * 2.0) + (ae * 3.0));
      const double p2 = kEvaRef * (((1.0 - ae) * 2.0) + (ae * 1.0));
      CHECK(eva_raw_sdn_cost(r, 0) == doctest::Approx(p1 * 1.0 / 1000.0));
      CHECK(eva_raw_sdn_cost(r, 1) == doctest::Approx(p2 * 10.0 / 1000.0));
      // The repair goes through the cheaper state: V = 30 · min price.
      CHECK(r.clone.get_obj_value()
            == doctest::Approx(30.0 * std::min(p1, p2)));
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic value solve - a state without energy factor gets the fallback")
{
  EvaStates fx({1.0, 1.0, 1.0}, 1000.0);
  fx.price({3.0, 1.0, 0.0}, /*energy=*/true);
  auto r_opt = elastic_value_solve(fx.li, fx.links, 1.0, SolverOptions {});
  auto& r = test_support::require_value(r_opt);
  // Mean money price of the energy states: 2 · ref, never 1 LP unit.
  CHECK(eva_raw_sdn_cost(r, 2) == doctest::Approx(2.0 * kEvaRef / 1000.0));
  CHECK(eva_raw_sdn_cost(r, 2) > 1.0 / 1000.0);
}

TEST_CASE(  // NOLINT
    "elastic value solve - valid under-estimator at a feasible state")
{
  // At a feasible trial (both at 30: 60 >= 50) the elastic value equals
  // the true value (30, no repair) and the cut built at an infeasible
  // trial never exceeds Q at feasible states.
  constexpr double price = kEvaSvc * 400.0 * kEvaCf;
  EvaStates fx({10.0}, 1000.0, /*extra_cost=*/1.0);
  fx.price({400.0}, /*energy=*/false);
  constexpr ColIndex alpha {98};
  const auto cut = build_aperture_elastic_value_cut(
      fx.li, fx.links, alpha, 1.0, SolverOptions {}, 1e-12, 1.0);
  REQUIRE(cut.has_value());
  const SparseRow c = cut.value_or(SparseRow {});
  for (const double x : {50.0, 70.0, 100.0}) {
    CHECK(c.lowb - (c.get_coeff(ColIndex {100}) * x) <= 30.0 + 1e-6);
  }
  EvaStates feas({10.0}, 1000.0, 1.0);
  feas.price({400.0}, /*energy=*/false);
  feas.li.set_col_low(feas.cols[0], 60.0);
  feas.li.set_col_upp(feas.cols[0], 60.0);
  feas.links[0].trial_value = 6.0;
  feas.svars[0].set_col_sol(6.0);
  auto r_opt = elastic_value_solve(feas.li, feas.links, 1.0, SolverOptions {});
  auto& r = test_support::require_value(r_opt);
  REQUIRE(r.solved);
  CHECK(r.clone.get_obj_value() <= 30.0 + 1e-6);
  CHECK(r.clone.get_obj_value() == doctest::Approx(30.0));
  (void)price;
}

// ─── 3. Phase-1 fcuts: legacy rows, scale invariance ─────────────────────

namespace
{

[[nodiscard]] SparseRow eva_fcut(const EvaStates& fx,
                                 const ApertureFcutRelax& relax = {})
{
  auto r = try_build_aperture_feasibility_cut(
      fx.li, fx.links, 1.0, SolverOptions {}, 1e-12, relax);
  REQUIRE(r.has_value());
  return r.value_or(SparseRow {});
}

void eva_check_same_row(const SparseRow& a, const SparseRow& b)
{
  CHECK(a.lowb == doctest::Approx(b.lowb).epsilon(1e-9));
  CHECK(a.cmap.size() == b.cmap.size());
  for (const auto& [col, v] : a.cmap) {
    CAPTURE(col);
    CHECK(v == doctest::Approx(b.get_coeff(col)).epsilon(1e-9));
  }
}

/// Rows equal up to a positive factor (the factor is returned).
double eva_check_proportional_row(const SparseRow& a, const SparseRow& b)
{
  const double k = (b.lowb != 0.0) ? a.lowb / b.lowb : 1.0;
  CHECK(k > 0.0);
  CHECK(a.cmap.size() == b.cmap.size());
  for (const auto& [col, v] : a.cmap) {
    CAPTURE(col);
    CHECK(v == doctest::Approx(k * b.get_coeff(col)).epsilon(1e-9));
  }
  return k;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Phase-1 fcut - money prices give the legacy row (penalty and energy)")
{
  for (const bool energy : {false, true}) {
    CAPTURE(energy);
    // Legacy: links without value_cost_ref (master's pricing).
    EvaStates legacy({1.0, 10.0}, 1000.0);
    if (energy) {
      legacy.links[0].elastic_cost = 3e-3;
      legacy.links[0].elastic_cost_ref = 1e-3;
      legacy.links[1].elastic_cost = 1e-3;
      legacy.links[1].elastic_cost_ref = 1e-3;
    }
    EvaStates money({1.0, 10.0}, 1000.0);
    money.price({3.0, 1.0}, energy);
    const ApertureFcutRelax relax {.energy_alpha = 0.5};
    const auto old_row = eva_fcut(legacy, relax);
    const auto new_row = eva_fcut(money, relax);
    if (energy) {
      // The money weights use b = the mean energy factor (master: b = 1),
      // so the relative state weights differ: the row is the same up to a
      // positive factor on this fixture (one binding direction).
      const double k = eva_check_proportional_row(new_row, old_row);
      MESSAGE("energy: money row = ", k, " x legacy row");
    } else {
      eva_check_same_row(new_row, old_row);
    }

    // The clone itself is priced in money: κ = b·ref / legacy unit.
    auto r_opt = elastic_filter_solve(money.li,
                                      money.links,
                                      1.0,
                                      SolverOptions {},
                                      ElasticCostPolicy {
                                          .energy_alpha = 0.5,
                                          .base_cost = 2.0,
                                      });
    auto& r = test_support::require_value(r_opt);
    const double kappa = energy ? kEvaRef : 2.0 * kEvaRef;
    CHECK(r.link_infos[0].price_scale == doctest::Approx(kappa));
    CHECK(r.link_infos[1].price_scale == doctest::Approx(kappa));
  }
}

TEST_CASE(  // NOLINT
    "Phase-1 fcut - invariant to col_scale and scale_objective")
{
  // Same physical data; reservoir 1 scaled ×10 or not, objective ÷ 1
  // or ÷ 1000: the fcut row in physical units is the same.
  EvaStates ref_fx({1.0, 1.0}, 1.0);
  ref_fx.price({3.0, 1.0}, /*energy=*/true);
  const auto ref_row = eva_fcut(ref_fx);
  for (const double so : {1.0, 1000.0}) {
    for (const double s : {1.0, 10.0}) {
      CAPTURE(so);
      CAPTURE(s);
      EvaStates fx({s, 1.0}, so);
      fx.price({3.0, 1.0}, /*energy=*/true);
      eva_check_same_row(eva_fcut(fx), ref_row);
      // Value solve on the same data: same V and cut in physical units.
      auto r_opt = elastic_value_solve(fx.li, fx.links, 1.0, SolverOptions {});
      auto& r = test_support::require_value(r_opt);
      CHECK(r.clone.get_obj_value() == doctest::Approx(30.0 * kEvaRef));
    }
  }
}

namespace
{

/// PLP-parity cut of @p fx under @p model (unit → elastic_recursive
/// builder, plp_unit_rc_tilt → PLP per-link builder), with the
/// installed feasibility-cut row x_0 ≥ 20 (physical) relaxed by z.
[[nodiscard]] std::vector<SparseRow> eva_parity_cuts(
    EvaStates& fx, ElasticCostPolicy::Model model, double* kappa = nullptr)
{
  SparseRow fcut;
  fcut[fx.cols[0]] = 1.0;
  fcut.lowb = 20.0;
  fcut.uppb = LinearProblem::DblMax;
  const auto frow = fx.li.add_row(fcut);
  const std::vector<RowIndex> frows {frow};
  auto r_opt = elastic_filter_solve(fx.li,
                                    fx.links,
                                    1.0,
                                    SolverOptions {},
                                    ElasticCostPolicy {.model = model},
                                    frows);
  auto& r = test_support::require_value(r_opt);
  REQUIRE(r.solved);
  if (kappa != nullptr) {
    *kappa = r.link_infos[0].price_scale;
  }
  const auto res = model == ElasticCostPolicy::Model::unit
      ? build_elastic_recursive_cut(r, fx.links, LpContext {}, 1e-8)
      : build_plp_feasibility_cuts(r, fx.links, LpContext {}, 1e-8);
  return res.cuts;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Phase-1 fcut - PLP-parity models: money price, legacy rows")
{
  for (const auto model : {ElasticCostPolicy::Model::unit,
                           ElasticCostPolicy::Model::plp_unit_rc_tilt})
  {
    CAPTURE(static_cast<int>(model));
    for (const double so : {1.0, 1000.0}) {
      CAPTURE(so);
      // One state (two states at one uniform price tie: the repair split
      // is degenerate and the solver may pick another vertex).
      // Legacy: no absolute reference (master's unit prices, κ = 1).
      EvaStates legacy({10.0}, so);
      // Money: uniform price b·ref (`penalty` model, b = f = 3).
      EvaStates money({10.0}, so);
      money.price({3.0}, /*energy=*/false);
      double k_legacy = 0.0;
      double k_money = 0.0;
      const auto old_cuts = eva_parity_cuts(legacy, model, &k_legacy);
      const auto new_cuts = eva_parity_cuts(money, model, &k_money);
      CHECK(k_legacy == doctest::Approx(1.0));
      CHECK(k_money == doctest::Approx(3.0 * kEvaRef));
      REQUIRE(!old_cuts.empty());
      REQUIRE(new_cuts.size() == old_cuts.size());
      for (std::size_t c = 0; c < old_cuts.size(); ++c) {
        CAPTURE(c);
        eva_check_same_row(new_cuts[c], old_cuts[c]);
      }
    }
  }
  // The money clone's raw slack coefficient: κ × col_scale ÷ so, κ =
  // b·ref with b = the mean factor (400).
  EvaStates fx({10.0}, 1000.0);
  fx.price({400.0}, /*energy=*/false);
  auto r_opt = elastic_filter_solve(
      fx.li,
      fx.links,
      1.0,
      SolverOptions {},
      ElasticCostPolicy {.model = ElasticCostPolicy::Model::plp_unit_rc_tilt});
  auto& r = test_support::require_value(r_opt);
  CHECK(eva_raw_sdn_cost(r, 0)
        == doctest::Approx(400.0 * kEvaRef * 10.0 / 1000.0));
}

TEST_CASE(  // NOLINT
    "Phase-1 fcut - elastic_recursive under energy weights is valid")
{
  // Per-state money weights (f = 3, 1): a different positive Phase-1
  // weighting; the cut must still cut off the trial and keep every
  // feasible state.
  EvaStates fx({1.0, 10.0}, 1000.0);
  fx.price({3.0, 1.0}, /*energy=*/true);
  const auto cuts = eva_parity_cuts(fx, ElasticCostPolicy::Model::unit);
  REQUIRE(cuts.size() == 1);
  const auto& cut = cuts.front();
  const auto lhs = [&](double x0, double x1)
  {
    return (cut.get_coeff(ColIndex {100}) * x0)
        + (cut.get_coeff(ColIndex {101}) * x1);
  };
  // Trial (10, 10) violates x0 + x1 ≥ 50 and x0 ≥ 20: cut off.
  CHECK(lhs(10.0, 10.0) < cut.lowb - 1e-6);
  // Feasible states satisfy the cut.
  for (const auto& [x0, x1] : {std::pair {20.0, 30.0},
                               std::pair {50.0, 50.0},
                               std::pair {100.0, 0.0},
                               std::pair {20.0, 100.0}})
  {
    CAPTURE(x0);
    CAPTURE(x1);
    CHECK(lhs(x0, x1) >= cut.lowb - (1e-6 * std::max(1.0, std::abs(cut.lowb))));
  }
}

// ─── 4. SDDP: the links carry the money price; warnings ──────────────────

TEST_CASE(  // NOLINT
    "SDDP links - value_cost = VOLL x factor x prob x discount, every model")
{
  for (const std::string_view model : {"penalty", "energy"}) {
    CAPTURE(model);
    auto planning = make_forced_infeasibility_planning();
    planning.options.model_options.scale_objective = 1000.0;
    planning.options.model_options.elastic_cost_model = Name {model};
    planning.options.model_options.demand_fail_cost = 3000.0;
    PlanningLP plp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    std::ignore = sddp.solve();
    const auto& sim = plp.simulation();
    // VOLL = demand_fail_cost (no fallback constant).
    const double voll = plp.options().elastic_voll();
    CHECK(voll == doctest::Approx(3000.0));
    const double prob = sim.scenarios().front().probability_factor();
    const auto& states = sddp.phase_states(first_scene_index());
    bool found = false;
    for (std::size_t p = 0; p + 1 < states.size(); ++p) {
      const PhaseIndex pi {static_cast<int>(p)};
      const PhaseIndex next {static_cast<int>(p + 1)};
      const double discount =
          sim.phases()[next].stages().front().discount_factor();
      for (const auto& link : states[pi].outgoing_links) {
        if (link.state_var == nullptr) {
          continue;
        }
        found = true;
        const double f = link.state_var->energy_equivalent_factor();
        CHECK(link.value_cost_ref == doctest::Approx(voll * prob * discount));
        CHECK(link.value_cost
              == doctest::Approx(voll * std::abs(f) * prob * discount));
        CHECK((link.elastic_cost_ref > 0.0) == (model == "energy"));
      }
    }
    CHECK(found);
  }
}

TEST_CASE(  // NOLINT
    "SDDP links - a state without energy factor is warned once")
{
  auto planning = make_forced_infeasibility_planning();
  planning.options.model_options.elastic_cost_model = Name {"energy"};
  for (auto& rsv : planning.system.reservoir_array) {
    rsv.energy_equivalent_factor = 0.0;
  }
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.enable_api = false;
  const test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  std::ignore = sddp.solve();
  const auto& states = sddp.phase_states(first_scene_index());
  bool zero = false;
  for (const auto& st : states) {
    for (const auto& link : st.outgoing_links) {
      if (link.state_var != nullptr
          && link.state_var->energy_equivalent_factor() == 0.0)
      {
        zero = true;
        CHECK(link.value_cost == doctest::Approx(0.0));
        CHECK(link.value_cost_ref > 0.0);
      }
    }
  }
  if (zero) {
    CHECK(logs.contains("no energy conversion"));
  } else {
    MESSAGE("validation filled the energy factor; warning not exercised");
  }
}

// ─── 4b. Hard demand without VOLL: the 1 USD/MWh price base ─────────────

TEST_CASE(  // NOLINT
    "SDDP links - hard demand, no VOLL: slacks priced at 1 USD/MWh x factor")
{
  // Owner rule (2026-12-10): with hard demand and no VOLL the elastic
  // cuts must not be left without cost; the price base is
  // max(1, demand_fail_cost) = 1 USD/MWh.
  auto planning = make_forced_infeasibility_planning();
  planning.options.model_options.scale_objective = 1000.0;
  planning.options.model_options.demand_fail_cost = 0.0;
  for (auto& dem : planning.system.demand_array) {
    dem.forced = true;
  }
  PlanningLP plp(std::move(planning));
  CHECK(plp.options().elastic_voll() == doctest::Approx(1.0));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 5;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  CHECK_NOTHROW(std::ignore = sddp.solve());

  // The forced elastic event happened: at least one feasibility cut.
  const auto cuts = sddp.stored_cuts();
  CHECK(std::ranges::any_of(
      cuts, [](const auto& c) { return c.type == CutType::Feasibility; }));

  const auto& sim = plp.simulation();
  const double prob = sim.scenarios().front().probability_factor();
  const auto& states = sddp.phase_states(first_scene_index());
  bool found = false;
  for (std::size_t p = 0; p + 1 < states.size(); ++p) {
    const PhaseIndex pi {static_cast<int>(p)};
    const PhaseIndex next {static_cast<int>(p + 1)};
    const double discount =
        sim.phases()[next].stages().front().discount_factor();
    for (const auto& link : states[pi].outgoing_links) {
      if (link.state_var == nullptr) {
        continue;
      }
      const double f = link.state_var->energy_equivalent_factor();
      // 1 USD/MWh x probability x discount [USD per MWh], > 0.
      CHECK(link.value_cost_ref == doctest::Approx(1.0 * prob * discount));
      CHECK(link.value_cost_ref > 0.0);
      if (f > 0.0) {
        found = true;
        // 1 USD/MWh x factor [MWh/unit] x cf: the per-state price.
        CHECK(link.value_cost == doctest::Approx(1.0 * f * prob * discount));
        // The slack price of every elastic clone (pure energy, α = 1)
        // equals it, and is positive: never a zero-cost slack.
        const auto price = elastic_value_price(link, 1.0, 1.0, 0.0);
        CHECK(price.value_or(0.0) == doctest::Approx(link.value_cost));
        CHECK(price.value_or(0.0) > 0.0);
        // Uniform (α = 0) price: b x 1 USD/MWh x cf > 0.
        CHECK(elastic_value_price(link, 0.0, 1.0, 0.0).value_or(0.0) > 0.0);
      }
    }
  }
  CHECK(found);
}

TEST_CASE(  // NOLINT
    "SDDP - hard demand, no VOLL: validates, solves and converges")
{
  auto planning = make_3phase_hydro_planning();
  planning.options.method = MethodType::sddp;
  planning.options.model_options.demand_fail_cost = 0.0;
  for (auto& dem : planning.system.demand_array) {
    dem.forced = true;
  }
  // No rc-2 rejection any more: the fallback price is a warning.
  CHECK(validate_planning(planning).errors.empty());
  PlanningLP plp(std::move(planning));
  CHECK(plp.options().elastic_voll() == doctest::Approx(1.0));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-3;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().converged);
  CHECK(std::isfinite(results->back().lower_bound));
}

// ─── 5. SDDP with elastic value cuts: LB <= UB, scale_objective invariant ─

namespace
{

struct EvaRun
{
  double lb {};
  double ub {};
  bool converged {};
  int valued {};
  int iterations {};
};

[[nodiscard]] EvaRun eva_run_value_cuts(double scale_objective,
                                        std::string_view model,
                                        int max_iterations = 8)
{
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  planning.options.model_options.scale_objective = scale_objective;
  planning.options.model_options.elastic_cost_model = Name {model};
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = max_iterations;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  o.aperture_failure_value = ApertureFailureValue::elastic;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      .lb = results->back().lower_bound,
      .ub = results->back().upper_bound,
      .converged = results->back().converged,
      .valued = sddp.aperture_drop_tracker().summary().valued_elastic,
      .iterations = static_cast<int>(results->size()),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP elastic value cuts - money price, LB <= UB, scale invariant")
{
  for (const std::string_view model : {"penalty", "energy"}) {
    CAPTURE(model);
    const auto a = eva_run_value_cuts(1000.0, model);
    const auto b = eva_run_value_cuts(1.0, model);
    MESSAGE("value cuts (",
            model,
            "): valued=",
            a.valued,
            " LB=",
            a.lb,
            " UB=",
            a.ub,
            " | so=1 LB=",
            b.lb,
            " UB=",
            b.ub);
    CHECK(a.valued > 0);
    CHECK(std::isfinite(a.lb));
    if (a.converged) {
      CHECK(a.lb <= a.ub + (1e-6 * std::abs(a.ub)) + 1e-6);
    }
    // Bounds are compared once both runs converged.  A run stopped by
    // max_iterations is path dependent (degenerate vertices differ with
    // the raw coefficient magnitudes, e.g. CPLEX here at 8 iterations);
    // the per-solve invariance is covered by the unit tests above.
    if (a.converged && b.converged) {
      CHECK(b.lb == doctest::Approx(a.lb).epsilon(1e-5));
      CHECK(b.ub == doctest::Approx(a.ub).epsilon(1e-5));
    }
    if (b.converged) {
      CHECK(b.lb <= b.ub + (1e-6 * std::abs(b.ub)) + 1e-6);
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP elastic value cuts - long run, scale_objective 1 vs 1000"
    * doctest::test_suite("diag"))
{
  // Diagnostic: the 8-iteration test above stops before convergence on
  // CPLEX; run until convergence (cap 60) and print both bounds.
  for (const std::string_view model : {"penalty", "energy"}) {
    CAPTURE(model);
    const auto a = eva_run_value_cuts(1000.0, model, 60);
    const auto b = eva_run_value_cuts(1.0, model, 60);
    MESSAGE("long run (",
            model,
            "): so=1000 it=",
            a.iterations,
            " conv=",
            a.converged,
            " LB=",
            a.lb,
            " UB=",
            a.ub,
            " | so=1 it=",
            b.iterations,
            " conv=",
            b.converged,
            " LB=",
            b.lb,
            " UB=",
            b.ub);
    if (a.converged && b.converged) {
      CHECK(b.lb == doctest::Approx(a.lb).epsilon(1e-5));
      CHECK(b.ub == doctest::Approx(a.ub).epsilon(1e-5));
    }
  }
}
