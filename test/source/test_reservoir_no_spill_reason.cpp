// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_no_spill_reason.cpp
 * @brief     `Reservoir.no_spill_reason`: a reservoir modelled without a
 *            spill route on purpose (e.g. Lago Laja / ELTORO).  Pure data:
 *            parsed, written back, never read by the LP.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "lp_file_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view nsr_kReason =
    "Lago Laja: lago natural, tan grande y con tantas filtraciones que no "
    "es posible llenarlo; sin vertimiento por diseño";

/// One drain-less reservoir feeding a turbine to the sea; @p extra is
/// appended to the reservoir's JSON members.
[[nodiscard]] std::string nsr_case_json(std::string_view extra)
{
  return std::format(
      R"({{
  "options": {{
    "model_options": {{ "demand_fail_cost": 1000, "use_single_bus": true }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }},
                     {{ "uid": 2, "duration": 2 }} ],
    "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 2 }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "no_spill_reason",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "capacity": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g_hyd", "bus": 1, "gcost": 0, "capacity": 100 }},
      {{ "uid": 2, "name": "thermal", "bus": 1, "gcost": 80,
         "capacity": 100 }} ],
    "junction_array": [
      {{ "uid": 1, "name": "j_lake" }},
      {{ "uid": 2, "name": "j_sea", "drain": true }} ],
    "waterway_array": [
      {{ "uid": 1, "name": "ww_gen", "junction_a": 1, "junction_b": 2,
         "fmin": 0, "fmax": 40 }} ],
    "flow_array": [
      {{ "uid": 1, "name": "inflow", "direction": 1, "junction": 1,
         "discharge": 5 }} ],
    "reservoir_array": [
      {{ "uid": 1, "name": "LAKE", "junction": 1, "capacity": 1000,
         "emin": 0, "emax": 1000, "eini": 500, "flow_conversion_rate": 1.0
         {} }} ],
    "turbine_array": [
      {{ "uid": 1, "name": "T1", "waterway": 1, "generator": 1,
         "production_factor": 1.0 }} ]
  }}
}})",
      extra);
}

[[nodiscard]] std::string nsr_read(const std::filesystem::path& path)
{
  std::ifstream in(path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// LP text of the case built with @p extra reservoir members.
[[nodiscard]] std::string nsr_lp_text(std::string_view extra,
                                      const std::string& tag)
{
  auto planning = parse_planning_json(nsr_case_json(extra));
  const auto vr = validate_planning(planning);
  REQUIRE(vr.errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  const auto dir = gtopt::test::unique_test_dir(tag);
  const auto stem = (dir / "lp").string();
  REQUIRE(system_lp.linear_interface().write_lp(stem).has_value());
  auto text = nsr_read(stem + ".lp");
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return text;
}

}  // namespace

TEST_CASE("Reservoir no_spill_reason JSON round-trip")  // NOLINT
{
  SUBCASE("absent -> nullopt")
  {
    const auto res = daw::json::from_json<Reservoir>(
        R"({"uid":1,"name":"r1","junction":1})");
    CHECK_FALSE(res.no_spill_reason.has_value());
    // Not written back when unset.
    CHECK_FALSE(daw::json::to_json(res).contains("no_spill_reason"));
  }

  SUBCASE("null -> nullopt")
  {
    const auto res = daw::json::from_json<Reservoir>(
        R"({"uid":1,"name":"r1","junction":1,"no_spill_reason":null})");
    CHECK_FALSE(res.no_spill_reason.has_value());
  }

  SUBCASE("set -> parsed and written back verbatim")
  {
    const auto json = std::format(
        R"({{"uid":1,"name":"ELTORO","junction":1,"no_spill_reason":"{}"}})",
        nsr_kReason);
    const auto res = daw::json::from_json<Reservoir>(json);
    REQUIRE(res.no_spill_reason.has_value());
    CHECK(res.no_spill_reason.value_or("") == nsr_kReason);

    const auto out = daw::json::to_json(res);
    const auto back = daw::json::from_json<Reservoir>(out);
    CHECK(back.no_spill_reason.value_or("") == nsr_kReason);
    // The other spill fields stay unset: the flag adds no route.
    CHECK_FALSE(back.spillway_cost.has_value());
    CHECK_FALSE(back.spillway_capacity.has_value());
    CHECK_FALSE(back.spill_junction.has_value());
  }
}

TEST_CASE(  // NOLINT
    "Reservoir no_spill_reason - the LP is byte-identical with or without it")
{
  const test::PlainLpFiles plain_lp_files;
  const auto without = nsr_lp_text("", "nsr_without");
  const auto with = nsr_lp_text(
      std::format(R"(, "no_spill_reason": "{}")", nsr_kReason), "nsr_with");
  CHECK_FALSE(without.empty());
  CHECK(without == with);
}
