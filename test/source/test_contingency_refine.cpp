// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_contingency_refine.cpp
 * @brief     Preventive N-1 screening (`model_options.contingency_mode`):
 *            a hand-solved 3-bus case and the IEEE 14-bus case checked
 *            against an independent dense DC N-1 power flow
 *
 * 3-bus case: b1 (g1, 10 $/MWh), b2 (g2, 50 $/MWh), b3 (load 150 MW);
 * unit reactances, l12 limit 100 MW, l23 / l13 200 MW.  The base
 * dispatch is g1 = 150 (cost 1500, f13 = 100, f12 = f23 = 50).  After
 * the outage of l13 all 150 MW of g1 flow over l12, so the preventive
 * dispatch must hold g1 <= 100: g2 = 50, cost 3500, and the row dual is
 * the 40 $/MWh redispatch spread.
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/ptdf_lodf.hpp>
#include <gtopt/system_lp.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace ctg_refine_test
{

struct Case3
{
  std::string opts {};  ///< extra model options
  std::string l12 {};  ///< extra l12 fields
  std::string ctg {R"([{"uid": 1, "name": "out_l13", "lines": ["l13"]}])"};
  std::string extra_buses {};
  std::string extra_lines {};
  std::string extra_demands {};
};

std::string json3(const Case3& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ctg3",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d3", "bus": 3, "lmax": 150}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100{}}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 200, "tmax_ba": 200}}{}
    ],
    "contingency_array": {}
  }}
}})",
      c.opts,
      c.extra_buses,
      c.extra_demands,
      c.l12,
      c.extra_lines,
      c.ctg);
}

std::string read_text(const std::filesystem::path& p);

