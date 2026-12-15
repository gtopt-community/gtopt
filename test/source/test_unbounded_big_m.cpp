// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_unbounded_big_m.cpp
 * @brief     Big-M coefficients read from column bounds must be finite
 *
 * A row such as the Commitment ``gen ≤ Pmax·u`` takes its big-M from the
 * generation column's upper bound.  An unbounded column carries the
 * DblMax sentinel; stamped into a matrix coefficient it overflowed to
 * -inf after scaling (an LP refused to solve) or reached the solver as
 * -1.8e308.  Regression for cases/invest_multi_3b/invest_multi_lp.json:
 * an expandable battery without ``pmax_discharge``.
 */
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/converter.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/inertia_provision.hpp>
#include <gtopt/inertia_zone.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_commitment.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

/// Two 1-h blocks, 10 $/MWh then 100 $/MWh, 50 MW of load in block 2.
/// A lossless battery with 100 MWh of fixed energy and the given power
/// fields (`battery_extra`, a JSON fragment that starts with a comma).
std::string unbounded_bigm_battery_case(std::string_view battery_extra)
{
  return std::string {R"json({
  "options": {
    "model_options": {
      "use_single_bus": true, "scale_objective": 1,
      "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [ {"uid": 1, "duration": 1}, {"uid": 2, "duration": 1} ],
    "stage_array": [ {"uid": 1, "first_block": 0, "count_block": 2} ],
    "scenario_array": [ {"uid": 1, "probability_factor": 1} ]
  },
  "system": {
    "name": "bigm_bat",
    "bus_array": [ {"uid": 1, "name": "b1"} ],
    "demand_array": [ {"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[0, 50]]} ],
    "generator_array": [
      {"uid": 1, "name": "cheap", "bus": "b1", "gcost": [[10, 1000]],
       "capacity": 200},
      {"uid": 2, "name": "dear", "bus": "b1", "gcost": 100, "capacity": 200}
    ],
    "battery_array": [
      {"uid": 1, "name": "bess", "bus": "b1",
       "input_efficiency": 1, "output_efficiency": 1,
       "annual_standing_loss": 0, "emin": 0, "emax": 100, "eini": 0,
       "capacity": 100)json"}
  + std::string {battery_extra} + R"json(}
    ]
  }
})json";
}

double unbounded_bigm_solve_obj(std::string_view json)
{
  auto planning = gtopt::test_json::planning_from_json(json);
  PlanningLP plp(std::move(planning));
  const auto result = plp.resolve();
  REQUIRE(result.has_value());
  return plp.systems().front().front().linear_interface().get_obj_value();
}

/// One 1-h block, one stage.
Simulation unbounded_bigm_simulation()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 1}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

/// One bus, a 50 MW load and a bounded 200 MW unit.
System unbounded_bigm_system()
{
  System system;
  system.name = "unbounded_bigm";
  system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };
  system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 200.0,
      },
  };
  return system;
}

/// Build the LP of @p system and return the LpBuildError it must raise.
LpBuildErrorInfo unbounded_bigm_build_error(const System& system)
{
  const auto simulation = unbounded_bigm_simulation();
  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  try {
    const SystemLP system_lp(system, simulation_lp);
  } catch (const LpBuildError& err) {
    return err.info();
  }
  FAIL("expected an LpBuildError");
  return {};
}

}  // namespace

// ─── 1. expand_batteries: finite pmax from the power axis ──────────────

