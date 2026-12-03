// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// @file test_uniform_commitment.cpp
/// @brief Uniform commitment structure: Commitment targets
///        `demand` and `battery` + `mode`, the
///        `model_options.battery_commitment_model` option, and the
///        equivalence of the `Battery.commitment` bool shorthand with the
///        explicit per-mode Commitment spec.
///
/// The LP cases reuse the two battery fixtures of
/// test_converter_commitment.cpp (independent charge / discharge floors,
/// negative-price burn) and solve each in three shapes:
///   * legacy   — `Battery.commitment = true`, default model option
///                (Converter `u_charge` binary);
///   * sugar    — the same input, `battery_commitment_model = "commitment"`
///                (two mode Commitments);
///   * explicit — no bool, two battery-mode Commitments written by hand.
/// All three must reach the same optimum.

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

enum class Shape : std::uint8_t
{
  as_is,  ///< input already shaped by the caller
  legacy,
  sugar,
  explicit_spec,
};

constexpr std::string_view shape_name(Shape s) noexcept
{
  switch (s) {
    case Shape::as_is:
      return "as_is";
    case Shape::legacy:
      return "legacy";
    case Shape::sugar:
      return "sugar";
    case Shape::explicit_spec:
      return "explicit";
  }
  return "?";
}

/// Turns @p battery / @p system into the requested shape: legacy and
/// sugar keep `Battery.commitment = true`; explicit drops the bool and
/// adds the two battery-mode Commitments (binary, like the sugar).
void apply_shape(System& system, Shape shape)
{
  if (shape == Shape::as_is) {
    return;
  }
  if (shape != Shape::explicit_spec) {
    system.battery_array.front().commitment = true;
    return;
  }
  system.battery_array.front().commitment.reset();
  system.commitment_array.push_back(Commitment {
      .uid = Uid {101},
      .name = "bat1_discharge",
      .battery = SingleId {Name {"bat1"}},
      .mode = Name {"discharge"},
      .relax = false,
  });
  system.commitment_array.push_back(Commitment {
      .uid = Uid {102},
      .name = "bat1_charge",
      .battery = SingleId {Name {"bat1"}},
      .mode = Name {"charge"},
      .relax = false,
  });
}

struct Solved
{
  double obj {};
  double charge1 {};
  double discharge1 {};
  double charge2 {};
  double discharge2 {};
  Index ncols {};
  Index nrows {};
};

/// Expand, build and solve @p system on @p simulation in @p shape.
Solved solve(System system,
             const Simulation& simulation,
             Shape shape,
             std::size_t nblocks)
{
  apply_shape(system, shape);
  system.expand_batteries(shape == Shape::sugar);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1000.0;
  if (shape == Shape::sugar) {
    opts.model_options.battery_commitment_model = "commitment";
  }
  opts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
  PlanningOptionsLP options {opts};
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(system, sim_lp);

  auto&& lp = sys_lp.linear_interface();
  const auto rc = lp.resolve();
  REQUIRE(rc.has_value());
  REQUIRE(rc.value() == 0);

  const auto& scen = sim_lp.scenarios().front();
  const auto& stage = sim_lp.stages().front();
  const DemandLP* dem = nullptr;
  for (const auto& d : sys_lp.elements<DemandLP>()) {
    if (d.demand().name == "bat1_dem") {
      dem = &d;
    }
  }
  const GeneratorLP* gen = nullptr;
  for (const auto& g : sys_lp.elements<GeneratorLP>()) {
    if (g.generator().name == "bat1_gen") {
      gen = &g;
    }
  }
  REQUIRE(dem != nullptr);
  REQUIRE(gen != nullptr);
  const auto& lcols = dem->load_cols_at(scen, stage);
  const auto& gcols = gen->generation_cols_at(scen, stage);
  REQUIRE(lcols.size() == nblocks);
  REQUIRE(gcols.size() == nblocks);
  const auto sol = lp.get_col_sol();
  Solved out {
      .obj = lp.get_obj_value(),
      .charge1 = sol[lcols.at(make_uid<Block>(1))],
      .discharge1 = sol[gcols.at(make_uid<Block>(1))],
      .ncols = lp.get_numcols(),
      .nrows = lp.get_numrows(),
  };
  if (nblocks > 1) {
    out.charge2 = sol[lcols.at(make_uid<Block>(2))];
    out.discharge2 = sol[gcols.at(make_uid<Block>(2))];
  }
  return out;
}

