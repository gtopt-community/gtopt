// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_reduction_method.cpp
 * @brief     lp_reduction folds scenario data only for a stated monolithic
 *            run, and keeps the units that hold voltage
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/flow_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

using namespace gtopt;

namespace
{

/// A river that feeds a turbine and a condenser (pmax = 0) at the same
/// bus; two phases.  @p method and @p model are JSON members.
[[nodiscard]] std::string rmt_json(std::string_view method,
                                   std::string_view model,
                                   std::string_view condenser)
{
  return std::format(R"({{
    "options": {{ {}
      "sddp_options": {{"max_iterations": 2, "low_memory_mode": "off"}},
      "model_options": {{"use_single_bus": true, "demand_fail_cost": 1000{} }}
    }},
    "simulation": {{
      "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
      "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                      {{"uid": 2, "first_block": 1, "count_block": 1}}],
      "scenario_array": [{{"uid": 1}}],
      "phase_array": [{{"uid": 1, "first_stage": 0, "count_stage": 1}},
                      {{"uid": 2, "first_stage": 1, "count_stage": 1}}]}},
    "system": {{
      "name": "rmt",
      "bus_array": [{{"uid": 1, "name": "b1"}}],
      "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}}],
      "generator_array": [
        {{"uid": 1, "name": "hydro", "bus": "b1", "gcost": 0, "pmax": 100}},
        {{"uid": 2, "name": "thermal", "bus": "b1", "gcost": 40, "pmax": 100}},
        {{"uid": 3, "name": "condenser", "bus": "b1", "gcost": 0,
          "pmax": 0{} }}],
      "junction_array": [{{"uid": 1, "name": "up"}},
                         {{"uid": 2, "name": "sea", "drain": true}}],
      "waterway_array": [{{"uid": 1, "name": "w1", "junction_a": "up",
                          "junction_b": "sea", "fmin": 0, "fmax": 100}}],
      "flow_array": [{{"uid": 1, "name": "river", "junction": "up",
                      "discharge": 20, "direction": 1}}],
      "turbine_array": [{{"uid": 1, "name": "t1", "waterway": "w1",
                         "generator": "hydro", "production_factor": 1}}]
    }}
  }})",
                     method,
                     model,
                     condenser);
}

[[nodiscard]] PlanningLP rmt_build(std::string_view method,
                                   std::string_view model = "",
                                   std::string_view condenser = "")
{
  return PlanningLP {
      parse_planning_json(rmt_json(method, model, condenser)),
  };
}

[[nodiscard]] bool rmt_has_flow_col(PlanningLP plp)
{
  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  REQUIRE(sys.elements<FlowLP>().size() == 1);
  const auto& stage = sys.phase().stages().front();
  return sys.elements<FlowLP>()
      .front()
      .lookup_flow_col(
          sys.scene().scenarios().front(), stage, stage.blocks().front().uid())
      .has_value();
}

[[nodiscard]] bool rmt_has_condenser(PlanningLP plp)
{
  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  REQUIRE(sys.elements<GeneratorLP>().size() == 3);
  return !sys.elements<GeneratorLP>()
              .back()
              .lookup_generation_cols(sys.scene().scenarios().front(),
                                      sys.phase().stages().front())
              .empty();
}

}  // namespace

TEST_CASE("lp_reduction folds the inflows only for a stated method")  // NOLINT
{
  CHECK(rmt_has_flow_col(rmt_build("")));
  CHECK(rmt_has_flow_col(rmt_build(R"("method": "sddp",)")));
  CHECK_FALSE(rmt_has_flow_col(rmt_build(R"("method": "monolithic",)")));
  CHECK(rmt_has_flow_col(
      rmt_build(R"("method": "monolithic",)", R"(, "lp_reduction": false)")));
}

TEST_CASE("SDDP refuses an LP with folded inflows")  // NOLINT
{
  SUBCASE("monolithic with lp_reduction")
  {
    auto plp = rmt_build(R"("method": "monolithic",)");
    SDDPMethod sddp(plp, SDDPOptions {});
    const auto res = sddp.ensure_initialized();
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().message.contains("its inflows are constants"));
  }
  SUBCASE("method not stated")
  {
    auto plp = rmt_build("");
    SDDPMethod sddp(plp, SDDPOptions {});
    CHECK(sddp.ensure_initialized().has_value());
  }
}

TEST_CASE("lp_reduction keeps a condenser when AC is calculated")  // NOLINT
{
  constexpr std::string_view q_range = R"(, "qmin": -10, "qmax": 10)";
  constexpr std::string_view v_set = R"(, "vset": 1.02)";
  // No use for reactive power: the unit at 0 MW needs no column.
  CHECK_FALSE(rmt_has_condenser(rmt_build("", "", q_range)));
  for (const std::string_view model :
       {R"(, "ac_check": "report")", R"(, "ac_opf_mode": "validate")"})
  {
    CAPTURE(model);
    CHECK(rmt_has_condenser(rmt_build("", model, q_range)));
    CHECK(rmt_has_condenser(rmt_build("", model, v_set)));
    CHECK_FALSE(rmt_has_condenser(rmt_build("", model, "")));
  }
}
