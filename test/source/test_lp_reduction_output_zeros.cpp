// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_reduction_output_zeros.cpp
 * @brief     Outputs of the blocks where `lp_reduction` builds no column
 *
 * Rule: an ACTIVE element whose value can only be 0 is written as 0; an
 * element out of service (`active = false`) has no row.  Every `_sol`
 * stream must have the same cells and values with and without
 * `lp_reduction`, with the monolithic method and SDDP.
 */

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// (scenario, uid, stage, block) → value of one stream.
using RozCells = std::map<std::tuple<int, int, int, int>, double>;
/// "Class/field" → cells.
using RozStreams = std::map<std::string, RozCells>;

/// Two chronological stages of two blocks.  Uid 1 of each class is in
/// normal use, uid 2 is active but can only be 0 in some or all blocks,
/// uid 3 is out of service.
[[nodiscard]] std::string roz_json(const std::filesystem::path& out,
                                   bool reduce,
                                   std::string_view method)
{
  std::string json = R"({
    "options": {
      "annual_discount_rate": 0.0, "output_format": "csv",
      "output_compression": "uncompressed", "output_usage_metrics": true,
      "output_directory": ")";
  json += out.generic_string();
  json += R"(", "method": ")";
  json += method;
  json += R"(",
      "sddp_options": {"max_iterations": 2},
      "model_options": {
        "use_single_bus": true, "use_kirchhoff": false,
        "scale_objective": 1000, "demand_fail_cost": 1000,
        "lp_reduction": )";
  json += reduce ? "true" : "false";
  json += R"(
      }
    },
    "simulation": {
      "block_array": [
        {"uid": 1, "duration": 1}, {"uid": 2, "duration": 2},
        {"uid": 3, "duration": 1}, {"uid": 4, "duration": 3}],
      "stage_array": [
        {"uid": 1, "first_block": 0, "count_block": 2, "chronological": true},
        {"uid": 2, "first_block": 2, "count_block": 2, "chronological": true}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}],
      "phase_array": [
        {"uid": 1, "first_stage": 0, "count_stage": 1},
        {"uid": 2, "first_stage": 1, "count_stage": 1}]
    },
    "system": {
      "name": "zeros",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [
        {"uid": 1, "name": "d1", "bus": "b1", "lmax": 50},
        {"uid": 2, "name": "d2", "bus": "b1", "lmax": [[7, 0], [0, 0]]},
        {"uid": 3, "name": "d3", "bus": "b1", "lmax": 9, "active": false},
        {"uid": 4, "name": "d4", "bus": "b1", "lmax": [[8, 8], [0, 0]],
         "fail_segments": [{"fraction": 0.5, "cost": 700},
                           {"fraction": 0.5, "cost": 900}]},
        {"uid": 5, "name": "d5", "bus": "b1", "lmax": 0, "fcost": 0}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 200,
         "capacity": 200},
        {"uid": 2, "name": "g2", "bus": "b1", "gcost": 4,
         "pmax": [[20, 0], [0, 0]], "capacity": 20},
        {"uid": 3, "name": "g3", "bus": "b1", "gcost": 1, "pmax": 30,
         "capacity": 30, "active": false},
        {"uid": 4, "name": "g4", "bus": "b1", "gcost": 3, "pmax": 0,
         "capacity": 25}],
      "commitment_array": [
        {"uid": 1, "name": "u1", "generator": "g1", "pmin": 5,
         "noload_cost": 1, "startup_cost": 2, "initial_status": 1},
        {"uid": 2, "name": "u4", "generator": "g4", "pmin": 5,
         "noload_cost": 1, "startup_cost": 2, "initial_status": 0},
        {"uid": 3, "name": "u3", "generator": "g3", "pmin": 5,
         "noload_cost": 1, "startup_cost": 2, "initial_status": 0}],
      "reserve_zone_array": [
        {"uid": 1, "name": "z1", "urreq": 10, "urcost": 500},
        {"uid": 2, "name": "z2", "urreq": 0, "urcost": 500},
        {"uid": 3, "name": "z3", "urreq": 5, "urcost": 500, "active": false}],
      "reserve_provision_array": [
        {"uid": 1, "name": "p1", "generator": "g1", "reserve_zones": ["z1"],
         "urmax": 40, "ur_provision_factor": 1, "urcost": 1},
        {"uid": 2, "name": "p4", "generator": "g4", "reserve_zones": ["z1"],
         "urmax": 40, "ur_provision_factor": 1, "urcost": 2},
        {"uid": 3, "name": "p3", "generator": "g3", "reserve_zones": ["z1"],
         "urmax": 40, "ur_provision_factor": 1, "urcost": 1}],
      "inertia_zone_array": [
        {"uid": 1, "name": "i1", "requirement": 20, "cost": 100},
        {"uid": 2, "name": "i2", "requirement": 0, "cost": 100}],
      "inertia_provision_array": [
        {"uid": 1, "name": "ip1", "generator": "g1", "inertia_zones": ["i1"],
         "provision_max": 20, "provision_factor": 1, "cost": 0.5},
        {"uid": 2, "name": "ip4", "generator": "g4", "inertia_zones": ["i1"],
         "provision_max": 20, "provision_factor": 1, "cost": 0.5},
        {"uid": 3, "name": "ip3", "generator": "g3", "inertia_zones": ["i1"],
         "provision_max": 20, "provision_factor": 1, "cost": 0.5},
        {"uid": 4, "name": "ip1b", "generator": "g1", "inertia_zones": ["i2"],
         "provision_max": 20, "provision_factor": 1, "cost": 0.5}],
      "junction_array": [
        {"uid": 1, "name": "j1", "drain": true},
        {"uid": 2, "name": "j2", "drain": true, "drain_capacity": 0},
        {"uid": 4, "name": "j4", "drain": true}],
      "flow_array": [{"uid": 1, "name": "f1", "junction": "j1",
                      "discharge": 6}],
      "waterway_array": [
        {"uid": 1, "name": "w1", "junction_a": "j1", "junction_b": "j4",
         "fmin": 2, "fmax": 2},
        {"uid": 2, "name": "w2", "junction_a": "j2", "junction_b": "j4",
         "fmin": 0, "fmax": 0},
        {"uid": 3, "name": "w3", "junction_a": "j1", "junction_b": "j4",
         "fmin": 0, "fmax": 9, "active": false}],
      "reservoir_array": [
        {"uid": 2, "name": "r2", "junction": "j2", "emin": 0, "emax": 10,
         "eini": 5, "fmin": 0, "fmax": 0}]
    }
  })";
  return json;
}