/// The one output file `<prefix>*.csv` in `dir` (the `s<scene>_p<phase>`
/// tag is not hard-coded); empty path when absent.
std::filesystem::path out_file(const std::filesystem::path& dir,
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

std::string read_out(const std::filesystem::path& dir, std::string_view prefix)
{
  const auto p = out_file(dir, prefix);
  return p.empty() ? std::string {} : read_text(p);
}

/// `ContingencyStats` read back from `contingency_summary_*.csv`.
ContingencyStats read_stats(const std::filesystem::path& dir)
{
  ContingencyStats st;
  const auto p = out_file(dir, "contingency_summary_s");
  if (p.empty()) {
    return st;
  }
  const auto csv = read_csv_strings_file(p);
  REQUIRE(csv.has_value());
  REQUIRE(csv->rows.size() == 1);
  const auto i = [&](std::string_view n) { return std::stoi(csv->at(0, n)); };
  const auto d = [&](std::string_view n) { return std::stod(csv->at(0, n)); };
  st.contingencies = i("contingencies");
  st.monitored = i("monitored");
  st.topologies = i("topologies");
  st.rows_added = i("rows_added");
  st.islanding_skipped = i("islanding_skipped");
  st.initial_violations = i("initial_violations");
  st.residual_violations = i("residual_violations");
  st.max_initial = d("max_initial_mw");
  st.max_residual = d("max_residual_mw");
  st.rounds = i("rounds");
  st.converged = i("converged") != 0;
  return st;
}

struct Run
{
  double obj {0.0};
  ContingencyStats stats {};
  std::string error {};
  double row_dual {0.0};  ///< dual of the first row in the flows file
  std::filesystem::path dir {};
};

/// Solve through `PlanningLP` (the monolithic hook runs the check) and
/// read the stats and the first row dual back from the output files.
Run run_refine(const std::string& text)
{
  auto planning = parse_planning_json(text);
  Run r;
  r.dir = gtopt::test::unique_test_dir("ctg_refine");
  planning.options.output_directory = r.dir.string();
  PlanningLP plp(std::move(planning));
  if (auto res = plp.resolve(); !res) {
    r.error = res.error().message;
    return r;
  }
  r.obj = plp.systems().front().front().linear_interface().get_obj_value();
  r.stats = read_stats(r.dir);
  if (const auto f = out_file(r.dir, "contingency_flows_s"); !f.empty()) {
    const auto csv = read_csv_strings_file(f);
    REQUIRE(csv.has_value());
    for (std::size_t k = 0; k < csv->rows.size(); ++k) {
      if (csv->at(k, "kind") == "row") {
        r.row_dual = std::stod(csv->at(k, "dual"));
        break;
      }
    }
  }
  return r;
}

std::string read_text(const std::filesystem::path& p)
{
  std::ifstream in(p);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace ctg_refine_test
}  // namespace

TEST_CASE("Contingency preventive 3-bus: hand-solved redispatch")  // NOLINT
{
  using ctg_refine_test::Case3;
  using ctg_refine_test::json3;
  using ctg_refine_test::run_refine;

  SUBCASE("off leaves the LP untouched")
  {
    const auto r = run_refine(json3({}));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.stats.rows_added == 0);
    CHECK(r.stats.contingencies == 0);
  }
  SUBCASE("report: checks, adds no row")
  {
    const auto r =
        run_refine(json3({.opts = R"(, "contingency_mode": "report")"}));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.stats.rows_added == 0);
    CHECK(r.stats.residual_violations == 1);
    CHECK(r.stats.max_residual == doctest::Approx(50.0));
    CHECK_FALSE(r.stats.converged);
    const auto flows = ctg_refine_test::read_out(r.dir, "contingency_flows_s");
    CHECK(flows.contains("violation"));
    CHECK(flows.contains("out_l13"));
    CHECK(flows.contains("150.000000"));
  }
  SUBCASE("preventive: g1 <= 100, cost 3500, dual 40")
  {
    const auto r =
        run_refine(json3({.opts = R"(, "contingency_mode": "preventive")"}));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
    CHECK(r.stats.rows_added == 1);
    CHECK(r.stats.rounds == 1);
    CHECK(r.stats.initial_violations == 1);
    CHECK(r.stats.max_initial == doctest::Approx(50.0));
    CHECK(r.stats.residual_violations == 0);
    CHECK(r.stats.converged);
    CHECK(std::abs(r.row_dual) == doctest::Approx(40.0));
    const auto summary =
        ctg_refine_test::read_out(r.dir, "contingency_summary_s");
    CHECK(summary.contains("preventive"));
    const auto flows = ctg_refine_test::read_out(r.dir, "contingency_flows_s");
    CHECK(flows.contains("row"));
    CHECK(flows.contains("normal"));  // no ste / lte: normal fallback
    CHECK(flows.contains("100.000000"));
  }
  SUBCASE("full screening equals lazy")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_screening": "full")",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
    CHECK(r.stats.rows_added >= 2);  // every checked pair
    CHECK(r.stats.converged);
  }
  SUBCASE("cycle_basis gives the same dispatch")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "kirchhoff_mode": "cycle_basis")",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
  }
  SUBCASE("ste rating (default) relaxes the post-contingency limit")
  {
    const auto r = run_refine(json3({
        .opts = R"(, "contingency_mode": "preventive")",
        .l12 = R"(, "ste_rating_ab": 120, "ste_rating_ba": 120)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx((120.0 * 10.0) + (30.0 * 50.0)));
    const auto flows = ctg_refine_test::read_out(r.dir, "contingency_flows_s");
    CHECK(flows.contains("ste"));
  }
  SUBCASE("lte rating falls back to normal when lte is unset")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_rating": "lte")",
        .l12 = R"(, "ste_rating_ab": 120, "ste_rating_ba": 120)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
  }
  SUBCASE("lte rating is used when set")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_rating": "lte")",
        .l12 = R"(, "lte_rating_ab": 110, "lte_rating_ba": 110)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx((110.0 * 10.0) + (40.0 * 50.0)));
  }
  SUBCASE("per-contingency rating overrides the model option")
  {
    const auto r = run_refine(json3({
        .opts = R"(, "contingency_mode": "preventive")",
        .l12 = R"(, "ste_rating_ab": 120, "ste_rating_ba": 120)",
        .ctg =
            R"([{"uid": 1, "name": "c", "lines": ["l13"], "rating": "normal"}])",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
  }
  SUBCASE("unmonitored line is not limited")
  {
    const auto r = run_refine(json3({
        .opts = R"(, "contingency_mode": "preventive")",
        .l12 = R"(, "monitored": false)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.stats.rows_added == 0);
    CHECK(r.stats.converged);
  }
  SUBCASE("soft rows: a cheap penalty buys the overload")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_penalty": 10)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0 + (50.0 * 10.0)));
    CHECK(r.stats.rows_added == 1);
  }
  SUBCASE("soft rows: a high penalty equals the hard row")
  {
    const auto r = run_refine(json3({
        .opts = R"(, "contingency_mode": "preventive")",
        .ctg =
            R"([{"uid": 1, "name": "c", "lines": ["l13"], "penalty": 5000}])",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
  }
  SUBCASE("automatic N-1 on every line keeps the same optimum")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_auto": "lines")",
        .ctg = "[]",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.contingencies == 3);
    CHECK(r.obj == doctest::Approx(3500.0));
    CHECK(r.stats.converged);
  }
  SUBCASE("max_rounds = 0 reports the residual")
  {
    const auto r = run_refine(json3({
        .opts =
            R"(, "contingency_mode": "preventive", "contingency_max_rounds": 0)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.stats.residual_violations == 1);
    CHECK_FALSE(r.stats.converged);
  }
}

TEST_CASE(  // NOLINT
    "Contingency ste rating with a soft-capped B->A line (#1156)")
{
  // b1: g1 10 $/MWh; b2: d2 20 MW + g2 50 $/MWh; b3 a hub.  Unit
  // reactances, so the base flow on l12 is 2/3 of g1 and all of g1
  // after the outage of l13.  l12: hard 100, normal 10 (penalty
  // 30 $/MWh), ste 19.  Each MW of g1 above 15 saves 40 $ and pays
  // 30·2/3 = 20 $ of overload, so g1 runs to the ste limit 19:
  //   obj = 19·10 + 1·50 + 30·(2/3·19 − 10) = 320 $.
  // `reverse` defines l12 as b2 → b1 (B→A flow): same physics, same
  // cost.  Before #1156 the B→A band of the lossless line was missing
  // and the reversed case cost 240 $ (the overload was free).
  using ctg_refine_test::run_refine;
  const auto json = [](bool reverse)
  {
    return std::format(
        R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "contingency_mode": "preventive"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ctg_softcap",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 300}}
    ],
    "demand_array": [{{"uid": 1, "name": "d2", "bus": 2, "lmax": 20}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": {}, "bus_b": {}, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100,
        "tmax_normal_ab": 10, "tmax_normal_ba": 10, "overload_penalty": 30,
        "ste_rating_ab": 19, "ste_rating_ba": 19}},
      {{"uid": 2, "name": "l13", "bus_a": 1, "bus_b": 3, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 3, "name": "l32", "bus_a": 3, "bus_b": 2, "reactance": 1,
        "tmax_ab": 100, "tmax_ba": 100}}
    ],
    "contingency_array": [{{"uid": 1, "name": "out_l13", "lines": ["l13"]}}]
  }}
}})",
        reverse ? 2 : 1,
        reverse ? 1 : 2);
  };
  constexpr double kExpected =
      (19.0 * 10.0) + (1.0 * 50.0) + (30.0 * ((2.0 / 3.0 * 19.0) - 10.0));
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    const auto r = run_refine(json(reverse));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(kExpected));
    CHECK(r.stats.rows_added >= 1);
    CHECK(r.stats.residual_violations == 0);
    CHECK(r.stats.converged);
    const auto flows = ctg_refine_test::read_out(r.dir, "contingency_flows_s");
    CHECK(flows.contains("ste"));
  }
}

