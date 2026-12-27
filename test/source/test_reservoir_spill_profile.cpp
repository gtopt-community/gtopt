// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_spill_profile.cpp
 * @brief     Reservoir spill over the blocks of a stage
 *            (`Reservoir.spill_profile`)
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/volume_right_lp.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace
{

/// Three 1 h blocks; the load (100 MW) is only in the second one.  The
/// reservoir (60 of 100 hm³) turbines at most 10 m³/s through T1; its
/// spill can reach T2 (1 MW per m³/s) through j_down.
struct ProfileCase
{
  std::string stage {};  ///< extra JSON members of the stage
  std::string reservoir {};  ///< extra JSON members of the reservoir
  std::string model {};  ///< extra JSON members of model_options
  std::string junction {};  ///< extra JSON members of the junction j_up
  std::string waterways {};  ///< extra waterway_array entries
};

/// The spill routed to j_down through the reservoir drain.
constexpr auto routed_drain =
    R"(, "spill_junction": 2, "spillway_cost": 0, "spillway_capacity": 200)";

[[nodiscard]] Planning profile_planning(const ProfileCase& c)
{
  return parse_planning_json(std::format(
      R"({{
  "options": {{ "model_options": {{
    "demand_fail_cost": 1000, "use_single_bus": true, "scale_objective": 1{0}
  }} }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }},
      {{ "uid": 2, "duration": 1 }}, {{ "uid": 3, "duration": 1 }} ],
    "stage_array": [
      {{ "uid": 1, "first_block": 0, "count_block": 3{1} }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "spill_profile",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [
      {{ "uid": 1, "name": "d1", "bus": 1, "lmax": [[0, 100, 0]] }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g_up", "bus": 1, "gcost": 0, "capacity": 1000 }},
      {{ "uid": 2, "name": "g_down", "bus": 1, "gcost": 0,
         "capacity": 1000 }},
      {{ "uid": 3, "name": "thermal", "bus": 1, "gcost": 100,
         "capacity": 1000 }} ],
    "junction_array": [
      {{ "uid": 1, "name": "j_up"{2} }},
      {{ "uid": 2, "name": "j_down", "drain": true }},
      {{ "uid": 3, "name": "j_sea", "drain": true }} ],
    "waterway_array": [
      {{ "uid": 1, "name": "ww_up", "junction_a": 1, "junction_b": 2,
         "fmin": 0, "fmax": 10 }},
      {{ "uid": 2, "name": "ww_down", "junction_a": 2, "junction_b": 3,
         "fmin": 0, "fmax": 500 }}{3} ],
    "reservoir_array": [
      {{ "uid": 1, "name": "R", "junction": 1, "capacity": 100,
         "emin": 0, "emax": 100, "eini": 60,
         "fmin": -1000, "fmax": 1000, "flow_conversion_rate": 1.0{4} }} ],
    "turbine_array": [
      {{ "uid": 1, "name": "T1", "waterway": 1, "generator": 1,
         "production_factor": 1.0 }},
      {{ "uid": 2, "name": "T2", "waterway": 2, "generator": 2,
         "production_factor": 1.0 }} ]
  }}
}})",
      c.model,
      c.stage,
      c.junction,
      c.waterways,
      c.reservoir));
}

struct ProfileResult
{
  double obj {0.0};
  Index rows {0};
  std::vector<double> spill {};  ///< [m³/s] per block
};

enum class SpillPath : uint8_t
{
  drain,
  junction,
  waterway,
};

