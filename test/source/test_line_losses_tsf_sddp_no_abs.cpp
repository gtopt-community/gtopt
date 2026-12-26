// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_losses_tsf_sddp_no_abs.cpp — the SDDP phase LPs get the
// single-piece ``tangent_signed_flow`` simplification too.
//
// On a two-sided capped line with one chord piece and no overflow tier
// the abs-flow proxy ``v`` (``line_flow_abs``), its two abs rows and the
// chord row are not emitted (``drop_abs_proxy`` in line_losses.cpp): the
// fictitious-loss guard is the loss thermal cost on ℓ.  The SDDP phase
// LPs are built by the same ``LineLP`` → ``add_tangent_signed_flow`` path
// as the monolithic LP, so they must carry no ``v`` either.  The SDDP
// bounds must equal the monolithic optimum of the same case, and
// rebuilding the former formulation on top of the monolithic phase LPs
// (``v`` priced at the pin, ``v ≥ ±f``, ``ℓ ≤ c·F·v``) must give the same
// (f, ℓ) and an objective higher by exactly the pin toll ``pin·Σ|f|``:
// the SDDP bounds are the former ones minus that toll.  (Rows added to a
// built phase LP do not reach the SDDP solve, which works on its own
// clones, so the former formulation is rebuilt on the monolithic LPs.)

#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{
namespace tsf_sddp_no_abs_test
{

constexpr double kV = 100.0;  ///< kV
constexpr double kR = 5.0;  ///< Ω → c = R/V² = 5e-4 per MW
constexpr double kC = kR / (kV * kV);
constexpr double kF = 200.0;  ///< MW, both directions
constexpr double kPin = 0.001;  ///< USD/MWh, the former v toll

// 2 buses, 2 phases of one 1 h block: cheap g1 at b1 feeds the b2 load
// over the lossy line (centered secant, K = 8 → 4 pieces per direction),
// dear g2 at b2 backs it up.  scale_objective 1, no discount.
constexpr std::string_view kCase = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": false,
      "line_losses_mode": "tangent_signed_flow", "loss_segments": 8,
      "line_losses_pwl": "centered",
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}],
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1}],
    "scene_array": [{"uid": 1, "first_scenario": 0, "count_scenario": 1}],
    "aperture_array": [{"uid": 1, "source_scenario": 1,
                        "probability_factor": 1}]
  },
  "system": {
    "name": "tsf_sddp_no_abs",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 500}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": 2, "lmax": 150}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 5, "reactance": 10,
       "tmax_ab": 200, "tmax_ba": 200}
    ]
  }
})";

struct FlowLoss
{
  double f {0.0};
  double loss {0.0};
};

struct Result
{
  double lb {0.0};
  double ub {0.0};
  std::vector<FlowLoss> cells;  ///< per (phase, block), phase order
  double sum_abs_f {0.0};
  int n_abs_cols {0};
};

[[nodiscard]] int count_abs_cols(const LinearInterface& li)
{
  int n = 0;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains("line_flow_abs")) {
      ++n;
    }
  }
  return n;
}

/// The former single-piece formulation on top of a built phase LP.
void add_former_proxy(SystemLP& sys)
{
  auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& line : sys.elements<LineLP>()) {
      const auto& fcols = line.flows_cols_at(scenario, stage);
      const auto& lcols = line.lossp_cols_at(scenario, stage);
      for (const auto& block : stage.blocks()) {
        const auto f = fcols.at(block.uid());
        const auto l = lcols.at(block.uid());
        const auto v = li.add_col(SparseCol {
            .lowb = 0.0,
            .uppb = kF,
            .cost = kPin,
        });
        auto r1 = SparseRow {}.greater_equal(0.0);
        r1[v] = 1.0;
        r1[f] = -1.0;
        auto r2 = SparseRow {}.greater_equal(0.0);
        r2[v] = 1.0;
        r2[f] = 1.0;
        auto chord = SparseRow {}.greater_equal(0.0);
        chord[v] = kC * kF;
        chord[l] = -1.0;
        [[maybe_unused]] const auto i1 = li.add_row(r1);
        [[maybe_unused]] const auto i2 = li.add_row(r2);
        [[maybe_unused]] const auto i3 = li.add_row(chord);
      }
    }
  }
}

/// The case JSON, as SDDP (``method = sddp``) or monolithic.
[[nodiscard]] std::string case_json(bool sddp)
{
  std::string json {kCase};
  if (sddp) {
    constexpr std::string_view key = R"("annual_discount_rate": 0.0,)";
    json.insert(json.find(key) + key.size(), R"( "method": "sddp",)");
  }
  return json;
}

