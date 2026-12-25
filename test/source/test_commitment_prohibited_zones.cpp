// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_prohibited_zones.cpp
 * @brief     `Commitment.prohibited_zones`: forbidden (rough-running)
 *            operating zones of a committed unit
 * @date      2026-12-21
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A zone (lower, upper) MW is a gap inside [pmin, pmax]: the unit runs at
 * or below `lower` or at or above `upper`, never inside (Lee & Breipohl,
 * IEEE TPWRS 8(1), 1993).  The LP gets one band binary y_k per allowed
 * band and block, Σ_k y_k = u and Σ_k L_k·y_k ≤ p ≤ Σ_k U_k·y_k; the
 * up / down reserve headroom stays inside the selected band.  Integer
 * commitments only (chronological stage, not relaxed, monolithic).
 *
 * Case: g1 (1 $/MWh, 100 MW, Commitment.pmin 10 MW) and g2 (10 $/MWh),
 * one bus, hourly blocks, no free disposal (g1 ≤ load).
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace prohibited_zones_test
{
namespace
{

struct Case
{
  std::vector<double> loads;  ///< one hourly block each
  std::string zones {R"([{"lower": 30, "upper": 70}])"};
  std::string uc_extra {};  ///< extra commitment members
  std::string model_extra {};  ///< extra model_options members
  std::string options_extra {};  ///< extra top-level options members
  std::string stage_extra {R"(, "chronological": true)"};
  std::string system_extra {};  ///< extra system arrays
};

[[nodiscard]] std::string make_json(const Case& c)
{
  std::string blocks;
  std::string lmax;
  for (std::size_t k = 0; k < c.loads.size(); ++k) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", k == 0 ? "" : ", ", k + 1);
    lmax += std::format("{}{}", k == 0 ? "" : ", ", c.loads[k]);
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0{},
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1{}}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": {}{}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "uc_prohibited_zones",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[{}]]}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1, "capacity": 100}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 10,
        "capacity": 1000}}],
    "commitment_array": [{{"uid": 1, "name": "g1_uc", "generator": "g1",
                           "pmin": 10, "prohibited_zones": {}{}}}]{}}}
}})",
      c.options_extra,
      c.model_extra,
      blocks,
      c.loads.size(),
      c.stage_extra,
      lmax,
      c.zones,
      c.uc_extra,
      c.system_extra);
}

struct Result
{
  double obj {0.0};
  std::vector<double> g1;  ///< g1 dispatch per block
  std::vector<double> u;  ///< g1 status per block
  std::vector<bool> zone_rows;  ///< zone envelope rows present per block
  std::vector<double> up_reserve;  ///< g1 up provision per block
  std::vector<double> dn_reserve;  ///< g1 down provision per block
};

/// Zone-row presence per block, without solving.  Empty when the system
/// holds no commitment at all (method sddp drops them).
[[nodiscard]] std::vector<bool> zone_rows_of(PlanningLP& plp)
{
  std::vector<bool> rows;
  for (auto& phase_systems : plp.systems()) {
    for (auto& sys : phase_systems) {
      const auto& ucs = sys.elements<CommitmentLP>();
      if (ucs.empty()) {
        continue;
      }
      const auto& scenario = sys.scene().scenarios().front();
      const auto& uc = ucs.front();
      for (const auto& stage : sys.phase().stages()) {
        for (const auto& block : stage.blocks()) {
          const auto up =
              uc.lookup_zone_upper_row(scenario, stage, block.uid());
          const auto lo =
              uc.lookup_zone_lower_row(scenario, stage, block.uid());
          rows.push_back(up.has_value() && lo.has_value());
        }
      }
    }
  }
  return rows;
}

