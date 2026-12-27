// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_partial_incumbent_output.cpp
 * @brief     A MIP stopped at a limit with a feasible incumbent keeps it:
 *            output checks run and the primal is written (#1131)
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (#1131): a monolithic MIP stopped at `time_limit` holding a
 * feasible incumbent made `resolve_scene_phases` return at once, so the
 * end-of-run checks (contingency report, AC check) never ran, and
 * `SystemLP::write_out` skipped the cell because it was not proven
 * optimal: "Writing PARTIAL output" wrote 0 files.
 *
 * The fixture forces the stop deterministically, as `test_mip_polish.cpp`
 * does: a MIP start that commits the EXPENSIVE unit g2 (pmin 30) plus
 * `mip_solution_limit = 1`, so the MIP stops right after accepting it, with
 * `mip_polish = false` so the incumbent itself is kept.  3-bus network of
 * `test_contingency_refine.cpp`: load 150 MW at b3; the incumbent
 * dispatches g1 = 120, g2 = 30 (optimum: g1 = 150, g2 off).  After the
 * outage of l13 all of g1 flows over l12 (limit 100): the report must see
 * the INCUMBENT's 20 MW excess, not the optimum's 50 MW.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/error.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solution_csv.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>

#include "config_test_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace partial_incumbent_test
{

constexpr std::string_view case_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "contingency_mode": "report"
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "partial_incumbent",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}
    ],
    "commitment_array": [
      {"uid": 1, "name": "g2_uc", "generator": 2, "pmin": 30,
       "startup_cost": 10, "initial_status": 0}
    ],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": 3, "lmax": 150}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
       "tmax_ab": 200, "tmax_ba": 200},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
       "tmax_ab": 200, "tmax_ba": 200}
    ],
    "contingency_array": [{"uid": 1, "name": "out_l13", "lines": ["l13"]}]
  }
})";

/// Two phases (one 1-block stage each) of the same network with a
/// battery whose energy is pinned (emin = emax = eini = 50): its stage-end
/// level is a state variable carried to phase 2.  `ac_check = derate`
/// would RE-SOLVE the cell (#1214).
constexpr std::string_view two_phase_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ac_check": "derate"
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1}],
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "partial_incumbent_two_phase",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}
    ],
    "commitment_array": [
      {"uid": 1, "name": "g2_uc", "generator": 2, "pmin": 30,
       "startup_cost": 10, "initial_status": 0}
    ],
    "battery_array": [
      {"uid": 1, "name": "bat", "bus": 1, "emin": 50, "emax": 50,
       "eini": 50, "capacity": 50, "use_state_variable": true,
       "daily_cycle": false}
    ],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": 3, "lmax": 150}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
       "tmax_ab": 200, "tmax_ba": 200},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
       "tmax_ab": 200, "tmax_ba": 200}
    ]
  }
})";

/// The one `<prefix>*.csv` directly in `dir`, or an empty path.
std::filesystem::path find_csv(const std::filesystem::path& dir,
                               std::string_view prefix)
{
  if (!std::filesystem::exists(dir)) {
    return {};
  }
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.starts_with(prefix) && name.ends_with(".csv")) {
      return e.path();
    }
  }
  return {};
}

std::string slurp(const std::filesystem::path& p)
{
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace partial_incumbent_test
}  // namespace