void collect(PlanningLP& plp, Result& r)
{
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      auto& li = sys.linear_interface();
      const auto sol = li.get_col_sol();
      const auto& scenario = sys.scene().scenarios().front();
      for (const auto& stage : sys.phase().stages()) {
        for (const auto& line : sys.elements<LineLP>()) {
          const auto& fcols = line.flows_cols_at(scenario, stage);
          const auto& lcols = line.lossp_cols_at(scenario, stage);
          for (const auto& block : stage.blocks()) {
            const FlowLoss c {
                .f = sol[fcols.at(block.uid())],
                .loss = sol[lcols.at(block.uid())],
            };
            r.sum_abs_f += std::abs(c.f);
            r.cells.push_back(c);
          }
        }
      }
    }
  }
}

[[nodiscard]] PlanningLP build(bool sddp)
{
  auto planning = gtopt::test_json::planning_from_json_strict(case_json(sddp));
  planning.options.lp_matrix_options.col_with_names = true;
  planning.options.lp_matrix_options.col_with_name_map = true;
  // `collect` reads the LineLP wrappers after the solve.  SDDP runs
  // `low_memory = compress` by default, whose unset `output_plan` is
  // `rebuild`: every disposable type (LineLP included) is dropped after
  // the build.  A capture keeps the unplanned LineLP resident.
  planning.options.lp_matrix_options.output_plan = OutputPlanMode::capture;
  return PlanningLP(std::move(planning));
}

[[nodiscard]] Result run_no_abs_sddp()
{
  auto plp = build(/*sddp=*/true);
  Result r;
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      r.n_abs_cols += count_abs_cols(sys.linear_interface());
    }
  }
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  r.lb = results->back().lower_bound;
  r.ub = results->back().upper_bound;
  collect(plp, r);
  return r;
}

/// Monolithic solve of every phase LP; ``former`` rebuilds the former
/// |f| proxy on top first.  ``lb = ub`` = Σ phase objectives.
[[nodiscard]] Result run_mono(bool former)
{
  auto plp = build(/*sddp=*/false);
  Result r;
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      r.n_abs_cols += count_abs_cols(sys.linear_interface());
      if (former) {
        add_former_proxy(sys);
      }
    }
  }
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      auto& li = sys.linear_interface();
      const auto rc = li.resolve();
      REQUIRE(rc.has_value());
      REQUIRE(rc.value_or(-1) == 0);
      r.ub += li.get_obj_value();
    }
  }
  r.lb = r.ub;
  collect(plp, r);
  return r;
}

}  // namespace tsf_sddp_no_abs_test
}  // namespace

TEST_CASE(  // NOLINT
    "tsf single piece under SDDP — phase LPs have no |f| proxy, same (f, ℓ), "
    "bounds lower by the pin toll")
{
  using namespace tsf_sddp_no_abs_test;
  const auto now = run_no_abs_sddp();
  const auto mono = run_mono(/*former=*/false);
  const auto before = run_mono(/*former=*/true);

  // The SDDP phase LPs go through the same LineLP path: no v at all.
  CHECK(now.n_abs_cols == 0);
  CHECK(mono.n_abs_cols == 0);

  REQUIRE(now.cells.size() == 2);
  REQUIRE(mono.cells.size() == now.cells.size());
  REQUIRE(before.cells.size() == now.cells.size());
  for (std::size_t i = 0; i < now.cells.size(); ++i) {
    CAPTURE(i);
    CAPTURE(now.cells[i].f);
    CAPTURE(now.cells[i].loss);
    // Real flow on every phase, loss on the centered secant.
    CHECK(now.cells[i].f > 50.0);
    CHECK(now.cells[i].loss > 0.0);
    CHECK(now.cells[i].f == doctest::Approx(mono.cells[i].f).epsilon(1e-7));
    CHECK(now.cells[i].loss
          == doctest::Approx(mono.cells[i].loss).epsilon(1e-7));
    CHECK(now.cells[i].f == doctest::Approx(before.cells[i].f).epsilon(1e-7));
    CHECK(now.cells[i].loss
          == doctest::Approx(before.cells[i].loss).epsilon(1e-7));
  }
  // No state between the phases: converged, LB = UB = monolithic optimum.
  CHECK(now.lb == doctest::Approx(now.ub).epsilon(1e-9));
  CHECK(now.ub == doctest::Approx(mono.ub).epsilon(1e-9));
  // The former v added only its toll: kPin·Σ|f| (1 h blocks, p = 1), so
  // the SDDP bounds are the former ones minus that toll.
  CHECK(before.ub - now.ub
        == doctest::Approx(kPin * now.sum_abs_f).epsilon(1e-6));
  CHECK(before.lb - now.lb
        == doctest::Approx(kPin * now.sum_abs_f).epsilon(1e-6));
}
