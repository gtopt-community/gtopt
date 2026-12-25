// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Corrective N-1 redispatch (`contingency_mode = "corrective"`):
// - two-bus co-optimisation of Ribeiro et al. (2025) (`fcqy-6y53`,
//   Tables 14-18: welfare $15,475, pe = [200, 100], ps = [180, 80]);
// - NTSyCS Art. 5-30 15-minute window (immediate STE check + ramp-capped
//   recourse back to normal/LTE);
// - series-compensated branches (x < 0) in angle-copy mode.

#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "tmp_dir_helpers.hpp"

namespace ctg_corr_test
{

using namespace gtopt;

[[nodiscard]] std::optional<CsvStrings> read_table(
    const std::filesystem::path& dir, std::string_view prefix)
{
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.starts_with(prefix) && name.ends_with(".csv")) {
      auto t = read_csv_strings_file(e.path());
      if (t) {
        return std::move(*t);
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

[[nodiscard]] double num(const CsvStrings& t,
                         std::size_t row,
                         std::string_view col)
{
  return std::stod(t.at(row, col));
}

[[nodiscard]] double sol_or_zero(SystemLP& sys, std::optional<ColIndex> col)
{
  return col ? sys.linear_interface().get_col_sol()[*col] : 0.0;
}

struct TwoBusRun
{
  double obj {0.0};
  std::vector<double> g0 {};
  std::vector<double> d0 {};
  std::vector<double> r_up {};
  std::vector<double> r_dn {};
  ContingencyStats stats {};
  std::filesystem::path dir {};
};

TwoBusRun solve_two_bus(const std::filesystem::path& dir,
                        double scale_obj = 1.0)
{
  auto planning = parse_planning_json(R"({
  "options": {
    "model_options": {
      "use_single_bus": false,
      "use_kirchhoff": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 100000.0,
      "contingency_mode": "corrective",
      "contingency_rating": "normal",
      "contingency_islanding": "shed"
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ribeiro_two_bus",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "capacity": 100, "gcost": 20},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 60, "capacity": 60, "gcost": 50},
      {"uid": 3, "name": "g3", "bus": 2, "pmax": 70, "capacity": 70, "gcost": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "d1", "bus": 1, "lmax": 90, "lmin": 0, "sink_price": 200},
      {"uid": 2, "name": "d2", "bus": 2, "lmax": 40, "lmin": 0, "sink_price": 150}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 70, "tmax_ba": 70}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 50, "drmax": 50,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 2, "drcost": 2},
      {"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 30, "drmax": 30,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 5, "drcost": 5},
      {"uid": 3, "name": "rp_g3", "generator": "g3", "urmax": 35, "drmax": 35,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 10, "drcost": 10},
      {"uid": 4, "name": "rp_d1", "demand": "d1", "urmax": 10, "drmax": 10,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 150, "drcost": 300},
      {"uid": 5, "name": "rp_d2", "demand": "d2", "urmax": 10, "drmax": 10,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 100, "drcost": 250}
    ],
    "contingency_array": [
      {"uid": 1, "name": "out_g1", "generators": ["g1"]},
      {"uid": 2, "name": "out_g2", "generators": ["g2"]},
      {"uid": 3, "name": "out_g3", "generators": ["g3"]},
      {"uid": 4, "name": "out_l12", "lines": ["l12"]}
    ]
  }
})");
  planning.options.model_options.scale_objective = scale_obj;
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  auto st = plp.resolve();
  REQUIRE(st.has_value());

  auto& sys = plp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& sc = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();

  TwoBusRun out;
  out.obj = li.get_obj_value();
  out.dir = dir;
  for (const auto& g : sys.elements<GeneratorLP>()) {
    out.g0.push_back(sol[g.lookup_generation_cols(sc, stage).at(buid)]);
  }
  for (const auto& d : sys.elements<DemandLP>()) {
    out.d0.push_back(sol[d.lookup_load_cols(sc, stage).at(buid)]);
  }
  for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
    const auto up = rp.lookup_up_provision_col(sc, stage, buid);
    const auto dn = rp.lookup_dn_provision_col(sc, stage, buid);
    out.r_up.push_back(up ? sol[*up] : 0.0);
    out.r_dn.push_back(dn ? sol[*dn] : 0.0);
  }
  const auto summary = read_table(dir, "contingency_summary_s");
  REQUIRE(summary.has_value());
  out.stats.contingencies = static_cast<int>(num(*summary, 0, "contingencies"));
  out.stats.rows_added = static_cast<int>(num(*summary, 0, "rows_added"));
  out.stats.residual_violations =
      static_cast<int>(num(*summary, 0, "residual_violations"));
  out.stats.converged = num(*summary, 0, "converged") != 0.0;
  return out;
}

struct TriangleRun
{
  double obj {0.0};
  double g1 {0.0};
  double g2 {0.0};
  double r_g1_dn {0.0};
  double r_g2_up {0.0};
  double imm_flow {0.0};
  double imm_limit {0.0};
  double post_flow {0.0};
  double post_limit {0.0};
  double post_slack {0.0};
};