TEST_CASE("battery_discharge_power_bound reads the power axis")  // NOLINT
{
  SUBCASE("power_capmax wins")
  {
    const Battery b {
        .power_capacity = 10.0,
        .power_expcap = 5.0,
        .power_expmod = 100.0,
        .power_capmax = 80.0,
    };
    CHECK(battery_discharge_power_bound(b).value_or(-1.0)
          == doctest::Approx(80.0));
  }
  SUBCASE("expandable: power_capacity + power_expcap * power_expmod")
  {
    const Battery b {
        .power_capacity = 0.0,
        .power_expcap = 5.0,
        .power_expmod = 100.0,
    };
    CHECK(battery_discharge_power_bound(b).value_or(-1.0)
          == doctest::Approx(500.0));
  }
  SUBCASE("expandable with unset power_capacity: base 0")
  {
    const Battery b {
        .power_expcap = 5.0,
        .power_expmod = 20.0,
    };
    CHECK(battery_discharge_power_bound(b).value_or(-1.0)
          == doctest::Approx(100.0));
  }
  SUBCASE("per-stage vectors: the largest stage ceiling")
  {
    const Battery b {
        .power_capacity = std::vector<Real> {10.0, 30.0},
        .power_expcap = 1.0,
        .power_expmod = std::vector<Real> {100.0, 0.0},
    };
    // stage 1: 10 + 100, stage 2: 30 + 0
    CHECK(battery_discharge_power_bound(b).value_or(-1.0)
          == doctest::Approx(110.0));
  }
  SUBCASE("fixed power_capacity")
  {
    const Battery b {
        .power_capacity = 60.0,
    };
    CHECK(battery_discharge_power_bound(b).value_or(-1.0)
          == doctest::Approx(60.0));
  }
  SUBCASE("no power rating: no bound")
  {
    CHECK_FALSE(battery_discharge_power_bound(Battery {}).has_value());
  }
  SUBCASE("power_expcap without power_expmod is not an expansion")
  {
    const Battery b {
        .power_expcap = 5.0,
    };
    CHECK_FALSE(battery_discharge_power_bound(b).has_value());
  }
  SUBCASE("file-backed field: no bound (values unknown before LP build)")
  {
    const Battery b {
        .power_capacity = 0.0,
        .power_expcap = 5.0,
        .power_expmod = FileSched {"bess_power_expmod"},
    };
    CHECK_FALSE(battery_discharge_power_bound(b).has_value());
  }
  SUBCASE("non-finite value: no bound")
  {
    const Battery b {
        .power_capacity = std::numeric_limits<double>::infinity(),
    };
    CHECK_FALSE(battery_discharge_power_bound(b).has_value());
  }
}

TEST_CASE("expand_batteries derives <bat>_gen pmax from the power axis")
{  // NOLINT
  const auto expand = [](Battery bat) -> System
  {
    System system;
    system.bus_array = {
        {
            .uid = Uid {1},
            .name = "b1",
        },
    };
    bat.uid = Uid {1};
    bat.name = "bess";
    bat.bus = Uid {1};
    system.battery_array = {bat};
    system.expand_batteries();
    return system;
  };
  const auto gen_pmax = [](const System& system) -> std::optional<double>
  {
    REQUIRE(system.generator_array.size() == 1);
    const auto& pmax = system.generator_array.front().pmax;
    if (!pmax) {
      return std::nullopt;
    }
    const auto* v = std::get_if<double>(&*pmax);
    REQUIRE(v != nullptr);
    return *v;
  };

  SUBCASE("unset pmax_discharge, expandable power axis")
  {
    const auto system = expand(Battery {
        .power_capacity = 0.0,
        .power_expcap = 5.0,
        .power_expmod = 100.0,
    });
    CHECK(gen_pmax(system).value_or(-1.0) == doctest::Approx(500.0));
    // Battery commitment is opt-in: a plain battery gets no uc_bess_gen.
    CHECK(system.commitment_array.empty());
  }
  SUBCASE("explicit pmax_discharge is kept")
  {
    const auto system = expand(Battery {
        .pmax_discharge = 40.0,
        .power_capacity = 0.0,
        .power_expcap = 5.0,
        .power_expmod = 100.0,
    });
    CHECK(gen_pmax(system).value_or(-1.0) == doctest::Approx(40.0));
  }
  SUBCASE("no power rating: pmax stays unset (validation reports it)")
  {
    const auto system = expand(Battery {});
    CHECK_FALSE(gen_pmax(system).has_value());
  }
}

