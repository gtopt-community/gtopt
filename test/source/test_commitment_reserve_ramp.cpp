// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_reserve_ramp.cpp
 * @brief     `Commitment.reserve_ramp_minutes`: ramp shared with the reserve
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One unit follows the load; the zone asks for more reserve than the ramp
 * can deliver.  With RU = RD = 60 MW/h and tau = 5 min the unit has 5 MW of
 * ramp in tau, and a change of D MW in one hour uses D/12 of it.
 */

#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace reserve_ramp_test
{
namespace
{

struct Case
{
  std::string loads {"100, 130, 130, 100"};
  int nblocks {4};
  std::string uc_extra {};  ///< extra commitment members (leading comma)
  std::string model_extra {};  ///< extra model_options (leading comma)
  double initial_status {1.0};
  double initial_power {100.0};
  double reserve {10.0};  ///< requirement and offer ceiling [MW]
  bool with_reserve {true};
  bool offline {false};
};

[[nodiscard]] std::string make_json(const Case& c)
{
  std::string blocks;
  for (int k = 1; k <= c.nblocks; ++k) {
    blocks +=
        std::format(R"({}{{"uid": {}, "duration": 1}})", k == 1 ? "" : ", ", k);
  }
  const auto reserves = c.with_reserve ? std::format(
                                             R"(,
    "reserve_zone_array": [{{"uid": 1, "name": "z", "urreq": {0},
                             "drreq": {0}, "urcost": 100, "drcost": 100}}],
    "reserve_provision_array": [{{"uid": 1, "name": "r1", "generator": 1,
        "reserve_zones": [1], "urmax": {0}, "drmax": {0},
        "ur_provision_factor": 1, "dr_provision_factor": 1,
        "offline": {1}}}])",
                                             c.reserve,
                                             c.offline)
                                       : std::string {};
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 100000,
                                  "scale_objective": 1 {}}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": {},
                      "chronological": true}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "reserve_ramp",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[{}]]}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10,
                          "capacity": 200}}],
    "commitment_array": [{{"uid": 1, "name": "uc1", "generator": 1,
        "ramp_up": 60, "ramp_down": 60, "initial_status": {},
        "initial_power": {} {}}}] {}}}
}})",
      c.model_extra,
      blocks,
      c.nblocks,
      c.loads,
      c.initial_status,
      c.initial_power,
      c.uc_extra,
      reserves);
}

struct Solved
{
  PlanningLP plp;

  explicit Solved(const Case& c)
      : plp(parse_planning_json(make_json(c)))
  {
    REQUIRE(plp.resolve().has_value());
  }

  [[nodiscard]] auto& sys() { return plp.systems().front().front(); }
  [[nodiscard]] double obj()
  {
    return sys().linear_interface().get_obj_value();
  }
  [[nodiscard]] Index rows() { return sys().linear_interface().get_numrows(); }

  /// Provision per block [MW]; an absent column reads 0.
  [[nodiscard]] std::vector<double> reserve(bool up)
  {
    auto& s = sys();
    const auto& scenario = s.scene().scenarios().front();
    const auto& stage = s.phase().stages().front();
    const auto& prov = s.elements<ReserveProvisionLP>().at(0);
    const auto sol = s.linear_interface().get_col_sol();
    std::vector<double> out;
    for (const auto& b : stage.blocks()) {
      const auto col = up
          ? prov.lookup_up_provision_col(scenario, stage, b.uid())
          : prov.lookup_dn_provision_col(scenario, stage, b.uid());
      out.push_back(col ? sol[*col] : 0.0);
    }
    return out;
  }
};

void check_values(const std::vector<double>& got,
                  const std::vector<double>& want)
{
  REQUIRE(got.size() == want.size());
  for (std::size_t i = 0; i < want.size(); ++i) {
    CAPTURE(i);
    CHECK(got[i] == doctest::Approx(want[i]).epsilon(1e-6));
  }
}

constexpr std::string_view kTau5 = R"(, "reserve_ramp_minutes": 5)";

}  // namespace

TEST_CASE("Commitment reserve_ramp_minutes: off by default")
{
  Solved s {Case {}};
  check_values(s.reserve(/*up=*/true), {10.0, 10.0, 10.0, 10.0});
  check_values(s.reserve(/*up=*/false), {10.0, 10.0, 10.0, 10.0});
  CHECK(s.obj() == doctest::Approx(4600.0));
}