[[nodiscard]] ProfileResult solve_profile(const ProfileCase& c,
                                          SpillPath path = SpillPath::drain)
{
  auto planning = profile_planning(c);
  REQUIRE(validate_planning(planning).errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  auto& li = system_lp.linear_interface();
  const auto status = li.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);

  const auto& s = simulation_lp.scenarios().front();
  const auto& t = simulation_lp.stages().front();
  const BIndexHolder<ColIndex>* cols = nullptr;
  if (path == SpillPath::drain) {
    cols = system_lp.elements<ReservoirLP>().front().find_drain_cols(s, t);
  } else if (path == SpillPath::junction) {
    cols = &system_lp.elements<JunctionLP>().front().drain_cols_at(s, t);
  } else {
    cols = &system_lp.elements<WaterwayLP>().back().flow_cols_at(s, t);
  }
  REQUIRE(cols != nullptr);
  ProfileResult r {.obj = li.get_obj_value(), .rows = li.get_numrows()};
  const auto sol = li.get_col_sol();
  for (const auto& block : t.blocks()) {
    // `lp_reduction`: a closed block has no column.
    const auto it = cols->find(block.uid());
    r.spill.push_back(it != cols->end() ? sol[it->second] : 0.0);
  }
  return r;
}

void check_uniform(const ProfileResult& r, double flow)
{
  for (const auto q : r.spill) {
    CHECK(q == doctest::Approx(flow));
  }
}

}  // namespace

TEST_CASE("Spill profile - default is one flow per non-chronological stage")
{
  // Water: 60 hm³ = 3·spill + T1.  Useful only in block 2: T1 gives 2 MW
  // per m³/s (T1 and T2), the spill 1 MW (T2).  With T1 = 10 in block 2,
  // free: spill 50 there; uniform: 50/3 in every block.
  const auto uniform = solve_profile({.reservoir = routed_drain});
  check_uniform(uniform, 50.0 / 3.0);
  // Thermal = 100 − 20 − 50/3 MWh at 100 USD/MWh (O&M cost < 1 USD).
  CHECK(uniform.obj
        == doctest::Approx(100.0 * (80.0 - (50.0 / 3.0))).epsilon(1e-3));

  const auto free = solve_profile({
      .reservoir = std::format(R"({}, "spill_profile": "free")", routed_drain),
  });
  CHECK(free.spill[1] == doctest::Approx(50.0));
  CHECK(free.spill[0] == doctest::Approx(0.0));
  CHECK(free.obj == doctest::Approx(100.0 * 30.0).epsilon(1e-3));
  CHECK(uniform.rows == free.rows + 2);
}

TEST_CASE("Spill profile - chronological stages are free unless uniform")
{
  const ProfileCase chrono {
      .stage = R"(, "chronological": true)",
      .reservoir = routed_drain,
  };
  CHECK(solve_profile(chrono).spill[1] == doctest::Approx(50.0));

  auto forced = chrono;
  forced.model = R"(, "reservoir_spill_profile": "uniform")";
  check_uniform(solve_profile(forced), 50.0 / 3.0);

  // The element value wins over the planning default.
  forced.reservoir += R"(, "spill_profile": "auto")";
  CHECK(solve_profile(forced).spill[1] == doctest::Approx(50.0));
}

TEST_CASE("Spill profile - one flow only with a state variable")
{
  // The level closes inside the stage: the spill may go to the block that
  // uses it, under every profile.
  std::string cycle;
  SUBCASE("daily_cycle")
  {
    cycle = R"("daily_cycle": true)";
  }
  SUBCASE("cycle_window")
  {
    cycle = R"("use_state_variable": false, "cycle_window": 3)";
  }
  SUBCASE("no state variable, no cycle")
  {
    cycle = R"("use_state_variable": false)";
  }
  CAPTURE(cycle);
  const ProfileCase tank {
      .reservoir = std::format("{}, {}", routed_drain, cycle),
  };
  auto free = tank;
  free.reservoir += R"(, "spill_profile": "free")";
  const auto automatic = solve_profile(tank);
  const auto expected = solve_profile(free);
  CHECK(automatic.rows == expected.rows);
  CHECK(automatic.obj == doctest::Approx(expected.obj));

  auto uniform = tank;
  uniform.reservoir += R"(, "spill_profile": "uniform")";
  CHECK(solve_profile(uniform).rows == expected.rows);

  auto global = tank;
  global.model = R"(, "reservoir_spill_profile": "uniform")";
  CHECK(solve_profile(global).rows == expected.rows);
}