TriangleRun solve_triangle(double ramp_g1_dn,
                           double ramp_g2_up,
                           double penalty,
                           std::string_view dir_name)
{
  const auto dir = gtopt::test::unique_test_dir(dir_name);
  auto planning = parse_planning_json(std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1.0, "demand_fail_cost": 100000.0,
      "contingency_mode": "corrective",
      "contingency_corrective_minutes": 15,
      "contingency_rating": "ste",
      "contingency_post_rating": "normal",
      "contingency_penalty": {}
    }}
  }},
  "simulation": {{
    "annual_discount_rate": 0.0,
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ntsycs_triangle",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}}
    ],
    "demand_array": [{{"uid": 1, "name": "d3", "bus": 3, "lmax": 150}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100,
        "ste_rating_ab": 160, "ste_rating_ba": 160}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}}
    ],
    "commitment_array": [
      {{"uid": 1, "name": "uc_g1", "generator": "g1", "relax": true,
        "ramp_up": 300, "ramp_down": {}}},
      {{"uid": 2, "name": "uc_g2", "generator": "g2", "relax": true,
        "ramp_up": {}, "ramp_down": 300}}
    ],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 0, "drmax": 100,
        "dr_provision_factor": 1.0, "drcost": 1}},
      {{"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 100, "drmax": 0,
        "ur_provision_factor": 1.0, "urcost": 1}}
    ],
    "contingency_array": [
      {{"uid": 1, "name": "out_l13", "lines": ["l13"]}}
    ]
  }}
}})",
      penalty,
      ramp_g1_dn,
      ramp_g2_up));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  auto st = plp.resolve();
  REQUIRE(st.has_value());

  auto& sys = plp.systems().front().front();
  const auto sol = sys.linear_interface().get_col_sol();
  const auto& sc = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();

  TriangleRun r;
  r.obj = sys.linear_interface().get_obj_value();
  const auto& gens = sys.elements<GeneratorLP>();
  r.g1 = sol[gens[0].lookup_generation_cols(sc, stage).at(buid)];
  r.g2 = sol[gens[1].lookup_generation_cols(sc, stage).at(buid)];
  for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
    const auto up = rp.lookup_up_provision_col(sc, stage, buid);
    const auto dn = rp.lookup_dn_provision_col(sc, stage, buid);
    if (rp.object().name == "rp_g1") {
      r.r_g1_dn = dn ? sol[*dn] : 0.0;
    } else if (rp.object().name == "rp_g2") {
      r.r_g2_up = up ? sol[*up] : 0.0;
    }
  }
  const auto flows = read_table(dir, "contingency_flows_s");
  REQUIRE(flows.has_value());
  for (std::size_t i = 0; i < flows->rows.size(); ++i) {
    if (flows->at(i, "line") != "l12") {
      continue;
    }
    if (flows->at(i, "check") == "immediate") {
      r.imm_flow = num(*flows, i, "post_flow");
      r.imm_limit = num(*flows, i, "limit_ab");
    } else {
      r.post_flow = num(*flows, i, "post_flow");
      r.post_limit = num(*flows, i, "limit_ab");
      r.post_slack = num(*flows, i, "slack");
    }
  }
  return r;
}

}  // namespace ctg_corr_test

TEST_CASE("Corrective reserve: two-bus Ribeiro et al. (2025) benchmark")
{
  using namespace ctg_corr_test;
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_ribeiro_2bus");
  const auto r = solve_two_bus(dir);

  CHECK(r.stats.contingencies == 4);
  CHECK(r.stats.converged);
  CHECK(r.stats.residual_violations == 0);
  CHECK(r.obj == doctest::Approx(-15475.0));

  REQUIRE(r.g0.size() == 3);
  CHECK(r.g0[0] == doctest::Approx(75.0));
  CHECK(r.g0[1] == doctest::Approx(30.0));
  CHECK(r.g0[2] == doctest::Approx(15.0));
  REQUIRE(r.d0.size() == 2);
  CHECK(r.d0[0] == doctest::Approx(80.0));
  CHECK(r.d0[1] == doctest::Approx(40.0));

  REQUIRE(r.r_up.size() == 5);
  CHECK(r.r_up[0] == doctest::Approx(0.0));
  CHECK(r.r_up[1] == doctest::Approx(30.0));
  CHECK(r.r_up[2] == doctest::Approx(35.0));
  CHECK(r.r_up[3] == doctest::Approx(10.0));
  CHECK(r.r_up[4] == doctest::Approx(0.0));
  CHECK(r.r_dn[1] == doctest::Approx(5.0));

  const auto redisp = read_table(dir, "redispatch_s");
  REQUIRE(redisp.has_value());
  const auto pk = [&](std::string_view ctg, std::string_view name)
  {
    for (std::size_t i = 0; i < redisp->rows.size(); ++i) {
      if (redisp->at(i, "contingency") == ctg && redisp->at(i, "name") == name)
      {
        return num(*redisp, i, "pk");
      }
    }
    return -1.0;
  };
  CHECK(pk("out_g1", "g1") == doctest::Approx(0.0));
  CHECK(pk("out_g1", "g2") == doctest::Approx(60.0));
  CHECK(pk("out_g1", "g3") == doctest::Approx(50.0));
  CHECK(pk("out_g1", "d1") == doctest::Approx(70.0));
  CHECK(pk("out_g1", "d2") == doctest::Approx(40.0));
  // Under out_g2 / out_g3 the zero-cost recourse is degenerate between
  // ramping g3 up and shedding d1; the exact physical invariant is Bus 2
  // KCL (surviving generation + net import = 40 MW).
  CHECK(pk("out_g2", "g3") + pk("out_g2", "g1") - pk("out_g2", "d1")
        == doctest::Approx(40.0));
  CHECK(pk("out_g3", "g2") + pk("out_g3", "g1") - pk("out_g3", "d1")
        == doctest::Approx(40.0));
  CHECK(pk("out_g2", "g3") >= 35.0);
  CHECK(pk("out_g2", "g3") <= 45.0);
  CHECK(pk("out_g3", "g2") >= 35.0);
  CHECK(pk("out_g3", "g2") <= 45.0);
  CHECK(pk("out_l12", "g1") == doctest::Approx(75.0));
  CHECK(pk("out_l12", "g2") == doctest::Approx(25.0));
  CHECK(pk("out_l12", "g3") == doctest::Approx(15.0));
  CHECK(pk("out_l12", "d1") == doctest::Approx(75.0));

  const auto flows = read_table(dir, "contingency_flows_s");
  REQUIRE(flows.has_value());
  bool found_g1_flow = false;
  for (std::size_t i = 0; i < flows->rows.size(); ++i) {
    if (flows->at(i, "contingency") == "out_g1"
        && flows->at(i, "line") == "l12")
    {
      found_g1_flow = true;
      CHECK(num(*flows, i, "pre_flow") == doctest::Approx(-5.0));
      CHECK(num(*flows, i, "post_flow") == doctest::Approx(-70.0));
      CHECK(num(*flows, i, "binding") == doctest::Approx(1.0));
    }
  }
  CHECK(found_g1_flow);

  const auto prices = read_table(dir, "security_prices_s");
  REQUIRE(prices.has_value());
  REQUIRE(prices->rows.size() == 2);
  for (std::size_t i = 0; i < 2; ++i) {
    CHECK(num(*prices, i, "pi0") == doctest::Approx(20.0));
  }
  CHECK(num(*prices, 0, "ps") == doctest::Approx(180.0));
  CHECK(num(*prices, 0, "pe") == doctest::Approx(200.0));
  CHECK(num(*prices, 1, "ps") == doctest::Approx(80.0));
  CHECK(num(*prices, 1, "pe") == doctest::Approx(100.0));
}