Simulation two_blocks(bool chronological)
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 1.0},
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
                  .chronological = chronological,
              },
          },
      .scenario_array = {{.uid = Uid {0}}},
  };
}

/// Independent-modes fixture (see test_converter_commitment.cpp): the
/// optimum charges >= 6 MW in block 1 and discharges in block 2, 960 $.
System independent_modes_system()
{
  return {
      .name = "IndependentModes",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = std::vector<std::vector<double>> {{40.0, 56.0}},
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 50.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bat1",
                  .bus = Uid {1},
                  .input_efficiency = 1.0,
                  .output_efficiency = 1.0,
                  .annual_standing_loss = 0.0,
                  .emin = 0.0,
                  .emax = 100.0,
                  .eini = 0.0,
                  .pmax_charge = 10.0,
                  .pmax_discharge = 10.0,
                  .pmin_charge = 6.0,
                  .pmin_discharge = 6.0,
                  .daily_cycle = false,
              },
          },
  };
}

/// Negative-price burn fixture: exclusivity forces c = d = 0 (-500 $);
/// without it the lossy battery burns energy (-560 $).
System burn_system(OptBool exclusive)
{
  return {
      .name = "BurnCase",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {{.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .lmax = 50.0}},
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = -10.0,
                  .capacity = 100.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bat1",
                  .bus = Uid {1},
                  .input_efficiency = 0.5,
                  .output_efficiency = 0.5,
                  .annual_standing_loss = 0.0,
                  .emin = 0.0,
                  .emax = 100.0,
                  .eini = 0.0,
                  .pmax_charge = 10.0,
                  .pmax_discharge = 10.0,
                  .daily_cycle = false,
                  .exclusive_charge_discharge = exclusive,
              },
          },
  };
}

Simulation one_block()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 1.0}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

[[nodiscard]] bool has_error(const ValidationResult& r, std::string_view what)
{
  return std::ranges::any_of(
      r.errors, [&](const std::string& e) { return e.contains(what); });
}

}  // namespace

TEST_CASE("Commitment JSON: battery / demand targets")  // NOLINT
{
  SUBCASE("battery mode without generator parses")
  {
    const auto c = daw::json::from_json<Commitment>(R"({
      "uid": 7, "name": "bc", "battery": "bat1", "mode": "charge",
      "pmin": 4, "min_up_time": 2, "relax": false
    })");
    CHECK(c.uid == 7);
    CHECK(std::get<Uid>(c.generator) == unknown_uid);
    REQUIRE(c.battery.has_value());
    CHECK(std::get<Name>(c.battery.value_or(SingleId {})) == "bat1");
    CHECK(c.mode.value_or("") == "charge");
    CHECK(c.is_charge_mode());
    CHECK_FALSE(c.targets_generator());
    CHECK(c.min_up_time.value_or(-1.0) == doctest::Approx(2.0));
    CHECK_FALSE(c.relax.value_or(true));

    // Round trip: no generator key is written, the target survives.
    const auto out = daw::json::to_json(c);
    CHECK_FALSE(out.contains("\"generator\""));
    const auto c2 = daw::json::from_json<Commitment>(out);
    CHECK(c2.is_charge_mode());
    CHECK(c2.min_up_time.value_or(-1.0) == doctest::Approx(2.0));
  }

  SUBCASE("demand target")
  {
    const auto c = daw::json::from_json<Commitment>(
        R"({"uid": 1, "name": "dc", "demand": 3, "pmin": 2})");
    REQUIRE(c.demand.has_value());
    CHECK(std::get<Uid>(c.demand.value_or(SingleId {})) == Uid {3});
    CHECK_FALSE(c.targets_generator());
    CHECK_FALSE(c.is_charge_mode());
  }

  SUBCASE("generator commitment is unchanged")
  {
    const auto c = daw::json::from_json<Commitment>(
        R"({"uid": 1, "name": "g", "generator": "th1", "startup_cost": 9})");
    CHECK(std::get<Name>(c.generator) == "th1");
    CHECK(c.targets_generator());
    const auto out = daw::json::to_json(c);
    CHECK(out.contains("\"generator\":\"th1\""));
    CHECK_FALSE(out.contains("\"battery\""));
    const auto c2 = daw::json::from_json<Commitment>(out);
    CHECK(std::get<Name>(c2.generator) == "th1");
  }

  SUBCASE("model option battery_commitment_model")
  {
    const auto m = daw::json::from_json<ModelOptions>(
        R"({"battery_commitment_model": "commitment"})");
    CHECK(m.battery_commitment_model.value_or("") == "commitment");
    CHECK(m.has_any());
    ModelOptions base;
    base.merge(ModelOptions {m});
    CHECK(base.battery_commitment_model.value_or("") == "commitment");
  }
}

