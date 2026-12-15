// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gas_literature_cases.cpp
 * @brief     Gas literature cases vs their published results: De Wolf &
 *            Smeers (2000) Belgian network (cases/gas_dewolf_belgium,
 *            gas_dewolf_belgium_fixed) and the Liu et al. (2023) IEGS-6-7
 *            coupled power-gas system (cases/gas_liu_iegs_6b7n)
 * @date      2026-12-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * - cost case: the published optimum 89.08584 (MINLPLib / GAMS
 *   `gastrans`), every linearized pipe on the exact Weymouth curve;
 * - fixed-supply case (Bakhouya & De Wolf, Tables 2-4): the published
 *   flows, the exact-Weymouth pressures of those flows (from
 *   cases/gas_dewolf_belgium/expected.json) and the published ratios;
 * - IEGS-6-7 point A1 (arXiv:2312.16712, Table V): objective 7099.6 $,
 *   G1/G2/G3 = 220/100/32 MW.
 *
 * Skipped when the HiGHS plugin is not loaded.
 */

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>

#include "test_paths.hpp"

using namespace gtopt;

namespace gas_literature_test
{
namespace
{

/// km3/h per Mm3/d.
constexpr double km3h_per_mm3d = 1000.0 / 24.0;

[[nodiscard]] bool highs_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

struct CaseResult
{
  double obj {0.0};
  std::map<std::string, double> generation;  ///< [MW]
  std::map<std::string, double> pressure;  ///< [bar]
  std::map<std::string, double> flow;  ///< [Mm3/d]
};

[[nodiscard]] CaseResult solve_case(const std::string& name)
{
  const auto path =
      std::filesystem::path {GTOPT_TEST_CASES_DIR} / name / (name + ".json");
  REQUIRE(std::filesystem::exists(path));
  std::ifstream in(path);
  std::stringstream buf;
  buf << in.rdbuf();
  Planning base;
  base.merge(parse_planning_json(buf.str()));
  base.options.lp_matrix_options.solver_name = "highs";
  const auto out =
      std::filesystem::temp_directory_path() / ("gtopt_gas_lit_" + name);
  base.options.output_directory = out.string();
  PlanningLP plp(std::move(base));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);

  auto& system_lp = plp.systems().front().front();
  auto&& li = system_lp.linear_interface();
  CaseResult r;
  r.obj = li.get_obj_value();
  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  for (const auto& node : system_lp.elements<GasNodeLP>()) {
    for (const auto& [buid, col] : node.pi_cols_at(scenario, stage)) {
      r.pressure[node.gas_node().name] = std::sqrt(sol[col]);
    }
  }
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    for (const auto& [buid, col] : gen.generation_cols_at(scenario, stage)) {
      r.generation[gen.generator().name] = sol[col];
    }
  }
  for (const auto& pipe : system_lp.elements<GasPipeLP>()) {
    for (const auto& [buid, col] : pipe.flow_cols_at(scenario, stage)) {
      r.flow[pipe.gas_pipe().name] = sol[col] / km3h_per_mm3d;
    }
  }
  return r;
}

}  // namespace
}  // namespace gas_literature_test

TEST_CASE(  // NOLINT
    "De Wolf-Smeers Belgian network - published optimum 89.08584")
{
  using namespace gas_literature_test;
  if (!highs_available()) {
    MESSAGE("Skipping De Wolf-Smeers case - HiGHS plugin not loaded");
    return;
  }
  const auto r = solve_case("gas_dewolf_belgium");
  // MINLPLib `gastrans` best known objective (SCIP, SHOT).
  CHECK(r.obj == doctest::Approx(89.08584).epsilon(1e-9));
  CHECK(r.pressure.size() == 22);
  CHECK(r.flow.size() == 19);
  // Bounds of the paper: Blaregnies >= 50 bar, Petange >= 25 bar.
  CHECK(r.pressure.at("Blaregnies") >= 50.0 - 1e-6);
  CHECK(r.pressure.at("Petange") >= 25.0 - 1e-6);
}

TEST_CASE(  // NOLINT
    "De Wolf-Smeers Belgian network - Bakhouya-De Wolf fixed supplies")
{
  using namespace gas_literature_test;
  if (!highs_available()) {
    MESSAGE("Skipping De Wolf-Smeers case - HiGHS plugin not loaded");
    return;
  }
  const auto r = solve_case("gas_dewolf_belgium_fixed");
  // Fixed supply cost 92.32104 + compression surrogate 0.455984.
  CHECK(r.obj == doctest::Approx(92.777024).epsilon(1e-7));

  // Table 2 flows [Mm3/d] (forced by the tree and the Table 3 supplies).
  const std::map<std::string, double> flows {
      {"Zeebrugge-Dudzele", 11.594},
      {"Dudzele-Brugge", 19.994},
      {"Gent-Zomergem", -4.490},
      {"Zomergem-Peronnes", 11.586},
      {"Voeren-Berneau", 19.344},
      {"Liege-Warnand", 12.979},
      {"Peronnes-Mons", 22.464},
      {"Arlon-Petange", 1.919},
  };
  for (const auto& [arc, f] : flows) {
    CAPTURE(arc);
    CHECK(std::abs(r.flow.at(arc) - f) < 1e-3);
  }

  // Exact Weymouth pressures [bar] of the published flows, anchored at
  // the binding bounds of the published solution (expected.json).
  const std::map<std::string, double> exact {
      {"Voeren", 50.0},
      {"Blaregnies", 50.0},
      {"Petange", 25.0},
      {"Berneau", 49.58474},
      {"Berneau_out", 57.47809},
      {"Sinsin", 47.27578},
      {"Sinsin_out", 58.93790},
      {"Zeebrugge", 56.76606},
      {"Arlon", 27.54172},
  };
  for (const auto& [node, p] : exact) {
    CAPTURE(node);
    CHECK(std::abs(r.pressure.at(node) - p) < 2e-3);
  }

  // Published compression ratios (Table 4): 1.166 and 1.242.
  const auto ratio = [&](const std::string& st)
  { return r.pressure.at(st + "_out") / r.pressure.at(st); };
  CHECK(std::abs(ratio("Berneau") - 1.166) < 0.008);
  CHECK(std::abs(ratio("Sinsin") - 1.242) < 0.008);
}

TEST_CASE(  // NOLINT
    "Liu et al. IEGS-6-7 coupled power-gas system - published point A1")
{
  using namespace gas_literature_test;
  if (!highs_available()) {
    MESSAGE("Skipping IEGS-6-7 case - HiGHS plugin not loaded");
    return;
  }
  const auto r = solve_case("gas_liu_iegs_6b7n");
  // 13.5 * 220 + 0.4 * 4924 + 0.36 * 6000 = 7099.6 $ (Table V).
  CHECK(r.obj == doctest::Approx(7099.6).epsilon(1e-9));
  CHECK(r.generation.at("G1") == doctest::Approx(220.0));
  CHECK(r.generation.at("G2") == doctest::Approx(100.0));
  CHECK(r.generation.at("G3") == doctest::Approx(32.0));
}