[[nodiscard]] double roz_number(const std::string& text)
{
  double value = 0.0;
  const auto* const first = text.data();
  const auto* const last = std::next(first, std::ssize(text));
  REQUIRE(std::from_chars(first, last, value).ec == std::errc {});
  return value;
}

/// Every per-block `_sol` stream written under @p out.
[[nodiscard]] RozStreams roz_read(const std::filesystem::path& out)
{
  RozStreams streams;
  for (const auto& e : std::filesystem::recursive_directory_iterator(out)) {
    const auto stem = e.path().stem().string();
    const auto pos = stem.find("_sol");
    if (!e.is_regular_file() || e.path().extension() != ".csv"
        || pos == std::string::npos)
    {
      continue;
    }
    const auto csv = read_csv_strings_file(e.path());
    REQUIRE(csv.has_value());
    if (!std::ranges::contains(csv->header, std::string {"block"})) {
      continue;
    }
    auto& cells = streams[e.path().parent_path().filename().string() + "/"
                          + stem.substr(0, pos)];
    for (std::size_t r = 0; r < csv->rows.size(); ++r) {
      const std::tuple key {
          std::stoi(csv->at(r, "scenario")),
          std::stoi(csv->at(r, "uid")),
          std::stoi(csv->at(r, "stage")),
          std::stoi(csv->at(r, "block")),
      };
      CHECK(cells.emplace(key, roz_number(csv->at(r, "value"))).second);
    }
  }
  return streams;
}