TEST_CASE("Spill profile - no usable volume means a free spill under auto")
{
  // emin = emax: the reservoir passes the inflow of each block on.  With
  // a variable inflow and no other outlet one spill flow is infeasible.
  const auto rows = [](std::string_view band, std::string_view profile)
  {
    auto planning = profile_planning({.reservoir = routed_drain});
    auto& rsv = planning.system.reservoir_array.front();
    rsv.emin = band == "none" ? 1000.0 : 0.0;
    rsv.emax = 1000.0;
    rsv.capacity = 1000.0;
    rsv.spill_profile = std::string {profile};
    const PlanningOptionsLP options {planning.options};
    SimulationLP simulation_lp(planning.simulation, options);
    SystemLP system_lp(planning.system, simulation_lp);
    return system_lp.linear_interface().get_numrows();
  };
  CHECK(rows("none", "auto") == rows("none", "free"));
  CHECK(rows("none", "uniform") == rows("none", "free") + 2);
  CHECK(rows("wide", "auto") == rows("wide", "free") + 2);
}

TEST_CASE("Spill profile - volume needed by one spill flow")
{
  const std::vector<double> hours {
      1.0,
      1.0,
      1.0,
  };
  const auto need = [&](const std::vector<double>& v)
  { return uniform_spill_volume(v, hours); };
  CHECK(need({
            30.0,
            30.0,
            30.0,
        })
        == doctest::Approx(0.0));
  // Full start: 90 m³/s from the first block, 180 below at the end.
  CHECK(need({
            90.0,
            0.0,
            0.0,
        })
        == doctest::Approx(180.0));
  // Empty start: no spill until the last block, 90 above.  Full: 60 below.
  CHECK(need({
            0.0,
            0.0,
            90.0,
        })
        == doctest::Approx(90.0));
  CHECK(uniform_spill_volume({}, {}) == doctest::Approx(0.0));
}

TEST_CASE("Spill profile - a small reservoir with a variable inflow solves")
{
  // 90 hm³ arrive in the first block (or upstream of the reservoir) and
  // the only outlet is the spill: one flow needs 180 hm³ of usable volume.
  const auto solve = [](double emin, std::string_view profile, bool upstream)
  {
    auto planning = profile_planning({.reservoir = routed_drain});
    auto& sys = planning.system;
    auto& rsv = sys.reservoir_array.front();
    rsv.capacity = 300.0;
    rsv.emax = 300.0;
    rsv.emin = emin;
    rsv.eini = 300.0;
    rsv.spill_profile = std::string {profile};
    sys.waterway_array.front().fmax = 0.0;
    if (upstream) {
      sys.junction_array.push_back({
          .uid = Uid {9},
          .name = "j_river",
      });
      sys.waterway_array.push_back({
          .uid = Uid {9},
          .name = "river",
          .junction_a = Uid {9},
          .junction_b = Uid {1},
          .fmin = 0.0,
          .fmax = 1000.0,
      });
    }
    sys.flow_array.push_back({
        .uid = Uid {1},
        .name = "inflow",
        .junction = Uid {upstream ? 9 : 1},
        .discharge =
            STBRealFieldSched {
                std::vector<std::vector<std::vector<double>>> {
                    {
                        {
                            90.0,
                            0.0,
                            0.0,
                        },
                    },
                },
            },
    });
    const PlanningOptionsLP options {planning.options};
    SimulationLP simulation_lp(planning.simulation, options);
    SystemLP system_lp(planning.system, simulation_lp);
    auto& li = system_lp.linear_interface();
    const auto status = li.resolve();
    return std::pair {
        status.has_value() && status.value() == 0,
        li.get_numrows(),
    };
  };
  for (const bool upstream : {false, true}) {
    CAPTURE(upstream);
    // 50 hm³ usable: the uniform spill has no solution, auto is free.
    CHECK_FALSE(solve(250.0, "uniform", upstream).first);
    CHECK(solve(250.0, "auto", upstream).first);
    CHECK(solve(250.0, "auto", upstream).second
          == solve(250.0, "free", upstream).second);
    // 200 hm³ usable: enough, one flow as before.
    CHECK(solve(100.0, "auto", upstream).first);
    CHECK(solve(100.0, "auto", upstream).second
          == solve(100.0, "uniform", upstream).second);
  }
}