[[nodiscard]] Result solve(const Case& c)
{
  Planning base;
  base.merge(parse_planning_json(make_json(c)));
  PlanningLP plp(std::move(base));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  Result r;
  r.zone_rows = zone_rows_of(plp);
  for (auto& phase_systems : plp.systems()) {
    for (auto& sys : phase_systems) {
      auto& li = sys.linear_interface();
      r.obj += li.get_obj_value();
      const auto sol = li.get_col_sol();
      const auto& scenario = sys.scene().scenarios().front();
      const auto& uc = sys.elements<CommitmentLP>().front();
      const auto& g1 = sys.elements<GeneratorLP>().front();
      const auto* rprov = sys.elements<ReserveProvisionLP>().empty()
          ? nullptr
          : &sys.elements<ReserveProvisionLP>().front();
      for (const auto& stage : sys.phase().stages()) {
        for (const auto& block : stage.blocks()) {
          const auto buid = block.uid();
          const auto gcol = g1.lookup_generation_col(scenario, stage, buid);
          r.g1.push_back(gcol ? sol[value_of(*gcol)] : 0.0);
          const auto ucol = uc.lookup_status_col(scenario, stage, buid);
          r.u.push_back(ucol ? sol[value_of(*ucol)] : 0.0);
          if (rprov != nullptr) {
            const auto ucl =
                rprov->lookup_up_provision_col(scenario, stage, buid);
            r.up_reserve.push_back(ucl ? sol[value_of(*ucl)] : 0.0);
            const auto dcl =
                rprov->lookup_dn_provision_col(scenario, stage, buid);
            r.dn_reserve.push_back(dcl ? sol[value_of(*dcl)] : 0.0);
          }
        }
      }
    }
  }
  return r;
}

/// True when @p p lies strictly inside zone (lo, hi).
[[nodiscard]] bool inside(double p, double lo, double hi)
{
  constexpr double tol = 1e-6;
  return p > lo + tol && p < hi - tol;
}

}  // namespace
}  // namespace prohibited_zones_test

using prohibited_zones_test::Case;
using prohibited_zones_test::inside;
using prohibited_zones_test::solve;

TEST_CASE("allowed_operating_bands: zones split [pmin, pmax]")  // NOLINT
{
  const auto band_eq = [](const OperatingBand& b, double lo, double hi)
  { return b.lower == doctest::Approx(lo) && b.upper == doctest::Approx(hi); };

  SUBCASE("one interior zone gives two bands")
  {
    const std::vector<ProhibitedZone> z {{.lower = 30, .upper = 70}};
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 2);
    CHECK(band_eq(b[0], 10, 30));
    CHECK(band_eq(b[1], 70, 100));
  }
  SUBCASE("unsorted zones, three bands")
  {
    const std::vector<ProhibitedZone> z {
        {.lower = 50, .upper = 70},
        {.lower = 20, .upper = 30},
    };
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 3);
    CHECK(band_eq(b[0], 10, 20));
    CHECK(band_eq(b[1], 30, 50));
    CHECK(band_eq(b[2], 70, 100));
  }
  SUBCASE("a zone covering pmin raises the minimum")
  {
    const std::vector<ProhibitedZone> z {{.lower = 5, .upper = 30}};
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 1);
    CHECK(band_eq(b[0], 30, 100));
  }
  SUBCASE("a zone covering pmax lowers the maximum")
  {
    const std::vector<ProhibitedZone> z {{.lower = 80, .upper = 120}};
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 1);
    CHECK(band_eq(b[0], 10, 80));
  }
  SUBCASE("zones outside the range are inert")
  {
    const std::vector<ProhibitedZone> z {
        {.lower = 2, .upper = 5},
        {.lower = 110, .upper = 130},
    };
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 1);
    CHECK(band_eq(b[0], 10, 100));
  }
  SUBCASE("a zone touching pmin drops the zero-width band")
  {
    const std::vector<ProhibitedZone> z {{.lower = 10, .upper = 40}};
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 1);
    CHECK(band_eq(b[0], 40, 100));
  }
  SUBCASE("overlapping zones merge")
  {
    const std::vector<ProhibitedZone> z {
        {.lower = 30, .upper = 60},
        {.lower = 50, .upper = 70},
    };
    const auto b = allowed_operating_bands(10, 100, z);
    REQUIRE(b.size() == 2);
    CHECK(band_eq(b[0], 10, 30));
    CHECK(band_eq(b[1], 70, 100));
  }
  SUBCASE("zones covering the whole range leave no band")
  {
    const std::vector<ProhibitedZone> z {{.lower = 0, .upper = 200}};
    CHECK(allowed_operating_bands(10, 100, z).empty());
  }
  SUBCASE("PLEXOS Pangue U1: MSL 18.4 MW, zone 21 + 59 MW")
  {
    const std::vector<ProhibitedZone> z {{.lower = 21, .upper = 80}};
    const auto b = allowed_operating_bands(18.4063, 224.9672, z);
    REQUIRE(b.size() == 2);
    CHECK(band_eq(b[0], 18.4063, 21));
    CHECK(band_eq(b[1], 80, 224.9672));
  }
}

