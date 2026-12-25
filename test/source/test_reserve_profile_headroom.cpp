// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_profile_headroom.cpp
 * @brief     Up reserve of a profiled generator is bounded by its resource
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The up-reserve headroom row of a provision is `g + r_up ≤ pmax` (or
 * `≤ capainst` for an expandable generator).  A GeneratorProfile bounds
 * the generation by `g ≤ p·C` in a separate row, so before this test the
 * reserve never saw the profile: a PV plant at night (p = 0) sold its
 * whole nameplate as up reserve, the reserve price fell to the PV bid and
 * the thermal unit that really holds the reserve was not called.
 *
 * Now the profile keeps its spillover column for a generator that offers
 * up reserve (`g + s = p·C`) and the provision adds `r_up − s ≤ 0`
 * (`ReserveProvision.uprofile`).
 *
 * Hand-computed values: one 1 h block, probability 1, no discounting,
 * scale_objective 1.  PV: C = 100 MW, gcost 0, up bid 1 $/MW.  Thermal:
 * 200 MW, gcost 50 $/MWh, up bid 30 $/MW.  Demand 50 MW, up requirement
 * 40 MW (shortage 5000 $/MW).
 */

#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// PV + thermal reserve case; @p pv_capacity_json is either a fixed
/// `"capacity": 100` or an expansion offer.
[[nodiscard]] std::string rph_json(double profile,
                                   const std::string& pv_capacity_json)
{
  return R"({
 "options": {"model_options": {"use_single_bus": true,
   "demand_fail_cost": 10000.0, "scale_objective": 1.0}},
 "simulation": {"block_array": [{"uid": 1, "duration": 1}],
   "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
   "scenario_array": [{"uid": 1}]},
 "system": {"name": "rph",
   "bus_array": [{"uid": 1, "name": "b1"}],
   "generator_array": [
     {"uid": 1, "name": "pv", "bus": "b1", "gcost": 0, )"
      + pv_capacity_json + R"(},
     {"uid": 2, "name": "th", "bus": "b1", "pmax": 200, "capacity": 200,
      "gcost": 50}],
   "generator_profile_array": [
     {"uid": 1, "name": "pvp", "generator": "pv", "profile": )"
      + std::to_string(profile) + R"(}],
   "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}],
   "reserve_zone_array": [{"uid": 1, "name": "z", "urreq": 40.0,
     "urcost": 5000.0}],
   "reserve_provision_array": [
     {"uid": 1, "name": "rpv", "generator": "pv", "reserve_zones": ["z"],
      "urmax": 100.0, "urcost": 1.0},
     {"uid": 2, "name": "rth", "generator": "th", "reserve_zones": ["z"],
      "urmax": 200.0, "urcost": 30.0}]
 }})";
}

struct RphRun
{
  PlanningLP plp;
  double obj {0.0};
  double pv_up {0.0};
  double th_up {0.0};
  bool has_profile_row {false};

  explicit RphRun(const std::string& json)
      : plp(test_json::planning_from_json(json))
  {
    auto status = plp.resolve();
    REQUIRE(status.has_value());
    auto& sys = plp.systems().front().front();
    auto& li = sys.linear_interface();
    REQUIRE(li.is_optimal());
    obj = li.get_obj_value();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto sol = li.get_col_sol();
    const auto& provs = sys.template elements<ReserveProvisionLP>();
    REQUIRE(provs.size() == 2);
    const auto buid = make_uid<Block>(1);
    const auto value = [&](const ReserveProvisionLP& rp) -> double
    {
      const auto col = rp.lookup_up_provision_col(scenario, stage, buid);
      return col ? sol[*col] : 0.0;
    };
    pv_up = value(provs[0]);
    th_up = value(provs[1]);
    has_profile_row =
        provs[0].lookup_up_profile_row(scenario, stage, buid).has_value();
  }
};

constexpr double rph_tol = 1e-6;

}  // namespace

TEST_SUITE("reserve_profile_headroom")
{
  TEST_CASE("PV at night (profile 0) offers no up reserve")  // NOLINT
  {
    RphRun run {rph_json(0.0, R"("pmax": 100, "capacity": 100)")};
    CHECK(run.has_profile_row);
    CHECK(run.pv_up == doctest::Approx(0.0).epsilon(rph_tol));
    CHECK(run.th_up == doctest::Approx(40.0).epsilon(rph_tol));
    // Thermal serves 50 MW at 50 $/MWh and holds 40 MW at 30 $/MW.
    CHECK(run.obj == doctest::Approx(50.0 * 50.0 + 40.0 * 30.0));
  }

  TEST_CASE("PV at profile 0.6 shares its 60 MW between energy and reserve")
  {
    // g_pv + r_pv ≤ 60: PV serves the 50 MW demand and holds 10 MW; the
    // thermal unit holds the other 30 MW (10·1 + 30·30 = 910).  Before
    // the fix: g_pv = 50 and r_pv = 40 ≤ 100 − 50 (cost 40).
    RphRun run {rph_json(0.6, R"("pmax": 100, "capacity": 100)")};
    CHECK(run.pv_up == doctest::Approx(10.0).epsilon(rph_tol));
    CHECK(run.th_up == doctest::Approx(30.0).epsilon(rph_tol));
    CHECK(run.obj == doctest::Approx(10.0 * 1.0 + 30.0 * 30.0));
  }

  TEST_CASE("expandable PV at night offers no up reserve")  // NOLINT
  {
    // capainst column (expcap·expmod = 100) with no capacity cost: the
    // headroom row `g + r ≤ capainst` alone let PV sell 40 MW.
    RphRun run {rph_json(0.0, R"("expcap": 100, "expmod": 1)")};
    CHECK(run.has_profile_row);
    CHECK(run.pv_up == doctest::Approx(0.0).epsilon(rph_tol));
    CHECK(run.th_up == doctest::Approx(40.0).epsilon(rph_tol));
    CHECK(run.obj == doctest::Approx(50.0 * 50.0 + 40.0 * 30.0));
  }

  TEST_CASE("a generator without a profile keeps the plain headroom row")
  {
    // The thermal provision gets no `uprofile` row (no profile).
    PlanningLP plp(test_json::planning_from_json(
        rph_json(0.0, R"("pmax": 100, "capacity": 100)")));
    REQUIRE(plp.resolve().has_value());
    auto& sys = plp.systems().front().front();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto& provs = sys.template elements<ReserveProvisionLP>();
    CHECK_FALSE(provs[1]
                    .lookup_up_profile_row(scenario, stage, make_uid<Block>(1))
                    .has_value());
  }
}