TEST_CASE("expand_batteries: legacy expansion is unchanged")  // NOLINT
{
  auto system = independent_modes_system();
  system.battery_array.front().commitment = true;
  system.expand_batteries();  // default: battery_commitment_model converter

  REQUIRE(system.commitment_array.size() == 1);
  const auto& dis = system.commitment_array.front();
  CHECK(dis.name == "uc_bat1_gen");
  CHECK(dis.targets_generator());
  CHECK_FALSE(dis.relax.value_or(true));
  CHECK(dis.pmin.has_value());
  REQUIRE(system.converter_array.size() == 1);
  CHECK(system.converter_array.front().commitment.value_or(false));
  REQUIRE(system.demand_array.size() == 2);
  CHECK(system.demand_array.back().lmin.has_value());  // hard, gated by u
}

TEST_CASE("expand_batteries: uniform sugar builds two mode Commitments")
{
  auto system = independent_modes_system();
  system.battery_array.front().commitment = true;
  system.expand_batteries(/*uniform_commitment=*/true);

  REQUIRE(system.commitment_array.size() == 2);
  const auto& dis = system.commitment_array[0];
  const auto& chg = system.commitment_array[1];
  CHECK(dis.name == "uc_bat1_gen");
  CHECK(dis.targets_generator());
  CHECK_FALSE(dis.relax.value_or(true));
  CHECK(dis.pmin.has_value());
  CHECK(chg.name == "uc_bat1_dem");
  REQUIRE(chg.demand.has_value());
  CHECK(std::get<Name>(chg.demand.value_or(SingleId {})) == "bat1_dem");
  CHECK_FALSE(chg.relax.value_or(true));
  CHECK(chg.pmin.has_value());
  CHECK(chg.uid != dis.uid);
  // The Converter no longer owns a charge binary; the charge floor moved
  // from Demand.lmin onto the charge Commitment.
  CHECK_FALSE(system.converter_array.front().commitment.has_value());
  CHECK_FALSE(system.demand_array.back().lmin.has_value());

  // Idempotent.
  system.expand_batteries(/*uniform_commitment=*/true);
  CHECK(system.commitment_array.size() == 2);
}