TEST_CASE("prohibited zones: the optimum avoids the zone")  // NOLINT
{
  // Unconstrained g1 would follow the load.  Zone (30, 70):
  //  - 50 MW: g1 = 30 (lower edge), g2 = 20 (70 would oversupply);
  //  - 80 MW: upper band, g1 = 80;  20 MW: lower band, g1 = 20;
  //  - 70 MW: the upper edge itself is allowed.
  const auto r = solve(Case {.loads = {50, 80, 20, 70}});
  REQUIRE(r.g1.size() == 4);
  CHECK(r.g1[0] == doctest::Approx(30.0));
  CHECK(r.g1[1] == doctest::Approx(80.0));
  CHECK(r.g1[2] == doctest::Approx(20.0));
  CHECK(r.g1[3] == doctest::Approx(70.0));
  for (const double g : r.g1) {
    CHECK_FALSE(inside(g, 30, 70));
  }
  // 30·1 + 20·10 + 80 + 20 + 70
  CHECK(r.obj == doctest::Approx(400.0));
  for (const bool z : r.zone_rows) {
    CHECK(z);
  }
}

TEST_CASE("prohibited zones: without zones the unit runs inside")  // NOLINT
{
  // Same case, empty list: g1 = 50 at the 50 MW hour.
  const auto r = solve(Case {.loads = {50, 80}, .zones = "[]"});
  CHECK(r.g1[0] == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx(130.0));
  for (const bool z : r.zone_rows) {
    CHECK_FALSE(z);
  }
}

TEST_CASE("prohibited zones: u = 0 forces g = 0")  // NOLINT
{
  // fixed_status 0 pins u = 0: Σ y_k = 0, so every band envelope is 0.
  const auto r = solve(Case {
      .loads = {50, 80},
      .uc_extra = R"(, "fixed_status": 0)",
  });
  for (std::size_t i = 0; i < r.g1.size(); ++i) {
    CAPTURE(i);
    CHECK(r.u[i] == doctest::Approx(0.0));
    CHECK(r.g1[i] == doctest::Approx(0.0));
    CHECK(r.zone_rows[i]);
  }
  CHECK(r.obj == doctest::Approx(1300.0));  // all from g2
}

TEST_CASE("prohibited zones: several zones")  // NOLINT
{
  // Zones (20, 30) and (50, 70): bands [10, 20], [30, 50], [70, 100].
  const auto r = solve(Case {
      .loads = {40, 60, 25, 85},
      .zones = R"([{"lower": 50, "upper": 70}, {"lower": 20, "upper": 30}])",
  });
  REQUIRE(r.g1.size() == 4);
  CHECK(r.g1[0] == doctest::Approx(40.0));
  CHECK(r.g1[1] == doctest::Approx(50.0));
  CHECK(r.g1[2] == doctest::Approx(20.0));
  CHECK(r.g1[3] == doctest::Approx(85.0));
  for (const double g : r.g1) {
    CHECK_FALSE(inside(g, 20, 30));
    CHECK_FALSE(inside(g, 50, 70));
  }
}

TEST_CASE("prohibited zones: one narrowed band on u")  // NOLINT
{
  // Zone (5, 30) covers pmin = 10: one band [30, 100] selected by u
  // itself.  At 20 MW the unit cannot run (30 would oversupply): off.
  const auto r = solve(Case {
      .loads = {20, 50},
      .zones = R"([{"lower": 5, "upper": 30}])",
  });
  CHECK(r.u[0] == doctest::Approx(0.0));
  CHECK(r.g1[0] == doctest::Approx(0.0));
  CHECK(r.g1[1] == doctest::Approx(50.0));
  CHECK(r.zone_rows[0]);
}