TEST_CASE(  // NOLINT
    "expandable battery without pmax_discharge builds and solves")
{
  // invest_multi_lp shape: power axis expandable, no pmax_discharge.
  // Before the fix the uc_bess_gen gen_upper row carried -DblMax·u and
  // the LP was refused (-inf after scaling).
  constexpr std::string_view power_axis =
      R"(, "power_capacity": 0, "power_expcap": 10, "power_expmod": 20,
          "power_annual_capcost": 1000)";
  const double obj =
      unbounded_bigm_solve_obj(unbounded_bigm_battery_case(power_axis));

  // The derived pmax (200 MW) never binds: an explicit, much larger
  // operational ceiling gives the same optimum.
  const double obj_explicit =
      unbounded_bigm_solve_obj(unbounded_bigm_battery_case(
          std::string {power_axis}
          + R"(, "pmax_discharge": 10000, "pmax_charge": 10000)"));
  CHECK(obj == doctest::Approx(obj_explicit).epsilon(1e-9));

  // 50 MW built: 50 MWh charged at 10 $/MWh plus the power annuity over
  // the 2-h stage.
  constexpr double hours_per_year = 8760.0;
  CHECK(
      obj
      == doctest::Approx((50.0 * 10.0) + (50.0 * 1000.0 * 2.0 / hours_per_year))
             .epsilon(1e-6));
}

// ─── 2. CommitmentLP: the gated column bound is a finite big-M ─────────

TEST_CASE(  // NOLINT
    "Commitment on an unbounded generator: vacuous gate or error")
{
  auto system = unbounded_bigm_system();
  Generator unbounded;
  unbounded.uid = Uid {2};
  unbounded.name = "g_unb";
  unbounded.bus = Uid {1};
  unbounded.gcost = 5.0;  // no pmax, no capacity: column bound DblMax
  system.generator_array.push_back(unbounded);

  Commitment uc;
  uc.uid = Uid {1};
  uc.name = "uc_unb";
  uc.generator = Uid {2};

  SUBCASE("cost-free commitment, no pmin: gate omitted, LP solves")
  {
    // p <= inf*u is vacuous: no gen_upper row, no error, and the cheap
    // unbounded unit serves the load.
    system.commitment_array.push_back(uc);
    const auto simulation = unbounded_bigm_simulation();
    const PlanningOptionsLP options;
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    auto& li = system_lp.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() == doctest::Approx(50.0 * 5.0));
  }
  SUBCASE("conditional pmin uses the gate: error")
  {
    uc.pmin = 10.0;
    system.commitment_array.push_back(uc);
    const auto info = unbounded_bigm_build_error(system);
    CHECK(info.class_name == "Commitment");
    CHECK(info.name == "uc_unb");
    CHECK(info.field == "pmax");
    CHECK(info.value == "unbounded");
    CHECK(info.detail.contains("g_unb"));
    CHECK(info.block == std::optional<Uid> {Uid {1}});
  }
  SUBCASE("ramps and operation wear default to the same Pmax")
  {
    // ramp_up set, startup_ramp unset (defaults to Pmax), wear on:
    // every one of these used the unbounded bound as a coefficient.
    uc.ramp_up = 10.0;
    uc.wear_hour_cost = 1.0;
    uc.wear_load_cost = 0.5;
    system.commitment_array.push_back(uc);
    const auto info = unbounded_bigm_build_error(system);
    CHECK(info.name == "uc_unb");
    CHECK(info.field == "pmax");
  }
}

TEST_CASE(  // NOLINT
    "Commitment on a bounded generator still builds")
{
  auto system = unbounded_bigm_system();
  Commitment uc;
  uc.uid = Uid {1};
  uc.name = "uc_g1";
  uc.generator = Uid {1};
  uc.ramp_up = 10.0;
  system.commitment_array.push_back(uc);

  const auto simulation = unbounded_bigm_simulation();
  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(li.is_optimal());
}

