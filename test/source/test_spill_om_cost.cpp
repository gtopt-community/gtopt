// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_spill_om_cost.cpp
 * @brief     Spill O&M cost of a reservoir's own spill (spill_om_cost.hpp)
 *
 * `model_options.spill_om_cost` [$/hm³] (default 1) / `Reservoir.
 * spill_om_cost`: added, as `c · flow_conversion_rate` $ per (m³/s)·h, to
 * the reservoir's storage drain, the drain of its junction and its spill
 * waterways (`_ver`, `Vert_`, type "spill"); the global value is capped at
 * `0.01 $/MWh × E`; 0 = the old LP.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace
{
namespace spill_om_test
{

constexpr double kFcr = Reservoir::default_flow_conversion_rate;
constexpr double kInflow = 10.0;  // m³/s

/// Blocks of 1 h and 4 h in one stage, one scenario.
Simulation make_simulation()
{
  return Simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 4.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
}

PlanningOptions make_options(std::optional<double> om)
{
  PlanningOptions opts;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.spill_om_cost = om;
  return opts;
}

/// A full reservoir r1 (eini = emax) on junction j1 with a forced inflow:
/// every m³/s of it must leave through the spill paths of the system.
Reservoir full_reservoir()
{
  return Reservoir {
      .uid = Uid {1},
      .name = "r1",
      .junction = Uid {1},
      .capacity = 10.0,
      .emin = 0.0,
      .emax = 10.0,
      .eini = 10.0,
      .efin = 10.0,
      .flow_conversion_rate = kFcr,
  };
}

System base_system()
{
  return System {
      .name = "SpillOm",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j1",
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .junction = Uid {1},
                  .discharge = kInflow,
              },
          },
      .reservoir_array = {full_reservoir()},
  };
}

struct Solved
{
  double obj {};
  std::vector<double> coeffs {};
};

Solved solve(const System& system, std::optional<double> om)
{
  const auto opts = make_options(om);
  const PlanningOptionsLP options(opts);
  const auto simulation = make_simulation();
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(system, sim_lp);
  auto&& lp = sys_lp.linear_interface();
  const auto coeffs = lp.get_obj_coeff();
  Solved out {.coeffs = {coeffs.begin(), coeffs.end()}};
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  out.obj = lp.get_obj_value_raw();
  return out;
}

/// Spilled volume of the fixture [hm³]: inflow × (1 h + 4 h) × fcr.
constexpr double kSpillHm3 = kInflow * 5.0 * kFcr;

}  // namespace spill_om_test
}  // namespace

TEST_CASE("spill_om_cost - resolution and unit conversion")  // NOLINT
{
  SpillOmRef ref;
  CHECK(spill_om_cost_hm3(ref, 1.0) == doctest::Approx(1.0));
  // 1 $/hm³ = 0.0036 $ per (m³/s)·h at the default conversion rate.
  CHECK(spill_om_flow_cost(ref, 1.0) == doctest::Approx(0.0036));
  CHECK(spill_om_flow_cost(ref, 1.0) == doctest::Approx(1e-6 * 3600.0));

  SUBCASE("cap binds only below the global value")
  {
    ref.cap = 0.5;
    CHECK(spill_om_cost_hm3(ref, 1.0) == doctest::Approx(0.5));
    ref.cap = 5.0;
    CHECK(spill_om_cost_hm3(ref, 1.0) == doctest::Approx(1.0));
  }
  SUBCASE("cap 0 = no plant downstream = plain global value")
  {
    ref.cap = 0.0;
    CHECK(spill_om_cost_hm3(ref, 1.0) == doctest::Approx(1.0));
  }
  SUBCASE("element value overrides, never capped, 0 disables")
  {
    ref.cap = 0.01;
    ref.element_cost = 3.0;
    CHECK(spill_om_cost_hm3(ref, 1.0) == doctest::Approx(3.0));
    CHECK(spill_om_cost_hm3(ref, 0.0) == doctest::Approx(3.0));
    ref.element_cost = 0.0;
    CHECK(spill_om_cost_hm3(ref, 1.0) == 0.0);
  }
  SUBCASE("global 0 disables")
  {
    CHECK(spill_om_cost_hm3(ref, 0.0) == 0.0);
    CHECK(spill_om_flow_cost(ref, 0.0) == 0.0);
  }
  SUBCASE("physical hm³: flow_conversion_rate plays no role")
  {
    Reservoir rsv;
    rsv.flow_conversion_rate = 1.0 / 24.0;
    CHECK(spill_om_flow_cost(SpillOmRef::from(rsv), 2.0)
          == doctest::Approx(0.0072));
  }
}