TEST_CASE("Corrective reserve: NTSyCS 15-minute STE and ramp-capped recourse")
{
  using namespace ctg_corr_test;
  SUBCASE("full 15-minute ramp restores the normal rating")
  {
    const auto r = solve_triangle(200.0, 200.0, 0.0, "ctg_corr_ntsycs_full");
    CHECK(r.g1 == doctest::Approx(150.0));
    CHECK(r.g2 == doctest::Approx(0.0));
    CHECK(r.r_g1_dn == doctest::Approx(50.0));
    CHECK(r.r_g2_up == doctest::Approx(50.0));
    CHECK(r.imm_flow == doctest::Approx(150.0));
    CHECK(r.imm_limit == doctest::Approx(160.0));
    CHECK(r.post_flow == doctest::Approx(100.0));
    CHECK(r.post_limit == doctest::Approx(100.0));
    CHECK(r.post_slack == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(1600.0));
  }
  SUBCASE("slow ramp-down limits the 15-minute recourse")
  {
    const auto r =
        solve_triangle(100.0, 200.0, 10.0, "ctg_corr_ntsycs_slow_dn");
    CHECK(r.g1 == doctest::Approx(150.0));
    CHECK(r.r_g1_dn == doctest::Approx(25.0));
    CHECK(r.r_g2_up == doctest::Approx(25.0));
    CHECK(r.imm_flow == doctest::Approx(150.0));
    CHECK(r.post_flow == doctest::Approx(125.0));
    CHECK(r.post_slack == doctest::Approx(25.0));
    CHECK(r.obj == doctest::Approx(1800.0));
  }
  SUBCASE("slow ramp-up of the replacing unit also limits the recourse")
  {
    const auto r =
        solve_triangle(200.0, 100.0, 10.0, "ctg_corr_ntsycs_slow_up");
    CHECK(r.r_g1_dn == doctest::Approx(25.0));
    CHECK(r.r_g2_up == doctest::Approx(25.0));
    CHECK(r.post_flow == doctest::Approx(125.0));
    CHECK(r.post_slack == doctest::Approx(25.0));
    CHECK(r.obj == doctest::Approx(1800.0));
  }
}

TEST_CASE("Corrective reserve: series-compensated branch (x < 0)")
{
  using namespace gtopt;
  const auto make_json = [](bool ntsycs)
  {
    return std::string {R"({
  "options": {
    "model_options": {
      "use_kirchhoff": true, "scale_objective": 1.0,
      "demand_fail_cost": 100000.0, "contingency_mode": "corrective")"}
    + (ntsycs ? R"(, "contingency_corrective_minutes": 15)" : "") + R"(
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "series_comp",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "gcost": 10},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 100, "gcost": 20}
    ],
    "demand_array": [{"uid": 1, "name": "d3", "bus": 3, "lmax": 50}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 0.3,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": -0.1,
       "tmax_ab": 100, "tmax_ba": 100}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g2", "generator": "g2", "urmax": 50,
       "ur_provision_factor": 1.0, "urcost": 1}
    ],
    "contingency_array": [
      {"uid": 1, "name": "out_g1", "generators": ["g1"]}
    ]
  }
})";
  };

  const auto dir = gtopt::test::unique_test_dir("ctg_corr_series_comp");
  auto planning = parse_planning_json(make_json(false));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  CHECK(plp.systems().front().front().linear_interface().get_obj_value()
        == doctest::Approx(550.0));

  auto bad = parse_planning_json(make_json(true));
  bad.options.output_directory = dir.string();
  PlanningLP plp_bad(std::move(bad));
  const auto st = plp_bad.resolve();
  REQUIRE_FALSE(st.has_value());
  CHECK(st.error().message.contains("negative series reactance"));
}

TEST_CASE("Corrective reserve: physical duals are invariant to scale_objective")
{
  using namespace ctg_corr_test;
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_ribeiro_scaled");
  const auto r = solve_two_bus(dir, 1000.0);
  CHECK(r.stats.converged);
  CHECK(r.obj == doctest::Approx(-15475.0));
  const auto prices = read_table(dir, "security_prices_s");
  REQUIRE(prices.has_value());
  REQUIRE(prices->rows.size() == 2);
  CHECK(num(*prices, 0, "pe") == doctest::Approx(200.0));
  CHECK(num(*prices, 1, "pe") == doctest::Approx(100.0));
  CHECK(num(*prices, 0, "ps") == doctest::Approx(180.0));
  CHECK(num(*prices, 1, "ps") == doctest::Approx(80.0));
}