TEST_CASE("Contingency islanding and guard rails")  // NOLINT
{
  using ctg_refine_test::Case3;
  using ctg_refine_test::json3;
  using ctg_refine_test::run_refine;
  const Case3 radial {
      .opts = R"(, "contingency_mode": "preventive")",
      .ctg = R"([{"uid": 1, "name": "out_l34", "lines": ["l34"]}])",
      .extra_buses = R"(, {"uid": 4, "name": "b4"})",
      .extra_lines = R"(, {"uid": 4, "name": "l34", "bus_a": 3, "bus_b": 4,
        "reactance": 1, "tmax_ab": 50, "tmax_ba": 50})",
      .extra_demands = R"(, {"uid": 2, "name": "d4", "bus": 4, "lmax": 10})",
  };
  SUBCASE("an islanding contingency is skipped")
  {
    const auto r = run_refine(json3(radial));
    REQUIRE(r.error.empty());
    CHECK(r.stats.islanding_skipped == 1);
    CHECK(r.stats.rows_added == 0);
    CHECK(r.obj == doctest::Approx(1600.0));  // g1 serves both loads
  }
  SUBCASE("contingency_islanding = error fails")
  {
    auto c = radial;
    c.opts += R"(, "contingency_islanding": "error")";
    const auto r = run_refine(json3(c));
    CHECK(r.error.contains("splits an island"));
  }
  SUBCASE("a DC link cannot be outaged")
  {
    auto c = radial;
    c.extra_lines = R"(, {"uid": 4, "name": "l34", "bus_a": 3, "bus_b": 4,
        "tmax_ab": 50, "tmax_ba": 50})";
    const auto r = run_refine(json3(c));
    CHECK(r.error.contains("DC link"));
  }
  SUBCASE("generator contingencies are rejected in preventive mode")
  {
    const auto r = run_refine(json3({
        .opts = R"(, "contingency_mode": "preventive")",
        .ctg =
            R"([{"uid": 1, "name": "cg", "lines": ["l13"], "generators": ["g1"]}])",
    }));
    CHECK(r.error.contains("generator"));
  }
  SUBCASE("generator contingencies are checked in report mode")
  {
    const auto dir = gtopt::test::unique_test_dir("ctg_report_gen");
    auto j = json3({
        .opts = R"(, "contingency_mode": "report")",
        .ctg = R"([{"uid": 1, "name": "cg", "generators": ["g2"]}])",
    });
    // Make g2 the cheap unit at b2 (g2 = 150, g1 = 0) and tighten l13 to
    // 80 MW: base f13 = 50 MW, and when g2 (non-reference bus) trips the
    // b1 slack picks up 150 MW over l12 + l13, pushing f13 to 100 MW.
    const auto pos_cost = j.find("\"gcost\": 10");
    j.replace(pos_cost, std::string {"\"gcost\": 10"}.size(), "\"gcost\": 60");
    const auto pos_l13 = j.find("\"name\": \"l13\"");
    const auto pos_tmax = j.find("\"tmax_ab\": 200", pos_l13);
    j.replace(
        pos_tmax, std::string {"\"tmax_ab\": 200"}.size(), "\"tmax_ab\": 80");
    auto planning = parse_planning_json(j);
    planning.options.output_directory = dir.string();
    PlanningLP plp(std::move(planning));
    REQUIRE(plp.resolve().has_value());
    const auto flows = ctg_refine_test::read_out(dir, "contingency_flows_s");
    CHECK(flows.contains("cg"));
    CHECK(flows.contains("100.000000"));
  }
}

