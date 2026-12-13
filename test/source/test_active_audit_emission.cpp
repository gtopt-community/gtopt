// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_emission.cpp
 * @brief     Active-schedule audit: emission zone / source / fuel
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

/// Three one-hour stages, load 50 MW each; dirty unit (10 $/MWh,
/// 1 t/MWh) and clean unit (100 $/MWh).  @p zone is the zone body.
[[nodiscard]] std::string emission_json(std::string_view zone,
                                        std::string_view source_active = "")
{
  return std::format(R"({{
  "name": "emission_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "dirty", "bus": 1, "gcost": 10, "pmax": 100,
      "capacity": 100 }},
    {{ "uid": 2, "name": "clean", "bus": 1, "gcost": 100, "pmax": 100,
      "capacity": 100 }} ],
  "emission_array": [ {{ "uid": 1, "name": "co2" }} ],
  "emission_zone_array": [ {} ],
  "emission_source_array": [ {{ "uid": 1, "name": "dirty_co2",
    "generator": "dirty", "zone": "z", "emission": "co2", "rate": 1.0
    {} }} ]
}})",
                     zone,
                     source_active);
}

}  // namespace

TEST_CASE(  // NOLINT
    "Active audit: emission zone inactive in the window's last stage")
{
  // Horizon window, cap 90 t; the zone is out of service in stage 3.
  // Stages 1-2 are one active run capped at 90 t: 90 MWh dirty + 10 MWh
  // clean = 1900 $.  Stage 3 has no zone: dirty serves 50 MWh = 500 $.
  // Before the fix the cap row (built only at the window's last stage,
  // where the zone is inactive) never existed: 1500 $, 100 t emitted.
  auto run = audit_run(emission_json(R"({ "uid": 1, "name": "z",
      "emission": "co2", "cap": 90, "cap_window": "horizon",
      "active": [1, 1, 0] })"),
                       3,
                       audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(1900.0 + 500.0));
  CHECK(run->census("EmissionZone", 3).total() == 0);
}

TEST_CASE(
    "Active audit: emission zone with an inactive middle stage")  // NOLINT
{
  // Horizon window, cap 40 t, zone out of service in stage 2: each active
  // run (stage 1, stage 3) is capped on its own at 40 t (40 dirty + 10
  // clean = 1400 $); stage 2 has no zone (50 dirty = 500 $).  Before the
  // fix stage 1 was uncapped (500 $): 2400 $.
  auto run = audit_run(emission_json(R"({ "uid": 1, "name": "z",
      "emission": "co2", "cap": 40, "cap_window": "horizon",
      "active": [1, 0, 1] })"),
                       3,
                       audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(1400.0 + 500.0 + 1400.0));
  CHECK(run->census("EmissionZone", 2).total() == 0);
}

TEST_CASE("Active audit: emission source inactive in a stage")  // NOLINT
{
  // Per-stage cap 25 t.  The source is out of service in stage 2, so its
  // emissions are not counted there: dirty 50 MWh = 500 $; stages 1 and
  // 3: 25 dirty + 25 clean = 2750 $ each.
  auto run =
      audit_run(emission_json(R"({ "uid": 1, "name": "z", "emission": "co2",
      "cap": 25 })",
                              R"(, "active": [1, 0, 1])"),
                3,
                audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(2750.0 + 500.0 + 2750.0));
}
