// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_ancillary.cpp
 * @brief     Active-schedule audit: reserves, LNG terminal, allowance pool
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;

namespace
{

/// g1 (50 $/MWh) serves d1 = 100 MW and offers up reserve to rz1
/// (requirement 20 MW, shortage 1000 $/MW).  @p zx / @p px / @p gx are
/// spliced into the zone / provision / generator.
[[nodiscard]] std::string reserve_json(std::string_view zx,
                                       std::string_view px,
                                       std::string_view gx = "")
{
  return std::format(R"({{
  "name": "reserve_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 100 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 50, "capacity": 300 {} }},
    {{ "uid": 2, "name": "g2", "bus": 1, "gcost": 80, "capacity": 300 }} ],
  "reserve_zone_array": [ {{ "uid": 1, "name": "rz1", "urreq": 20,
    "urcost": 1000 {} }} ],
  "reserve_provision_array": [ {{ "uid": 1, "name": "rp1",
    "generator": 1, "reserve_zones": [1], "urmax": 100,
    "ur_provision_factor": 1 {} }} ]
}})",
                     gx,
                     zx,
                     px);
}

/// Demand 120 MW; `gas` (1 $/MWh) burns 1 m³/MWh from `tank`, which
/// receives 300 m³ per stage at 2 $/m³; `backup` costs 1000 $/MWh.
[[nodiscard]] std::string lng_json(std::string_view tank_x,
                                   std::string_view gas_x)
{
  return std::format(R"({{
  "name": "lng_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 120 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "gas", "bus": 1, "gcost": 1, "capacity": 100 {} }},
    {{ "uid": 2, "name": "backup", "bus": 1, "gcost": 1000,
      "capacity": 500 }} ],
  "lng_terminal_array": [ {{
    "uid": 1, "name": "tank", "emin": 0, "emax": 10000, "eini": 0,
    "annual_standing_loss": 0, "delivery": 300, "delivery_cost": 2,
    "generators": [ {{ "generator": 1, "heat_rate": 1.0 }} ] {} }} ]
}})",
                     gas_x,
                     tank_x);
}

}  // namespace

TEST_CASE("Active audit: reserve zone inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(reserve_json(R"(, "active": [1, 0])", ""), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(2 * 100 * 50.0));
  CHECK(run->census("ReserveZone", 1).total() > 0);
  CHECK(run->census("ReserveZone", 2).total() == 0);
  // No zone row in stage 2 → the provision builds no column there.
  CHECK(run->census("ReserveProvision", 1).cols > 0);
  CHECK(run->census("ReserveProvision", 2).total() == 0);
}

TEST_CASE("Active audit: reserve provision inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(reserve_json("", R"(, "active": [1, 0])"), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 2: the requirement is short 20 MW at 1000 $/MW.
  CHECK(obj == doctest::Approx((2 * 100 * 50.0) + (20 * 1000.0)));
  CHECK(run->census("ReserveProvision", 2).total() == 0);
}

TEST_CASE(  // NOLINT
    "Active audit: reserve provision on an inactive generator")
{
  auto run = audit_run(
      reserve_json("", "", R"(, "active": [1, 0])"), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 2: g2 serves d1 (8000) and no one offers reserve (20000).
  CHECK(obj == doctest::Approx(5000.0 + 8000.0 + (20 * 1000.0)));
  CHECK(run->census("Generator", 2, Uid {1}).total() == 0);
  CHECK(run->census("ReserveProvision", 2).total() == 0);
}

TEST_CASE("Active audit: LNG terminal generator inactive in a stage")  // NOLINT
{
  // `gas` is out of service in stage 2: stage 1 burns 100 (100 + 20
  // backup), stage 2 runs on backup alone while the tank banks the
  // delivery.  lp_reduction (folded delivery) gives the same optimum.
  const auto json = lng_json("", R"(, "active": [1, 0])");
  auto off = audit_run(json, 2, audit_options(/*lp_reduction=*/false));
  auto on = audit_run(json, 2, audit_options(/*lp_reduction=*/true));
  const double obj_off = off->solve();
  const double obj_on = on->solve();
  REQUIRE_FALSE(std::isnan(obj_off));
  CHECK(obj_off == doctest::Approx(100.0 + 20'000.0 + 120'000.0 + 1200.0));
  CHECK(obj_on == doctest::Approx(obj_off));
  CHECK(off->census("Generator", 2, Uid {1}).total() == 0);
  CHECK(on->census("LngTerminal", 1).cols < off->census("LngTerminal", 1).cols);
}

TEST_CASE("Active audit: LNG terminal commissioned in stage 2")  // NOLINT
{
  auto run =
      audit_run(lng_json(R"(, "active": [0, 1])", ""), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Out of service: no tank, only the `nofuel` row that keeps the linked
  // unit at 0 MW (it has no other gas in stage 1).
  CHECK(run->census("LngTerminal", 1).cols == 0);
  CHECK(run->census("LngTerminal", 1).rows == 1);
  CHECK(run->census("LngTerminal", 2).total() > 0);
}

TEST_CASE("Active audit: allowance pool commissioned in stage 2")  // NOLINT
{
  constexpr std::string_view json = R"({
  "name": "pool_active",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
  "allowance_pool_array": [ {
    "uid": 1, "name": "co2", "emin": 0, "emax": 1000, "eini": 100,
    "delivery": 50, "use_state_variable": true,
    "active": [0, 1] } ]
})";
  auto off = audit_run(json, 2, audit_options(/*lp_reduction=*/false));
  auto on = audit_run(json, 2, audit_options(/*lp_reduction=*/true));
  const double obj_off = off->solve();
  REQUIRE_FALSE(std::isnan(obj_off));
  CHECK(on->solve() == doctest::Approx(obj_off));
  CHECK(off->census("AllowancePool", 1).total() == 0);
  CHECK(off->census("AllowancePool", 2).total() > 0);
  CHECK(on->census("AllowancePool", 1).total() == 0);
}