TEST_CASE("Spill profile - overflow modes keep the drain per block")
{
  const auto json =
      std::format(R"({}, "spill_mode": "overflow")", routed_drain);
  const auto a = solve_profile({.reservoir = json});
  const auto b =
      solve_profile({.reservoir = json + R"(, "spill_profile": "uniform")"});
  CHECK(a.rows == b.rows);
  CHECK(a.obj == doctest::Approx(b.obj));
}

TEST_CASE("Spill profile - spill waterway and junction drain")
{
  SUBCASE("spill waterway of the reservoir")
  {
    ProfileCase c {
        .waterways = R"(, { "uid": 3, "name": "R_ver_1_2", "junction_a": 1,
          "junction_b": 2, "fmin": 0, "fmax": 200 })",
    };
    check_uniform(solve_profile(c, SpillPath::waterway), 50.0 / 3.0);
    c.model = R"(, "reservoir_spill_profile": "free")";
    CHECK(solve_profile(c, SpillPath::waterway).spill[1]
          == doctest::Approx(50.0));
  }

  SUBCASE("any other waterway is untouched")
  {
    const ProfileCase c {
        .waterways = R"(, { "uid": 3, "name": "canal", "junction_a": 1,
          "junction_b": 2, "fmin": 0, "fmax": 200 })",
    };
    CHECK(solve_profile(c, SpillPath::waterway).spill[1]
          == doctest::Approx(50.0));
  }

  SUBCASE("a closed block is left out, the open ones stay equal")
  {
    const ProfileCase c {
        .waterways = R"(, { "uid": 3, "name": "R_ver", "junction_a": 1,
          "junction_b": 2, "fmin": 0, "fmax": [[0, 200, 200]] })",
    };
    const auto r = solve_profile(c, SpillPath::waterway);
    CHECK(r.spill[0] == doctest::Approx(0.0));
    CHECK(r.spill[1] == doctest::Approx(25.0));
    CHECK(r.spill[2] == doctest::Approx(25.0));
  }

  SUBCASE("an arc with a forced release is not tied")
  {
    ProfileCase c {
        .waterways = R"(, { "uid": 3, "name": "R_ver", "junction_a": 1,
          "junction_b": 2, "fmin": [[5, 0, 0]], "fmax": 200 })",
    };
    const auto r = solve_profile(c, SpillPath::waterway);
    CHECK(r.spill[0] == doctest::Approx(5.0));
    CHECK(r.spill[1] == doctest::Approx(45.0));
  }

  SUBCASE("drain of the reservoir's junction")
  {
    ProfileCase c {.junction = R"(, "drain": true)"};
    const auto uniform = solve_profile(c, SpillPath::junction);
    c.reservoir = R"(, "spill_profile": "free")";
    CHECK(uniform.rows == solve_profile(c, SpillPath::junction).rows + 2);
  }
}

TEST_CASE("Spill profile - unknown name is a validation error")
{
  auto planning =
      profile_planning({.reservoir = R"(, "spill_profile": "sometimes")"});
  CHECK_FALSE(validate_planning(planning).errors.empty());
  planning.system.reservoir_array.front().spill_profile = "uniform";
  CHECK(validate_planning(planning).errors.empty());
  planning.options.model_options.reservoir_spill_profile = "bad";
  CHECK_FALSE(validate_planning(planning).errors.empty());
}

