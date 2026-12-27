// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_output_range.cpp
 * @brief     `ReserveProvision.output_min` / `output_max`: a unit gives a
 *            reserve only while its output is inside a range (AGC band)
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Case: g1 (1 $/MWh, 100 MW, Commitment.pmin 10 MW) and g2 (10 $/MWh), one
 * bus, hourly blocks, no free disposal (g1 <= load).  Only g1 gives
 * reserve: 1 $/MW; a missing MW costs 100 $.  Every value is computed by
 * hand.
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_reserve_provision.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace reserve_output_range_test
{
namespace
{

/// One provision of g1; @p extra holds the range and the other fields.
[[nodiscard]] std::string provision(int uid,
                                    std::string_view zone,
                                    std::string_view extra)
{
  return std::format(
      R"({{"uid": {}, "name": "p{}", "generator": "g1",
           "reserve_zones": ["{}"]{}}})",
      uid,
      uid,
      zone,
      extra);
}

/// Up offer (100 MW at 1 $/MW) of g1 in zone `up`.
[[nodiscard]] std::string up_offer(std::string_view range, int uid = 1)
{
  return provision(
      uid, "up", std::format(R"(, "urmax": 100, "urcost": 1{})", range));
}

/// Down offer (100 MW at 1 $/MW) of g1 in zone `dn`.
[[nodiscard]] std::string dn_offer(std::string_view range, int uid = 1)
{
  return provision(
      uid, "dn", std::format(R"(, "drmax": 100, "drcost": 1{})", range));
}

struct Case
{
  std::vector<double> loads;  ///< one hourly block each
  std::string provisions;
  double shortage {100};  ///< $/MW of reserve not given
  double requirement {10};  ///< MW, each zone in use
  std::string uc_extra {};  ///< extra commitment members
  bool committed {true};
  std::string model_extra {};
  std::string options_extra {};
  std::string stage_extra {R"(, "chronological": true)"};
  std::string g1_extra {R"(, "capacity": 100)"};
  std::string commitments {};  ///< replaces the commitment of g1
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
  std::string uc = c.commitments;
  if (uc.empty() && c.committed) {
    uc = std::format(
        R"({{"uid": 1, "name": "g1_uc", "generator": "g1", "pmin": 10{}}})",
        c.uc_extra);
  }
  std::string zones;
  if (c.provisions.contains(R"("up")")) {
    zones +=
        std::format(R"({{"uid": 1, "name": "up", "urreq": {}, "urcost": {}}})",
                    c.requirement,
                    c.shortage);
  }
  if (c.provisions.contains(R"("up2")")) {
    zones += std::format(
        R"({}{{"uid": 2, "name": "up2", "urreq": {}, "urcost": {}}})",
        zones.empty() ? "" : ", ",
        c.requirement,
        c.shortage);
  }
  if (c.provisions.contains(R"("dn")")) {
    zones += std::format(
        R"({}{{"uid": 3, "name": "dn", "drreq": {}, "drcost": {}}})",
        zones.empty() ? "" : ", ",
        c.requirement,
        c.shortage);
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
    "name": "reserve_output_range",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[{}]]}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1{}}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 10,
        "capacity": 1000}}],
    "commitment_array": [{}],
    "reserve_zone_array": [{}],
    "reserve_provision_array": [{}]}}
}})",
      c.options_extra,
      c.model_extra,
      blocks,
      c.loads.size(),
      c.stage_extra,
      lmax,
      c.g1_extra,
      uc,
      zones,
      c.provisions);
}

[[nodiscard]] PlanningLP build(const Case& c)
{
  Planning base;
  base.merge(parse_planning_json(make_json(c)));
  return PlanningLP {std::move(base)};
}

/// Values of one provision, one entry per block.
struct ProvisionResult
{
  std::vector<double> up;
  std::vector<double> dn;
  std::vector<std::optional<ColIndex>> range_col;
  std::vector<double> in_range;  ///< -1 when the block has no selector
};

struct Result
{
  double obj {0.0};
  std::vector<double> g1;
  std::vector<ProvisionResult> provisions;
};

