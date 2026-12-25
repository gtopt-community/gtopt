// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_tier_no_early_return.cpp
 * @brief     An unusable startup-tier set must not cut CommitmentLP short
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `CommitmentLP::add_to_lp` used to `return true` from inside the C8-C10
 * tier block when `cold_start_time < hot_start_time`, which skipped every
 * later section: the max/min-starts rows, the fast-start registration and
 * the PAMPL `commitment(...).status/startup/shutdown` variables.  An
 * inverted tier set is valid input (warning + flat-cost fallback,
 * docs/unit-commitment.md 4.5); only the tier rows are skipped.  Helpers
 * are prefixed `cter_` for unity builds.
 */

#include <optional>

#include <doctest/doctest.h>
#include <gtopt/commitment.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

struct CterCase
{
  System system;
  Simulation simulation;
};

/// One bus, 100 MW demand, cheap committed g1 (10 $/MWh, off at t = 0)
/// and expensive free g2 (50 $/MWh), four 1-hour chronological blocks.
[[nodiscard]] auto cter_make_case(OptInt max_starts) -> CterCase
{
  CterCase tc;
  tc.system.name = "cter";
  tc.system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  tc.system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };
  tc.system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .pmax = 100.0,
          .gcost = 10.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {2},
          .name = "g2",
          .bus = Uid {1},
          .pmax = 100.0,
          .gcost = 50.0,
          .capacity = 100.0,
      },
  };
  // Inverted windows: cold_start_time (2) < hot_start_time (6).
  tc.system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "g1_uc",
          .generator = Uid {1},
          .pmin = 20.0,
          .initial_status = 0.0,
          .initial_hours = 1.0,
          .relax = true,
          .hot_start_cost = 10.0,
          .warm_start_cost = 20.0,
          .cold_start_cost = 40.0,
          .hot_start_time = 6.0,
          .cold_start_time = 2.0,
          .max_starts = max_starts,
      },
  };
  tc.simulation.block_array = {
      {
          .uid = Uid {0},
          .duration = 1.0,
      },
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
      {
          .uid = Uid {2},
          .duration = 1.0,
      },
      {
          .uid = Uid {3},
          .duration = 1.0,
      },
  };
  tc.simulation.stage_array = {
      {
          .uid = Uid {0},
          .first_block = 0,
          .count_block = 4,
          .chronological = true,
      },
  };
  tc.simulation.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return tc;
}

struct CterResult
{
  int rows {0};
  double obj {0.0};
  bool status_registered {false};
  bool startup_registered {false};
  bool shutdown_registered {false};
};

[[nodiscard]] auto cter_build(OptInt max_starts) -> CterResult
{
  const auto tc = cter_make_case(max_starts);
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(tc.simulation, options);
  simulation_lp.set_need_ampl_variables(/*v=*/true);
  SystemLP system_lp(tc.system, simulation_lp);

  const auto& sc = system_lp.system_context();
  const auto& scenarios = system_lp.scene().scenarios();
  const auto& stages = system_lp.phase().stages();
  REQUIRE(scenarios.size() == 1);
  REQUIRE(stages.size() == 1);
  REQUIRE(stages[0].blocks().size() == 4);
  const auto sc_uid = scenarios[0].uid();
  const auto st_uid = stages[0].uid();
  const auto bk_uid = stages[0].blocks()[0].uid();
  constexpr auto cls = std::string_view {"commitment"};

  auto&& li = system_lp.linear_interface();
  CterResult res {
      .rows = static_cast<int>(li.get_numrows()),
      .status_registered =
          sc.find_ampl_col(cls, Uid {1}, "status", sc_uid, st_uid, bk_uid)
              .has_value(),
      .startup_registered =
          sc.find_ampl_col(cls, Uid {1}, "startup", sc_uid, st_uid, bk_uid)
              .has_value(),
      .shutdown_registered =
          sc.find_ampl_col(cls, Uid {1}, "shutdown", sc_uid, st_uid, bk_uid)
              .has_value(),
  };
  const auto status = li.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value_or(-1) == 0);
  res.obj = li.get_obj_value();
  return res;
}

}  // namespace

TEST_CASE(
    "CommitmentLP inverted start tiers keep max_starts and PAMPL vars")  // NOLINT
{
  const auto no_cap = cter_build(std::nullopt);
  const auto cap0 = cter_build(0);

  SUBCASE("the max_starts row is emitted after the skipped tier block")
  {
    CHECK(cap0.rows == no_cap.rows + 1);
  }

  SUBCASE("max_starts = 0 is enforced: g1 never starts, g2 serves load")
  {
    // 4 h x 100 MW x 50 $/MWh.
    CHECK(cap0.obj == doctest::Approx(20000.0));
    // Without the cap g1 starts once at the fallback cost (largest tier,
    // 40 $) and serves 4 h x 100 MW x 10 $/MWh.
    CHECK(no_cap.obj == doctest::Approx(4040.0));
  }

  SUBCASE("PAMPL commitment status/startup/shutdown are registered")
  {
    CHECK(no_cap.status_registered);
    CHECK(no_cap.startup_registered);
    CHECK(no_cap.shutdown_registered);
    CHECK(cap0.status_registered);
    CHECK(cap0.startup_registered);
    CHECK(cap0.shutdown_registered);
  }
}