TEST_CASE("expand_batteries: explicit battery-mode Commitments")  // NOLINT
{
  auto system = independent_modes_system();
  apply_shape(system, Shape::explicit_spec);
  system.commitment_array[0].min_up_time = 3.0;
  system.expand_batteries();

  // The explicit discharge spec replaces the synthetic uc_bat1_gen.
  REQUIRE(system.commitment_array.size() == 2);
  const auto& dis = system.commitment_array[0];
  const auto& chg = system.commitment_array[1];
  CHECK(dis.name == "bat1_discharge");
  CHECK(std::get<Name>(dis.generator) == "bat1_gen");
  CHECK_FALSE(dis.battery.has_value());
  CHECK(dis.min_up_time.value_or(0.0) == doctest::Approx(3.0));
  CHECK(dis.pmin.has_value());  // pmin_discharge inherited
  CHECK(std::get<Name>(chg.demand.value_or(SingleId {})) == "bat1_dem");
  CHECK_FALSE(chg.battery.has_value());
  CHECK(chg.pmin.has_value());  // pmin_charge inherited
  // Both mode floors are gated: no hard floors left.
  CHECK_FALSE(system.generator_array.back().pmin.has_value());
  CHECK_FALSE(system.demand_array.back().lmin.has_value());
  CHECK_FALSE(system.converter_array.front().commitment.value_or(false));

  SUBCASE("explicit pmin wins over the battery floor")
  {
    auto s2 = independent_modes_system();
    apply_shape(s2, Shape::explicit_spec);
    s2.commitment_array[1].pmin = 1.5;
    s2.expand_batteries();
    const auto pm = s2.commitment_array[1].pmin.value_or(RealFieldSched2 {0.0});
    REQUIRE(std::holds_alternative<double>(pm));
    CHECK(std::get<double>(pm) == doctest::Approx(1.5));
  }
}

TEST_CASE("expand_batteries: battery mode of a multi-element battery")
{
  System system {
      .name = "MultiElement",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {{.uid = Uid {5}, .name = "chg", .bus = Uid {1}, .lmax = 10.0}},
      .generator_array =
          {{.uid = Uid {6}, .name = "dis", .bus = Uid {1}, .capacity = 10.0}},
      .battery_array = {{.uid = Uid {1}, .name = "bat1", .emax = 100.0}},
      .converter_array =
          {
              {
                  .uid = Uid {1},
                  .name = "conv1",
                  .battery = Uid {1},
                  .generator = Uid {6},
                  .demand = Uid {5},
              },
          },
      .commitment_array =
          {
              {
                  .uid = Uid {1},
                  .name = "c_chg",
                  .battery = SingleId {Uid {1}},
                  .mode = Name {"charge"},
              },
              {
                  .uid = Uid {2},
                  .name = "c_dis",
                  .battery = SingleId {Name {"bat1"}},
              },
          },
  };
  system.expand_batteries();
  CHECK(std::get<Uid>(
            system.commitment_array[0].demand.value_or(SingleId {Uid {0}}))
        == Uid {5});
  CHECK(std::get<Uid>(system.commitment_array[1].generator) == Uid {6});
  CHECK_FALSE(system.commitment_array[0].battery.has_value());
  CHECK_FALSE(system.commitment_array[1].battery.has_value());
}

TEST_CASE(  // NOLINT
    "Battery.commitment shorthand equals the explicit per-mode spec")
{
  for (const bool chrono : {false, true}) {
    CAPTURE(chrono);
    const auto sim = two_blocks(chrono);
    const auto legacy =
        solve(independent_modes_system(), sim, Shape::legacy, 2);
    const auto sugar = solve(independent_modes_system(), sim, Shape::sugar, 2);
    const auto expl =
        solve(independent_modes_system(), sim, Shape::explicit_spec, 2);
    for (const auto& [shape, r] : {std::pair {Shape::legacy, legacy},
                                   std::pair {Shape::sugar, sugar},
                                   std::pair {Shape::explicit_spec, expl}})
    {
      CAPTURE(shape_name(shape));
      CHECK(r.obj == doctest::Approx(960.0).epsilon(1e-6));
      CHECK(r.charge1 >= 6.0 - 1e-6);
      CHECK(r.discharge1 == doctest::Approx(0.0));
      CHECK(r.charge2 == doctest::Approx(0.0));
      CHECK(r.discharge2 >= 6.0 - 1e-6);
    }
    // The bool under the uniform model IS the explicit spec: same LP.
    CHECK(sugar.ncols == expl.ncols);
    CHECK(sugar.nrows == expl.nrows);
  }
}