[[nodiscard]] Result solve(const Case& c)
{
  auto plp = build(c);
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto value = [&](std::optional<ColIndex> col, double absent)
  { return col ? sol[value_of(*col)] : absent; };
  Result r {
      .obj = li.get_obj_value(),
      .g1 = {},
      .provisions = {},
  };
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& g1 = sys.elements<GeneratorLP>().front();
  for (const auto& block : stage.blocks()) {
    r.g1.push_back(
        value(g1.lookup_generation_col(scenario, stage, block.uid()), 0.0));
  }
  for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
    ProvisionResult p;
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      p.up.push_back(
          value(rp.lookup_up_provision_col(scenario, stage, buid), 0.0));
      p.dn.push_back(
          value(rp.lookup_dn_provision_col(scenario, stage, buid), 0.0));
      const auto z = rp.lookup_in_range_col(scenario, stage, buid);
      p.range_col.push_back(z);
      p.in_range.push_back(value(z, -1.0));
    }
    r.provisions.push_back(std::move(p));
  }
  return r;
}

struct Shape
{
  Index rows {0};
  Index cols {0};
  bool has_range {false};
  bool integer {false};  ///< some column of the LP is integer
};

[[nodiscard]] Shape shape_of(const Case& c)
{
  auto plp = build(c);
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  // The SDDP methods drop the elements that they do not update.
  sys.rebuild_collections_if_needed();
  REQUIRE_FALSE(sys.elements<ReserveProvisionLP>().empty());
  return {
      .rows = li.get_numrows(),
      .cols = li.get_numcols(),
      .has_range = sys.elements<ReserveProvisionLP>()
                       .front()
                       .lookup_in_range_col(
                           scenario, stage, stage.blocks().front().uid())
                       .has_value(),
      .integer = !li.declared_integer_cols().empty(),
  };
}

[[nodiscard]] std::vector<std::string> errors_of(const Case& c)
{
  auto planning = parse_planning_json(make_json(c));
  auto result = validate_planning(planning);
  static_cast<void>(check_bound_consistency(result, planning));
  return result.errors;
}

[[nodiscard]] bool names_error(const std::vector<std::string>& errors,
                               std::string_view text)
{
  return std::ranges::any_of(errors,
                             [&](const auto& e) { return e.contains(text); });
}

}  // namespace
}  // namespace reserve_output_range_test

using reserve_output_range_test::Case;
using reserve_output_range_test::dn_offer;
using reserve_output_range_test::errors_of;
using reserve_output_range_test::names_error;
using reserve_output_range_test::provision;
using reserve_output_range_test::shape_of;
using reserve_output_range_test::solve;
using reserve_output_range_test::up_offer;

