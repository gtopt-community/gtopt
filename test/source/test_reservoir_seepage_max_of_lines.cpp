// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_seepage_max_of_lines.cpp
 * @brief     `model_options.seepage_mode = max_of_lines`
 *
 * The piecewise seepage curve is evaluated at efin as the upper envelope
 * of its lines (`q >= c_k + s_k · efin` for every segment, `q >= fmin`)
 * instead of the PLP form (segment selected at the start-of-stage volume,
 * one equality row).  The Colbún-like fixture is the CEN 2026-10 curve:
 * the PLP form gives per-stage floors 460 / 660.3 / 666.2 hm³ above
 * emin = 381.6 hm³; the envelope has none and equals the PLP curve
 * at 700 / 1059 hm³.
 */

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// Unique helper names: the test suite is a unity build.
namespace
{

constexpr Real colbun_emin = 381.6243;
constexpr Real colbun_emax = 1553.2459;

std::vector<ReservoirSeepageSegment> seep_mol_colbun_2026()
{
  return {
      {.volume = 0.0, .slope = 0.0, .constant = 0.0},
      {.volume = 660.6, .slope = 0.004061368, .constant = -1.868229129},
      {.volume = 750.0, .slope = 0.011517246, .constant = -7.605085852},
      {.volume = 979.5, .slope = 0.011894884, .constant = -7.924137075},
  };
}

/// PLP value of the curve at V (segment selected at V itself).
Real seep_mol_plp_q(Real v)
{
  const auto segs = seep_mol_colbun_2026();
  const auto coeffs = select_seepage_coeffs(segs, v);
  return coeffs.intercept + (coeffs.slope * v);
}

/// One reservoir drained by a free hydro unit (720 h block, demand above
/// what the water can serve) plus a seepage waterway to a drain.  The
/// water has value, so the seepage flow is as small as the rows allow.
System seep_mol_colbun_system(Real emin, Real eini)
{
  return System {
      .name = "seepage_max_of_lines",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 4000.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 10000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 10000.0,
              },
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_rsv"},
              {.uid = Uid {2}, .name = "j_drain", .drain = true},
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_turb",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 10000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_filt",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 1000.0,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "colbun",
                  .junction = Uid {1},
                  .capacity = 2000.0,
                  .emin = emin,
                  .emax = colbun_emax,
                  .eini = eini,
              },
          },
      .reservoir_seepage_array =
          {
              {
                  .uid = Uid {1},
                  .name = "colbun_filt",
                  .waterway = Uid {2},
                  .reservoir = Uid {1},
                  .segments = seep_mol_colbun_2026(),
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };
}

Simulation seep_mol_month()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 720}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

/// Options with `seepage_mode` = @p mode; unset = `max_of_lines`, the
/// mode this file tests (the built-in default is `convex_hull`).
PlanningOptionsLP seep_mol_options(OptName mode)
{
  PlanningOptions po;
  po.model_options.scale_objective = OptReal {1.0};
  po.model_options.seepage_mode =
      mode ? std::move(mode) : OptName {"max_of_lines"};
  return PlanningOptionsLP {std::move(po)};
}

/// Options without `seepage_mode`: the built-in default.
PlanningOptionsLP seep_mol_default_options()
{
  PlanningOptions po;
  po.model_options.scale_objective = OptReal {1.0};
  return PlanningOptionsLP {std::move(po)};
}

struct SeepMolSolved
{
  Real efin {0.0};
  Real q {0.0};
  std::size_t segment_rows {0};
  std::size_t equality_rows {0};
};

SeepMolSolved seep_mol_solve(const System& system,
                             const PlanningOptionsLP& options)
{
  const auto simulation = seep_mol_month();
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(lp.is_optimal());
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto& seep = system_lp.elements<ReservoirSeepageLP>().front();
  const auto sol = lp.get_col_sol();
  SeepMolSolved out;
  out.efin = sol[static_cast<std::size_t>(rsv.efin_col_at(scenario, stage))];
  const auto& cols = seep.seepage_cols_at(scenario, stage);
  REQUIRE(cols.size() == 1);
  out.q = sol[static_cast<std::size_t>(cols.begin()->second)];
  out.equality_rows = seep.seepage_rows_at(scenario, stage).size();
  for (const auto& [buid, rows] :
       seep.seepage_segment_rows_at_or_empty(scenario, stage))
  {
    out.segment_rows += rows.size();
  }
  return out;
}

}  // namespace

