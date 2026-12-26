// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_elastic_energy_pricing.cpp
 * @brief     `elastic_cost_model = energy`: elastic slack pricing
 *
 * Raw slack cost of an energy state = svc × energy_equivalent_factor ×
 * cost_factor(probability, discount) × col_scale(dep) / scale_objective
 * (StateVarLink::elastic_cost × col_scale).  Phase-1 clones normalise it
 * by the global-svc reference; `penalty` keeps the legacy price.
 */
#include <cmath>
#include <optional>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// min 0·x1 + 0·x2, both fixed at their trial values, no other rows.
struct EepTwoStateLp
{
  LinearInterface li;
  ColIndex x1 {};
  ColIndex x2 {};

  EepTwoStateLp()
  {
    x1 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    x2 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    // x1 + x2 >= 50: the trial (10, 10) is infeasible, the elastic
    // clone must lift one of them.
    SparseRow row;
    row[x1] = 1.0;
    row[x2] = 1.0;
    row.lowb = 50.0;
    row.uppb = LinearProblem::DblMax;
    std::ignore = li.add_row(row);
    std::ignore = li.initial_solve();
    li.set_col(x1, 10.0);
    li.set_col(x2, 10.0);
  }
};

[[nodiscard]] StateVarLink eep_make_link(ColIndex dep,
                                         double var_scale,
                                         double elastic_cost,
                                         double elastic_cost_ref)
{
  return StateVarLink {
      .source_col = ColIndex {99},
      .dependent_col = dep,
      .source_phase_index = PhaseIndex {0},
      .target_phase_index = PhaseIndex {1},
      .trial_value = 10.0,
      .source_low = 0.0,
      .source_upp = 100.0 * var_scale,
      .var_scale = var_scale,
      .elastic_cost = elastic_cost,
      .elastic_cost_ref = elastic_cost_ref,
  };
}

}  // namespace

TEST_CASE(
    "elastic energy pricing - Phase-1 slack = penalty x weight x scale")  // NOLINT
{
  EepTwoStateLp fx;
  // Link 1: energy factor 3 (elastic_cost / ref = 3); link 2: legacy.
  const std::vector<StateVarLink> links = {
      eep_make_link(fx.x1, 2.0, 0.3, 0.1),
      eep_make_link(fx.x2, 2.0, 0.0, 0.0),
  };
  constexpr double penalty = 0.5;
  auto elastic = elastic_filter_solve(fx.li, links, penalty, SolverOptions {});
  REQUIRE(elastic.has_value());
  const auto& ev = test_support::require_value(elastic);
  REQUIRE(ev.link_infos.size() == 2);
  const auto obj = ev.clone.get_obj_coeff();
  const auto& i1 = ev.link_infos[0];
  const auto& i2 = ev.link_infos[1];
  REQUIRE(i1.relaxed);
  REQUIRE(i2.relaxed);
  CHECK(obj[i1.sup_col] == doctest::Approx(penalty * 3.0 * 2.0));
  CHECK(obj[i1.sdn_col] == doctest::Approx(penalty * 3.0 * 2.0));
  CHECK(obj[i2.sup_col] == doctest::Approx(penalty * 2.0));
  CHECK(obj[i2.sdn_col] == doctest::Approx(penalty * 2.0));
  // The cheaper (legacy-priced) state carries the repair.
  REQUIRE(ev.solved);
}

TEST_CASE(
    "elastic energy pricing - elastic_recursive unit model uses the weight")  // NOLINT
{
  EepTwoStateLp fx;
  const std::vector<StateVarLink> links = {
      eep_make_link(fx.x1, 4.0, 0.9, 0.3),
      eep_make_link(fx.x2, 4.0, 0.0, 0.0),
  };
  const ElasticCostPolicy unit {
      .model = ElasticCostPolicy::Model::unit,
  };
  auto elastic =
      elastic_filter_solve(fx.li, links, 123.0, SolverOptions {}, unit);
  REQUIRE(elastic.has_value());
  const auto& ev = test_support::require_value(elastic);
  const auto obj = ev.clone.get_obj_coeff();
  CHECK(obj[ev.link_infos[0].sup_col] == doctest::Approx(3.0 * 4.0));
  CHECK(obj[ev.link_infos[1].sup_col] == doctest::Approx(4.0));
}