TEST_CASE(  // NOLINT
    "spill_om_cost - same physical reservoir, hm³ vs (m³/s)·day units")
{
  // One plant downstream with chain E_chain [MW/(m³/s)]; the reservoir is
  // described once in hm³ (fcr 0.0036) and once in (m³/s)·day (fcr 1/24,
  // as CEN PCP).  $ per (m³/s)·h and the cap decision must agree.
  const auto run = [](double fcr, double chain)
  {
    auto sys = daw::json::from_json<System>(std::format(
        R"({{"name": "u",
          "junction_array": [{{"uid": 1, "name": "j1"}}],
          "turbine_array": [{{"uid": 1, "name": "t1", "junction_a": 1,
            "generator": 1, "production_factor": {}}}],
          "reservoir_array": [{{"uid": 1, "name": "r", "junction": 1,
            "flow_conversion_rate": {}}}]}})",
        chain,
        fcr));
    std::ignore = fill_energy_equivalent_factors(sys);
    const auto ref = SpillOmRef::from(sys.reservoir_array.front());
    return std::pair {spill_om_flow_cost(ref, 1.0),
                      summarize_spill_om(sys, 1.0).capped.size()};
  };
  for (const double chain : {0.43, 0.2, 2.0}) {
    CAPTURE(chain);
    const auto hm3 = run(0.0036, chain);
    const auto day = run(1.0 / 24.0, chain);
    CHECK(day.first == doctest::Approx(hm3.first));
    CHECK(day.second == hm3.second);
    // USD/MWh = $/(m³/s)·h / E_chain <= 0.01.
    CHECK(hm3.first / chain <= 0.01 + 1e-12);
  }
  // ANGOSTURA-like 0.43 MW/(m³/s): 0.0084 $/MWh, not capped.
  CHECK(run(1.0 / 24.0, 0.43).first == doctest::Approx(0.0036));
  CHECK(run(1.0 / 24.0, 0.43).second == 0);
  // 0.2 MW/(m³/s) < 0.36: capped at 0.01 $/MWh x 0.2 MW/(m³/s).
  CHECK(run(1.0 / 24.0, 0.2).first == doctest::Approx(0.002));
  CHECK(run(1.0 / 24.0, 0.2).second == 1);
}

TEST_CASE("spill_om_cost - spill waterway names")  // NOLINT
{
  const auto named = [](std::string_view name)
  {
    Waterway ww;
    ww.name = Name {name};
    return is_spill_waterway(ww);
  };
  CHECK(named("COLBUN_ver"));
  CHECK(named("COLBUN_ver_28_29"));
  CHECK(named("ELTORO_VER_37_38"));
  CHECK(named("Vert_PANGUE"));
  CHECK_FALSE(named("COLBUN_gen_28_29"));
  CHECK_FALSE(named("filt_COLBUN_28_31"));
  CHECK_FALSE(named("COLBUN_extrac_0_28_29"));
  CHECK_FALSE(named("river_vertical"));
  Waterway typed;
  typed.name = "gate_1";
  typed.type = "Spill";
  CHECK(is_spill_waterway(typed));
}