TEST_CASE("Corrective reserve: zero-impedance tie and DC link recourse")
{
  using namespace gtopt;
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_tie_dc");
  auto planning = parse_planning_json(R"({
  "options": {
    "model_options": {
      "use_kirchhoff": true, "scale_objective": 1.0,
      "demand_fail_cost": 100000.0, "contingency_mode": "corrective",
      "contingency_rating": "normal", "contingency_islanding": "shed"
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "tie_and_dc",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3"},
      {"uid": 4, "name": "b4"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "gcost": 10},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 100, "gcost": 20},
      {"uid": 3, "name": "g3", "bus": 3, "pmax": 100, "gcost": 30}
    ],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": 3, "lmax": 60},
      {"uid": 2, "name": "d4", "bus": 4, "lmax": 30}
    ],
    "line_array": [
      {"uid": 1, "name": "tie12", "bus_a": 1, "bus_b": 2, "reactance": 0.0,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 3, "name": "dc34", "bus_a": 3, "bus_b": 4,
       "tmax_ab": 40, "tmax_ba": 40}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g2", "generator": "g2", "urmax": 50, "drmax": 0,
       "ur_provision_factor": 1.0, "urcost": 1},
      {"uid": 2, "name": "rp_g3", "generator": "g3", "urmax": 60, "drmax": 0,
       "ur_provision_factor": 1.0, "urcost": 1}
    ],
    "contingency_array": [
      {"uid": 1, "name": "out_g1", "generators": ["g1"]}
    ]
  }
})");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value() == doctest::Approx(990.0));

  const auto prices = ctg_corr_test::read_table(dir, "security_prices_s");
  REQUIRE(prices.has_value());
  REQUIRE(prices->rows.size() == 4);
  for (std::size_t i = 0; i < 4; ++i) {
    CHECK(ctg_corr_test::num(*prices, i, "pi0") == doctest::Approx(10.0));
    CHECK(ctg_corr_test::num(*prices, i, "ps") == doctest::Approx(1.0));
    CHECK(ctg_corr_test::num(*prices, i, "pe") == doctest::Approx(11.0));
  }
}

TEST_CASE("Corrective reserve: N-k group outage honours per-stage active")
{
  using namespace gtopt;
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_nk_stages");
  auto planning = parse_planning_json(R"({
  "options": {
    "model_options": {
      "use_kirchhoff": true, "scale_objective": 1.0,
      "demand_fail_cost": 100000.0, "contingency_mode": "corrective",
      "contingency_rating": "normal", "contingency_islanding": "shed"
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1}
    ],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "nk_stages",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 200, "gcost": 10},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 200, "gcost": 50}
    ],
    "demand_array": [{"uid": 1, "name": "d3", "bus": 3, "lmax": 100}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1.0,
       "tmax_ab": 200, "tmax_ba": 200},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1.0,
       "tmax_ab": 200, "tmax_ba": 200}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 0, "drmax": 100,
       "dr_provision_factor": 1.0, "drcost": 1},
      {"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 100, "drmax": 0,
       "ur_provision_factor": 1.0, "urcost": 1}
    ],
    "contingency_array": [
      {"uid": 1, "name": "n2_l12_l13", "lines": ["l12", "l13"],
       "active": [0, 1]}
    ]
  }
})");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value() == doctest::Approx(2200.0));

  const auto sc = sys.scene().scenarios().front();
  const auto& stages = sys.phase().stages();
  for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
    const auto& s1 = stages[0];
    const auto& s2 = stages[1];
    if (rp.object().name == "rp_g1") {
      CHECK(ctg_corr_test::sol_or_zero(
                sys,
                rp.lookup_dn_provision_col(sc, s1, s1.blocks().front().uid()))
            == doctest::Approx(0.0));
      CHECK(ctg_corr_test::sol_or_zero(
                sys,
                rp.lookup_dn_provision_col(sc, s2, s2.blocks().front().uid()))
            == doctest::Approx(100.0));
    } else if (rp.object().name == "rp_g2") {
      CHECK(ctg_corr_test::sol_or_zero(
                sys,
                rp.lookup_up_provision_col(sc, s1, s1.blocks().front().uid()))
            == doctest::Approx(0.0));
      CHECK(ctg_corr_test::sol_or_zero(
                sys,
                rp.lookup_up_provision_col(sc, s2, s2.blocks().front().uid()))
            == doctest::Approx(100.0));
    }
  }
}