TEST_CASE(
    "prohibited zones: zones outside [pmin, pmax] emit nothing")  // NOLINT
{
  const auto r = solve(Case {
      .loads = {50},
      .zones = R"([{"lower": 2, "upper": 5}, {"lower": 120, "upper": 150}])",
  });
  CHECK(r.g1[0] == doctest::Approx(50.0));
  CHECK_FALSE(r.zone_rows[0]);
}

TEST_CASE("prohibited zones: up reserve stays inside the band")  // NOLINT
{
  // 25 MW load, 10 MW up requirement only g1 offers (shortage 1000 $/MW).
  // The provision bids 1 $/MW, so offering more than required is not a tie.
  // Without the zone: g1 = 25, r_up = 10 (25 + 10 ≤ 100).  With zone
  // (30, 70) g1 is in the lower band and g1 + r_up ≤ 30: g1 = 20,
  // g2 = 5, r_up = 10 (cost 80) beats g1 = 25 with 5 MW short (5030).
  const std::string reserve = R"(,
    "reserve_zone_array": [{"uid": 1, "name": "rz", "urreq": 10,
                            "urcost": 1000}],
    "reserve_provision_array": [{"uid": 1, "name": "g1_up",
      "generator": "g1", "reserve_zones": ["rz"], "urmax": 100, "urcost": 1,
      "ur_provision_factor": 1}])";
  const auto with = solve(Case {.loads = {25}, .system_extra = reserve});
  CHECK(with.g1[0] == doctest::Approx(20.0));
  CHECK(with.up_reserve[0] == doctest::Approx(10.0));
  CHECK(with.g1[0] + with.up_reserve[0] <= doctest::Approx(30.0));
  CHECK(with.obj == doctest::Approx(80.0));

  const auto without = solve(Case {
      .loads = {25},
      .model_extra = R"(, "use_prohibited_zones": false)",
      .system_extra = reserve,
  });
  CHECK(without.g1[0] == doctest::Approx(25.0));
  CHECK(without.up_reserve[0] == doctest::Approx(10.0));
  CHECK(without.obj == doctest::Approx(35.0));
}

TEST_CASE("prohibited zones: down reserve stays inside the band")  // NOLINT
{
  // 75 MW load, 10 MW down requirement only g1 offers.  Upper band
  // [70, 100]: g1 − r_dn ≥ 70 with g1 ≤ 75 gives r_dn ≤ 5 (5 MW short,
  // 75 + 5 + 5000).  Lower band [10, 30]: g1 = 30, r_dn = 10, g2 = 45
  // (30 + 10 + 450 = 490) wins.  The 1 $/MW bid avoids a tie above 10 MW.
  const std::string reserve = R"(,
    "reserve_zone_array": [{"uid": 1, "name": "rz", "drreq": 10,
                            "drcost": 1000}],
    "reserve_provision_array": [{"uid": 1, "name": "g1_dn",
      "generator": "g1", "reserve_zones": ["rz"], "drmax": 100, "drcost": 1,
      "dr_provision_factor": 1}])";
  const auto r = solve(Case {.loads = {75}, .system_extra = reserve});
  CHECK(r.g1[0] == doctest::Approx(30.0));
  CHECK(r.dn_reserve[0] == doctest::Approx(10.0));
  CHECK(r.obj == doctest::Approx(490.0));
}

TEST_CASE("prohibited zones: use_prohibited_zones = false")  // NOLINT
{
  // The old behaviour stays reachable: no band rows, g1 = 50.
  const auto r = solve(Case {
      .loads = {50, 80},
      .model_extra = R"(, "use_prohibited_zones": false)",
  });
  CHECK(r.g1[0] == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx(130.0));
  for (const bool z : r.zone_rows) {
    CHECK_FALSE(z);
  }
}

