// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_lp_reduction.cpp
 * @brief     lp_reduction at the source: new elements, on vs off
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Each case solves the same system with `model_options.lp_reduction`
 * off and on: the optimum is the same and the reduced LP is smaller by
 * exactly the provably-zero entities of the element under test.
 */

#include <cmath>
#include <string_view>

#include <doctest/doctest.h>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;
using gtopt::test::LpCensus;

namespace
{

struct OnOff
{
  double obj_off {0.0};
  double obj_on {0.0};
  LpCensus off;
  LpCensus on;
};

/// Solve @p json over @p nstages with lp_reduction off and on; census of
/// class @p cname in stage 1.
[[nodiscard]] OnOff on_off(std::string_view json,
                           std::string_view cname,
                           int nstages = 1,
                           bool single_bus = true)
{
  auto off = audit_run(
      json, nstages, audit_options(/*lp_reduction=*/false, single_bus));
  auto on = audit_run(
      json, nstages, audit_options(/*lp_reduction=*/true, single_bus));
  OnOff r {
      .obj_off = off->solve(),
      .obj_on = on->solve(),
      .off = off->census(cname, 1),
      .on = on->census(cname, 1),
  };
  REQUIRE_FALSE(std::isnan(r.obj_off));
  REQUIRE_FALSE(std::isnan(r.obj_on));
  return r;
}

}  // namespace

TEST_CASE("lp_reduction: junction drain with zero capacity")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "drain0",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
  "junction_array": [
    { "uid": 1, "name": "j_up", "drain": true, "drain_capacity": 0 },
    { "uid": 2, "name": "j_down", "drain": true } ],
  "waterway_array": [ { "uid": 1, "name": "ww1", "junction_a": 1,
    "junction_b": 2, "fmin": 0, "fmax": 100 } ],
  "flow_array": [ { "uid": 1, "name": "river", "direction": 1,
    "junction": 1, "discharge": 20 } ]
})";
  const auto r = on_off(json, "Junction");
  CHECK(r.obj_on == doctest::Approx(r.obj_off));
  CHECK(r.obj_off == doctest::Approx(100.0));
  CHECK(r.off.cols - r.on.cols == 1);  // j_up's [0, 0] drain
  CHECK(r.off.rows == r.on.rows);
}

TEST_CASE("lp_reduction: pump capacity row becomes a column bound")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "pump_cap",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "generator_array": [
    { "uid": 1, "name": "gh", "bus": "b1", "pmax": 200, "capacity": 200,
      "gcost": 0 },
    { "uid": 2, "name": "gt", "bus": "b1", "pmax": 500, "capacity": 500,
      "gcost": 100 } ],
  "demand_array": [
    { "uid": 1, "name": "d1", "bus": "b1", "lmax": 100 },
    { "uid": 2, "name": "pd", "bus": "b1", "lmax": 100, "fcost": 0 } ],
  "junction_array": [ { "uid": 1, "name": "jl", "drain": true },
                      { "uid": 2, "name": "ju" } ],
  "flow_array": [ { "uid": 1, "name": "f1", "junction": "jl",
    "direction": 1, "discharge": 50 } ],
  "waterway_array": [ { "uid": 1, "name": "w", "junction_a": "jl",
    "junction_b": "ju", "fmin": 0, "fmax": 100 } ],
  "turbine_array": [ { "uid": 1, "name": "t1", "generator": "gh",
    "junction_a": "ju", "production_factor": 2 } ],
  "pump_array": [ { "uid": 1, "name": "p", "waterway": "w",
    "demand": "pd", "pump_factor": 1, "capacity": 30 } ]
})";
  // Pumping 1 MW lifts 1 m³/s worth 2 MW at gh: the pump runs at its
  // 30 m³/s capacity: gh = 60, thermal = 100 + 30 − 60 = 70 MW.
  const auto r = on_off(json, "Pump");
  CHECK(r.obj_on == doctest::Approx(r.obj_off));
  CHECK(r.obj_off == doctest::Approx(70.0 * 100.0));
  CHECK(r.off.rows - r.on.rows == 1);  // the capacity row
}