TEST_CASE(
    "Corrective reserve: guard rails (MIP, single-bus, LinDistFlow, bad ref)")
{
  using namespace gtopt;
  const auto make_json =
      [](std::string_view extra_opts, std::string_view extra_sys)
  {
    return std::string {R"({
  "options": {
    "model_options": {
      "use_kirchhoff": true, "scale_objective": 1.0,
      "demand_fail_cost": 100000.0, "contingency_mode": "corrective")"}
    + std::string {extra_opts} + R"(
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "guards",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "gcost": 10},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 100, "gcost": 20}
    ],
    "demand_array": [{"uid": 1, "name": "d2", "bus": 2, "lmax": 50}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g2", "generator": "g2", "urmax": 50,
       "ur_provision_factor": 1.0, "urcost": 1}
    ],
    "contingency_array": [
      {"uid": 1, "name": "out_g1", "generators": ["g1"]}
    ])" + std::string {extra_sys}
    + "}}";
  };

  const auto dir = gtopt::test::unique_test_dir("ctg_corr_guards");
  SUBCASE("integer commitment is rejected")
  {
    auto p = parse_planning_json(make_json(
        "",
        R"(, "commitment_array": [{"uid": 1, "name": "uc2", "generator": "g2",
             "transition_integrality": "binary"}])"));
    p.options.output_directory = dir.string();
    PlanningLP plp(std::move(p));
    const auto st = plp.resolve();
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().message.contains("on a MIP"));
  }
  SUBCASE("single-bus model is skipped cleanly")
  {
    auto p = parse_planning_json(make_json(", \"use_single_bus\": true", ""));
    p.options.output_directory = dir.string();
    PlanningLP plp(std::move(p));
    REQUIRE(plp.resolve().has_value());
  }
  SUBCASE("LinDistFlow network model is skipped cleanly")
  {
    auto p = parse_planning_json(
        make_json(", \"network_model\": \"lindistflow\"", ""));
    p.options.output_directory = dir.string();
    PlanningLP plp(std::move(p));
    REQUIRE(plp.resolve().has_value());
  }
  SUBCASE("unknown generator in contingency is rejected")
  {
    auto p = parse_planning_json(make_json("", ""));
    p.system.contingency_array[0].generators = {
        SingleId {std::string {"nope"}}};
    p.options.output_directory = dir.string();
    PlanningLP plp(std::move(p));
    const auto st = plp.resolve();
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().message.contains("unknown generator"));
  }
}

namespace ctg_corr_test
{

struct ServedRun
{
  bool solved {false};
  double obj {0.0};
  double flow_l12 {0.0};
  double flow_l23 {0.0};
  double d3_p0 {-1.0};
  double d3_pk {-1.0};
};

/// Triangle b1–b2–b3 (x = 1, 300 MW lines), cheap g1 at b1, expensive
/// g2 at b2, one demand `d3` at b3 and the outage of l13: after it the
/// whole served load reaches b3 through l12 → l23.
ServedRun solve_served_triangle(std::string_view demand,
                                bool option_c,
                                std::string_view provisions,
                                std::string_view dir_name)
{
  const auto dir = gtopt::test::unique_test_dir(dir_name);
  auto planning = parse_planning_json(std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1.0, "demand_fail_cost": 1000.0,
      "demand_fail_rhs_shift": {},
      "contingency_mode": "corrective", "contingency_rating": "normal"
    }}
  }},
  "simulation": {{
    "annual_discount_rate": 0.0,
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "corrective_served_load",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}}
    ],
    "demand_array": [{}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}}
    ],
    "reserve_provision_array": [{}],
    "contingency_array": [{{"uid": 1, "name": "out_l13", "lines": ["l13"]}}]
  }}
}})",
      option_c ? "true" : "false",
      demand,
      provisions));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  ServedRun r;
  if (!plp.resolve().has_value()) {
    return r;
  }
  r.solved = true;
  auto& sys = plp.systems().front().front();
  r.obj = sys.linear_interface().get_obj_value();
  const auto flows = read_table(dir, "contingency_flows_s");
  REQUIRE(flows.has_value());
  for (std::size_t i = 0; i < flows->rows.size(); ++i) {
    if (flows->at(i, "line") == "l12") {
      r.flow_l12 = num(*flows, i, "post_flow");
    } else if (flows->at(i, "line") == "l23") {
      r.flow_l23 = num(*flows, i, "post_flow");
    }
  }
  if (const auto redisp = read_table(dir, "redispatch_s")) {
    for (std::size_t i = 0; i < redisp->rows.size(); ++i) {
      if (redisp->at(i, "name") == "d3") {
        r.d3_p0 = num(*redisp, i, "p0");
        r.d3_pk = num(*redisp, i, "pk");
      }
    }
  }
  return r;
}

constexpr std::string_view served_d3_rp =
    R"({"uid": 1, "name": "rp_d3", "demand": "d3", "urmax": 10, "urcost": 1})";
constexpr std::string_view served_d3_k3 =
    R"({"uid": 1, "name": "d3", "bus": 3, "lmax": 60,
        "fail_segments": [{"fraction": 0.5, "cost": 100},
                          {"fraction": 0.3, "cost": 200},
                          {"cost": 300}]})";

}  // namespace ctg_corr_test

TEST_CASE(
    "Corrective reserve: Option C and fail_segments demand in post-outage KCL")
{
  using namespace ctg_corr_test;
  // Physical post-outage KCL g − d_served − outflow = 0 with
  // d_served = Σ tranches (+ lmax under Option C).  The load is fully
  // served by g1 (10 $/MWh < any curtailment cost), and after l13 trips
  // it all flows b1 → b2 → b3.  Before the fix the KCL subtracted only
  // tranche 1 (or `load − lmax`), i.e. a phantom injection: the base
  // and post-outage balances then disagreed (the LP was infeasible or
  // curtailed the load to reconcile them).
  SUBCASE("Option C single tranche")
  {
    const auto r = solve_served_triangle(
        R"({"uid": 1, "name": "d3", "bus": 3, "lmax": 100})",
        true,
        served_d3_rp,
        "ctg_corr_served_optc");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(1000.0));
    CHECK(r.flow_l12 == doctest::Approx(100.0));
    CHECK(r.flow_l23 == doctest::Approx(100.0));
    CHECK(r.d3_p0 == doctest::Approx(100.0));
    CHECK(r.d3_pk == doctest::Approx(100.0));
  }
  SUBCASE("fail_segments K = 3 (Option A)")
  {
    const auto r = solve_served_triangle(
        served_d3_k3, false, served_d3_rp, "ctg_corr_served_k3");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(600.0));
    CHECK(r.flow_l12 == doctest::Approx(60.0));
    CHECK(r.flow_l23 == doctest::Approx(60.0));
    CHECK(r.d3_p0 == doctest::Approx(60.0));
    CHECK(r.d3_pk == doctest::Approx(60.0));
  }
  SUBCASE("fail_segments K = 3 under Option C")
  {
    const auto r = solve_served_triangle(
        served_d3_k3, true, served_d3_rp, "ctg_corr_served_k3_optc");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(600.0));
    CHECK(r.flow_l23 == doctest::Approx(60.0));
    CHECK(r.d3_pk == doctest::Approx(60.0));
  }
}

