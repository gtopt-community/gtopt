// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_discount_bounds.cpp
 * @brief     Discount-rate invariants of the deterministic SDDP collapse
 *
 * Owner battery, all synthetic and inline (single bus, hydro + thermal +
 * reservoir state, 6 phases × 1 stage × 2 h):
 *
 *   A1 — with `annual_discount_rate` d > 0, 2-3 SDDP iterations collapse
 *        to the discounted monolithic LP: LB ≤ UB·(1+1e-6) at EVERY
 *        iteration and both bounds match the monolithic objective to
 *        1e-4 relative.  Parametrised over d ∈ {0.0, 0.08, 0.30}.
 *        This test fails loudly if the discount convention of the cuts
 *        breaks (e.g. cuts discounted twice, or the α column and the cut
 *        constants in different PV bases): the LB departs from the
 *        monolithic PV and LB ≤ UB is violated.
 *
 *   A2 — d = 0.0 written explicitly is byte-identical to the field being
 *        absent (monolithic objective and SDDP bounds).
 *
 *   C2 — per-stage discount applied EXACTLY once: a state-only case
 *        (constant-volume reservoir) with known per-stage costs must
 *        equal the analytic present value
 *        PV = Σ_t cost_t · (1+d)^(−hours_t/8760) to 1e-6 relative, in
 *        both the monolithic and the SDDP solve.  If the LP discounted a
 *        stage zero or two times, this fails.
 */

#include <array>
#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/utils.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// 6-phase single-bus hydro+thermal case with reservoir state.  The
/// stage durations (2 blocks × 12 h = 24 h per stage) make the per-stage
/// discount factors non-trivial.  @p discount_json is either
/// `"annual_discount_rate": <d>` or empty (field absent — A2 control).
[[nodiscard]] auto discount_planning(std::string_view discount_json,
                                     bool with_state) -> Planning
{
  const auto* const state_sys = with_state ? R"(    "junction_array": [
      {"uid": 1, "name": "j_up"},
      {"uid": 2, "name": "j_down", "drain": true}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
       "fmin": 0.0, "fmax": 200.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 60.0,
       "efin": 20.0, "efin_cost": 1000.0,
       "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
       "discharge": 10.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
       "production_factor": 1.0}
    ])"
                                           : R"(    "junction_array": [
      {"uid": 1, "name": "j_up"}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 60.0,
       "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}
    ])";

  std::string blocks;
  for (int b = 1; b <= 12; ++b) {
    blocks += std::format(
        R"({{"uid": {}, "duration": 12.0}}{})", b, b == 12 ? "" : ", ");
  }
  std::string stages;
  std::string phases;
  for (int s = 0; s < 6; ++s) {
    stages +=
        std::format(R"({{"uid": {}, "first_block": {}, "count_block": 2}}{})",
                    s + 1,
                    2 * s,
                    s == 5 ? "" : ", ");
    phases +=
        std::format(R"({{"uid": {}, "first_stage": {}, "count_stage": 1}}{})",
                    s + 1,
                    s,
                    s == 5 ? "" : ", ");
  }

  return gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0
    }}
  }},
  "simulation": {{
    {4}
    "block_array": [{1}],
    "stage_array": [{2}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1.0}}],
    "phase_array": [{3}],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}]
  }},
  "system": {{
    "name": "discount_case",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": "b1",
        "gcost": 5.0, "capacity": 40.0}},
      {{"uid": 2, "name": "thermal", "bus": "b1",
        "gcost": 50.0, "capacity": 100.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}
    ],
{0}
  }}
}})",
      state_sys,
      blocks,
      stages,
      phases,
      discount_json));
}

/// Per-stage demand capacities for C2: demand k active in stage k only,
/// so the analytic cost of stage t is `10 $/MWh · cap_t · 8760 h`.
[[nodiscard]] auto analytic_pv_case(double d) -> Planning
{
  auto planning = discount_planning("", /*with_state=*/false);
  // Canonical location (simulation.annual_discount_rate); the stage
  // discounts derive from it at LP build.
  planning.simulation.annual_discount_rate = d;
  // One 8760 h block per stage (each stage its own block — a shared
  // block breaks the cumulative timeinit the stage discount derives
  // from, measured as an all-ones discount factor).
  planning.simulation.block_array.clear();
  for (std::size_t s = 0; s < planning.simulation.stage_array.size(); ++s) {
    planning.simulation.block_array.push_back(
        Block {.uid = Uid {static_cast<int>(s + 1)}, .duration = 8760.0});
    auto& stg = planning.simulation.stage_array[s];
    stg.first_block = s;
    stg.count_block = 1;
  }
  const std::array caps {
      40.0,
      30.0,
      50.0,
      40.0,
      30.0,
      50.0,
  };
  planning.system.demand_array.clear();
  for (int k = 0; k < 6; ++k) {
    // One demand per stage, active in its stage only (1-D stage schedule).
    auto active = std::vector<IntBool>(6, static_cast<IntBool>(0));
    active[static_cast<std::size_t>(k)] = 1;
    planning.system.demand_array.push_back(Demand {
        .uid = Uid {k + 1},
        .name = std::format("d{}", k + 1),
        .active = std::move(active),
        .bus = Uid {1},
        .capacity = caps[static_cast<std::size_t>(k)],
    });
  }
  // Serve the load with a flat 10 $/MWh generator so the stage cost
  // is exactly `10 x cap x 8760` (zeroing the capacity instead sheds
  // the load at demand_fail_cost = 1000 $/MWh — measured, ×100).
  for (auto& gen : planning.system.generator_array) {
    gen.gcost = 10.0;
  }
  return planning;
}