TEST_CASE("SeepageMode option names and default (convex_hull)")  // NOLINT
{
  CHECK(enum_from_name<SeepageMode>("max_of_lines")
        == SeepageMode::max_of_lines);
  CHECK(enum_from_name<SeepageMode>("segment_at_start")
        == SeepageMode::segment_at_start);
  CHECK_FALSE(enum_from_name<SeepageMode>("bogus").has_value());
  CHECK(seep_mol_default_options().seepage_mode() == SeepageMode::convex_hull);
  CHECK(seep_mol_options({}).seepage_mode() == SeepageMode::max_of_lines);
  CHECK(seep_mol_options("segment_at_start").seepage_mode()
        == SeepageMode::segment_at_start);
  CHECK(seep_mol_options("nope").seepage_mode() == SeepageMode::convex_hull);

  ModelOptions base;
  ModelOptions over;
  over.seepage_mode = OptName {"segment_at_start"};
  base.merge(over);
  CHECK(base.seepage_mode.value_or("") == "segment_at_start");
}

TEST_CASE("ReservoirSeepageLP max_of_lines: Colbún curve")  // NOLINT
{
  SUBCASE("no floor: a stage starting in segment 3 drains to emin")
  {
    const auto got = seep_mol_solve(seep_mol_colbun_system(colbun_emin, 1059.0),
                                    seep_mol_options({}));
    CHECK(got.efin == doctest::Approx(colbun_emin).epsilon(1e-6));
    // Envelope at emin: max(0, every line < 0) = 0.
    CHECK(got.q == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(got.segment_rows == 5);  // 4 lines + the chord cap
    CHECK(got.equality_rows == 0);
  }

  SUBCASE("segment_at_start keeps the PLP floors")
  {
    const auto got = seep_mol_solve(seep_mol_colbun_system(colbun_emin, 1059.0),
                                    seep_mol_options("segment_at_start"));
    // eini 1059 selects segment 3: q = −7.924 + 0.011895·efin ≥ 0.
    CHECK(got.efin == doctest::Approx(7.924137075 / 0.011894884));
    CHECK(got.efin > 666.0);
    CHECK(got.segment_rows == 0);
    CHECK(got.equality_rows == 1);

    const auto seg1 = seep_mol_solve(seep_mol_colbun_system(colbun_emin, 700.0),
                                     seep_mol_options("segment_at_start"));
    CHECK(seg1.efin == doctest::Approx(460.0).epsilon(1e-4));
  }

  SUBCASE("equals the PLP curve at 700 and 1059 hm³")
  {
    // efin is pushed down to emin = V (the water is worth more in the
    // turbine), so q is the envelope at V.
    for (const Real v : {700.0, 1059.0}) {
      CAPTURE(v);
      const auto got = seep_mol_solve(seep_mol_colbun_system(v, v + 50.0),
                                      seep_mol_options({}));
      CHECK(got.efin == doctest::Approx(v));
      CHECK(got.q == doctest::Approx(seep_mol_plp_q(v)).epsilon(1e-6));
    }
    CHECK(seep_mol_plp_q(700.0) == doctest::Approx(0.97473).epsilon(1e-4));
    CHECK(seep_mol_plp_q(1059.0) == doctest::Approx(4.67294).epsilon(1e-4));
  }

  SUBCASE("near a break-point the envelope takes the larger line")
  {
    // At 750 hm³ segment 1 (1.1777) lies above segment 2 (1.0328).
    const auto got = seep_mol_solve(seep_mol_colbun_system(750.0, 800.0),
                                    seep_mol_options({}));
    CHECK(
        got.q
        == doctest::Approx(-1.868229129 + (0.004061368 * 750.0)).epsilon(1e-6));
  }
}

TEST_CASE(
    "ReservoirSeepageLP max_of_lines: chord cap stops a bypass")  // NOLINT
{
  // The seepage outlet feeds a downstream turbine while the main turbine
  // waterway is capped at 1 m³/s: the water is worth more through the
  // seepage, so the `>=` rows alone would push q up to its fmax.  The
  // chord of the envelope over [emin, emax] caps it.
  auto system = seep_mol_colbun_system(colbun_emin, 1059.0);
  system.waterway_array[0].fmax = 1.0;
  system.junction_array.push_back({.uid = Uid {3}, .name = "j_down"});
  system.waterway_array[1].junction_b = Uid {3};
  system.waterway_array.push_back({
      .uid = Uid {3},
      .name = "ww_down",
      .junction_a = Uid {3},
      .junction_b = Uid {2},
      .fmin = 0.0,
      .fmax = 10000.0,
  });
  system.generator_array.push_back({
      .uid = Uid {3},
      .name = "hydro_down",
      .bus = Uid {1},
      .gcost = 0.0,
      .capacity = 10000.0,
  });
  system.turbine_array.push_back({
      .uid = Uid {2},
      .name = "tur_down",
      .waterway = Uid {3},
      .generator = Uid {3},
      .production_factor = 1.0,
  });
  const auto got = seep_mol_solve(system, seep_mol_options({}));
  const Real q_emax = -7.924137075 + (0.011894884 * colbun_emax);
  const Real chord_slope = q_emax / (colbun_emax - colbun_emin);
  CHECK(got.q <= q_emax + 1e-6);
  CHECK(
      got.q
      == doctest::Approx(chord_slope * (got.efin - colbun_emin)).epsilon(1e-6));
  CHECK(got.q < 1000.0);
}

TEST_CASE("ReservoirSeepageLP max_of_lines: update_lp is a no-op")  // NOLINT
{
  const auto simulation = seep_mol_month();
  const auto options = seep_mol_options({});
  SimulationLP simulation_lp(simulation, options);
  const auto system = seep_mol_colbun_system(colbun_emin, 1059.0);
  SystemLP system_lp(system, simulation_lp);
  auto& seep = system_lp.elements<ReservoirSeepageLP>().front();
  CHECK(seep.update_lp(system_lp,
                       simulation_lp.scenarios().front(),
                       simulation_lp.stages().front())
        == 0);
}

TEST_CASE("SDDP with max_of_lines seepage: cuts stay valid")  // NOLINT
{
  // 5 phases; the reservoir loses water through a convex seepage curve
  // max(0.01·V, 0.03·V − 4) (break at 200 hm³).  The fixed envelope rows
  // make every phase LP independent of the trial state, so the Benders
  // cuts are valid: LB ≤ monolithic optimum ≤ UB, and SDDP converges.
  const auto add_seepage = [](Planning& planning)
  {
    auto& sys = planning.system;
    sys.waterway_array.push_back({
        .uid = Uid {2},
        .name = "ww_filt",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 100.0,
    });
    sys.reservoir_seepage_array = {
        {
            .uid = Uid {1},
            .name = "filt",
            .waterway = Uid {2},
            .reservoir = Uid {1},
            .segments =
                {
                    {.volume = 0.0, .slope = 0.01, .constant = 0.0},
                    {.volume = 200.0, .slope = 0.03, .constant = -4.0},
                },
        },
    };
    planning.options.model_options.seepage_mode = "max_of_lines";
  };

  auto mono_planning = make_5phase_reservoir_planning();
  add_seepage(mono_planning);
  PlanningLP mono(std::move(mono_planning));
  const auto mono_result = mono.resolve();
  REQUIRE(mono_result.has_value());
  double mono_total = 0.0;
  for (int p = 0; p < 5; ++p) {
    mono_total += mono.system(first_scene_index(), PhaseIndex {p})
                      .linear_interface()
                      .get_obj_value_raw();
  }
  CHECK(mono_total > 0.0);

  auto sddp_planning = make_5phase_reservoir_planning();
  add_seepage(sddp_planning);
  PlanningLP plp(std::move(sddp_planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 50;
  sddp_opts.convergence_tol = 1e-4;
  SDDPMethod sddp(plp, sddp_opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  CHECK(last.converged);
  for (const auto& it : *results) {
    CAPTURE(it.iteration_index);
    CHECK(it.lower_bound <= (mono_total * (1.0 + 1e-6)) + 1e-6);
  }
  CHECK(last.upper_bound == doctest::Approx(mono_total).epsilon(0.01));
  CHECK(last.lower_bound == doctest::Approx(mono_total).epsilon(0.01));
}

TEST_CASE(
    "Seepage default convex_hull = max_of_lines on a convex curve")  // NOLINT
{
  // The convex Colbún-like curve max(0, 0.01·V − 2, 0.03·V − 10)
  // (continuous: break-points at 200 and 400 hm³): same efin, same
  // seepage, same objective under the default and under max_of_lines,
  // both with the water valued (drain) and in the bypass.
  const auto solve = [](const System& system, const PlanningOptionsLP& opts)
  {
    const auto simulation = seep_mol_month();
    SimulationLP simulation_lp(simulation, opts);
    SystemLP system_lp(system, simulation_lp);
    auto&& lp = system_lp.linear_interface();
    REQUIRE(lp.resolve().has_value());
    REQUIRE(lp.is_optimal());
    return lp.get_obj_value_raw();
  };
  for (const Real eini : {450.0, 800.0, 1059.0}) {
    CAPTURE(eini);
    auto system = seep_mol_colbun_system(colbun_emin, eini);
    system.reservoir_seepage_array[0].segments = {
        {.volume = 0.0, .slope = 0.0, .constant = 0.0},
        {.volume = 200.0, .slope = 0.01, .constant = -2.0},
        {.volume = 400.0, .slope = 0.03, .constant = -10.0},
    };
    const auto hull = seep_mol_solve(system, seep_mol_default_options());
    const auto lines = seep_mol_solve(system, seep_mol_options({}));
    CHECK(hull.efin == doctest::Approx(lines.efin).epsilon(1e-9));
    CHECK(hull.q == doctest::Approx(lines.q).epsilon(1e-9));
    CHECK(
        solve(system, seep_mol_default_options())
        == doctest::Approx(solve(system, seep_mol_options({}))).epsilon(1e-9));
  }
}
