// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// VolumeRight.ecost is charged ONCE per stage on the stage-end stock
// (`ecost_mode = per_stage`, the VolumeRight default), as PLP charges the
// Maule Invernada economy cost: `FO(vmdeif) = FVol · EconInvernCosto`
// (genpdmaule.f:529), one stage-final volume column per stage.  The legacy
// charge on every block's volume (N times per N-block stage) stays
// reachable with `ecost_mode = per_block`.
//
// Fixture: 1 stage of 3 blocks (1 h, 2 h, 3 h), a volume right frozen at
// 4 hm³ (eini = emax = 4 hm³, fmax = 0), ecost 100 $/hm³, a 10 MW demand
// served at 10 $/MWh (600 $).

#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/json/json_volume_right.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/volume_right_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kStock = 4.0;  // hm³
constexpr double kEcost = 100.0;  // $/hm³
constexpr double kEnergyCost = 10.0 * 6.0 * 10.0;  // 600 $

/// One stage of 3 blocks (1 h, 2 h, 3 h), discount @p discount and
/// @p n_scen equiprobable scenarios.
Simulation make_three_block_simulation(double discount, int n_scen)
{
  Simulation sim {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 2.0,
              },
              {
                  .uid = Uid {3},
                  .duration = 3.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 3,
                  .discount_factor = discount,
              },
          },
  };
  for (int s = 1; s <= n_scen; ++s) {
    sim.scenario_array.push_back({
        .uid = Uid {s},
        .probability_factor = 1.0 / n_scen,
    });
  }
  return sim;
}

std::string system_json(std::string_view ecost_mode)
{
  const auto mode_field = ecost_mode.empty()
      ? std::string {}
      : std::format(R"(,"ecost_mode":"{}")", ecost_mode);
  return std::format(R"({{
   "name":"vr_ecost","bus_array":[{{"uid":1,"name":"b1"}}],
   "demand_array":[{{"uid":1,"name":"d1","bus":1,"capacity":10}}],
   "generator_array":[{{"uid":1,"name":"g1","bus":1,"gcost":10,
     "capacity":20}}],
   "volume_right_array":[{{"uid":1,"name":"vr","purpose":"economy",
     "emin":0,"emax":{0},"eini":{0},"fmax":0,"ecost":{1}{2}}}]}})",
                     kStock,
                     kEcost,
                     mode_field);
}

struct EcostRun
{
  double obj {std::numeric_limits<double>::quiet_NaN()};
  int costed_blocks {0};  ///< energy columns with a nonzero obj coeff
  bool last_block_costed {false};
};

/// Solve the fixture; count the VolumeRight energy columns (scenario 1)
/// that carry an objective coefficient.
EcostRun run(std::string_view ecost_mode, double discount, int n_scen)
{
  const auto sys = gtopt::test_json::system_from_json(system_json(ecost_mode));
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  const PlanningOptionsLP options(popts);
  const auto sim = make_three_block_simulation(discount, n_scen);
  SimulationLP simulation_lp(sim, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  EcostRun out;
  if (!result.has_value() || result.value() != 0) {
    return out;
  }
  out.obj = li.get_obj_value();

  const auto& scenario = system_lp.scene().scenarios().front();
  const auto& stage = system_lp.phase().stages().front();
  const auto& vr_lp = system_lp.elements<VolumeRightLP>().front();
  const auto& ecols = vr_lp.energy_cols_at(scenario, stage);
  const auto obj = li.get_obj_coeff();
  const auto last_buid = stage.blocks().back().uid();
  for (const auto& [buid, col] : ecols) {
    if (std::abs(obj[col]) > 0.0) {
      ++out.costed_blocks;
      out.last_block_costed = out.last_block_costed || buid == last_buid;
    }
  }
  return out;
}

}  // namespace

TEST_CASE("VolumeRight ecost_mode JSON round trip")  // NOLINT
{
  const auto sys = gtopt::test_json::system_from_json(system_json("per_block"));
  REQUIRE(sys.volume_right_array.size() == 1);
  CHECK(sys.volume_right_array.front().ecost_mode
        == std::optional {StorageEcostMode::per_block});

  const auto unset = gtopt::test_json::system_from_json(system_json(""));
  CHECK_FALSE(unset.volume_right_array.front().ecost_mode.has_value());

  const auto json = daw::json::to_json(sys.volume_right_array.front());
  CHECK(json.find(R"("ecost_mode":"per_block")") != std::string::npos);

  CHECK_THROWS(std::ignore =
                   gtopt::test_json::system_from_json(system_json("per_hour")));
}

TEST_CASE("VolumeRight ecost is charged once per stage")  // NOLINT
{
  SUBCASE("default (unset) = per_stage: one charge on the end stock")
  {
    const auto r = run("", 1.0, 1);
    // 600 $ + 100 $/hm³ × 4 hm³ = 1000 $ (was 1800 $ before the fix).
    CHECK(r.obj == doctest::Approx(kEnergyCost + (kEcost * kStock)));
    CHECK(r.costed_blocks == 1);
    CHECK(r.last_block_costed);
  }

  SUBCASE("explicit per_stage")
  {
    const auto r = run("per_stage", 1.0, 1);
    CHECK(r.obj == doctest::Approx(1000.0));
    CHECK(r.costed_blocks == 1);
    CHECK(r.last_block_costed);
  }

  SUBCASE("per_block (legacy) charges every block")
  {
    const auto r = run("per_block", 1.0, 1);
    // 600 $ + 3 blocks × 100 $/hm³ × 4 hm³ = 1800 $ (the old value).
    CHECK(r.obj == doctest::Approx(kEnergyCost + (3.0 * kEcost * kStock)));
    CHECK(r.costed_blocks == 3);
  }

  SUBCASE("per_stage is probability- and discount-weighted")
  {
    // Two equiprobable scenarios, discount 0.8: every cost × 0.8.
    const auto r = run("per_stage", 0.8, 2);
    CHECK(r.obj == doctest::Approx(0.8 * (kEnergyCost + (kEcost * kStock))));
    CHECK(r.costed_blocks == 1);
  }

  SUBCASE("per_block is probability- and discount-weighted")
  {
    const auto r = run("per_block", 0.8, 2);
    CHECK(r.obj
          == doctest::Approx(0.8 * (kEnergyCost + (3.0 * kEcost * kStock))));
    CHECK(r.costed_blocks == 3);
  }
}
