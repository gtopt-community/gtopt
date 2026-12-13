// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_tie_level_floor.cpp
 * @brief     `model_options.ldf_tie_floor = "level"`: the LinDistFlow
 *            zero-impedance tie floor per voltage level
 *
 * Two-level feeder: s —l1— m —l2— n at 23 kV, the transformer `tr`
 * (12 kV side) n → f, then f —l3— g —l4— h at 12 kV.  Per level the
 * floor is max(dc_line_reactance_threshold, rel × median |Z|/V²) of
 * the LinDistFlow lines of the level (rel = 0.01):
 *
 *   23 kV: l1 4.23e-3, l2 6.8e-6 → median (upper) 4.23e-3, floor 4.23e-5
 *   12 kV: tr 1.43e-3, l3 4.05e-3, l4 6.6e-6 → median 1.43e-3,
 *          floor 1.43e-5
 *
 * l2 (|R|/V² 3.8e-6, |X|/V² 5.7e-6) and l4 (3.5e-6, 5.6e-6) are above
 * the absolute 1e-6 floor, so they tie only under `level`.
 */

#include <cmath>
#include <format>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

std::string tlf_json(const std::string& opts, const std::string& l4 = {})
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "network_model": "lindistflow",
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "tlf",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 23, "reference_theta": 0,
        "vmin_pu": 1.0, "vmax_pu": 1.0}},
      {{"uid": 2, "name": "m", "voltage": 23}},
      {{"uid": 3, "name": "n", "voltage": 23}},
      {{"uid": 4, "name": "f", "voltage": 12}},
      {{"uid": 5, "name": "g", "voltage": 12}},
      {{"uid": 6, "name": "h", "voltage": 12}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "dm", "bus": 2, "lmax": 1, "power_factor": 0.9}},
      {{"uid": 2, "name": "dh", "bus": 6, "lmax": 2, "power_factor": 0.9}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 23,
        "resistance": 1.0, "reactance": 2.0}},
      {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3, "voltage": 23,
        "resistance": 0.002, "reactance": 0.003}},
      {{"uid": 3, "name": "tr", "bus_a": 3, "bus_b": 4, "voltage": 12,
        "resistance": 0.05, "reactance": 0.2}},
      {{"uid": 4, "name": "l3", "bus_a": 4, "bus_b": 5, "voltage": 12,
        "resistance": 0.3, "reactance": 0.5}},
      {{"uid": 5, "name": "l4", "bus_a": 5, "bus_b": 6, "voltage": 12,
        {}}}
    ]
  }}
}})",
      opts,
      l4.empty() ? R"("resistance": 0.0005, "reactance": 0.0008)" : l4);
}

struct TlfOut
{
  std::vector<std::pair<double, double>> floors {};
  std::map<std::string, bool> tie {};  ///< zero P coefficient in the drop row
  double obj {0.0};
  int nrows {0};
  int ncols {0};
  std::vector<double> drop_coefs {};  ///< every drop-row P coefficient
};

TlfOut tlf_run(const std::string& opts, const std::string& l4 = {})
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(tlf_json(opts, l4));
  PlanningLP planning_lp(std::move(planning));
  TlfOut out;
  out.floors =
      planning_lp.planning().options.model_options.ldf_tie_floor_levels;
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& sim = sys.system_context().simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  const auto buid = stage.blocks().front().uid();
  out.obj = li.get_obj_value();
  out.nrows = static_cast<int>(li.get_numrows());
  out.ncols = static_cast<int>(li.get_numcols());
  for (const auto& line : sys.elements<LineLP>()) {
    const auto& rows = line.vdrop_rows_at(scenario, stage);
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto rit = rows.find(buid);
    const auto cit = fp.find(buid);
    REQUIRE(rit != rows.end());
    REQUIRE(cit != fp.end());
    const double kp = li.get_coeff(rit->second, cit->second);
    out.tie[line.line().name] = kp == 0.0;
    out.drop_coefs.push_back(kp);
  }
  return out;
}

double floor_of(const TlfOut& o, double level)
{
  for (const auto& [lv, f] : o.floors) {
    if (std::abs(lv - level) < 1e-9) {
      return f;
    }
  }
  return -1.0;
}

}  // namespace

