// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_demand_unserved_role.cpp
 * @brief     Unserved energy is reported by the role of a demand, not by
 *            its curtailment price
 * @date      2026-12-26
 *
 * A load that is curtailed for free (`demand_fail_cost = 0`, `fcost: 0`)
 * is still unserved: it enters `fail_sol_at` and the `unserved_demand`
 * indicator.  The charge demand of a battery is not a load: its idle
 * capacity is never unserved, neither when `System::expand_batteries`
 * makes it nor when the case names the Converter itself.  Optional
 * consumption is a sink (`sink_price: 0`): the LP of `fcost: 0` without
 * a failure.
 */

#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/demand_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_stats.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

using namespace gtopt;

namespace
{

/// One bus, one block of 2 h, a 50 MW unit at 10 $/MWh and the given
/// demands / extra arrays / extra generators (with a leading comma).
[[nodiscard]] Planning dur_planning(double demand_fail_cost,
                                    std::string_view demands,
                                    std::string_view extra = {},
                                    std::string_view generators = {})
{
  Planning planning;
  planning.merge(parse_planning_json(std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
              "model_options": {{"use_single_bus": true,
                                "demand_fail_cost": {},
                                "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 2}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "dur",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10,
       "capacity": 50}}{}]{}}}
}})",
      demand_fail_cost,
      demands,
      generators,
      extra)));
  return planning;
}

struct DurResult
{
  double fail {0.0};  ///< Σ `fail_sol_at` [MW]
  double unserved {0.0};  ///< `unserved_demand` indicator [MWh]
  bool any_reports {false};
  double obj {0.0};
  std::vector<double> loads;  ///< load column of each demand [MW]
  /// Column bounds and costs, row bounds, then the dense matrix.
  std::vector<double> lp;
};

[[nodiscard]] DurResult dur_solve(Planning planning)
{
  PlanningLP plp(std::move(planning));
  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  REQUIRE(li.resolve().has_value());
  REQUIRE(li.is_optimal());
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& block = stage.blocks().front();
  const auto sol = li.get_col_sol();
  DurResult out;
  for (const auto& dem : sys.elements<DemandLP>()) {
    out.fail += dem.fail_sol_at(scenario, stage, block, sol);
    out.any_reports = out.any_reports || dem.reports_fail();
  }
  out.obj = li.get_obj_value();
  for (const auto& dem : sys.elements<DemandLP>()) {
    const auto& cols = dem.lookup_load_cols(scenario, stage);
    out.loads.push_back(sol[cols.at(block.uid())]);
  }
  const auto col_low = li.get_col_low();
  const auto col_upp = li.get_col_upp();
  const auto col_obj = li.get_obj_coeff();
  const auto row_low = li.get_row_low();
  const auto row_upp = li.get_row_upp();
  for (const auto c : iota_range<ColIndex>(0, li.get_numcols())) {
    out.lp.push_back(col_low[c]);
    out.lp.push_back(col_upp[c]);
    out.lp.push_back(col_obj[c]);
  }
  for (const auto r : iota_range<RowIndex>(0, li.get_numrows())) {
    out.lp.push_back(row_low[r]);
    out.lp.push_back(row_upp[r]);
    for (const auto c : iota_range<ColIndex>(0, li.get_numcols())) {
      out.lp.push_back(li.get_coeff(r, c));
    }
  }
  sys.accumulate_convergence_indicators(first_scene_index(),
                                        first_phase_index());
  out.unserved = li.solver_stats().unserved_demand;
  return out;
}

}  // namespace

TEST_CASE("Demand role - free curtailment is unserved energy")  // NOLINT
{
  SUBCASE("demand_fail_cost = 0, no fcost")
  {
    const auto r = dur_solve(dur_planning(
        0.0, R"({"uid": 1, "name": "d1", "bus": "b1", "lmax": 40})"));
    CHECK(r.fail == doctest::Approx(40.0));
    CHECK(r.unserved == doctest::Approx(80.0));
  }
  SUBCASE("fcost = 0 next to a priced demand")
  {
    const auto r = dur_solve(dur_planning(
        1000.0,
        R"({"uid": 1, "name": "d1", "bus": "b1", "lmax": 40, "fcost": 0},
           {"uid": 2, "name": "d2", "bus": "b1", "lmax": 20})"));
    CHECK(r.fail == doctest::Approx(40.0));
    CHECK(r.unserved == doctest::Approx(80.0));
  }
}

TEST_CASE("Demand role - no failure without a load to serve")  // NOLINT
{
  SUBCASE("forced demand")
  {
    const auto r = dur_solve(
        dur_planning(0.0,
                     R"({"uid": 1, "name": "d1", "bus": "b1", "lmax": 40,
            "forced": true})"));
    CHECK_FALSE(r.any_reports);
    CHECK(r.unserved == doctest::Approx(0.0));
  }
  SUBCASE("sink")
  {
    const auto r = dur_solve(
        dur_planning(0.0,
                     R"({"uid": 1, "name": "d1", "bus": "b1", "lmax": 40,
            "sink_price": 0})"));
    CHECK_FALSE(r.any_reports);
    CHECK(r.unserved == doctest::Approx(0.0));
  }
  SUBCASE("uncapped unpriced load: no infinite failure")
  {
    const auto r = dur_solve(
        dur_planning(0.0, R"({"uid": 1, "name": "d1", "bus": "b1"})"));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.unserved == doctest::Approx(0.0));
  }
}