TEST_CASE(  // NOLINT
    "Uniform battery commitment keeps charge/discharge exclusivity")
{
  for (const auto shape : {Shape::legacy, Shape::sugar, Shape::explicit_spec}) {
    CAPTURE(shape_name(shape));
    SUBCASE("default exclusive")
    {
      const auto r = solve(burn_system({}), one_block(), shape, 1);
      CHECK(r.obj == doctest::Approx(-500.0).epsilon(1e-6));
      CHECK(r.charge1 == doctest::Approx(0.0));
      CHECK(r.discharge1 == doctest::Approx(0.0));
    }
    SUBCASE("exclusive_charge_discharge = false")
    {
      const auto r = solve(burn_system(false), one_block(), shape, 1);
      CHECK(r.obj == doctest::Approx(-560.0).epsilon(1e-6));
      CHECK(r.charge1 == doctest::Approx(8.0));
      CHECK(r.discharge1 == doctest::Approx(2.0));
    }
  }
}

TEST_CASE(  // NOLINT
    "Charge-mode Commitment options reach the charge side")
{
  // Chronological independent-modes case: the optimum starts charging
  // once (block 1).  A charge-mode startup_cost, unreachable with the
  // legacy u_charge binary, is now paid: 960 + 7.
  auto system = independent_modes_system();
  apply_shape(system, Shape::explicit_spec);
  system.commitment_array[1].startup_cost = 7.0;
  const auto r = solve(
      std::move(system), two_blocks(/*chronological=*/true), Shape::as_is, 2);
  CHECK(r.obj == doctest::Approx(967.0).epsilon(1e-6));
  CHECK(r.charge1 >= 6.0 - 1e-6);
  CHECK(r.discharge2 >= 6.0 - 1e-6);
}

TEST_CASE("Commitment on a plain Demand gates the served load")  // NOLINT
{
  // Flexible demand dsm (5..10 MW when on, worth 20 $/MWh as fcost) next
  // to a 30 $/MWh generator: serving it costs more than its value, so
  // with the commitment the LP switches it off (load = 0) instead of
  // serving the 5 MW hard floor.
  System system {
      .name = "DemandUC",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "dsm",
                  .bus = Uid {1},
                  .lmax = 10.0,
                  .fcost = 20.0,
              },
          },
      .generator_array = {{.uid = Uid {1},
                           .name = "g1",
                           .bus = Uid {1},
                           .gcost = 30.0,
                           .capacity = 50.0}},
      .commitment_array =
          {
              {
                  .uid = Uid {1},
                  .name = "dsm_uc",
                  .demand = SingleId {Name {"dsm"}},
                  .pmin = 5.0,
                  .relax = false,
              },
          },
  };
  PlanningOptions opts;
  opts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
  PlanningOptionsLP options {opts};
  const auto simulation = two_blocks(/*chronological=*/true);
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(system, sim_lp);
  auto&& lp = sys_lp.linear_interface();
  const auto rc = lp.resolve();
  REQUIRE(rc.has_value());
  REQUIRE(rc.value() == 0);

  const auto& cmt = sys_lp.elements<CommitmentLP>().front();
  CHECK_FALSE(cmt.targets_generator());
  const auto& scen = sim_lp.scenarios().front();
  const auto& stage = sim_lp.stages().front();
  const auto& lcols =
      sys_lp.elements<DemandLP>().front().load_cols_at(scen, stage);
  const auto sol = lp.get_col_sol();
  for (const auto& [buid, lcol] : lcols) {
    const auto ucol = cmt.lookup_status_col(scen, stage, buid);
    REQUIRE(ucol.has_value());
    const double u = sol[ucol.value_or(ColIndex {0})];
    const double load = sol[lcol];
    // load = 0 when off, within [5, 10] when on.
    CHECK(load <= (10.0 * u) + 1e-6);
    CHECK(load >= (5.0 * u) - 1e-6);
  }
}