namespace
{

/// Volume caps [hm³] of the three blocks of @p element.
template<typename Element>
[[nodiscard]] std::vector<double> volume_caps(const SystemLP& system_lp,
                                              const SimulationLP& simulation_lp)
{
  const auto& s = simulation_lp.scenarios().front();
  const auto& t = simulation_lp.stages().front();
  const auto& cols = system_lp.elements<Element>().front().energy_cols_at(s, t);
  const auto upper = system_lp.linear_interface().get_col_upp();
  std::vector<double> caps;
  for (const auto& block : t.blocks()) {
    caps.push_back(upper[cols.at(block.uid())]);
  }
  return caps;
}

}  // namespace

TEST_CASE("Storage cap margin - blocks inside the stage pass the cap")
{
  // The small right (2 hm³) takes 0.1 % of its cap, not the whole margin.
  for (const double margin : {0.0, 0.01}) {
    CAPTURE(margin);
    auto planning = profile_planning(ProfileCase {.reservoir = routed_drain});
    if (margin > 0.0) {
      planning.options.model_options.storage_cap_margin = margin;
    }
    planning.system.volume_right_array.push_back({
        .uid = Uid {1},
        .name = "right",
        .emax = 2.0,
        .eini = 2.0,
    });
    REQUIRE(validate_planning(planning).errors.empty());
    const PlanningOptionsLP options {planning.options};
    SimulationLP simulation_lp(planning.simulation, options);
    const SystemLP system_lp(planning.system, simulation_lp);

    const auto lake = volume_caps<ReservoirLP>(system_lp, simulation_lp);
    REQUIRE(lake.size() == 3);
    CHECK(lake[0] == doctest::Approx(100.0 + margin).epsilon(1e-9));
    CHECK(lake[1] == doctest::Approx(100.0 + margin).epsilon(1e-9));
    CHECK(lake[2] == doctest::Approx(100.0).epsilon(1e-9));

    const double right_cap = margin > 0.0 ? 2.002 : 2.0;
    for (const auto cap : volume_caps<VolumeRightLP>(system_lp, simulation_lp))
    {
      CHECK(cap == doctest::Approx(right_cap).epsilon(1e-9));
    }
  }
}

TEST_CASE("Storage cap margin - one water value for a full reservoir")
{
  // Full at the start, one spill flow for the three 1 h blocks.  With the
  // exact cap 0.005 hm³ more must leave in the first block, so the spill
  // runs three times that volume; with the margin it leaves by the end.
  const auto spill_cost = [](double eini, double margin)
  {
    auto planning = profile_planning(ProfileCase {
        .reservoir = R"(, "spillway_cost": 50, "spillway_capacity": 200)",
    });
    auto& lake = planning.system.reservoir_array.front();
    lake.eini = eini;
    planning.system.waterway_array.front().fmax = 0.0;
    planning.options.model_options.storage_cap_margin = margin;
    lake.emax = 100.0;
    lake.capacity = 100.0;
    const PlanningOptionsLP options {planning.options};
    SimulationLP simulation_lp(planning.simulation, options);
    SystemLP system_lp(planning.system, simulation_lp);
    auto& li = system_lp.linear_interface();
    REQUIRE(li.resolve().has_value());
    REQUIRE(li.is_optimal());
    return li.get_obj_value();
  };
  const double exact = spill_cost(100.005, 0.0) - spill_cost(100.0, 0.0);
  const double margin = spill_cost(100.005, 0.01) - spill_cost(100.0, 0.01);
  CHECK(margin > 0.0);
  CHECK(exact == doctest::Approx(3.0 * margin).epsilon(1e-4));
}

TEST_CASE("Storage cap margin - a negative value is a validation error")
{
  auto planning = profile_planning(ProfileCase {});
  planning.options.model_options.storage_cap_margin = -0.01;
  const auto result = validate_planning(planning);
  CHECK(std::ranges::any_of(result.errors,
                            [](const std::string& e)
                            { return e.contains("storage_cap_margin"); }));
}