TEST_CASE(  // NOLINT
    "battery without any power rating: uc_<bat>_gen gate is vacuous")
{
  // No pmax_discharge and no power axis: nothing bounds <bat>_gen.  A
  // valid input (the energy rows bound the flow): the cost-free legacy
  // uc_bess_gen (battery_commitment_synthetic) gets no gen_upper rows
  // and the LP solves, never with a -1.8e308 coefficient.
  auto system = unbounded_bigm_system();
  system.battery_array = {
      {
          .uid = Uid {1},
          .name = "bess",
          .bus = Uid {1},
          .emin = 0.0,
          .emax = 100.0,
          .eini = 0.0,
          .capacity = 100.0,
      },
  };

  SUBCASE("no mode binaries: builds and solves")
  {
    system.expand_batteries(/*uniform_commitment=*/false,
                            /*default_flow_mode=*/ {},
                            /*synthetic_commitment=*/true);
    REQUIRE(system.commitment_array.size() == 1);
    const auto simulation = unbounded_bigm_simulation();
    const PlanningOptionsLP options;
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    auto& li = system_lp.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    CHECK(li.is_optimal());
  }
  SUBCASE("exclusive mode binaries need the discharge bound: error")
  {
    // Battery.commitment: u_charge + u_discharge <= 1 is void if the
    // discharge status gates nothing.
    system.battery_array.front().commitment = true;
    system.battery_array.front().pmax_charge = 50.0;
    system.expand_batteries();
    const auto info = unbounded_bigm_build_error(system);
    CHECK(info.class_name == "Converter");
    CHECK(info.field == "pmax");
    CHECK(info.value == "unbounded");
  }
  SUBCASE("discharge floor needs the discharge bound: error")
  {
    system.battery_array.front().commitment = true;
    system.battery_array.front().exclusive_charge_discharge = false;
    system.battery_array.front().pmax_charge = 50.0;
    system.battery_array.front().pmin_discharge = 5.0;
    system.expand_batteries();
    const auto info = unbounded_bigm_build_error(system);
    CHECK(info.class_name == "Commitment");
    CHECK(info.name == "uc_bess_gen");
    CHECK(info.field == "pmax");
  }
}

// ─── 3. ConverterLP: the legacy mode binaries' big-M ───────────────────