TEST_CASE(
    "Contingency preventive through PlanningLP (monolithic hook)")  // NOLINT
{
  auto planning = parse_planning_json(ctg_refine_test::json3(
      {.opts = R"(, "contingency_mode": "preventive")"}));
  const auto dir = gtopt::test::unique_test_dir("ctg_refine_plp");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value() == doctest::Approx(3500.0));
  CHECK(ctg_refine_test::read_out(dir, "contingency_summary_s")
            .contains("preventive"));
}

namespace
{
namespace ctg_refine_test
{

struct Ieee14
{
  double obj {0.0};
  ContingencyStats stats {};
  /// max overload [MW] of the final dispatch over every (line outage,
  /// monitored line, block), by an independent dense DC power flow
  double max_dense_overload {0.0};
};

Ieee14 run_ieee14(std::string_view mode,
                  std::string_view screening,
                  std::string_view kirchhoff = "node_angle")
{
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_14b"
      / "ieee_14b.json";
  REQUIRE(std::filesystem::exists(path));
  auto planning = parse_planning_json(read_text(path));
  auto& mo = planning.options.model_options;
  mo.scale_objective = 1.0;
  mo.kirchhoff_mode = std::string {kirchhoff};
  mo.contingency_mode = std::string {mode};
  mo.contingency_auto = "lines";
  mo.contingency_rating = "normal";
  mo.contingency_screening = std::string {screening};
  mo.contingency_tolerance = 1e-3;
  // tight limits so that N-1 binds (the normal limits of the case are
  // loose): 60 % of tmax
  for (auto& l : planning.system.line_array) {
    for (auto* t : {&l.tmax_ab, &l.tmax_ba}) {
      if (t->has_value()) {
        *t = 0.6 * std::get<double>(**t);
      }
    }
  }
  const auto dir = gtopt::test::unique_test_dir("ctg_ieee14");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  Ieee14 out;
  out.stats = read_stats(dir);
  auto&& li = sys.linear_interface();
  out.obj = li.get_obj_value();

  // independent N-1 check of the final dispatch: dense PTDF of the
  // network without each line, injections from the solved flows
  const auto sol = li.get_col_sol();
  const auto& lines = sys.elements<LineLP>();
  const auto nb = static_cast<int>(sys.elements<BusLP>().size());
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  std::vector<ptdf::Branch> br;
  for (const auto& l : lines) {
    br.push_back({
        .from = static_cast<int>(sys.element_index(l.bus_a_sid())),
        .to = static_cast<int>(sys.element_index(l.bus_b_sid())),
        .b = 1.0 / l.param_reactance(stage.uid()).value_or(1.0),
    });
  }
  for (const auto& block : stage.blocks()) {
    const auto bu = block.uid();
    std::vector<double> f(lines.size(), 0.0);
    std::vector<double> p(static_cast<std::size_t>(nb), 0.0);
    for (std::size_t i = 0; i < lines.size(); ++i) {
      const auto& fp = lines[i].flowp_cols_at(scenario, stage);
      const auto& fn = lines[i].flown_cols_at(scenario, stage);
      if (const auto it = fp.find(bu); it != fp.end()) {
        f[i] += sol[it->second];
      }
      if (const auto it = fn.find(bu); it != fn.end()) {
        f[i] -= sol[it->second];
      }
      p[static_cast<std::size_t>(br[i].from)] += f[i];
      p[static_cast<std::size_t>(br[i].to)] -= f[i];
    }
    for (std::size_t k = 0; k < lines.size(); ++k) {
      std::vector<ptdf::Branch> rest;
      std::vector<std::size_t> idx;
      for (std::size_t m = 0; m < lines.size(); ++m) {
        if (m != k) {
          rest.push_back(br[m]);
          idx.push_back(m);
        }
      }
      const auto h = ptdf::dense_ptdf(nb, rest);
      REQUIRE(h.has_value());
      // islanding outage: an island without a balanced injection
      auto net = ptdf::PtdfNetwork::build(nb, rest);
      REQUIRE(net.has_value());
      if (net->num_islands() > 1) {
        continue;
      }
      for (std::size_t r = 0; r < rest.size(); ++r) {
        double post = 0.0;
        for (int q = 0; q < nb; ++q) {
          post += (*h)[(r * static_cast<std::size_t>(nb))
                       + static_cast<std::size_t>(q)]
              * p[static_cast<std::size_t>(q)];
        }
        const auto& l = lines[idx[r]];
        const auto lim = l.normal_limit(scenario, stage, bu);
        REQUIRE(lim.has_value());
        const auto [lab, lba] = lim.value_or(std::pair {0.0, 0.0});
        const double over = std::max(post - lab, -lba - post);
        out.max_dense_overload = std::max(out.max_dense_overload, over);
      }
    }
  }
  return out;
}

}  // namespace ctg_refine_test
}  // namespace