TEST_CASE("Corrective reserve: post-outage KCL and STE shift use lossfactor")
{
  using namespace ctg_corr_test;
  // Triangle b1–b2–b3 (x = 1), reference bus b2.  g1 at b1 (10 $/MWh,
  // lossfactor 0.05) serves d3 at b3 (95 MW, lossfactor 0.03): the base
  // balance needs 0.95·g1 = 1.03·95 = 97.85 → g1 = 103 (base flows: l13
  // 2/3 and l12 = l23 1/3 of 97.85).  When g1 trips (τ = 15 min):
  //  - immediate: the reference bus picks up the lost 0.95·103 = 97.85 MW
  //    (not 103): l12 = 32.6167 − 2/3·97.85 = −32.6167;
  //  - post window: g2 at b2 (up offer, 1 $/MW) covers 1.03·95 = 97.85,
  //    so l23 = 2/3·97.85 = 65.2333 and the objective is
  //    103·10 + 97.85·1 = 1127.85.
  // With ±1 coefficients the KCL asked g2 for only 95 MW (obj 1125) and
  // the immediate shift used 103 MW.
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_lossfactor");
  auto planning = parse_planning_json(R"({
  "options": {
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1.0, "demand_fail_cost": 1000.0,
      "contingency_mode": "corrective",
      "contingency_corrective_minutes": 15,
      "contingency_rating": "ste", "contingency_post_rating": "normal"
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "corrective_lossfactor",
    "bus_array": [
      {"uid": 1, "name": "b1"},
      {"uid": 2, "name": "b2", "reference_theta": 0},
      {"uid": 3, "name": "b3"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300,
       "lossfactor": 0.05},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}
    ],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": 3, "lmax": 95, "lossfactor": 0.03}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
       "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
       "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
       "tmax_ab": 300, "tmax_ba": 300}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g2", "generator": "g2", "urmax": 200,
       "urcost": 1}
    ],
    "contingency_array": [{"uid": 1, "name": "out_g1", "generators": ["g1"]}]
  }
})");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value() == doctest::Approx(1127.85));

  const auto flows = read_table(dir, "contingency_flows_s");
  REQUIRE(flows.has_value());
  bool found_imm = false;
  bool found_post = false;
  for (std::size_t i = 0; i < flows->rows.size(); ++i) {
    const auto line = flows->at(i, "line");
    const bool imm = flows->at(i, "check") == "immediate";
    if (imm && line == "l12") {
      found_imm = true;
      CHECK(num(*flows, i, "pre_flow") == doctest::Approx(97.85 / 3.0));
      CHECK(num(*flows, i, "post_flow") == doctest::Approx(-97.85 / 3.0));
    } else if (!imm && line == "l23") {
      found_post = true;
      CHECK(num(*flows, i, "post_flow") == doctest::Approx(2.0 * 97.85 / 3.0));
    }
  }
  CHECK(found_imm);
  CHECK(found_post);

  const auto redisp = read_table(dir, "redispatch_s");
  REQUIRE(redisp.has_value());
  bool found_g2 = false;
  for (std::size_t i = 0; i < redisp->rows.size(); ++i) {
    if (redisp->at(i, "name") == "g2") {
      found_g2 = true;
      CHECK(num(*redisp, i, "pk") == doctest::Approx(97.85));
    }
  }
  CHECK(found_g2);
}

namespace ctg_corr_test
{

struct IslandRun
{
  bool solved {false};
  double obj {0.0};
  int islanding_skipped {-1};
  double g3_pk {-1.0};
  std::vector<double> ps {};
  std::vector<double> pe {};
};

/// Triangle b1 (ref) – b2 – b3; the outage of l13 + l23 islands b3.
IslandRun solve_island_case(std::string_view extra_opts,
                            std::string_view gens,
                            std::string_view demands,
                            std::string_view provisions,
                            std::string_view dir_name)
{
  const auto dir = gtopt::test::unique_test_dir(dir_name);
  auto planning = parse_planning_json(std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1.0, "demand_fail_cost": 1000.0,
      "contingency_mode": "corrective", "contingency_rating": "normal",
      "contingency_islanding": "shed"{}
    }}
  }},
  "simulation": {{
    "annual_discount_rate": 0.0,
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "corrective_island",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [{}],
    "demand_array": [{}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 300, "tmax_ba": 300}}
    ],
    "reserve_provision_array": [{}],
    "contingency_array": [
      {{"uid": 1, "name": "island_b3", "lines": ["l13", "l23"]}}
    ]
  }}
}})",
      extra_opts,
      gens,
      demands,
      provisions));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  IslandRun r;
  if (!plp.resolve().has_value()) {
    return r;
  }
  r.solved = true;
  r.obj = plp.systems().front().front().linear_interface().get_obj_value();
  if (const auto summary = read_table(dir, "contingency_summary_s")) {
    r.islanding_skipped =
        static_cast<int>(num(*summary, 0, "islanding_skipped"));
  }
  if (const auto redisp = read_table(dir, "redispatch_s")) {
    for (std::size_t i = 0; i < redisp->rows.size(); ++i) {
      if (redisp->at(i, "name") == "g3") {
        r.g3_pk = num(*redisp, i, "pk");
      }
    }
  }
  if (const auto prices = read_table(dir, "security_prices_s")) {
    for (std::size_t i = 0; i < prices->rows.size(); ++i) {
      r.ps.push_back(num(*prices, i, "ps"));
      r.pe.push_back(num(*prices, i, "pe"));
    }
  }
  return r;
}

}  // namespace ctg_corr_test