TEST_CASE("reserve output range: below, inside, above")  // NOLINT
{
  SUBCASE("below output_min there is no reserve")
  {
    // 25 MW of load: g1 cannot reach 35 MW.  25 + 10 MW missing * 100.
    const auto r = solve(Case {
        .loads = {25},
        .provisions = up_offer(R"(, "output_min": 35)"),
    });
    CHECK(r.obj == doctest::Approx(1025.0));
    CHECK(r.g1[0] == doctest::Approx(25.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(0.0));
    CHECK(r.provisions[0].in_range[0] == doctest::Approx(0.0));
  }
  SUBCASE("the same case without a range gives the reserve")
  {
    const auto r = solve(Case {.loads = {25}, .provisions = up_offer("")});
    CHECK(r.obj == doctest::Approx(35.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(10.0));
    CHECK_FALSE(r.provisions[0].range_col[0].has_value());
  }
  SUBCASE("inside")
  {
    const auto r = solve(Case {
        .loads = {50},
        .provisions = up_offer(R"(, "output_min": 35)"),
    });
    CHECK(r.obj == doctest::Approx(60.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(10.0));
    CHECK(r.provisions[0].in_range[0] == doctest::Approx(1.0));
  }
  SUBCASE("above output_max the unit comes down for the reserve")
  {
    // p + r <= 60: g1 = 50, g2 = 30.  50 + 300 + 10.
    const auto r = solve(Case {
        .loads = {80},
        .provisions = up_offer(R"(, "output_max": 60)"),
    });
    CHECK(r.obj == doctest::Approx(360.0));
    CHECK(r.g1[0] == doctest::Approx(50.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(10.0));
  }
  SUBCASE("outside the range the output is free")
  {
    // A missing MW costs 5 $: g1 stays at 80 MW with no reserve.
    const auto r = solve(Case {
        .loads = {80},
        .provisions = up_offer(R"(, "output_max": 60)"),
        .shortage = 5,
    });
    CHECK(r.obj == doctest::Approx(130.0));
    CHECK(r.g1[0] == doctest::Approx(80.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(0.0));
    CHECK(r.provisions[0].in_range[0] == doctest::Approx(0.0));
  }
}

TEST_CASE("reserve output range: down reserve and both directions")  // NOLINT
{
  SUBCASE("down: p - r_dn >= output_min")
  {
    // g1 = 40 leaves 5 MW above 35.  40 + 5 + 5 * 100.
    const auto r = solve(Case {
        .loads = {40},
        .provisions = dn_offer(R"(, "output_min": 35)"),
    });
    CHECK(r.obj == doctest::Approx(545.0));
    CHECK(r.provisions[0].dn[0] == doctest::Approx(5.0));
  }
  SUBCASE("both: output_min + r_dn <= p <= output_max - r_up")
  {
    // g1 = 50 in [45, 50], g2 = 50.  50 + 500 + 20.
    const std::string range = R"(, "output_min": 35, "output_max": 60)";
    const auto r = solve(Case {
        .loads = {100},
        .provisions = up_offer(range) + ", " + dn_offer(range, 2),
    });
    CHECK(r.obj == doctest::Approx(570.0));
    CHECK(r.g1[0] == doctest::Approx(50.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(10.0));
    CHECK(r.provisions[1].dn[0] == doctest::Approx(10.0));
    // One selector for the two provisions.
    REQUIRE(r.provisions[0].range_col[0].has_value());
    CHECK((r.provisions[0].range_col[0] == r.provisions[1].range_col[0]));
  }
}

TEST_CASE("reserve output range: unit off or without commitment")  // NOLINT
{
  const auto offer = up_offer(R"(, "output_min": 35)");
  SUBCASE("off: no reserve")
  {
    // 50 MW from g2 and 10 MW missing.
    const auto r = solve(Case {
        .loads = {50},
        .provisions = offer,
        .uc_extra = R"(, "fixed_status": 0)",
    });
    CHECK(r.obj == doctest::Approx(1500.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(0.0));
    CHECK(r.provisions[0].in_range[0] == doctest::Approx(0.0));
  }
  SUBCASE("no commitment: the binary of the range is enough")
  {
    const auto r = solve(Case {
        .loads = {25, 50},
        .provisions = offer,
        .committed = false,
    });
    CHECK(r.obj == doctest::Approx(1085.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(0.0));
    CHECK(r.provisions[0].up[1] == doctest::Approx(10.0));
  }
  SUBCASE("commitment periods of two blocks: one binary per block")
  {
    const auto r = solve(Case {
        .loads = {25, 50},
        .provisions = offer,
        .uc_extra = R"(, "commitment_period": 2)",
    });
    CHECK(r.obj == doctest::Approx(1085.0));
    CHECK(r.provisions[0].up[1] == doctest::Approx(10.0));
  }
  SUBCASE("power-based commitment at a constant output")
  {
    const auto r = solve(Case {
        .loads = {50, 50},
        .provisions = offer,
        .uc_extra = R"(, "uc_formulation": "power_based",
                        "initial_status": 1, "initial_power": 50)",
    });
    CHECK(r.obj == doctest::Approx(120.0));
  }
  SUBCASE("a member of a configuration commitment")
  {
    const auto r = solve(Case {
        .loads = {25, 50},
        .provisions = offer,
        .commitments = R"({"uid": 1, "name": "cfg", "pmin": 10,
                           "members": [{"generator": "g1"}]})",
    });
    CHECK(r.obj == doctest::Approx(1085.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(0.0));
  }
}

TEST_CASE("reserve output range: several provisions of one unit")  // NOLINT
{
  const auto up2 = [](std::string_view extra)
  {
    return provision(
        2, "up2", std::format(R"(, "urmax": 100, "urcost": 1{})", extra));
  };
  SUBCASE("different ranges have their own binary")
  {
    // At 30 MW the first service is given (from 20 MW), the second is not
    // (from 35 MW).  30 + 10 + 1000.
    const auto r = solve(Case {
        .loads = {30},
        .provisions = up_offer(R"(, "output_min": 20)") + ", "
            + up2(R"(, "output_min": 35)"),
    });
    CHECK(r.obj == doctest::Approx(1040.0));
    CHECK(r.provisions[0].up[0] == doctest::Approx(10.0));
    CHECK(r.provisions[1].up[0] == doctest::Approx(0.0));
    CHECK((r.provisions[0].range_col[0] != r.provisions[1].range_col[0]));
  }
  SUBCASE("without shared headroom each one has its own limit")
  {
    // p + r <= 60 for each: g1 = 50, g2 = 50.  50 + 500 + 20.
    const auto r = solve(Case {
        .loads = {100},
        .provisions = up_offer(R"(, "output_max": 60)") + ", "
            + up2(R"(, "output_max": 60)"),
    });
    CHECK(r.obj == doctest::Approx(570.0));
  }
  SUBCASE("shared headroom: the sum stays in the range")
  {
    // p + r1 + r2 <= 60: g1 = 40, g2 = 60.  40 + 600 + 20.
    const std::string extra = R"(, "output_max": 60, "shared_headroom": true)";
    const auto r = solve(Case {
        .loads = {100},
        .provisions = up_offer(extra) + ", " + up2(extra),
    });
    CHECK(r.obj == doctest::Approx(660.0));
    CHECK(r.g1[0] == doctest::Approx(40.0));
  }
}

TEST_CASE("reserve output range: provision floor")  // NOLINT
{
  // urmin = 5 holds only in the range: at 25 MW the unit runs without
  // reserve; at 50 MW it gives 5 MW although only 2 MW are required.
  const auto offer = up_offer(R"(, "output_min": 35, "urmin": 5)");
  for (const bool committed : {true, false}) {
    CAPTURE(committed);
    const auto below = solve(Case {
        .loads = {25},
        .provisions = offer,
        .committed = committed,
    });
    CHECK(below.obj == doctest::Approx(1025.0));
    CHECK(below.g1[0] == doctest::Approx(25.0));
    const auto inside = solve(Case {
        .loads = {50},
        .provisions = offer,
        .requirement = 2,
        .committed = committed,
    });
    CHECK(inside.obj == doctest::Approx(55.0));
    CHECK(inside.provisions[0].up[0] == doctest::Approx(5.0));
  }
}

TEST_CASE("reserve output range: with a prohibited zone")  // NOLINT
{
  // Bands [10, 40] and [70, 100], reserve from 35 MW: g1 = 35 gives 5 MW
  // up to 40, g2 = 15.  35 + 150 + 5 + 5 * 100.
  const auto r = solve(Case {
      .loads = {50},
      .provisions = up_offer(R"(, "output_min": 35)"),
      .uc_extra = R"(, "prohibited_zones": [{"lower": 40, "upper": 70}])",
  });
  CHECK(r.obj == doctest::Approx(690.0));
  CHECK(r.g1[0] == doctest::Approx(35.0));
  CHECK(r.provisions[0].up[0] == doctest::Approx(5.0));
}

TEST_CASE("reserve output range: derated unit and schedules")  // NOLINT
{
  // Block 2: pmax 20 MW is below the range, so no reserve and no error.
  // (50 + 10) + (15 + 1000).
  const Case derated {
      .loads = {50, 15},
      .provisions = up_offer(R"(, "output_min": 35)"),
      .g1_extra = R"(, "capacity": 100, "pmax": [[100, 20]])",
  };
  CHECK_FALSE(names_error(errors_of(derated), "output_min"));
  CHECK(solve(derated).obj == doctest::Approx(1075.0));

  // One value per block: 35 MW only in block 1.  (25 + 1000) + (25 + 10).
  const auto r = solve(Case {
      .loads = {25, 25},
      .provisions = up_offer(R"(, "output_min": [[35, 10]])"),
  });
  CHECK(r.obj == doctest::Approx(1060.0));
  CHECK_FALSE(r.provisions[0].range_col[1].has_value());
}

TEST_CASE("reserve output range: covering range leaves the LP alone")  // NOLINT
{
  const auto plain = shape_of(Case {.loads = {50}, .provisions = up_offer("")});
  const auto covering = shape_of(Case {
      .loads = {50},
      .provisions = up_offer(R"(, "output_min": 10, "output_max": 100)"),
  });
  CHECK(covering.rows == plain.rows);
  CHECK(covering.cols == plain.cols);
  CHECK_FALSE(covering.has_range);

  const auto tight = shape_of(Case {
      .loads = {50},
      .provisions = up_offer(R"(, "output_min": 35)"),
  });
  CHECK(tight.has_range);
  CHECK(tight.cols == plain.cols + 1);
  // range_status, range_lower, range_up_provision
  CHECK(tight.rows == plain.rows + 3);
}

TEST_CASE("reserve output range: no binary where it is relaxed")  // NOLINT
{
  // At most 10 MW offered, so r <= 10 z.
  const auto offer =
      provision(1, "up", R"(, "urmax": 10, "urcost": 1, "output_min": 35)");
  // Continuous status: 35 z <= p = 25, r = 50/7.  25 + r + 100 (10 - r).
  constexpr double relaxed_obj = 25.0 + 1000.0 - (99.0 * 50.0 / 7.0);

  SUBCASE("load blocks without commitment")
  {
    const Case c {
        .loads = {25},
        .provisions = offer,
        .committed = false,
        .stage_extra = "",
    };
    CHECK_FALSE(shape_of(c).integer);
    CHECK(shape_of(c).has_range);
    CHECK(solve(c).obj == doctest::Approx(relaxed_obj));
  }
  SUBCASE("load blocks with an integer status")
  {
    // u = 1: 10 + 25 z <= 25, z = 0.6, r = 6.  25 + 6 + 400.
    const auto r = solve(Case {
        .loads = {25},
        .provisions = offer,
        .stage_extra = "",
    });
    CHECK(r.obj == doctest::Approx(431.0));
    CHECK(r.provisions[0].in_range[0] == doctest::Approx(0.6));
  }
  SUBCASE("relaxed commitment")
  {
    const Case c {
        .loads = {25},
        .provisions = offer,
        .uc_extra = R"(, "relax": true)",
    };
    CHECK_FALSE(shape_of(c).integer);
    CHECK(solve(c).obj == doctest::Approx(relaxed_obj));
  }
  SUBCASE("continuous phase (--no-mip)")
  {
    const Case c {
        .loads = {25},
        .provisions = offer,
        .model_extra = R"(, "continuous_phases": "all")",
    };
    CHECK_FALSE(shape_of(c).integer);
    CHECK(shape_of(c).has_range);
  }
  SUBCASE("commitment left out")
  {
    const Case c {
        .loads = {25},
        .provisions = offer,
        .model_extra = R"(, "skip_commitment": true)",
    };
    CHECK_FALSE(shape_of(c).integer);
    CHECK(shape_of(c).has_range);
  }
  SUBCASE("method sddp")
  {
    const Case c {
        .loads = {25},
        .provisions = offer,
        .committed = false,
        .options_extra = R"(, "method": "sddp")",
    };
    CHECK_FALSE(shape_of(c).integer);
    CHECK(shape_of(c).has_range);
  }
}

TEST_CASE("reserve output range: validation")  // NOLINT
{
  const auto errors = [](std::string_view extra)
  { return errors_of(Case {.loads = {50}, .provisions = up_offer(extra)}); };

  CHECK_FALSE(names_error(errors(R"(, "output_min": 35, "output_max": 100)"),
                          "output_m"));
  CHECK(names_error(errors(R"(, "output_min": 60, "output_max": 35)"),
                    "> ReserveProvision.output_max"));
  CHECK(names_error(errors(R"(, "output_min": 120)"), "output_min 120"));
  CHECK(names_error(errors(R"(, "output_min": -5)"), "output_min"));
  CHECK(names_error(errors(R"(, "output_min": 35, "offline": true)"),
                    "offline (cold) reserve"));

  // The range is the output of a generator.
  auto p = parse_planning_json(reserve_output_range_test::make_json(Case {
      .loads = {50},
      .provisions = up_offer(R"(, "output_min": 35)"),
  }));
  auto& rp = p.system.reserve_provision_array.front();
  rp.generator.reset();
  rp.demand = SingleId {Name {"d1"}};
  CHECK(names_error(validate_planning(p).errors, "do not apply to a demand"));
}

TEST_CASE("reserve output range: JSON round trip")  // NOLINT
{
  const auto rp = daw::json::from_json<ReserveProvision>(R"({
    "uid": 7, "name": "csf_u3", "generator": "U3", "reserve_zones": ["csf"],
    "output_min": 35, "output_max": [[180, 190]]})");
  const auto back =
      daw::json::from_json<ReserveProvision>(daw::json::to_json(rp));
  REQUIRE(back.output_min.has_value());
  CHECK(std::get<Real>(back.output_min.value_or(0.0)) == doctest::Approx(35.0));
  const auto grid =
      std::get<std::vector<std::vector<Real>>>(back.output_max.value_or(0.0));
  REQUIRE(grid.size() == 1);
  CHECK(grid[0][1] == doctest::Approx(190.0));
}
