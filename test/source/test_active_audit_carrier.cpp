// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_carrier.cpp
 * @brief     Active-schedule audit: carrier storage on an inactive node
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A carrier storage that is active while its node is out of service has
 * no balance row to charge from: its flows are pinned at 0.  Before the
 * fix the charge column was a free [0, inf) inflow (carrier from
 * nothing) that a later stage discharged into the then-active node.
 */

#include <cmath>
#include <format>
#include <string_view>

#include <doctest/doctest.h>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;

namespace
{

/// H₂ node out of service in stage 1; an H₂ offtake priced at 200 $/MWh
/// in stage 2; a cavern on the node (always active) and NO H₂ source.
constexpr std::string_view carrier_storage_json = R"({
  "name": "h2_storage_node_gap",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
  "hydrogen_node_array": [ { "uid": 11, "name": "h2", "active": [0, 1] } ],
  "hydrogen_demand_array": [
    { "uid": 1, "name": "offtake", "hydrogen_node": 11, "lmax": 100,
      "price": 200 } ],
  "hydrogen_storage_array": [
    { "uid": 1, "name": "cavern", "hydrogen_node": 11,
      "emin": 0, "emax": 1000, "eini": 0, "capacity": 1000 } ]
})";

}  // namespace

TEST_CASE("Active audit: carrier storage on an inactive node")  // NOLINT
{
  // Only g1 serving d1 (2 × 10 MWh × 10 $/MWh = 200): there is no H₂
  // source, so the offtake cannot be served.  Before the fix the cavern
  // charged 100 MWh from nothing in stage 1 and sold it in stage 2
  // (200 − 100 × 200 = −19800).
  auto run = audit_run(carrier_storage_json, 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(200.0));

  // The inactive node owns nothing in stage 1; the offtake on it is
  // dropped there too.
  CHECK(run->census("HydrogenNode", 1).total() == 0);
  CHECK(run->census("HydrogenDemand", 1).total() == 0);
  CHECK(run->census("HydrogenNode", 2).rows > 0);
}

TEST_CASE("Active audit: gas elements inactive in a stage")  // NOLINT
{
  // S → (pipe) → T → (compressor) → U; the city on U.  Each element is
  // out of service in stage 2 in turn and owns nothing there.
  const auto gas_json = [](std::string_view pipe_x,
                           std::string_view comp_x,
                           std::string_view supply_x,
                           std::string_view demand_x,
                           std::string_view node_x)
  {
    return std::format(R"({{
  "name": "gas_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 10 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }} ],
  "gas_node_array": [
    {{ "uid": 1, "name": "S", "pmin": 30, "pmax": 70 }},
    {{ "uid": 2, "name": "T", "pmin": 30, "pmax": 70 }},
    {{ "uid": 3, "name": "U", "pmin": 30, "pmax": 70 {} }} ],
  "gas_supply_array": [ {{ "uid": 1, "name": "SUPPLY", "gas_node": "S",
    "fmax": 1000, "cost": 1 {} }} ],
  "gas_demand_array": [ {{ "uid": 1, "name": "CITY", "gas_node": "U",
    "load": 50, "fail_cost": 3000 {} }} ],
  "gas_pipe_array": [ {{ "uid": 1, "name": "S_T", "gas_node_a": "S",
    "gas_node_b": "T", "weymouth_mode": "none", "fmax": 300 {} }} ],
  "gas_compressor_array": [ {{ "uid": 1, "name": "CS", "gas_node_in": "T",
    "gas_node_out": "U", "fmax": 300, "max_ratio": 2.0,
    "fuel_model": "none" {} }} ]
}})",
                       node_x,
                       supply_x,
                       demand_x,
                       pipe_x,
                       comp_x);
  };
  constexpr std::string_view off2 = R"(, "active": [1, 0])";

  SUBCASE("pipe")
  {
    auto run = audit_run(gas_json(off2, "", "", "", ""), 2, audit_options());
    REQUIRE_FALSE(std::isnan(run->solve()));
    CHECK(run->census("GasPipe", 1).total() > 0);
    CHECK(run->census("GasPipe", 2).total() == 0);
  }
  SUBCASE("compressor")
  {
    auto run = audit_run(gas_json("", off2, "", "", ""), 2, audit_options());
    REQUIRE_FALSE(std::isnan(run->solve()));
    CHECK(run->census("GasCompressor", 1).total() > 0);
    CHECK(run->census("GasCompressor", 2).total() == 0);
  }
  SUBCASE("supply")
  {
    auto run = audit_run(gas_json("", "", off2, "", ""), 2, audit_options());
    REQUIRE_FALSE(std::isnan(run->solve()));
    CHECK(run->census("GasSupply", 2).total() == 0);
  }
  SUBCASE("demand")
  {
    auto run = audit_run(gas_json("", "", "", off2, ""), 2, audit_options());
    REQUIRE_FALSE(std::isnan(run->solve()));
    CHECK(run->census("GasDemand", 1).total() > 0);
    CHECK(run->census("GasDemand", 2).total() == 0);
  }
  SUBCASE("node strands its compressor and demand")
  {
    auto run = audit_run(gas_json("", "", "", "", off2), 2, audit_options());
    REQUIRE_FALSE(std::isnan(run->solve()));
    CHECK(run->census("GasNode", 2, Uid {3}).total() == 0);
    CHECK(run->census("GasCompressor", 2).total() == 0);
    CHECK(run->census("GasDemand", 2).total() == 0);
    CHECK(run->census("GasPipe", 2).total() > 0);
  }
}

TEST_CASE("Active audit: carrier converter and demand inactive")  // NOLINT
{
  // An electrolyser feeding an H₂ offtake; each is out of service in
  // stage 2 in turn.
  const auto h2_json = [](std::string_view ely_x, std::string_view dem_x)
  {
    return std::format(R"({{
  "name": "h2_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 10 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 }} ],
  "hydrogen_node_array": [ {{ "uid": 11, "name": "h2" }} ],
  "carrier_converter_array": [ {{ "uid": 1, "name": "ely",
    "from_carrier": "electric", "to_carrier": "hydrogen",
    "from_node": 1, "to_node": 11, "efficiency": 1, "capacity": 100 {} }} ],
  "hydrogen_demand_array": [ {{ "uid": 1, "name": "offtake",
    "hydrogen_node": 11, "lmax": 20, "price": 200 {} }} ]
}})",
                       ely_x,
                       dem_x);
  };
  constexpr std::string_view off2 = R"(, "active": [1, 0])";

  SUBCASE("converter")
  {
    auto run = audit_run(h2_json(off2, ""), 2, audit_options());
    const double obj = run->solve();
    REQUIRE_FALSE(std::isnan(obj));
    // Stage 1 sells 20 MWh at 200 for 200 of power; stage 2 cannot.
    CHECK(obj == doctest::Approx(300.0 - 4000.0 + 100.0));
    CHECK(run->census("CarrierConverter", 2).total() == 0);
  }
  SUBCASE("demand")
  {
    auto run = audit_run(h2_json("", off2), 2, audit_options());
    const double obj = run->solve();
    REQUIRE_FALSE(std::isnan(obj));
    CHECK(obj == doctest::Approx(300.0 - 4000.0 + 100.0));
    CHECK(run->census("HydrogenDemand", 2).total() == 0);
  }
}