TEST_CASE("ldf_tie_floor = level: per-level floors")  // NOLINT
{
  const auto o = tlf_run(R"(, "ldf_tie_floor": "level")");
  REQUIRE(o.floors.size() == 2);
  CHECK(floor_of(o, 23.0)
        == doctest::Approx(0.01 * std::hypot(1.0, 2.0) / (23.0 * 23.0)));
  CHECK(floor_of(o, 12.0)
        == doctest::Approx(0.01 * std::hypot(0.05, 0.2) / (12.0 * 12.0)));
  // l2 and l4 tie; l1, tr, l3 keep their drop terms
  CHECK(o.tie.at("l2"));
  CHECK(o.tie.at("l4"));
  CHECK_FALSE(o.tie.at("l1"));
  CHECK_FALSE(o.tie.at("tr"));
  CHECK_FALSE(o.tie.at("l3"));
}

TEST_CASE("ldf_tie_floor = absolute keeps today's LP")  // NOLINT
{
  const auto def = tlf_run("");
  const auto abs = tlf_run(R"(, "ldf_tie_floor": "absolute")");
  CHECK(def.floors.empty());
  CHECK(abs.floors.empty());
  CHECK_FALSE(def.tie.at("l2"));  // above 1e-6
  CHECK_FALSE(def.tie.at("l4"));
  // bit-identical LP and optimum
  CHECK(def.nrows == abs.nrows);
  CHECK(def.ncols == abs.ncols);
  CHECK(def.drop_coefs == abs.drop_coefs);
  CHECK(def.obj == abs.obj);
  // level ties two lines: same row count (a tie keeps its drop row)
  const auto lvl = tlf_run(R"(, "ldf_tie_floor": "level")");
  CHECK(lvl.nrows == def.nrows);
}

TEST_CASE("ldf_tie_floor = level: both-below rule and modes")  // NOLINT
{
  SUBCASE("a large R keeps l4 out (both R and X must be below)")
  {
    const auto o = tlf_run(R"(, "ldf_tie_floor": "level")",
                           R"("resistance": 0.01, "reactance": 0.0008)");
    CHECK_FALSE(o.tie.at("l4"));
    CHECK(o.tie.at("l2"));
  }
  SUBCASE("dc mode: no floors, no ties")
  {
    const auto o =
        tlf_run(R"(, "ldf_tie_floor": "level", "tiny_reactance_mode": "dc")");
    CHECK(o.floors.empty());
    CHECK_FALSE(o.tie.at("l2"));
  }
  SUBCASE("rel = 0 disables the relative term")
  {
    const auto o = tlf_run(
        R"(, "ldf_tie_floor": "level", "tiny_reactance_rel_threshold": 0)");
    CHECK(o.floors.empty());
    CHECK_FALSE(o.tie.at("l4"));
  }
  SUBCASE("the absolute floor stays a lower bound")
  {
    const auto o = tlf_run(
        R"(, "ldf_tie_floor": "level", "dc_line_reactance_threshold": 1e-4)");
    CHECK(floor_of(o, 23.0) == doctest::Approx(1e-4));
    CHECK(o.tie.at("l2"));
  }
}

TEST_CASE("ldf_tie_floor option parsing")  // NOLINT
{
  PlanningOptions po;
  CHECK(PlanningOptionsLP(po).ldf_tie_floor() == LdfTieFloor::absolute);
  po.model_options.ldf_tie_floor = "level";
  CHECK(PlanningOptionsLP(po).ldf_tie_floor() == LdfTieFloor::level);
  // the level floor reads the derived table, else the absolute floor
  po.model_options.ldf_tie_floor_levels = {{23.0, 1e-5}};
  const PlanningOptionsLP lp(po);
  CHECK(lp.ldf_tie(0.002, 0.003, 23.0, 23.0));  // 3.8e-6, 5.7e-6 < 1e-5
  CHECK_FALSE(lp.ldf_tie(0.002, 0.006, 23.0, 23.0));  // 1.1e-5
  po.model_options.ldf_tie_floor = "absolute";
  CHECK_FALSE(PlanningOptionsLP(po).ldf_tie(0.002, 0.003, 23.0, 23.0));
}