[[nodiscard]] double monolithic_objective(Planning planning)
{
  planning.options.method = MethodType::monolithic;
  PlanningLP plp(std::move(planning));
  const auto res = plp.resolve();
  if (!res.has_value()) {
    FAIL(std::format("monolithic resolve failed: {}", res.error().message));
  }
  REQUIRE(*res == 1);
  double total = 0.0;
  for (auto pi = first_phase_index();
       to_size(pi) < plp.simulation().phases().size();
       pi = next(pi))
  {
    total += plp.system(first_scene_index(), pi)
                 .linear_interface()
                 .get_obj_value_raw();
  }
  return total;
}

struct DiscountSddpRun
{
  double lb {};
  double ub {};
  std::vector<double> iter_lb {};
  std::vector<double> iter_ub {};
};

[[nodiscard]] DiscountSddpRun run_discount_sddp(Planning planning,
                                                int max_iterations)
{
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1e-9;  // iterate the full budget
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  DiscountSddpRun run;
  sddp.set_iteration_callback(
      [&run](const SDDPIterationResult& r)
      {
        run.iter_lb.push_back(r.lower_bound);
        run.iter_ub.push_back(r.upper_bound);
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  run.lb = results->back().lower_bound;
  run.ub = results->back().upper_bound;
  return run;
}

}  // namespace

TEST_CASE(
    "A1: deterministic SDDP with discount collapses to the "
    "discounted monolithic LP")  // NOLINT
{
  for (const double d : {0.0, 0.08, 0.30}) {
    CAPTURE(d);
    const auto discount_json = d == 0.0
        ? std::string {}
        : std::format("\"annual_discount_rate\": {}", d);

    const double mono = monolithic_objective(
        discount_planning(discount_json, /*with_state=*/true));
    REQUIRE(mono > 0.0);
    auto sddp_run = run_discount_sddp(
        discount_planning(discount_json, /*with_state=*/true), 3);

    // LB ≤ UB at every reported iteration.
    REQUIRE(sddp_run.iter_lb.size() == sddp_run.iter_ub.size());
    for (std::size_t i = 0; i < sddp_run.iter_lb.size(); ++i) {
      CAPTURE(i);
      CHECK(sddp_run.iter_lb[i] <= sddp_run.iter_ub[i] * (1.0 + 1e-6));
    }

    // Both bounds collapse to the discounted monolithic optimum.
    CAPTURE(mono);
    CAPTURE(sddp_run.lb);
    CAPTURE(sddp_run.ub);
    CHECK(sddp_run.ub == doctest::Approx(mono).epsilon(1e-4));
    CHECK(sddp_run.lb == doctest::Approx(mono).epsilon(1e-4));

    if (d > 0.0) {
      // The discount must actually move the objective: the d>0 optimum is
      // strictly below the undiscounted one.
      CHECK(mono
            < monolithic_objective(discount_planning("", /*with_state=*/true)));
    }
  }
}

TEST_CASE("A2: annual_discount_rate = 0.0 equals the field absent")  // NOLINT
{
  const double mono_absent =
      monolithic_objective(discount_planning("", /*with_state=*/true));
  const double mono_zero =
      monolithic_objective(discount_planning("\"annual_discount_rate\": 0.0",
                                             /*with_state=*/true));
  CAPTURE(mono_absent);
  CAPTURE(mono_zero);
  CHECK(mono_zero == doctest::Approx(mono_absent).epsilon(1e-12));

  const auto sddp_absent =
      run_discount_sddp(discount_planning("", /*with_state=*/true), 3);
  const auto sddp_zero =
      run_discount_sddp(discount_planning("\"annual_discount_rate\": 0.0",
                                          /*with_state=*/true),
                        3);
  CAPTURE(sddp_absent.ub);
  CAPTURE(sddp_zero.ub);
  CAPTURE(sddp_absent.lb);
  CAPTURE(sddp_zero.lb);
  CHECK(sddp_zero.ub == doctest::Approx(sddp_absent.ub).epsilon(1e-12));
  CHECK(sddp_zero.lb == doctest::Approx(sddp_absent.lb).epsilon(1e-12));
}

TEST_CASE(
    "C2: per-stage discount applied exactly once (analytic PV)")  // NOLINT
{
  for (const double d : {0.0, 0.08}) {
    CAPTURE(d);
    // PV = Σ_t 10 $/MWh · cap_t · 8760 h · (1+d)^(−8760·t/8760).
    const std::array caps {
        40.0,
        30.0,
        50.0,
        40.0,
        30.0,
        50.0,
    };
    double pv = 0.0;
    for (int t = 0; t < 6; ++t) {
      pv += 10.0 * caps[static_cast<std::size_t>(t)] * 8760.0
          * annual_discount_factor(d, 8760.0 * t);
    }
    CAPTURE(pv);

    const double mono = monolithic_objective(analytic_pv_case(d));
    CAPTURE(mono);
    CHECK(mono == doctest::Approx(pv).epsilon(1e-6));

    const auto sddp_run = run_discount_sddp(analytic_pv_case(d), 3);
    CAPTURE(sddp_run.lb);
    CAPTURE(sddp_run.ub);
    CHECK(sddp_run.ub == doctest::Approx(pv).epsilon(1e-6));
    CHECK(sddp_run.lb == doctest::Approx(pv).epsilon(1e-6));
  }
}