TEST_CASE(
    "Corrective reserve: islanding shed builds island KCL with tau > 0 and "
    "spills surplus")
{
  using namespace ctg_corr_test;
  SUBCASE("tau = 15 min: the island balances on its own reserves")
  {
    // Base: g1 (10 $/MWh) serves d3 = 50 MW at b3.  Outage of l13 + l23:
    // island {b3} covers its 50 MW with g3's up offer (2 $/MW), the main
    // island {b1, b2} has no load left and g1 drops 50 MW on its down
    // offer (1 $/MW).  obj = 50·10 + 50·2 + 50·1 = 650.  Prices: one more
    // MW at b3 costs 10 + 1 (g1 drop) + 2 (g3) → pe3 = 13, ps3 = 2; at
    // b1 / b2 pe = 10, ps = −1 (the load stays in the main island and
    // trims the g1 drop).  Before the fix the contingency was skipped
    // under tau > 0 (obj 500, no recourse).
    const auto r = solve_island_case(
        R"(, "contingency_corrective_minutes": 15,
             "contingency_post_rating": "normal")",
        R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300},
           {"uid": 3, "name": "g3", "bus": 3, "gcost": 40, "pmax": 100})",
        R"({"uid": 3, "name": "d3", "bus": 3, "lmax": 50})",
        R"({"uid": 1, "name": "rp_g1", "generator": "g1", "drmax": 100,
            "drcost": 1},
           {"uid": 3, "name": "rp_g3", "generator": "g3", "urmax": 100,
            "urcost": 2})",
        "ctg_corr_island_tau");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(650.0));
    CHECK(r.islanding_skipped == 0);
    CHECK(r.g3_pk == doctest::Approx(50.0));
    REQUIRE(r.pe.size() == 3);
    CHECK(r.pe[0] == doctest::Approx(10.0));
    CHECK(r.pe[1] == doctest::Approx(10.0));
    CHECK(r.pe[2] == doctest::Approx(13.0));
    CHECK(r.ps[0] == doctest::Approx(-1.0));
    CHECK(r.ps[2] == doctest::Approx(2.0));
  }
  SUBCASE("island with must-run output above its load spills the surplus")
  {
    // g3 must run at pmin 80 MW at b3 with a 50 MW load and no down
    // offer: 30 MW leave the island in the base case.  After the outage
    // the island cannot absorb them: `island_spill` = 30 at
    // demand_fail_cost, the main island replaces the import with g1's up
    // offer.  obj = 70·10 + 80·20 + 30·1 + 30·1000 = 32 330.  With only
    // the deficit slack the LP was infeasible.
    const auto r = solve_island_case(
        "",
        R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300},
           {"uid": 3, "name": "g3", "bus": 3, "gcost": 20, "pmin": 80,
            "pmax": 100})",
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100},
           {"uid": 3, "name": "d3", "bus": 3, "lmax": 50})",
        R"({"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 100,
            "urcost": 1})",
        "ctg_corr_island_spill");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(32330.0));
  }
  SUBCASE("island_spill is free under allow_oversupply")
  {
    const auto r = solve_island_case(
        R"(, "allow_oversupply": true)",
        R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300},
           {"uid": 3, "name": "g3", "bus": 3, "gcost": 20, "pmin": 80,
            "pmax": 100})",
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100},
           {"uid": 3, "name": "d3", "bus": 3, "lmax": 50})",
        R"({"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 100,
            "urcost": 1})",
        "ctg_corr_island_spill_free");
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(2330.0));
  }
}

TEST_CASE("Corrective reserve: a bus inactive in a stage is skipped")
{
  using namespace gtopt;
  // b3 (and its load d3 and line l13) exist only in stage 1.  Two
  // parallel lines l12a / l12b feed d2; out_l12a leaves l12b carrying
  // the whole transfer (within 100 MW), so no recourse is needed.
  // Stage 1: g1 = 60 (d2 50 + d3 10), stage 2: g1 = 50 → obj 1100.
  // Before the fix stage 2 threw std::out_of_range on b3's missing
  // balance row.
  const auto dir = gtopt::test::unique_test_dir("ctg_corr_inactive_bus");
  auto planning = parse_planning_json(R"({
  "options": {
    "model_options": {
      "use_kirchhoff": true, "scale_objective": 1.0,
      "demand_fail_cost": 1000.0, "contingency_mode": "corrective",
      "contingency_rating": "normal"
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1}
    ],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "inactive_bus",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"},
      {"uid": 3, "name": "b3", "active": [1, 0]}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 200, "gcost": 10}
    ],
    "demand_array": [
      {"uid": 2, "name": "d2", "bus": 2, "lmax": 50},
      {"uid": 3, "name": "d3", "bus": 3, "lmax": 10, "active": [1, 0]}
    ],
    "line_array": [
      {"uid": 1, "name": "l12a", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l12b", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1.0,
       "tmax_ab": 100, "tmax_ba": 100, "active": [1, 0]}
    ],
    "contingency_array": [{"uid": 1, "name": "out_l12a", "lines": ["l12a"]}]
  }
})");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  std::optional<bool> solved;
  try {
    solved = plp.resolve().has_value();
  } catch (const std::exception& e) {
    FAIL_CHECK(e.what());
  }
  REQUIRE(solved.value_or(false));
  auto& sys = plp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value() == doctest::Approx(1100.0));

  const auto prices = ctg_corr_test::read_table(dir, "security_prices_s");
  REQUIRE(prices.has_value());
  // 3 buses in stage 1, b3 skipped in stage 2.
  CHECK(prices->rows.size() == 5);
  for (std::size_t i = 0; i < prices->rows.size(); ++i) {
    CHECK_FALSE((prices->at(i, "bus") == "b3"
                 && ctg_corr_test::num(*prices, i, "stage") == 2.0));
  }
}