TEST_CASE("lp_reduction: fuel with a zero min_offtake")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "fuel_floor0",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 100 } ],
  "fuel_array": [ { "uid": 1, "name": "gas", "price": 10,
    "min_offtake": 0 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "fuel": 1, "heat_rate": 2,
      "capacity": 200 } ]
})";
  const auto r = on_off(json, "Fuel");
  CHECK(r.obj_on == doctest::Approx(r.obj_off));
  CHECK(r.obj_off == doctest::Approx(100.0 * 2.0 * 10.0));
  CHECK(r.off.rows - r.on.rows == 1);  // Σ hr·gen ≥ 0
}

TEST_CASE("lp_reduction: priced reserve requirement of zero")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "reserve_req0",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 100 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 50, "capacity": 300 } ],
  "reserve_zone_array": [ { "uid": 1, "name": "rz1", "urreq": 0,
    "urcost": 1000 } ],
  "reserve_provision_array": [ { "uid": 1, "name": "rp1",
    "generator": 1, "reserve_zones": [1], "urmax": 100,
    "ur_provision_factor": 1 } ]
})";
  const auto r = on_off(json, "ReserveZone");
  CHECK(r.obj_on == doctest::Approx(r.obj_off));
  CHECK(r.obj_off == doctest::Approx(5000.0));
  CHECK(r.off.cols - r.on.cols == 1);  // the [0, 0] requirement column
  CHECK(r.off.rows == r.on.rows);  // the row stays (provision anchor)
}

TEST_CASE("lp_reduction: gas supply and gas demand at zero")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "gas0",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
  "gas_node_array": [ { "uid": 1, "name": "N", "pmin": 30, "pmax": 70 } ],
  "gas_supply_array": [
    { "uid": 1, "name": "S_on", "gas_node": "N", "fmax": 100, "cost": 2 },
    { "uid": 2, "name": "S_off", "gas_node": "N", "fmax": 0, "cost": 1 } ],
  "gas_demand_array": [
    { "uid": 1, "name": "city", "gas_node": "N", "load": 40,
      "fail_cost": 3000 },
    { "uid": 2, "name": "idle", "gas_node": "N", "load": 0,
      "fail_cost": 3000 } ]
})";
  const auto sup = on_off(json, "GasSupply");
  CHECK(sup.obj_on == doctest::Approx(sup.obj_off));
  CHECK(sup.obj_off == doctest::Approx(100.0 + (40.0 * 2.0)));
  CHECK(sup.off.cols - sup.on.cols == 1);  // S_off's [0, 0] flow
  const auto dem = on_off(json, "GasDemand");
  CHECK(dem.off.cols - dem.on.cols == 1);  // idle's [0, 0] fail column
}

TEST_CASE("lp_reduction: hydrogen demand with zero lmax")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "h2_zero",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 } ],
  "hydrogen_node_array": [ { "uid": 11, "name": "h2" } ],
  "carrier_converter_array": [ { "uid": 1, "name": "ely",
    "from_carrier": "electric", "to_carrier": "hydrogen",
    "from_node": 1, "to_node": 11, "efficiency": 1, "capacity": 100 } ],
  "hydrogen_demand_array": [
    { "uid": 1, "name": "offtake", "hydrogen_node": 11, "lmax": 20,
      "price": 200 },
    { "uid": 2, "name": "closed", "hydrogen_node": 11, "lmax": 0,
      "price": 300 } ]
})";
  const auto r = on_off(json, "HydrogenDemand");
  CHECK(r.obj_on == doctest::Approx(r.obj_off));
  // 30 MW from g1 (300); the offtake sells 20 MWh of H₂ at 200 (−4000).
  CHECK(r.obj_off == doctest::Approx(300.0 - 4000.0));
  CHECK(r.off.cols - r.on.cols == 1);
}