namespace
{

/// A multi-element battery (raw Generator / Demand / Battery / Converter)
/// with the legacy `Converter.commitment` mode binaries.
System unbounded_bigm_mode_system(bool bound_discharge, bool bound_charge)
{
  auto system = unbounded_bigm_system();
  Generator bgen;
  bgen.uid = Uid {2};
  bgen.name = "bgen";
  bgen.bus = Uid {1};
  bgen.gcost = 0.0;
  if (bound_discharge) {
    bgen.pmax = 50.0;
  }
  system.generator_array.push_back(bgen);

  Demand bdem;
  bdem.uid = Uid {2};
  bdem.name = "bdem";
  bdem.bus = Uid {1};
  bdem.fcost = 0.0;
  if (bound_charge) {
    bdem.lmax = 50.0;
  }
  system.demand_array.push_back(bdem);

  Battery bat;
  bat.uid = Uid {1};
  bat.name = "bat";
  bat.emin = 0.0;
  bat.emax = 100.0;
  bat.eini = 0.0;
  bat.capacity = 100.0;
  system.battery_array.push_back(bat);

  Converter conv;
  conv.uid = Uid {1};
  conv.name = "conv";
  conv.battery = Uid {1};
  conv.generator = Uid {2};
  conv.demand = Uid {2};
  conv.commitment = true;
  system.converter_array.push_back(conv);
  return system;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Converter mode binaries reject an unbounded gated side")
{
  SUBCASE("unbounded discharge generator")
  {
    const auto info = unbounded_bigm_build_error(
        unbounded_bigm_mode_system(/*bound_discharge=*/false,
                                   /*bound_charge=*/true));
    CHECK(info.class_name == "Converter");
    CHECK(info.name == "conv");
    CHECK(info.field == "pmax");
    CHECK(info.value == "unbounded");
    CHECK(info.detail.contains("discharge"));
  }
  SUBCASE("unbounded charge demand")
  {
    const auto info = unbounded_bigm_build_error(
        unbounded_bigm_mode_system(/*bound_discharge=*/true,
                                   /*bound_charge=*/false));
    CHECK(info.class_name == "Converter");
    CHECK(info.field == "lmax");
    CHECK(info.detail.contains("pmax_charge"));
  }
  SUBCASE("both sides rated: builds and solves")
  {
    const auto system = unbounded_bigm_mode_system(/*bound_discharge=*/true,
                                                   /*bound_charge=*/true);
    const auto simulation = unbounded_bigm_simulation();
    const PlanningOptionsLP options;
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    auto& li = system_lp.linear_interface();
    REQUIRE(li.resolve().has_value());
    CHECK(li.is_optimal());
  }
}

// ─── 4. LineCommitmentLP: the breaker gating rows' big-M ───────────────

namespace
{

/// b1 (200 MW unit) — l12 — b2 (50 MW load), a LineCommitment on l12 and
/// one chronological stage.  `rated` sets tmax_ab / tmax_ba.
std::optional<LpBuildErrorInfo> unbounded_bigm_line_build(bool rated)
{
  auto system = unbounded_bigm_system();
  system.bus_array.push_back({
      .uid = Uid {2},
      .name = "b2",
  });
  system.demand_array.front().bus = Uid {2};
  Line line;
  line.uid = Uid {1};
  line.name = "l12";
  line.bus_a = Uid {1};
  line.bus_b = Uid {2};
  line.reactance = 0.1;
  if (rated) {
    line.tmax_ab = 100.0;
    line.tmax_ba = 100.0;
  }
  system.line_array.push_back(line);
  LineCommitment lc;
  lc.uid = Uid {1};
  lc.name = "l12_ots";
  lc.line = Uid {1};
  lc.relax = true;
  system.line_commitment_array.push_back(lc);

  auto simulation = unbounded_bigm_simulation();
  simulation.stage_array.front().chronological = true;
  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  try {
    SystemLP system_lp(system, simulation_lp);
    auto& li = system_lp.linear_interface();
    REQUIRE(li.resolve().has_value());
    CHECK(li.is_optimal());
  } catch (const LpBuildError& err) {
    return err.info();
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE(  // NOLINT
    "LineCommitment on an unrated line fails the LP build")
{
  SUBCASE("no tmax, no capacity")
  {
    const auto opt_info = unbounded_bigm_line_build(/*rated=*/false);
    REQUIRE(opt_info.has_value());
    const auto info = opt_info.value_or(LpBuildErrorInfo {});
    CHECK(info.class_name == "LineCommitment");
    CHECK(info.name == "l12_ots");
    CHECK(info.field == "tmax_ab");
    CHECK(info.value == "unbounded");
    CHECK(info.detail.contains("l12"));
  }
  SUBCASE("rated line builds and solves")
  {
    CHECK_FALSE(unbounded_bigm_line_build(/*rated=*/true).has_value());
  }
}

// ─── 5. InertiaProvisionLP: H·S / Pmin with an unbounded unit ──────────

TEST_CASE(  // NOLINT
    "InertiaProvision on an unbounded generator without pmin fails")
{
  // No provision_factor, Generator.pmin = 0 and no pmax / capacity: the
  // default pf = H·S / Pmax divided by the DblMax bound (~1e-306, eps-
  // filtered: the unit's inertia silently vanished).
  auto system = unbounded_bigm_system();
  Generator unbounded;
  unbounded.uid = Uid {2};
  unbounded.name = "g_sync";
  unbounded.bus = Uid {1};
  unbounded.gcost = 30.0;
  system.generator_array.push_back(unbounded);
  system.inertia_zone_array = {
      {
          .uid = Uid {1},
          .name = "iz1",
          .requirement = 200.0,
          .cost = 10000.0,
      },
  };
  system.inertia_provision_array = {
      {
          .uid = Uid {1},
          .name = "ip_sync",
          .generator = Uid {2},
          .inertia_zones = {SingleId {Uid {1}}},
          .inertia_constant = 4.0,
          .rated_power = 100.0,
      },
  };
  const auto info = unbounded_bigm_build_error(system);
  CHECK(info.class_name == "InertiaProvision");
  CHECK(info.name == "ip_sync");
  CHECK(info.field == "provision_factor");
  CHECK(info.detail.contains("g_sync"));
}

// ─── 6. GasTurbineLP: the pressure-gate slope scales with pmax ─────────

TEST_CASE(  // NOLINT
    "GasTurbine pressure gate on an unbounded generator fails")
{
  // One gas node feeding a gas-fired unit G_R with no pmax / capacity and
  // a minimum fuel-gas pressure: the gate row `P − s·π ≤ c` has
  // s = pmax / (p_min² − (p_min − band)²), infinite here.
  const auto system = gtopt::test_json::system_from_json(R"({
 "name":"bigm_plant","bus_array":[{"uid":1,"name":"B"}],
 "generator_array":[
  {"uid":1,"name":"G_R","bus":"B","gcost":0},
  {"uid":2,"name":"DIESEL","bus":"B","pmax":2000,"capacity":2000,
   "gcost":220}],
 "demand_array":[{"uid":1,"name":"D","bus":"B","lmax":600}],
 "gas_node_array":[
  {"uid":1,"name":"R","pmin":5,"pmax":60,"p_init":35}],
 "gas_supply_array":[{"uid":1,"name":"SUPPLY","gas_node":"R","fmax":1000,
   "cost":300,"type":"lng_regas"}],
 "gas_turbine_array":[{"uid":1,"name":"G_R_gas","generator":"G_R",
   "gas_node":"R","heat_rate":0.2,"min_pressure":30.0,
   "pressure_band":0.5}]})");
  const auto info = unbounded_bigm_build_error(system);
  CHECK(info.class_name == "GasTurbine");
  CHECK(info.name == "G_R_gas");
  CHECK(info.field == "pmax");
  CHECK(info.detail.contains("G_R"));
}

// ─── 7. LinDistFlow: a candidate's C / C_max scaling ───────────────────

TEST_CASE(  // NOLINT
    "LinDistFlow candidate with an unbounded expansion ceiling fails")
{
  // Candidate l2 (capacity 0) whose expansion is effectively unbounded
  // (expmod 1e30): C_max is the infinity sentinel, so every α = C / C_max
  // coefficient of its drop / hull / loss rows collapsed to ~0 and the
  // built line's voltage drop was never enforced.
  auto planning = gtopt::test_json::planning_from_json(R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ldf_bigm",
    "bus_array": [
      {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
      {"uid": 2, "name": "b", "voltage": 10}
    ],
    "generator_array": [
      {"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
       "qmin": -100, "qmax": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "d", "bus": 2, "lmax": 1, "power_factor": 0.8}
    ],
    "line_array": [
      {"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
       "resistance": 1.0, "reactance": 2.0},
      {"uid": 2, "name": "l2", "bus_a": 1, "bus_b": 2, "voltage": 10,
       "resistance": 1.0, "reactance": 2.0, "capacity": 0, "expcap": 5,
       "expmod": 1e30, "annual_capcost": 1752}
    ]
  }
})");
  const PlanningOptionsLP options(planning.options);
  SimulationLP simulation_lp(planning.simulation, options);
  std::optional<LpBuildErrorInfo> error;
  try {
    const SystemLP system_lp(planning.system, simulation_lp);
  } catch (const LpBuildError& err) {
    error = err.info();
  }
  REQUIRE(error.has_value());
  const auto info = error.value_or(LpBuildErrorInfo {});
  CHECK(info.class_name == "Line");
  CHECK(info.name == "l2");
  CHECK(info.field == "capmax");
  CHECK(info.value == "unbounded");
}

// ─── 8. LinearProblem::flatten: the general safety net ─────────────────

namespace
{

/// One labelled column and one labelled row `coeff·x ≤ 0`, flattened
/// without equilibration (scale factors 1: the coefficient stays as is).
FlatLinearProblem unbounded_bigm_flat(double coeff,
                                      double infinity = LinearProblem::DblMax,
                                      double col_scale = 1.0)
{
  LinearProblem lp("bigm_flatten");
  lp.set_infinity(infinity);
  const auto x = lp.add_col(SparseCol {
      .uppb = 1.0,
      .cost = 1.0,
      .scale = col_scale,
      .class_name = "Commitment",
      .variable_name = "status",
      .variable_uid = Uid {7},
  });
  auto row =
      SparseRow {
          .class_name = "Commitment",
          .constraint_name = "gen_upper",
          .variable_uid = Uid {7},
      }
          .less_equal(0.0);
  row[x] = coeff;
  std::ignore = lp.add_row(std::move(row));
  LpMatrixOptions opts;
  opts.equilibration_method = LpEquilibrationMethod::none;
  return lp.flatten(opts);
}

}  // namespace

TEST_CASE(  // NOLINT
    "flatten rejects unbounded-sized coefficients with row / col labels")
{
  SUBCASE("-DblMax coefficient that stays finite is still rejected")
  {
    const auto flat = unbounded_bigm_flat(-LinearProblem::DblMax);
    REQUIRE(flat.non_finite.count == 1);
    REQUIRE(flat.non_finite.entries.size() == 1);
    const auto& e = flat.non_finite.entries.front();
    CHECK(e.kind == "coeff");
    CHECK(e.value == -LinearProblem::DblMax);
    CHECK(e.location.contains("Commitment.gen_upper"));
    CHECK(e.location.contains("Commitment.status"));
  }
  SUBCASE("at / past the solver infinity (CPLEX 1e20)")
  {
    const auto flat = unbounded_bigm_flat(-1e25, /*infinity=*/1e20);
    CHECK(flat.non_finite.count == 1);
  }
  SUBCASE("raw value checked before scaling")
  {
    // col_scale 1e-300 would bring -DblMax down to a "normal" -1.8e8:
    // the physical value is the sentinel, so it is still rejected.
    const auto flat = unbounded_bigm_flat(
        -LinearProblem::DblMax, LinearProblem::DblMax, /*col_scale=*/1e-300);
    REQUIRE(flat.non_finite.count == 1);
    CHECK(flat.non_finite.entries.front().value == -LinearProblem::DblMax);
  }
  SUBCASE("scaling overflow is still caught after scaling")
  {
    const auto flat =
        unbounded_bigm_flat(-1e300, LinearProblem::DblMax, /*col_scale=*/1e10);
    CHECK(flat.non_finite.count == 1);
  }
  SUBCASE("large but legitimate coefficients pass")
  {
    CHECK(unbounded_bigm_flat(-1e15).non_finite.count == 0);
    CHECK(unbounded_bigm_flat(-1e15, /*infinity=*/1e20).non_finite.count == 0);
  }
  SUBCASE("NaN still reported")
  {
    CHECK(unbounded_bigm_flat(std::numeric_limits<double>::quiet_NaN())
              .non_finite.count
          == 1);
  }
}

TEST_CASE(  // NOLINT
    "LP validation names an infinity-sized coefficient in its message")
{
  LpValidationStats st;
  const LpValidationOptions defaults {};
  st.note_nan(-LinearProblem::DblMax, "coeff", "row 3 col 4", defaults);
  REQUIRE(st.nan_count == 1);
  CHECK(st.blocks_solve(defaults));
  const auto msg = st.non_finite_message("cell");
  CHECK(msg.contains("solver infinity"));
  CHECK(msg.contains("row 3 col 4"));
}

// ─── 9. validate_planning: report the missing bound before LP build ────

namespace
{

Planning unbounded_bigm_planning()
{
  Planning p;
  p.simulation = unbounded_bigm_simulation();
  p.system = unbounded_bigm_system();
  return p;
}

bool unbounded_bigm_has_error(const ValidationResult& r,
                              std::string_view a,
                              std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [&](const std::string& e)
                             { return e.contains(a) && e.contains(b); });
}

}  // namespace

TEST_CASE(  // NOLINT
    "validate_planning reports a battery without a discharge bound")
{
  auto p = unbounded_bigm_planning();
  Battery bat;
  bat.uid = Uid {1};
  bat.name = "bess";
  bat.bus = Uid {1};
  bat.emax = 100.0;
  bat.capacity = 100.0;

  SUBCASE("no power rating, no mode binaries: valid (gate vacuous)")
  {
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_charge"));
  }
  SUBCASE("exclusive mode binaries, no discharge bound: error")
  {
    bat.commitment = true;
    bat.pmax_charge = 50.0;
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK(unbounded_bigm_has_error(r, "Battery uid=1 'bess'", "uc_bess_gen"));
    CHECK(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
  }
  SUBCASE("non-exclusive, no floors (uniform model): no error")
  {
    p.options.model_options.battery_commitment_model = "commitment";
    bat.commitment = true;
    bat.exclusive_charge_discharge = false;
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_charge"));
  }
  SUBCASE("expandable power axis gives the bound: no error")
  {
    bat.commitment = true;
    bat.pmax_charge = 50.0;
    bat.power_capacity = 0.0;
    bat.power_expcap = 5.0;
    bat.power_expmod = 100.0;
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
  }
  SUBCASE("file-backed power axis cannot be read here: error")
  {
    bat.commitment = true;
    bat.pmax_charge = 50.0;
    bat.power_capacity = 0.0;
    bat.power_expcap = 5.0;
    bat.power_expmod = FileSched {"bess_power_expmod"};
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
  }
  SUBCASE("single flow mode synthesises no commitment: no error")
  {
    bat.commitment = true;
    bat.flow_mode = "single";
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
  }
  SUBCASE("charge-mode commitment needs pmax_charge")
  {
    bat.pmax_discharge = 50.0;
    bat.commitment = true;
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK(unbounded_bigm_has_error(r, "'bess'", "pmax_charge"));
    CHECK_FALSE(unbounded_bigm_has_error(r, "'bess'", "pmax_discharge"));
  }
}

TEST_CASE(  // NOLINT
    "validate_planning reports a Commitment on an unbounded generator")
{
  auto p = unbounded_bigm_planning();
  Generator unbounded;
  unbounded.uid = Uid {2};
  unbounded.name = "g_unb";
  unbounded.bus = Uid {1};
  p.system.generator_array.push_back(unbounded);

  Commitment uc;
  uc.uid = Uid {1};
  uc.name = "uc_unb";
  uc.generator = Name {"g_unb"};

  SUBCASE("cost-free commitment without pmin: vacuous gate, no error")
  {
    p.system.commitment_array = {uc};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'uc_unb'", "g_unb"));
  }
  SUBCASE("conditional pmin on an unbounded generator: error")
  {
    uc.pmin = 10.0;
    p.system.commitment_array = {uc};
    const auto r = validate_planning(p);
    CHECK(unbounded_bigm_has_error(r, "Commitment uid=1 'uc_unb'", "g_unb"));
  }
  SUBCASE("ramp on an unbounded generator: error")
  {
    uc.ramp_up = 10.0;
    p.system.commitment_array = {uc};
    const auto r = validate_planning(p);
    CHECK(unbounded_bigm_has_error(r, "Commitment uid=1 'uc_unb'", "g_unb"));
  }
  SUBCASE("expandable generator is bounded: no error")
  {
    uc.pmin = 10.0;
    p.system.generator_array.back().expcap = 10.0;
    p.system.generator_array.back().expmod = 5.0;
    p.system.commitment_array = {uc};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'uc_unb'", "g_unb"));
  }
  SUBCASE("bounded generator: no error")
  {
    uc.generator = Uid {1};
    p.system.commitment_array = {uc};
    const auto r = validate_planning(p);
    CHECK_FALSE(unbounded_bigm_has_error(r, "'uc_unb'", "upper bound"));
  }
}

// ─── 10. cases/invest_multi_3b/invest_multi_lp.json solves again ───────

#ifdef GTOPT_TEST_CASES_DIR
TEST_CASE(  // NOLINT
    "invest_multi_lp case solves with the derived battery pmax")
{
  // The case behind the report: battery `bess` with an expandable power
  // axis (power_expcap 5 x power_expmod 100) and no pmax_discharge.  Its
  // uc_bess_gen gen_upper row carried -inf; the derived pmax is 500 MW.
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR}
      / "invest_multi_3b" / "invest_multi_lp.json";
  auto parsed = parse_planning_files({path.string()});
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  auto planning = std::move(*parsed);
  const auto vr = validate_planning(planning);
  CHECK(vr.ok());
  PlanningLP plp {std::move(planning), LpMatrixOptions {}};
  const auto res = plp.resolve(SolverOptions {});
  REQUIRE(res.has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());
  // cases/invest_multi_3b/golden/lp/solution.csv (HiGHS 1.16): the
  // derived bound does not bind (60.7 MW of power is built).
  CHECK(li.get_obj_value() == doctest::Approx(542785.8671260315).epsilon(1e-6));
}
#endif