TEST_CASE(  // NOLINT
    "MIP stopped at a limit with an incumbent: checks run, primal written")
{
  using namespace partial_incumbent_test;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  // CPLEX accepts the injected start as its first incumbent and stops on
  // the solution limit (CPXMIP_SOL_LIM) deterministically; another MIP
  // solver may improve the start first, which only weakens the test.
  const std::string solver =
      reg.has_solver("cplex") ? "cplex" : solver_test::first_mip_solver();
  if (solver.empty()) {
    MESSAGE("No MIP-capable solver plugin available — skipping");
    return;
  }
  CAPTURE(solver);

  const auto dir = gtopt::test::unique_test_dir("partial_incumbent");
  auto planning = parse_planning_json(case_json);
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  planning.options.output_compression = CompressionCodec::uncompressed;
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  REQUIRE(li.has_integer_cols());

  // Bad but feasible start: solve once with g2 committed (u fixed to 1)
  // and keep that solution, then free u again.
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto* ucols =
      sys.elements<CommitmentLP>().front().find_status_cols(scen, stage);
  REQUIRE(ucols != nullptr);
  REQUIRE_FALSE(ucols->empty());
  std::vector<ColIndex> u_cols;
  std::vector<double> u_low;
  std::vector<double> u_upp;
  for (const auto& [buid, col] : *ucols) {
    u_cols.push_back(col);
    u_low.push_back(li.get_col_low_raw()[static_cast<std::size_t>(col)]);
    u_upp.push_back(li.get_col_upp_raw()[static_cast<std::size_t>(col)]);
  }
  for (const auto col : u_cols) {
    li.set_col_low_raw(col, 1.0);
    li.set_col_upp_raw(col, 1.0);
  }
  REQUIRE(li.resolve(SolverOptions {}).has_value());
  const auto forced = li.get_col_sol_raw();
  const std::vector<double> start(forced.begin(), forced.end());
  for (std::size_t k = 0; k < u_cols.size(); ++k) {
    li.set_col_low_raw(u_cols[k], u_low[k]);
    li.set_col_upp_raw(u_cols[k], u_upp[k]);
  }
  const bool injected =
      li.set_mip_start(start, MipStartEffort::check_feasibility);
  CAPTURE(injected);

  const auto result = plp.resolve(SolverOptions {
      .presolve = false,
      .max_fallbacks = 0,
      .mip_polish = false,
      .mip_solution_limit = 1,
  });
  if (result.has_value()) {
    if (solver == "cplex") {
      FAIL("CPLEX did not stop on the solution limit with the start");
    }
    MESSAGE(solver << " reached the optimum before the solution limit — "
                      "the limit-stop path is covered on CPLEX");
    return;
  }

  // The stop is a soft one (run classified Partial), and names the cell.
  CHECK(result.error().code == ErrorCode::SolverError);
  CHECK(result.error().message.contains("with a feasible incumbent"));
  CHECK_FALSE(li.is_optimal());
  REQUIRE(li.has_usable_solution());
  // Unpolished MIP incumbent: no LP duals.
  CHECK(li.duals_unavailable());
  CHECK(li.get_row_dual().empty());

  // 1. The contingency report ran on the incumbent: g1 = 120 → 20 MW
  //    over l12 after the outage of l13 (the optimum would give 50).
  const auto summary = find_csv(dir, "contingency_summary_s");
  REQUIRE_FALSE(summary.empty());
  const auto csv = read_csv_strings_file(summary);
  REQUIRE(csv.has_value());
  REQUIRE(csv->rows.size() == 1);
  CHECK(std::stoi(csv->at(0, "residual_violations")) == 1);
  CHECK(std::stod(csv->at(0, "max_residual_mw"))
        == doctest::Approx(20.0).epsilon(1e-6));

  // 2. The partial output holds the incumbent's primal (was: 0 files).
  plp.write_out();
  const auto gen = gtopt::test_helpers::read_uid_values_long(
      dir / "Generator" / "generation_sol", 2);
  REQUIRE(gen.size() == 2);
  CHECK(gen[0] == doctest::Approx(120.0).epsilon(1e-6));
  CHECK(gen[1] == doctest::Approx(30.0).epsilon(1e-6));

  // 3. solution.csv says "feasible, not proven optimal".
  const auto sol_csv = slurp(dir / "solution.csv");
  CHECK(
      sol_csv.contains(solution_status_name(solution_status_limit_incumbent)));

  // 4. solver_status.json is terminal (#1214): it stayed
  //    "running" after a Partial run.  "done" + converged = false =
  //    finished, not proven optimal.
  const auto status_path = dir / "solver_status.json";
  REQUIRE(std::filesystem::exists(status_path));
  auto status = slurp(status_path);
  std::erase_if(status, [](char ch) { return ch == ' ' || ch == '\n'; });
  CAPTURE(status);
  CHECK(status.contains(R"("status":"done")"));
  CHECK(status.contains(R"("converged":false)"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "Kept incumbent: state clamped, re-solving AC refinement skipped "
    "(#1214)")
{
  using namespace partial_incumbent_test;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("cplex")) {
    MESSAGE("CPLEX not available — the deterministic limit stop needs it");
    return;
  }

  const auto dir = gtopt::test::unique_test_dir("partial_incumbent_2ph");
  auto planning = parse_planning_json(two_phase_json);
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  planning.options.output_compression = CompressionCodec::uncompressed;
  planning.options.lp_matrix_options.solver_name = "cplex";
  PlanningLP plp(std::move(planning));

  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  REQUIRE(li.has_integer_cols());

  // Bad start of phase 1 (g2 committed, as in the test above) whose
  // battery state sits a solver tolerance ABOVE its upper bound — what a
  // MIP incumbent may hold (accepted within the feasibility tolerance).
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto* ucols =
      sys.elements<CommitmentLP>().front().find_status_cols(scen, stage);
  REQUIRE(ucols != nullptr);
  std::vector<ColIndex> u_cols;
  std::vector<double> u_low;
  std::vector<double> u_upp;
  for (const auto& [buid, col] : *ucols) {
    u_cols.push_back(col);
    u_low.push_back(li.get_col_low_raw()[static_cast<std::size_t>(col)]);
    u_upp.push_back(li.get_col_upp_raw()[static_cast<std::size_t>(col)]);
  }
  for (const auto col : u_cols) {
    li.set_col_low_raw(col, 1.0);
    li.set_col_upp_raw(col, 1.0);
  }
  REQUIRE(li.resolve(SolverOptions {}).has_value());
  const auto forced = li.get_col_sol_raw();
  std::vector<double> start(forced.begin(), forced.end());
  for (std::size_t k = 0; k < u_cols.size(); ++k) {
    li.set_col_low_raw(u_cols[k], u_low[k]);
    li.set_col_upp_raw(u_cols[k], u_upp[k]);
  }
  const auto& states =
      plp.simulation().state_variables(SceneIndex {0}, PhaseIndex {0});
  REQUIRE_FALSE(states.empty());
  constexpr double above = 5e-7;  // < CPLEX feasibility tolerance (1e-6)
  for (const auto& [key, sv] : states) {
    const auto c = static_cast<std::size_t>(sv.col());
    start[c] = li.get_col_upp_raw()[c] + above;
  }
  const bool injected =
      li.set_mip_start(start, MipStartEffort::check_feasibility);
  CAPTURE(injected);

  const auto result = plp.resolve(SolverOptions {
      .presolve = false,
      .max_fallbacks = 0,
      .mip_polish = false,
      .mip_solution_limit = 1,
  });
  REQUIRE_FALSE(result.has_value());

  // 1. A soft stop on the incumbent, not a failure of the AC derate loop
  //    re-solving the stopped MIP; and the derate loop did not run (no
  //    AC-check report from it).
  CHECK(result.error().code == ErrorCode::SolverError);
  CHECK(result.error().message.contains("with a feasible incumbent"));
  CHECK_FALSE(result.error().message.contains("AC check"));
  CHECK(find_csv(dir, "ac_check_").empty());

  // 2. The battery state handed to phase 2 lies inside the source
  //    column's bounds: get_col_sol() does not clamp a non-optimal
  //    solve, so the propagation clamps it.
  const auto& src = sys.linear_interface();
  for (const auto& [key, sv] : states) {
    const double lo = src.get_col_low()[sv.col()];
    const double hi = src.get_col_upp()[sv.col()];
    for (const auto& dep : sv.dependent_variables()) {
      const auto& dli =
          plp.system(dep.scene_index(), dep.phase_index()).linear_interface();
      const double pinned_lo = dli.get_col_low()[dep.col()];
      const double pinned_hi = dli.get_col_upp()[dep.col()];
      CAPTURE(pinned_lo);
      CAPTURE(pinned_hi);
      CHECK(pinned_lo >= lo - 1e-12);
      CHECK(pinned_hi <= hi + 1e-12);
    }
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// A MIP that ended in a solver error lost the verified start it was given:
// gtopt wrote no solution (seen on a weekly PCP whose MIP ended in numerical
// trouble at the root).
TEST_CASE(  // NOLINT
    "MIP failed without a solution: the verified start is written")
{
  using namespace partial_incumbent_test;

#ifndef GTOPT_TEST_HOOKS
  MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
#else
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const std::string solver = solver_test::first_mip_solver();
  if (solver.empty()) {
    MESSAGE("No MIP-capable solver plugin available — skipping");
    return;
  }
  CAPTURE(solver);

  // The start is published as it is, or its fixed-integer LP is solved.
  for (const bool reuse : {true, false}) {
    CAPTURE(reuse);
    const auto dir = gtopt::test::unique_test_dir("failed_mip_start");
    auto planning = parse_planning_json(case_json);
    planning.options.output_directory = dir.string();
    planning.options.output_format = DataFormat::csv;
    planning.options.output_compression = CompressionCodec::uncompressed;
    planning.options.lp_matrix_options.solver_name = solver;
    auto& ms = planning.options.monolithic_options.mip_start.emplace();
    ms.enabled = true;
    ms.skip_proven.enabled = false;  // the MIP must run (and fail)
    ms.reuse_verify_solution = reuse;
    PlanningLP plp(std::move(planning));

    const gtopt::test::config::ScopedEnv forced {"GTOPT_TEST_FORCE_MIP_FAIL",
                                                 "1"};
    const auto result = plp.resolve(SolverOptions {
        .presolve = false,
        .max_fallbacks = 0,
    });

    // A soft stop (run classified Partial) that says what is written.
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::SolverError);
    CHECK(result.error().message.contains("verified MIP start kept"));
    CHECK(result.error().message.contains("lower bound"));

    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    REQUIRE(li.has_usable_solution());
    CHECK(li.last_mip_polish().polished);
    CHECK_FALSE(li.last_mip_polish().mip_optimal);
    const auto& report = sys.last_mip_start_report();
    REQUIRE(report.has_value());
    CHECK((report && report->start_verified));
    // The gap is written whenever the relaxation gave a bound.
    CHECK(result.error().message.contains("% above the ")
          == (report && report->relax_bound.has_value()));
    CHECK(li.get_obj_value()
          == doctest::Approx(report ? report->start_obj.value_or(-1.0) : -1.0));

    // The dispatch is written and serves the 150 MW load.
    plp.write_out();
    const auto gen = gtopt::test_helpers::read_uid_values_long(
        dir / "Generator" / "generation_sol", 2);
    REQUIRE(gen.size() == 2);
    CHECK(gen[0] + gen[1] == doctest::Approx(150.0).epsilon(1e-6));

    // Never reported as optimal.
    const auto sol_csv = slurp(dir / "solution.csv");
    CHECK(
        sol_csv.contains(solution_status_name(solution_status_limit_polished)));
    CHECK_FALSE(sol_csv.contains(solution_status_name(0)));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
#endif
}