TEST_CASE("Demand role - idle battery charging is not unserved")  // NOLINT
{
  constexpr std::string_view load =
      R"({"uid": 1, "name": "d1", "bus": "b1", "lmax": 40})";

  SUBCASE("battery expanded by gtopt")
  {
    const auto r = dur_solve(dur_planning(1000.0, load, R"(,
    "battery_array": [
      {"uid": 1, "name": "bat", "bus": "b1", "emin": 0, "emax": 100,
       "eini": 0, "capacity": 100, "pmax_charge": 30,
       "pmax_discharge": 30}])"));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.unserved == doctest::Approx(0.0));
  }
  SUBCASE("battery, converter and charge demand given by the case")
  {
    const auto r = dur_solve(dur_planning(
        1000.0,
        std::format(R"({}, {{"uid": 2, "name": "bat_dem", "bus": "b1",
                            "lmax": 30, "fcost": 0}})",
                    load),
        R"(,
    "battery_array": [
      {"uid": 1, "name": "bat", "emin": 0, "emax": 100, "eini": 0,
       "capacity": 100}],
    "converter_array": [
      {"uid": 1, "name": "bat_conv", "battery": "bat",
       "generator": "bat_gen", "demand": "bat_dem", "capacity": 30}])",
        R"(, {"uid": 2, "name": "bat_gen", "bus": "b1", "gcost": 0,
              "capacity": 30})"));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.unserved == doctest::Approx(0.0));
  }
}

TEST_CASE("Demand role - sink_price 0 is the LP of fcost 0")  // NOLINT
{
  // A 20 MW load and the flexible demand "ev" with the given fields.
  const auto solve = [](std::string_view fields,
                        std::string_view price,
                        std::string_view extra = {},
                        bool rhs_shift = false)
  {
    auto planning = dur_planning(
        1000.0,
        std::format(R"({{"uid": 1, "name": "d1", "bus": "b1", "lmax": 20}},
                       {{"uid": 2, "name": "ev", "bus": "b1", {}, "{}": 0}})",
                    fields,
                    price),
        extra);
    planning.options.model_options.demand_fail_rhs_shift = rhs_shift;
    return dur_solve(std::move(planning));
  };
  // Same matrix, bounds and costs; the solution is checked with it.
  const auto check_same =
      [&](std::string_view fields, double load, std::string_view extra = {})
  {
    CAPTURE(fields);
    const auto fcost = solve(fields, "fcost", extra);
    const auto sink = solve(fields, "sink_price", extra);
    CHECK(sink.lp == fcost.lp);
    CHECK(sink.obj == doctest::Approx(fcost.obj));
    REQUIRE(sink.loads.size() == 2);
    CHECK(sink.loads[1] == doctest::Approx(load));
    CHECK(fcost.loads[1] == doctest::Approx(load));
    // Only the report differs.
    CHECK(sink.fail == doctest::Approx(0.0));
    CHECK(fcost.fail > 1.0);
  };

  SUBCASE("lmax schedule")
  {
    check_same(R"("lmax": [[25]])", 0.0);
  }
  SUBCASE("lmin")
  {
    check_same(R"("lmax": 25, "lmin": 5)", 5.0);
  }
  SUBCASE("hard emin of the stage")
  {
    check_same(R"("lmax": 25, "emin": 30)", 15.0);
  }
  SUBCASE("hard emin per day")
  {
    // 2 h of a 24 h day: 120 / 12 = 10 MWh in the block.
    check_same(R"("lmax": 25, "emin": 120, "emin_period": "day")", 5.0);
  }
  SUBCASE("soft emin")
  {
    check_same(R"("lmax": 25, "emin": 30, "ecost": 300)", 15.0);
  }
  SUBCASE("lman emin with its own ecost")
  {
    check_same(R"("lmax": 25, "emin": 30, "ecost": 300, "emin_mode": "lman")",
               0.0);
  }
  SUBCASE("expandable capacity")
  {
    check_same(R"("lmax": 25, "lmin": 12, "capacity": 5, "expcap": 10,
                  "expmod": 3, "annual_capcost": 1000)",
               12.0);
  }
  SUBCASE("user constraint on the load")
  {
    check_same(R"("lmax": 25)", 12.0, R"(,
    "user_constraint_array": [
      {"uid": 1, "name": "uc", "expression": "demand('ev').load >= 12"}])");
  }
  SUBCASE("demand_fail_rhs_shift: other columns, same optimum")
  {
    constexpr std::string_view fields = R"("lmax": 25, "lmin": 5)";
    const auto fcost = solve(fields, "fcost", {}, true);
    const auto sink = solve(fields, "sink_price", {}, true);
    CHECK(sink.obj == doctest::Approx(fcost.obj));
    CHECK(sink.fail == doctest::Approx(0.0));
    CHECK(fcost.fail == doctest::Approx(20.0));
  }
  SUBCASE("lman emin without ecost: NOT the same LP")
  {
    // The reward falls back to `fcost` (0: nothing is drawn), but for a
    // sink to demand_fail_cost: the 30 MWh are drawn at 10 $/MWh.
    constexpr std::string_view fields =
        R"("lmax": 25, "emin": 30, "emin_mode": "lman")";
    const auto fcost = solve(fields, "fcost");
    const auto sink = solve(fields, "sink_price");
    CHECK(sink.lp != fcost.lp);
    CHECK(fcost.obj == doctest::Approx(20.0 * 2.0 * 10.0));
    CHECK(sink.obj == doctest::Approx(fcost.obj + (30.0 * (10.0 - 1000.0))));
  }
}