TEST_CASE(
    "elastic energy pricing - state_repair ignores the energy price")  // NOLINT
{
  EepTwoStateLp fx;
  const std::vector<StateVarLink> links = {
      eep_make_link(fx.x1, 1.0, 0.9, 0.3),
  };
  const ElasticCostPolicy plp {
      .model = ElasticCostPolicy::Model::plp_unit_rc_tilt,
  };
  auto elastic =
      elastic_filter_solve(fx.li, links, 123.0, SolverOptions {}, plp);
  REQUIRE(elastic.has_value());
  const auto& ev = test_support::require_value(elastic);
  const auto obj = ev.clone.get_obj_coeff();
  CHECK(obj[ev.link_infos[0].sup_col] == doctest::Approx(1.0));
}

TEST_CASE(
    "elastic energy pricing - Phase-1 weights invariant to scale_objective")  // NOLINT
{
  // svc 1000 $/MWh, f = 400 MWh/hm³, cost_factor 0.5; scale_objective 1
  // vs 1000 scales elastic_cost and its reference alike: same weight.
  for (const double so : {1.0, 1000.0}) {
    CAPTURE(so);
    const double cf = 0.5 / so;
    EepTwoStateLp fx;
    const std::vector<StateVarLink> links = {
        eep_make_link(fx.x1, 1.0e-3, 1000.0 * 400.0 * cf, 1000.0 * cf),
    };
    auto elastic = elastic_filter_solve(fx.li, links, 1.0, SolverOptions {});
    REQUIRE(elastic.has_value());
    const auto& ev = test_support::require_value(elastic);
    const auto obj = ev.clone.get_obj_coeff();
    // 400 MWh/hm³ × 1e-3 hm³ per LP unit = 0.4 MWh per raw slack unit.
    CHECK(obj[ev.link_infos[0].sup_col] == doctest::Approx(0.4));
  }
}

namespace
{

struct EepSddpRun
{
  double lb {};
  double ub {};
};

[[nodiscard]] EepSddpRun eep_run_forced(double scale_objective,
                                        std::optional<double> energy_scale,
                                        std::string_view cost_model)
{
  auto planning = make_forced_infeasibility_planning();
  planning.options.model_options.scale_objective = scale_objective;
  planning.options.model_options.elastic_cost_model = Name {cost_model};
  if (energy_scale) {
    planning.options.variable_scales.push_back(VariableScale {
        .class_name = "Reservoir",
        .variable = "energy",
        .uid = planning.system.reservoir_array[0].uid,
        .scale = *energy_scale,
    });
  }
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      .lb = results->back().lower_bound,
      .ub = results->back().upper_bound,
  };
}

}  // namespace

TEST_CASE(
    "elastic energy pricing - SDDP bounds invariant to scaling")  // NOLINT
{
  // Same physical slack cost, cut and objective whether the objective is
  // divided by 1 or 1000 and whether the reservoir column is scaled.
  const auto base = eep_run_forced(1.0, std::nullopt, "energy");
  const auto so1000 = eep_run_forced(1000.0, std::nullopt, "energy");
  const auto scaled = eep_run_forced(1000.0, 0.01, "energy");
  CHECK(std::isfinite(base.ub));
  CHECK(so1000.ub == doctest::Approx(base.ub).epsilon(1e-6));
  CHECK(so1000.lb == doctest::Approx(base.lb).epsilon(1e-6));
  CHECK(scaled.ub == doctest::Approx(base.ub).epsilon(1e-6));
  CHECK(scaled.lb == doctest::Approx(base.lb).epsilon(1e-6));
}

TEST_CASE("elastic energy pricing - legacy penalty model still runs")  // NOLINT
{
  const auto legacy = eep_run_forced(1.0, std::nullopt, "penalty");
  const auto energy = eep_run_forced(1.0, std::nullopt, "energy");
  CHECK(std::isfinite(legacy.ub));
  CHECK(std::isfinite(energy.ub));
}

TEST_CASE("elastic energy pricing - default model is penalty")  // NOLINT
{
  // Owner decisions 2026-12-08 / 2026-12-19: `energy` is opt-in until
  // tested on real cases; the default stays the uniform `penalty` price
  // (december_provision: energy pricing produced 3x the feasibility
  // cuts, kappa 2.9e11 and an infeasible simulation).
  const PlanningOptionsLP def_opts {PlanningOptions {}};
  CHECK_FALSE(def_opts.elastic_cost_model_is_energy());

  PlanningOptions energy;
  energy.model_options.elastic_cost_model = Name {"energy"};
  CHECK(PlanningOptionsLP {energy}.elastic_cost_model_is_energy());

  PlanningOptions penalty;
  penalty.model_options.elastic_cost_model = Name {"penalty"};
  CHECK_FALSE(PlanningOptionsLP {penalty}.elastic_cost_model_is_energy());
}
