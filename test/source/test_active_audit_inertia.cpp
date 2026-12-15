// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_inertia.cpp
 * @brief     Active-schedule audit: inertia zone / provision
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An inertia provision whose zones are all out of service in a stage has
 * no consumer for its column: it builds nothing there.  Before the fix
 * the provision column and its `p ≥ r` coupling row were built anyway,
 * capped only by the dispatch, so a negative provision cost earned a
 * phantom objective credit.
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

/// g1 (pmax 200, 40 $/MWh) serves d1 = 100 MW; an inertia zone (300 MWs,
/// shortage 1000 $/MWs) with schedule @p zone_active; a provision on g1
/// (pf = 8 MWs/MW) whose cost is @p cost $/MW.
[[nodiscard]] std::string inertia_json(std::string_view zone_active,
                                       double cost,
                                       std::string_view provision_active = "")
{
  return std::format(R"({{
  "name": "inertia_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 100 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 40, "pmax": 200,
      "capacity": 200 }} ],
  "inertia_zone_array": [ {{ "uid": 1, "name": "iz", "requirement": 300,
                            "cost": 1000 {} }} ],
  "inertia_provision_array": [ {{ "uid": 1, "name": "ip",
    "generator": "g1", "inertia_zones": [1], "provision_factor": 8,
    "cost": {} {} }} ]
}})",
                     zone_active,
                     cost,
                     provision_active);
}

}  // namespace

TEST_CASE("Active audit: inertia zone inactive in a stage")  // NOLINT
{
  // Dispatch 2 × 100 × 40 = 8000.  Stage 1: r = 37.5 MW covers 300 MWs
  // at −1 $/MW, but a negative cost drives r to its cap p = 100 → −100.
  // Stage 2: the zone is out of service, so the provision is not built
  // (before the fix it earned another −100 with no zone to serve).
  auto run = audit_run(
      inertia_json(R"(, "active": [1, 0])", -1.0), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(8000.0 - 100.0));

  CHECK(run->census("InertiaZone", 1).total() > 0);
  CHECK(run->census("InertiaZone", 2).total() == 0);
  CHECK(run->census("InertiaProvision", 1).cols == 1);
  CHECK(run->census("InertiaProvision", 1).rows == 1);
  CHECK(run->census("InertiaProvision", 2).total() == 0);
}

TEST_CASE("Active audit: inertia provision inactive in a stage")  // NOLINT
{
  // The provision is out of service in stage 2: the zone pays the
  // 300 MWs shortage there (300 × 1000) and the provision owns nothing.
  auto run = audit_run(
      inertia_json("", 0.0, R"(, "active": [1, 0])"), 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(8000.0 + (300.0 * 1000.0)));
  CHECK(run->census("InertiaProvision", 1).cols == 1);
  CHECK(run->census("InertiaProvision", 2).total() == 0);
}

TEST_CASE("Active audit: inertia provision on an inactive generator")  // NOLINT
{
  // g1 is out of service in stage 2; g2 (pmax 200, 60 $/MWh, no
  // provision) serves d1 there.  The provision drops out with its
  // generator, so the zone pays the 300 MWs shortage in stage 2.
  constexpr std::string_view json = R"({
  "name": "inertia_gen_inactive",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 100 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 40, "pmax": 200,
      "capacity": 200, "active": [1, 0] },
    { "uid": 2, "name": "g2", "bus": 1, "gcost": 60, "pmax": 200,
      "capacity": 200 } ],
  "inertia_zone_array": [ { "uid": 1, "name": "iz", "requirement": 300,
                            "cost": 1000 } ],
  "inertia_provision_array": [ { "uid": 1, "name": "ip",
    "generator": "g1", "inertia_zones": [1], "provision_factor": 8 } ]
})";
  auto run = audit_run(json, 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(4000.0 + 6000.0 + (300.0 * 1000.0)));
  CHECK(run->census("Generator", 2, Uid {1}).total() == 0);
  CHECK(run->census("InertiaProvision", 2).total() == 0);
}