TEST_CASE("prohibited zones: not emitted on relaxed or SDDP stages")  // NOLINT
{
  const auto rows_of = [](const Case& c)
  {
    Planning base;
    base.merge(parse_planning_json(prohibited_zones_test::make_json(c)));
    PlanningLP plp(std::move(base));
    return prohibited_zones_test::zone_rows_of(plp);
  };
  const auto none = [](const std::vector<bool>& rows)
  {
    REQUIRE_FALSE(rows.empty());
    for (const bool z : rows) {
      CHECK_FALSE(z);
    }
  };

  SUBCASE("integer reference: rows emitted")
  {
    for (const bool z : rows_of(Case {.loads = {50, 80}})) {
      CHECK(z);
    }
  }
  SUBCASE("Commitment.relax")
  {
    none(rows_of(Case {.loads = {50, 80}, .uc_extra = R"(, "relax": true)"}));
  }
  SUBCASE("continuous phase (--no-mip)")
  {
    none(rows_of(Case {
        .loads = {50, 80},
        .model_extra = R"(, "continuous_phases": "all")",
    }));
  }
  SUBCASE("non-chronological stage")
  {
    none(rows_of(Case {.loads = {50, 80}, .stage_extra = ""}));
  }
  SUBCASE("method sddp")
  {
    // SDDP keeps no commitment in the LP, so there is nothing to list.
    for (const bool z : rows_of(Case {
             .loads = {50, 80},
             .options_extra = R"(, "method": "sddp")",
         }))
    {
      CHECK_FALSE(z);
    }
  }
  SUBCASE("relaxed solve keeps [pmin, pmax]")
  {
    const auto r =
        solve(Case {.loads = {50}, .uc_extra = R"(, "relax": true)"});
    CHECK(r.g1[0] == doctest::Approx(50.0));
  }
}

TEST_CASE("prohibited zones: JSON round trip")  // NOLINT
{
  const auto cm = daw::json::from_json<Commitment>(R"({
    "uid": 7, "name": "pangue_u1", "generator": "PANGUE_U1",
    "prohibited_zones": [{"lower": 21, "upper": 80},
                         {"lower": 150.5, "upper": 160}]})");
  REQUIRE(cm.prohibited_zones.size() == 2);
  CHECK(cm.prohibited_zones[0].lower == doctest::Approx(21.0));
  CHECK(cm.prohibited_zones[0].upper == doctest::Approx(80.0));
  CHECK(cm.prohibited_zones[1].lower == doctest::Approx(150.5));
  const auto back = daw::json::from_json<Commitment>(daw::json::to_json(cm));
  REQUIRE(back.prohibited_zones.size() == 2);
  CHECK(back.prohibited_zones[1].upper == doctest::Approx(160.0));

  const auto plain = daw::json::from_json<Commitment>(
      R"({"uid": 1, "name": "u", "generator": "g"})");
  CHECK(plain.prohibited_zones.empty());

  const auto opts = parse_planning_json(prohibited_zones_test::make_json(Case {
      .loads = {1}, .model_extra = R"(, "use_prohibited_zones": false)"}));
  CHECK_FALSE(opts.options.model_options.use_prohibited_zones.value_or(true));
}

TEST_CASE("prohibited zones: validation")  // NOLINT
{
  const auto errors_of = [](std::string_view zones, std::string_view target)
  {
    auto p = parse_planning_json(prohibited_zones_test::make_json(Case {
        .loads = {50},
        .zones = std::string {zones},
    }));
    if (!target.empty()) {
      auto& cm = p.system.commitment_array.front();
      cm.generator = SingleId {unknown_uid};
      cm.demand = SingleId {Name {target}};
    }
    return validate_planning(p).errors;
  };
  const auto has = [](const std::vector<std::string>& errs)
  {
    return std::ranges::any_of(
        errs, [](const auto& e) { return e.contains("prohibited"); });
  };
  CHECK_FALSE(has(errors_of(R"([{"lower": 30, "upper": 70}])", "")));
  CHECK(has(errors_of(R"([{"lower": 70, "upper": 30}])", "")));
  CHECK(has(errors_of(R"([{"lower": -5, "upper": 30}])", "")));
  CHECK(has(errors_of(R"([{"lower": 30, "upper": 70}])", "d1")));
}