TEST_CASE("spill_om_cost - the cap from the energy factor")  // NOLINT
{
  // r_high: chain 2 MW/(m3/s) -> E = 555.6 MWh/hm3, cap 5.56 (not binding)
  // r_low: chain 0.18 -> E = 50, cap 0.5 $/hm3 (binding)
  // r_dry: no plant downstream -> cap 0 (plain global value)
  // r_eef: explicit factor 20 MWh/hm3 -> cap 0.2
  constexpr std::string_view json = R"({
    "name": "cap",
    "junction_array": [
      {"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2"},
      {"uid": 3, "name": "j3"}, {"uid": 4, "name": "j4"}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t1", "junction_a": 1, "generator": 1,
       "production_factor": 2.0},
      {"uid": 2, "name": "t2", "junction_a": 2, "generator": 2,
       "production_factor": 0.18}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "r_high", "junction": 1},
      {"uid": 2, "name": "r_low", "junction": 2},
      {"uid": 3, "name": "r_dry", "junction": 3},
      {"uid": 4, "name": "r_eef", "junction": 4,
       "energy_equivalent_factor": 20.0}
    ]
  })";
  auto sys = daw::json::from_json<System>(json);
  std::ignore = fill_energy_equivalent_factors(sys);
  const auto& rs = sys.reservoir_array;
  CHECK(rs[0].spill_om_cost_cap.value_or(-1.0)
        == doctest::Approx(0.01 * 2.0 / spill_om_test::kFcr));
  CHECK(rs[1].spill_om_cost_cap.value_or(-1.0)
        == doctest::Approx(0.01 * 0.18 / spill_om_test::kFcr));
  CHECK(rs[2].spill_om_cost_cap.value_or(-1.0) == 0.0);
  CHECK(rs[3].spill_om_cost_cap.value_or(-1.0) == doctest::Approx(0.2));
  // The dry reservoir got the fallback factor 1, but no cap from it.
  CHECK(rs[2].energy_equivalent_factor.value_or(0.0) == doctest::Approx(1.0));

  // Idempotent: a second pass does not read the fallback 1 as a factor.
  std::ignore = fill_energy_equivalent_factors(sys);
  CHECK(rs[2].spill_om_cost_cap.value_or(-1.0) == 0.0);

  // Every capped value stays below 0.01 $/MWh of energy equivalent.
  for (const auto& r : rs) {
    const double c = spill_om_cost_hm3(SpillOmRef::from(r), 1.0);
    const double e = r.spill_om_cost_cap.value_or(0.0) / 0.01;
    if (e > 0.0) {
      CHECK(c / e <= 0.01 + 1e-12);
    }
  }
  CHECK(spill_om_cost_hm3(SpillOmRef::from(rs[1]), 1.0)
        == doctest::Approx(0.5));
  CHECK(spill_om_cost_hm3(SpillOmRef::from(rs[2]), 1.0)
        == doctest::Approx(1.0));

  const auto summary = summarize_spill_om(sys, 1.0);
  CHECK(summary.priced == 4);
  REQUIRE(summary.capped.size() == 2);
  CHECK(summary.capped[0].starts_with("r_low"));
  CHECK(summary.capped[1].starts_with("r_eef"));
  REQUIRE(summary.no_energy.size() == 1);
  CHECK(summary.no_energy[0] == "r_dry");
  CHECK(summary.errors.empty());

  sys.reservoir_array[0].spill_om_cost = -1.0;
  CHECK(summarize_spill_om(sys, -2.0).errors.size() == 2);
}

TEST_CASE("spill_om_cost - junction drain of the reservoir")  // NOLINT
{
  using namespace spill_om_test;
  auto system = base_system();
  system.junction_array.front().drain = true;

  CHECK(solve(system, 0.0).obj == doctest::Approx(0.0));
  CHECK(solve(system, 1.0).obj == doctest::Approx(kSpillHm3));
  CHECK(solve(system, 2.5).obj == doctest::Approx(2.5 * kSpillHm3));

  SUBCASE("added on top of drain_cost")
  {
    system.junction_array.front().drain_cost = 2.0;
    const double user = 2.0 * kInflow * 5.0;
    CHECK(solve(system, 0.0).obj == doctest::Approx(user));
    CHECK(solve(system, 1.0).obj == doctest::Approx(user + kSpillHm3));
  }
  SUBCASE("per-reservoir override")
  {
    system.reservoir_array.front().spill_om_cost = 3.0;
    CHECK(solve(system, 1.0).obj == doctest::Approx(3.0 * kSpillHm3));
    CHECK(solve(system, 0.0).obj == doctest::Approx(3.0 * kSpillHm3));
    system.reservoir_array.front().spill_om_cost = 0.0;
    CHECK(solve(system, 1.0).obj == doctest::Approx(0.0));
  }
  SUBCASE("a drain of a junction without reservoir is never charged")
  {
    system.reservoir_array.clear();
    CHECK(solve(system, 1.0).obj == doctest::Approx(0.0));
  }
}