[[nodiscard]] RozStreams roz_run(bool reduce, std::string_view method)
{
  const auto out = test::unique_test_dir("red_zeros");
  Planning planning;
  planning.merge(parse_planning_json(roz_json(out, reduce, method)));
  PlanningLP planning_lp {std::move(planning)};
  REQUIRE(planning_lp.resolve().has_value());
  planning_lp.write_out();
  auto streams = roz_read(out);
  std::filesystem::remove_all(out);
  return streams;
}

/// Number of rows of @p uid, all of them 0.
[[nodiscard]] int roz_zero_rows(const RozStreams& s,
                                const std::string& stream,
                                int uid)
{
  int rows = 0;
  const auto it = s.find(stream);
  if (it == s.end()) {
    return rows;
  }
  for (const auto& [key, value] : it->second) {
    if (std::get<1>(key) == uid) {
      CHECK(value == doctest::Approx(0.0));
      ++rows;
    }
  }
  return rows;
}

}  // namespace

TEST_CASE(  // NOLINT
    "lp_reduction outputs: 0 for an active element, no row for one out of "
    "service")
{
  for (const std::string_view method : {"monolithic", "sddp"}) {
    CAPTURE(method);
    const auto on = roz_run(/*reduce=*/true, method);
    const auto off = roz_run(/*reduce=*/false, method);

    // Same streams, same cells, same values.
    for (const auto& [name, cells] : off) {
      CAPTURE(name);
      const auto it = on.find(name);
      REQUIRE(it != on.end());
      for (const auto& [key, value] : cells) {
        CAPTURE(std::get<1>(key));
        CAPTURE(std::get<3>(key));
        const auto cell = it->second.find(key);
        CHECK(cell != it->second.end());
        if (cell != it->second.end()) {
          CHECK(cell->second == doctest::Approx(value));
        }
      }
      CHECK(it->second.size() == cells.size());
    }
    CHECK(on.size() == off.size());

    // Active, but nothing to give: a 0 in each of the four blocks.
    CHECK(roz_zero_rows(on, "Generator/generation", 4) == 4);
    CHECK(roz_zero_rows(on, "Generator/usage_on", 4) == 4);
    CHECK(roz_zero_rows(on, "ReserveProvision/uprovision", 2) == 4);
    CHECK(roz_zero_rows(on, "InertiaProvision/provision", 2) == 4);
    CHECK(roz_zero_rows(on, "ReserveZone/urequirement", 2) == 4);
    CHECK(roz_zero_rows(on, "InertiaZone/requirement", 2) == 4);
    CHECK(roz_zero_rows(on, "Waterway/flow", 2) == 4);
    CHECK(roz_zero_rows(on, "Reservoir/extraction", 2) == 4);
    CHECK(roz_zero_rows(on, "Junction/drain", 2) == 4);

    // Out of service: no row in any stream.
    CHECK(roz_zero_rows(on, "Generator/generation", 3) == 0);
    CHECK(roz_zero_rows(on, "Generator/srmc", 3) == 0);
    CHECK(roz_zero_rows(on, "Demand/load", 3) == 0);
    CHECK(roz_zero_rows(on, "Demand/fail", 3) == 0);
    CHECK(roz_zero_rows(on, "Waterway/flow", 3) == 0);
    CHECK(roz_zero_rows(on, "ReserveZone/urequirement", 3) == 0);
    CHECK(roz_zero_rows(on, "ReserveProvision/uprovision", 3) == 0);
    CHECK(roz_zero_rows(on, "InertiaProvision/provision", 3) == 0);
    CHECK(roz_zero_rows(on, "Commitment/status", 3) == 0);
  }
}

TEST_CASE(  // NOLINT
    "lp_reduction outputs: a unit out for the whole horizon is off")
{
  const auto on = roz_run(/*reduce=*/true, "monolithic");
  for (const auto* const stream :
       {"Commitment/status", "Commitment/startup", "Commitment/shutdown"})
  {
    CAPTURE(stream);
    CHECK(roz_zero_rows(on, stream, 2) == 4);
  }
  // Its marginal cost is still data of the case.
  const auto it = on.find("Generator/srmc");
  REQUIRE(it != on.end());
  const auto cell = it->second.find(std::tuple {1, 4, 1, 1});
  REQUIRE(cell != it->second.end());
  CHECK(cell->second == doctest::Approx(3.0));
}