namespace ctg_corr_test
{

/// The NTSyCS triangle of `solve_triangle` (g1 150 MW at b1 must drop,
/// g2 at b2 must rise, so that l12 returns within 100 MW after out_l13)
/// with a configurable block length and g2 commitment / provision.
double solve_window_triangle(double block_hours,
                             std::string_view g2_commitment,
                             std::string_view g2_provision,
                             std::string_view dir_name)
{
  const auto dir = gtopt::test::unique_test_dir(dir_name);
  auto planning = parse_planning_json(std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1.0, "demand_fail_cost": 100000.0,
      "contingency_mode": "corrective",
      "contingency_corrective_minutes": 15,
      "contingency_rating": "ste", "contingency_post_rating": "normal",
      "contingency_penalty": 10
    }}
  }},
  "simulation": {{
    "annual_discount_rate": 0.0,
    "block_array": [{{"uid": 1, "duration": {}}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ntsycs_window",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}}
    ],
    "demand_array": [{{"uid": 1, "name": "d3", "bus": 3, "lmax": 150}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100,
        "ste_rating_ab": 160, "ste_rating_ba": 160}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}}
    ],
    "commitment_array": [
      {{"uid": 1, "name": "uc_g1", "generator": "g1", "relax": true,
        "ramp_up": 1200, "ramp_down": 1200}},
      {}
    ],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 0,
        "drmax": 100, "dr_provision_factor": 1.0, "drcost": 1}},
      {}
    ],
    "contingency_array": [
      {{"uid": 1, "name": "out_l13", "lines": ["l13"]}}
    ]
  }}
}})",
      block_hours,
      g2_commitment,
      g2_provision));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  return plp.systems().front().front().linear_interface().get_obj_value();
}

}  // namespace ctg_corr_test

TEST_CASE("Corrective reserve: window recourse within the block and start-up")
{
  using namespace ctg_corr_test;
  // After out_l13, l12 carries g1's 150 MW; it must return to 100 MW,
  // i.e. g1 −x and g2 +x with x = 50, the shortfall 50 − x priced at
  // the 10 $/MWh contingency penalty.  Reserves cost 1 $/MW, energy
  // 1500 $/h (g1 = 150 at 10 $/MWh); every cost is × block hours.
  constexpr std::string_view online_g2 =
      R"({"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 100,
          "drmax": 0, "ur_provision_factor": 1.0, "urcost": 1})";
  SUBCASE("5-minute block: the ramp moves g2 over 5 minutes, not 15")
  {
    // ramp_up 300 MW/h: 300·5/60 = 25 MW (15 min would give 75 ≥ 50).
    // obj = (1500 + 25 + 25 + 25·10) / 12 = 150 (before: 1600/12).
    const double obj = solve_window_triangle(
        1.0 / 12.0,
        R"({"uid": 2, "name": "uc_g2", "generator": "g2", "relax": true,
            "ramp_up": 300, "ramp_down": 1200})",
        online_g2,
        "ctg_corr_window_5min");
    CHECK(obj == doctest::Approx(150.0));
  }
  SUBCASE("hourly block: the 15-minute window caps the ramp")
  {
    // 300·15/60 = 75 ≥ 50: full restoration, obj = 1500 + 50 + 50.
    const double obj = solve_window_triangle(
        1.0,
        R"({"uid": 2, "name": "uc_g2", "generator": "g2", "relax": true,
            "ramp_up": 300, "ramp_down": 1200})",
        online_g2,
        "ctg_corr_window_1h");
    CHECK(obj == doctest::Approx(1600.0));
  }
  SUBCASE("offline reserve is capped by the start-up envelope")
  {
    // g2 is off (u = 0) and offers cold reserve; starting it gives at
    // most startup_ramp = 20 MW in the window: x = 20, shortfall 30.
    // obj = 1500 + 20 + 20 + 30·10 = 1840 (before: the online ramp
    // 400·0.25 = 100 let the cold reserve deliver the full 50 → 1600).
    const double obj = solve_window_triangle(
        1.0,
        R"({"uid": 2, "name": "uc_g2", "generator": "g2", "relax": true,
            "ramp_up": 400, "ramp_down": 1200, "startup_ramp": 20})",
        R"({"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 100,
            "drmax": 0, "ur_provision_factor": 1.0, "urcost": 1,
            "offline": true})",
        "ctg_corr_window_offline");
    CHECK(obj == doctest::Approx(1840.0));
  }
  SUBCASE("every active Commitment of the unit bounds the recourse")
  {
    // Two commitments on g2: the second one's ramp_up 100 MW/h (25 MW in
    // the window) binds: x = 25, obj = 1500 + 25 + 25 + 25·10 = 1800
    // (before: only the first, ramp 300 → 75 MW, obj 1600).
    const double obj = solve_window_triangle(
        1.0,
        R"({"uid": 2, "name": "uc_g2", "generator": "g2", "relax": true,
            "ramp_up": 300, "ramp_down": 1200},
           {"uid": 3, "name": "uc_g2_tight", "generator": "g2",
            "relax": true, "ramp_up": 100, "ramp_down": 1200})",
        online_g2,
        "ctg_corr_window_two_cmt");
    CHECK(obj == doctest::Approx(1800.0));
  }
}