TEST_CASE("Contingency IEEE 14-bus all-line N-1")  // NOLINT
{
  using ctg_refine_test::run_ieee14;
  const auto report = run_ieee14("report", "lazy");
  const auto lazy = run_ieee14("preventive", "lazy");
  const auto full = run_ieee14("preventive", "full");
  const auto cycle = run_ieee14("preventive", "lazy", "cycle_basis");
  MESSAGE(std::format(
      "IEEE 14 N-1: base obj {:.4f} ({} violations, max {:.3f} MW); lazy "
      "obj {:.4f} ({} rows, {} rounds); full obj {:.4f} ({} rows); "
      "cycle_basis obj {:.4f} ({} rows)",
      report.obj,
      report.stats.residual_violations,
      report.stats.max_residual,
      lazy.obj,
      lazy.stats.rows_added,
      lazy.stats.rounds,
      full.obj,
      full.stats.rows_added,
      cycle.obj,
      cycle.stats.rows_added));

  CHECK(report.stats.residual_violations > 0);  // N-1 binds
  CHECK(report.max_dense_overload > 1.0);
  CHECK(lazy.stats.converged);
  CHECK(full.stats.converged);
  CHECK(lazy.obj > report.obj);
  CHECK(lazy.obj == doctest::Approx(full.obj).epsilon(1e-7));
  CHECK(cycle.obj == doctest::Approx(lazy.obj).epsilon(1e-7));
  CHECK(lazy.stats.rows_added < full.stats.rows_added);
  // the independent dense DC N-1 flow of the secure dispatch
  CHECK(lazy.max_dense_overload <= 1e-3 + 1e-6);
  CHECK(full.max_dense_overload <= 1e-3 + 1e-6);
}