TEST_CASE("spill_om_cost - reservoir storage drain")  // NOLINT
{
  using namespace spill_om_test;
  auto system = base_system();
  system.reservoir_array.front().spillway_cost = 0.0;

  CHECK(solve(system, 0.0).obj == doctest::Approx(0.0));
  CHECK(solve(system, 1.0).obj == doctest::Approx(kSpillHm3));

  SUBCASE("added on top of spillway_cost")
  {
    system.reservoir_array.front().spillway_cost = 2.0;
    const double user = 2.0 * kInflow * 5.0;
    CHECK(solve(system, 1.0).obj == doctest::Approx(user + kSpillHm3));
  }
}

TEST_CASE("spill_om_cost - _ver spill waterway only")  // NOLINT
{
  using namespace spill_om_test;
  auto system = base_system();
  system.junction_array.push_back({
      .uid = Uid {2},
      .name = "ocean",
      .drain = true,
  });
  system.waterway_array = {
      {
          .uid = Uid {1},
          .name = "r1_ver_1_2",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fcost = 2.0,
      },
  };
  const double user = 2.0 * kInflow * 5.0;
  CHECK(solve(system, 0.0).obj == doctest::Approx(user));
  // The ocean drain is no reservoir's junction: only the arc is charged.
  CHECK(solve(system, 1.0).obj == doctest::Approx(user + kSpillHm3));

  SUBCASE("a generation / canal arc is not a spill arc")
  {
    system.waterway_array.front().name = "r1_gen_1_2";
    CHECK(solve(system, 1.0).obj == doctest::Approx(user));
  }
}

TEST_CASE("spill_om_cost - 0 leaves every objective coefficient")  // NOLINT
{
  using namespace spill_om_test;
  // Junction drain + storage drain + _ver arc, all with user costs.
  auto system = base_system();
  system.junction_array.front().drain = true;
  system.junction_array.front().drain_cost = 0.7;
  system.reservoir_array.front().spillway_cost = 0.3;
  system.junction_array.push_back({
      .uid = Uid {2},
      .name = "ocean",
      .drain = true,
  });
  system.waterway_array = {
      {
          .uid = Uid {1},
          .name = "r1_ver",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fcost = 0.5,
      },
  };
  const auto off = solve(system, 0.0);
  const auto on = solve(system, 1.0);
  REQUIRE(off.coeffs.size() == on.coeffs.size());
  // Exactly 6 columns move (3 spill paths x 2 blocks), each by
  // 0.0036 $/(m³/s)·h x block duration; the rest are bit-identical.
  std::size_t moved = 0;
  for (std::size_t i = 0; i < off.coeffs.size(); ++i) {
    if (off.coeffs[i] != on.coeffs[i]) {
      ++moved;
      const double d = on.coeffs[i] - off.coeffs[i];
      const bool one_h = std::abs(d - kFcr) < 1e-12;
      const bool four_h = std::abs(d - (4.0 * kFcr)) < 1e-12;
      CHECK((one_h || four_h));
    }
  }
  CHECK(moved == 6);
  // The option off: the user costs alone, exactly (x duration).
  const auto user_cost = [&](double c)
  {
    return std::ranges::count_if(
        off.coeffs, [&](double v) { return v == c || v == 4.0 * c; });
  };
  CHECK(user_cost(0.7) == 2);
  CHECK(user_cost(0.3) == 2);
  CHECK(user_cost(0.5) == 2);
}