TEST_CASE("validate_planning: Commitment targets")  // NOLINT
{
  const auto base = []
  {
    Planning p;
    p.system.bus_array = {{.uid = Uid {1}, .name = "b1"}};
    p.system.demand_array = {{.uid = Uid {1}, .name = "d1", .bus = Uid {1}}};
    p.system.battery_array = {
        {.uid = Uid {1}, .name = "bat1", .bus = Uid {1}, .emax = 10.0},
    };
    p.simulation.block_array = {{.uid = Uid {1}, .duration = 1.0}};
    p.simulation.stage_array = {{.uid = Uid {1}, .count_block = 1}};
    return p;
  };

  SUBCASE("valid battery modes and demand target")
  {
    auto p = base();
    p.system.commitment_array = {
        {.uid = Uid {1},
         .name = "a",
         .battery = SingleId {Name {"bat1"}},
         .mode = Name {"charge"}},
        {.uid = Uid {2}, .name = "b", .battery = SingleId {Uid {1}}},
        {.uid = Uid {3}, .name = "c", .demand = SingleId {Name {"d1"}}},
        {.uid = Uid {4}, .name = "e", .demand = SingleId {Name {"bat1_dem"}}},
    };
    const auto r = validate_planning(p);
    CHECK_FALSE(has_error(r, "Commitment uid="));
  }
  SUBCASE("two targets")
  {
    auto p = base();
    p.system.commitment_array = {
        {.uid = Uid {1},
         .name = "x",
         .generator = Name {"g"},
         .demand = SingleId {Name {"d1"}}},
    };
    CHECK(has_error(validate_planning(p), "exactly one of generator"));
  }
  SUBCASE("no target")
  {
    auto p = base();
    p.system.commitment_array = {{.uid = Uid {1}, .name = "x"}};
    CHECK(has_error(validate_planning(p), "exactly one of generator"));
  }
  SUBCASE("bad mode / mode without battery")
  {
    auto p = base();
    p.system.commitment_array = {
        {.uid = Uid {1},
         .name = "x",
         .battery = SingleId {Name {"bat1"}},
         .mode = Name {"charging"}},
        {.uid = Uid {2},
         .name = "y",
         .demand = SingleId {Name {"d1"}},
         .mode = Name {"charge"}},
    };
    const auto r = validate_planning(p);
    CHECK(has_error(r, "must be 'charge' or 'discharge'"));
    CHECK(has_error(r, "mode is only valid with battery"));
  }
  SUBCASE("unknown battery / demand, duplicate mode")
  {
    auto p = base();
    p.system.commitment_array = {
        {.uid = Uid {1}, .name = "x", .battery = SingleId {Name {"nope"}}},
        {.uid = Uid {2}, .name = "y", .demand = SingleId {Name {"nope"}}},
        {.uid = Uid {3}, .name = "z", .battery = SingleId {Name {"bat1"}}},
        {.uid = Uid {4},
         .name = "w",
         .battery = SingleId {Name {"bat1"}},
         .mode = Name {"discharge"}},
    };
    const auto r = validate_planning(p);
    CHECK(has_error(r, "battery not found"));
    CHECK(has_error(r, "demand not found"));
    CHECK(has_error(r, "already has a discharge commitment"));
  }
  SUBCASE("generator-only fields on a charge target")
  {
    auto p = base();
    p.system.commitment_array = {
        {.uid = Uid {1},
         .name = "x",
         .battery = SingleId {Name {"bat1"}},
         .mode = Name {"charge"},
         .noload_fuel = 1.0},
    };
    CHECK(has_error(validate_planning(p), "generator (or battery discharge)"));
  }
  SUBCASE("battery_commitment_model name")
  {
    auto p = base();
    p.options.model_options.battery_commitment_model = "both";
    CHECK(has_error(validate_planning(p), "battery_commitment_model"));
  }
  SUBCASE("exclusive_charge_discharge with a charge-mode Commitment")
  {
    auto p = base();
    p.system.battery_array.front().exclusive_charge_discharge = true;
    p.system.commitment_array = {
        {.uid = Uid {1},
         .name = "a",
         .battery = SingleId {Name {"bat1"}},
         .mode = Name {"charge"}},
    };
    const auto r = validate_planning(p);
    CHECK(std::ranges::none_of(
        r.warnings,
        [](const std::string& w)
        {
          return w.contains("exclusive_charge_discharge = true is ignored");
        }));
  }
}