namespace
{
namespace ctg_refine_test
{

/// `json3` plus a FutureCost with one state-independent boundary cut
/// `α >= 1000` (the `rsv1` coefficient is 0 and there is no reservoir:
/// skip_coeff drops it).  The lone cut is installed as the equality
/// `α = 1000`, so the objective rises by exactly 1000.
std::string json3_with_cut(const Case3& c, const std::filesystem::path& csv)
{
  {
    std::ofstream ofs(csv);
    ofs << "iteration,scene,rhs,rsv1\n1,1,1000.0,0.0\n";
  }
  auto text = json3(c);
  const std::string anchor = R"("contingency_array")";
  const auto pos = text.find(anchor);
  REQUIRE(pos != std::string::npos);
  text.insert(pos,
              std::format(R"("future_cost_array": [{{"uid": 1, "name": "fcf",
      "cuts_file": "{}", "mean_shift": false, "mode": "combined"}}],
    )",
                          csv.generic_string()));
  return text;
}

}  // namespace ctg_refine_test
}  // namespace

TEST_CASE(  // NOLINT
    "Contingency preventive with a monolithic boundary cut")
{
  // The boundary cut is loaded before the first solve; the contingency
  // rows come after it.  They used to throw "a structural row added after
  // a cut cannot be replayed in place"; now the row moves ahead of the
  // cut block and the optimum is the cut-free one + 1000.
  using ctg_refine_test::Case3;
  using ctg_refine_test::json3_with_cut;
  using ctg_refine_test::run_refine;
  const auto dir = gtopt::test::unique_test_dir("ctg_bc");
  const auto csv = dir / "boundary_cuts.csv";

  SUBCASE("off: the cut alone (LP unchanged by the fix)")
  {
    const auto r = run_refine(json3_with_cut({}, csv));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0 + 1000.0));
    CHECK(r.stats.rows_added == 0);
  }
  SUBCASE("preventive: g1 <= 100, cost 3500 + 1000, dual 40")
  {
    const auto r = run_refine(
        json3_with_cut({.opts = R"(, "contingency_mode": "preventive")"}, csv));
    INFO(r.error);
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0 + 1000.0));
    CHECK(r.stats.rows_added == 1);
    CHECK(r.stats.residual_violations == 0);
    CHECK(r.stats.converged);
    // The row dual is read at the index the record returned: wrong after
    // the move, it would be the cut's dual (1).
    CHECK(std::abs(r.row_dual) == doctest::Approx(40.0));
  }
  SUBCASE("full screening")
  {
    const auto r = run_refine(json3_with_cut(
        {.opts =
             R"(, "contingency_mode": "preventive", "contingency_screening": "full")"},
        csv));
    INFO(r.error);
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0 + 1000.0));
    CHECK(r.stats.rows_added >= 2);
    CHECK(r.stats.converged);
  }
}