TEST_CASE(  // NOLINT
    "spill_om_cost - the flat 2-stage spill face is no longer degenerate")
{
  // 2 stages x 1 block of 100 h.  r1: emax 100, eini 50; stage-1 inflow
  // 250 m³/s (90 hm³), none in stage 2; a 10 MW load served by the turbine
  // (pf 1, 3.6 hm³ per stage).  Stage 1 must spill at least 36.4 hm³, and
  // the stage-1 end volume V1 can be anything in [3.6, 100]: spilling in
  // stage 1 or keeping the water to the end costs the same — a flat
  // optimal face.  With the spill O&M cost every hm³ spilled costs, so
  // keeping the water (V1 = 100) is the unique optimum.  Shown by capping
  // V1 at 60: free without the cost, +40 hm³ x c with it.
  const auto make = [](double stage1_emax)
  {
    return System {
        .name = "FlatSpill",
        .bus_array =
            {
                {
                    .uid = Uid {1},
                    .name = "b1",
                },
            },
        .demand_array =
            {
                {
                    .uid = Uid {1},
                    .name = "d1",
                    .bus = Uid {1},
                    .capacity = 10.0,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "hydro",
                    .bus = Uid {1},
                    .gcost = 0.0,
                    .capacity = 100.0,
                },
            },
        .junction_array =
            {
                {
                    .uid = Uid {1},
                    .name = "j1",
                },
                {
                    .uid = Uid {2},
                    .name = "sea",
                    .drain = true,
                },
            },
        .waterway_array =
            {
                {
                    .uid = Uid {1},
                    .name = "r1_gen",
                    .junction_a = Uid {1},
                    .junction_b = Uid {2},
                },
            },
        .flow_array =
            {
                {
                    .uid = Uid {1},
                    .name = "inflow",
                    .junction = Uid {1},
                    .discharge =
                        std::vector<std::vector<std::vector<Real>>> {
                            {
                                {250.0},
                                {0.0},
                            },
                        },
                },
            },
        .reservoir_array =
            {
                {
                    .uid = Uid {1},
                    .name = "r1",
                    .junction = Uid {1},
                    .spillway_cost = 0.0,
                    .capacity = 100.0,
                    .emin = 0.0,
                    .emax =
                        std::vector<std::vector<Real>> {
                            {stage1_emax},
                            {100.0},
                        },
                    .eini = 50.0,
                    .flow_conversion_rate =
                        Reservoir::default_flow_conversion_rate,
                },
            },
        .turbine_array =
            {
                {
                    .uid = Uid {1},
                    .name = "t1",
                    .waterway = Uid {1},
                    .generator = Uid {1},
                    .production_factor = 1.0,
                },
            },
    };
  };
  const Simulation simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 100.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 100.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  const auto objective = [&](double stage1_emax, double om)
  {
    PlanningOptions opts;
    opts.model_options.use_single_bus = true;
    opts.model_options.scale_objective = 1.0;
    opts.model_options.demand_fail_cost = 1000.0;
    opts.model_options.spill_om_cost = om;
    const PlanningOptionsLP options(opts);
    SimulationLP sim_lp(simulation, options);
    const auto system = make(stage1_emax);
    SystemLP sys_lp(system, sim_lp);
    auto&& lp = sys_lp.linear_interface();
    const auto result = lp.resolve();
    REQUIRE(result.has_value());
    return lp.get_obj_value_raw();
  };

  // Without the cost: V1 = 60 is as good as V1 = 100 (degenerate).
  CHECK(objective(60.0, 0.0) == doctest::Approx(objective(100.0, 0.0)));
  CHECK(objective(100.0, 0.0) == doctest::Approx(0.0));

  // With it: the spilled total is the minimum, 36.4 hm³, only at V1 = 100;
  // V1 = 60 spills 40 hm³ more.
  constexpr double om = 1.0;
  const double best = objective(100.0, om);
  CHECK(best == doctest::Approx(om * (50.0 + 90.0 - 3.6 - 100.0)));
  CHECK(objective(60.0, om) - best == doctest::Approx(om * 40.0));
}