TEST_CASE("Commitment reserve_ramp_minutes: ramp and reserve share the ramp")
{
  Solved s {Case {
      .uc_extra = std::string {kTau5},
  }};
  // 5 MW in 5 min; +30 MW/h uses 2.5 up and frees 2.5 down, -30 the reverse
  check_values(s.reserve(/*up=*/true), {5.0, 2.5, 5.0, 7.5});
  check_values(s.reserve(/*up=*/false), {5.0, 7.5, 5.0, 2.5});
  // energy 10 x 460 MWh + shortage 100 x (20 up + 20 down) MW.h
  CHECK(s.obj() == doctest::Approx(8600.0));
}

TEST_CASE("Commitment reserve_ramp_minutes: a block shorter than tau")
{
  // tau = 90 min > 1 h: the ramp of the block itself, 60 MW, is shared
  Solved s {Case {
      .loads = "100, 130",
      .nblocks = 2,
      .uc_extra = R"(, "reserve_ramp_minutes": 90)",
      .reserve = 100.0,
  }};
  check_values(s.reserve(/*up=*/true), {60.0, 30.0});
}

TEST_CASE("Commitment reserve_ramp_minutes: a starting unit has its ramp")
{
  // Off in block 1 (no load, pmin 20), started to SU = 50 MW in block 2.
  Solved s {Case {
      .loads = "0, 50",
      .nblocks = 2,
      .uc_extra = R"(, "pmin": 20, "startup_ramp": 50,
                      "reserve_ramp_minutes": 5)",
      .initial_status = 0.0,
      .initial_power = 0.0,
  }};
  check_values(s.reserve(/*up=*/true), {0.0, 5.0});
}

TEST_CASE("Commitment reserve_ramp_minutes: nothing changes without reserve")
{
  Solved off {Case {
      .with_reserve = false,
  }};
  Solved on {Case {
      .uc_extra = std::string {kTau5},
      .with_reserve = false,
  }};
  CHECK(on.rows() == off.rows());
  CHECK(on.obj() == doctest::Approx(off.obj()));
}

TEST_CASE("Commitment reserve_ramp_minutes: cold reserve is not limited")
{
  // The unit is off all day; its cold reserve does not come from the ramp.
  const Case base {
      .loads = "0, 0",
      .nblocks = 2,
      .uc_extra = R"(, "pmin": 20)",
      .initial_status = 0.0,
      .initial_power = 0.0,
      .offline = true,
  };
  auto coupled = base;
  coupled.uc_extra += kTau5;
  Solved off {base};
  Solved on {coupled};
  CHECK(on.rows() == off.rows());
  check_values(on.reserve(/*up=*/true), off.reserve(/*up=*/true));
}

TEST_CASE("Commitment reserve_ramp_minutes: power-based ramps")
{
  // Block averages 100 and 115 MW: the boundary power goes 100, 100, 130.
  const Case pb {
      .loads = "100, 115",
      .nblocks = 2,
      .uc_extra = R"(, "uc_formulation": "power_based")",
  };
  auto coupled = pb;
  coupled.uc_extra += kTau5;
  Solved off {pb};
  Solved on {coupled};
  // PB5 alone shares the ramp of the whole hour: 60 - 30 > 10
  check_values(off.reserve(/*up=*/true), {10.0, 10.0});
  check_values(on.reserve(/*up=*/true), {5.0, 2.5});
}

TEST_CASE("Commitment reserve_ramp_minutes: JSON round trip")
{
  const auto planning = parse_planning_json(make_json(Case {
      .uc_extra = std::string {kTau5},
  }));
  const auto& cm = planning.system.commitment_array.front();
  CHECK(cm.reserve_ramp_minutes.value_or(-1.0) == doctest::Approx(5.0));
  const auto back = parse_planning_json(daw::json::to_json(planning));
  CHECK(back.system.commitment_array.front().reserve_ramp_minutes.value_or(-1.0)
        == doctest::Approx(5.0));
}

TEST_CASE("Commitment reserve_ramp_minutes: validation")
{
  const auto validate = [](const Case& c)
  {
    auto planning = parse_planning_json(make_json(c));
    return validate_planning(planning);
  };

  CHECK(validate(Case {
                     .uc_extra = std::string {kTau5},
                 })
            .errors.empty());
  CHECK_FALSE(validate(Case {
                           .uc_extra = R"(, "reserve_ramp_minutes": 0)",
                       })
                  .errors.empty());
  CHECK_FALSE(validate(Case {
                           .uc_extra = R"(, "reserve_ramp_minutes": -5)",
                       })
                  .errors.empty());
  CHECK_FALSE(validate(Case {
                           .uc_extra = std::string {kTau5},
                           .model_extra = R"(, "ramp_formula": "central2")",
                       })
                  .errors.empty());
}

}  // namespace reserve_ramp_test