TEST_CASE("Contingency.monitored: rows only for the listed lines")  // NOLINT
{
  // out_l13 overloads l12 (150 > 100); l23 stays within 200.  A per-
  // contingency `monitored` list never adds pairs beyond the listed lines
  // (an operator's exact outage × monitored security list).
  using ctg_refine_test::Case3;
  using ctg_refine_test::json3;
  using ctg_refine_test::run_refine;
  const auto ctg = [](std::string_view monitored)
  {
    return std::format(
        R"([{{"uid": 1, "name": "out_l13", "lines": ["l13"],
             "monitored": {}}}])",
        monitored);
  };
  constexpr std::string_view preventive =
      R"(, "contingency_mode": "preventive")";
  constexpr std::string_view full =
      R"(, "contingency_mode": "preventive", "contingency_screening": "full")";

  SUBCASE("only l23 monitored: the l12 overload is not constrained")
  {
    const auto r = run_refine(
        json3({.opts = std::string {preventive}, .ctg = ctg(R"(["l23"])")}));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.stats.rows_added == 0);
    CHECK(r.stats.residual_violations == 0);
  }
  SUBCASE("l12 monitored (by uid): same as the global list")
  {
    const auto r = run_refine(
        json3({.opts = std::string {preventive}, .ctg = ctg("[1]")}));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(3500.0));
    CHECK(r.stats.rows_added == 1);
  }
  SUBCASE("full screening: one row per listed pair, not per line")
  {
    const auto all = run_refine(json3({.opts = std::string {full}}));
    REQUIRE(all.error.empty());
    CHECK(all.stats.rows_added >= 2);  // l12 and l23
    const auto sub = run_refine(
        json3({.opts = std::string {full}, .ctg = ctg(R"(["l12"])")}));
    REQUIRE(sub.error.empty());
    CHECK(sub.stats.rows_added == 1);
    CHECK(sub.obj == doctest::Approx(3500.0));
  }
  SUBCASE("an empty list monitors nothing")
  {
    const auto r =
        run_refine(json3({.opts = std::string {full}, .ctg = ctg("[]")}));
    REQUIRE(r.error.empty());
    CHECK(r.stats.rows_added == 0);
    CHECK(r.obj == doctest::Approx(1500.0));
  }
  SUBCASE("report mode honours the list")
  {
    const auto r =
        run_refine(json3({.opts = R"(, "contingency_mode": "report")",
                          .ctg = ctg(R"(["l23"])")}));
    REQUIRE(r.error.empty());
    CHECK(r.stats.residual_violations == 0);
  }
  SUBCASE("an unknown monitored line is an error")
  {
    const auto r = run_refine(
        json3({.opts = std::string {preventive}, .ctg = ctg(R"(["nope"])")}));
    CHECK(r.error.contains("unknown monitored line"));
  }
  SUBCASE("JSON round trip")
  {
    auto planning = parse_planning_json(
        json3({.opts = std::string {preventive}, .ctg = ctg(R"(["l12", 2])")}));
    const auto& c = planning.system.contingency_array.front();
    REQUIRE(c.monitored.has_value());
    CHECK(c.monitored.value_or(Array<SingleId> {}).size() == 2);
    const auto again = parse_planning_json(daw::json::to_json(planning));
    CHECK(again.system.contingency_array.front()
              .monitored.value_or(Array<SingleId> {})
              .size()
          == 2);
    auto unset = parse_planning_json(json3({}));
    CHECK_FALSE(unset.system.contingency_array.front().monitored.has_value());
  }
}

TEST_CASE(  // NOLINT
    "Contingency: series-compensated branch (#1129)")
{
  using ctg_refine_test::json3;
  using ctg_refine_test::run_refine;

  // A second b2 – b3 path through b4 with a series capacitor: l24 x = 1.5,
  // l43 x = -0.5 (net 1.0).  The LP's DC power flow takes it; the LODF
  // screening does not (B indefinite).
  const auto compensated = [](std::string_view mode)
  {
    return json3({
        .opts = std::format(R"(, "contingency_mode": "{}")", mode),
        .extra_buses = R"(, {"uid": 4, "name": "b4"})",
        .extra_lines = R"(,
      {"uid": 4, "name": "l24", "bus_a": 2, "bus_b": 4, "reactance": 1.5,
        "tmax_ab": 200, "tmax_ba": 200},
      {"uid": 5, "name": "l43", "bus_a": 4, "bus_b": 3, "reactance": -0.5,
        "tmax_ab": 200, "tmax_ba": 200})",
    });
  };

  SUBCASE("report keeps the solve and marks the block unscreened")
  {
    // was: the whole run failed (InvalidInput) even in report mode
    const auto r = run_refine(compensated("report"));
    REQUIRE(r.error.empty());
    const auto p = ctg_refine_test::out_file(r.dir, "contingency_summary_s");
    REQUIRE_FALSE(p.empty());
    const auto csv = read_csv_strings_file(p);
    REQUIRE(csv.has_value());
    REQUIRE(csv->rows.size() == 1);
    CHECK(csv->at(0, "unscreened_blocks") == "1");
    CHECK(csv->at(0, "converged") == "0");
    CHECK(csv->at(0, "residual_violations") == "0");
  }

  SUBCASE("preventive cannot secure it: a clear error")
  {
    const auto r = run_refine(compensated("preventive"));
    REQUIRE_FALSE(r.error.empty());
    CHECK(r.error.contains("negative series reactance"));
    CHECK(r.error.contains("l43"));
  }
}
