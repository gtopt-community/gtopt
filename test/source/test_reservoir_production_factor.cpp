// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_production_factor.hpp
 * @brief     Unit tests for ReservoirProductionFactor,
 * evaluate_production_factor, and the LP coefficient update mechanism
 * @date      2026-03-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/update_context.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// ─── evaluate_production_factor tests
// ──────────────────────────────────────────────

TEST_CASE("evaluate_production_factor with empty segments returns 1.0")
{
  using namespace gtopt;

  const std::vector<ProductionFactorSegment> segments {};
  CHECK(evaluate_production_factor(segments, 0.0) == doctest::Approx(1.0));
  CHECK(evaluate_production_factor(segments, 500.0) == doctest::Approx(1.0));
}

TEST_CASE("evaluate_production_factor with single segment")
{
  using namespace gtopt;

  // constant = 1.2, slope = 0.0002, volume breakpoint = 0
  // efficiency(V) = 1.2 + 0.0002 * (V - 0) = 1.2 + 0.0002 * V
  const std::vector<ProductionFactorSegment> segments {
      {.volume = 0.0, .slope = 0.0002, .constant = 1.2},
  };

  CHECK(evaluate_production_factor(segments, 0.0) == doctest::Approx(1.2));
  CHECK(evaluate_production_factor(segments, 500.0) == doctest::Approx(1.3));
  CHECK(evaluate_production_factor(segments, 1000.0) == doctest::Approx(1.4));
}

TEST_CASE(
    "evaluate_production_factor with multiple segments (concave envelope)")
{
  using namespace gtopt;

  // Two segments creating a concave envelope (PLP FRendimientos style):
  // constant is the value AT the breakpoint (point-slope form).
  // seg1: constant=2.0, slope=0.001, volume=0.0 → 2.0 + 0.001 * (V-0)
  // seg2: constant=2.8, slope=0.0002, volume=500.0 → 2.8 + 0.0002*(V-500)
  //
  // The Fortran FRendimientos computes min over all segments:
  // At V=0:   seg1=2.0, seg2=2.8+0.0002*(-500)=2.7 → min=2.0
  // At V=500: seg1=2.5, seg2=2.8 → min=2.5
  // At V=1500: seg1=3.5, seg2=2.8+0.0002*1000=3.0 → min=3.0
  const std::vector<ProductionFactorSegment> segments {
      {.volume = 0.0, .slope = 0.001, .constant = 2.0},
      {.volume = 500.0, .slope = 0.0002, .constant = 2.8},
  };

  CHECK(evaluate_production_factor(segments, 0.0) == doctest::Approx(2.0));
  CHECK(evaluate_production_factor(segments, 500.0) == doctest::Approx(2.5));
  CHECK(evaluate_production_factor(segments, 1500.0) == doctest::Approx(3.0));
}

TEST_CASE("evaluate_production_factor never returns negative")
{
  using namespace gtopt;

  // slope = -0.01 → at large volume, result would go negative
  const std::vector<ProductionFactorSegment> segments {
      {.volume = 0.0, .slope = -0.01, .constant = 1.0},
  };

  CHECK(evaluate_production_factor(segments, 0.0) == doctest::Approx(1.0));
  CHECK(evaluate_production_factor(segments, 50.0) == doctest::Approx(0.5));
  CHECK(evaluate_production_factor(segments, 200.0) == doctest::Approx(0.0));
}

// ─── ReservoirProductionFactor struct tests
// ───────────────────────────────────────

TEST_CASE("ReservoirProductionFactor default construction")
{
  using namespace gtopt;

  const ReservoirProductionFactor re;

  CHECK(re.uid == Uid {unknown_uid});
  CHECK(re.name == Name {});
  CHECK_FALSE(re.active.has_value());
  CHECK(re.turbine == SingleId {unknown_uid});
  CHECK(re.reservoir == SingleId {unknown_uid});
  CHECK_FALSE(re.mean_production_factor.has_value());
  CHECK(re.mean_production_factor_or_default() == doctest::Approx(1.0));
  CHECK(re.segments.empty());
}

TEST_CASE("ReservoirProductionFactor attribute assignment")
{
  using namespace gtopt;

  ReservoirProductionFactor re;

  re.uid = 9001;
  re.name = "eff_colbun";
  re.turbine = Uid {101};
  re.reservoir = Uid {201};
  re.mean_production_factor = 1.53;
  re.segments = {
      {.volume = 0.0, .slope = 0.0002294, .constant = 1.2558},
      {.volume = 500.0, .slope = 0.0001, .constant = 1.53},
  };
  CHECK(re.uid == 9001);
  CHECK(re.name == "eff_colbun");
  CHECK(std::get<Uid>(re.turbine) == Uid {101});
  CHECK(std::get<Uid>(re.reservoir) == Uid {201});
  CHECK(re.mean_production_factor.value_or(-1.0) == doctest::Approx(1.53));
  CHECK(re.segments.size() == 2);
  CHECK(re.segments[0].constant == doctest::Approx(1.2558));
  CHECK(re.segments[1].slope == doctest::Approx(0.0001));
}

// ─── ProductionFactorSegment tests
// ────────────────────────────────────────────────

TEST_CASE("ProductionFactorSegment default values")
{
  using namespace gtopt;

  const ProductionFactorSegment seg;

  CHECK(seg.volume == doctest::Approx(0.0));
  CHECK(seg.slope == doctest::Approx(0.0));
  CHECK(seg.constant == doctest::Approx(0.0));
}

// ─── Turbine main_reservoir field ───────────────────────────────────────────

TEST_CASE("Turbine main_reservoir field")
{
  using namespace gtopt;

  SUBCASE("default has no main_reservoir")
  {
    const Turbine turbine;
    CHECK_FALSE(turbine.main_reservoir.has_value());
  }

  SUBCASE("can set main_reservoir")
  {
    Turbine turbine;
    turbine.main_reservoir = Uid {201};

    REQUIRE(turbine.main_reservoir.has_value());
    CHECK(std::get<Uid>(turbine.main_reservoir.value()) == Uid {201});
  }
}

// ─── SystemLP with ReservoirProductionFactor
// ──────────────────────────────────────

TEST_CASE("SystemLP with reservoir production factor element")
{
  using namespace gtopt;

  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };

  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };

  const Array<Junction> junction_array = {
      {
          .uid = Uid {1},
          .name = "j_upstream",
      },
      {
          .uid = Uid {2},
          .name = "j_downstream",
          .drain = true,
      },
  };

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };

  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 500.0,
      },
  };

  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };

  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.001, .constant = 1.0},
                  {.volume = 800.0, .slope = 0.0001, .constant = 1.5},
              },
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
              {
                  .uid = Uid {2},
                  .duration = 2,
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

  const System system = {
      .name = "HydroEfficiencyTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto&& lp = system_lp.linear_interface();
  CHECK(lp.get_numrows() > 0);
  CHECK(lp.get_numcols() > 0);

  SUBCASE("system solves successfully")
  {
    auto result = lp.resolve();
    REQUIRE(result.has_value());
    CHECK(result.value() == 0);
  }

  SUBCASE("ReservoirProductionFactorLP stores coefficient indices")
  {
    auto& effs = system_lp.elements<ReservoirProductionFactorLP>();
    REQUIRE(effs.size() == 1);

    auto& eff = effs.front();
    CHECK(eff.has_coeff_indices(make_uid<Scenario>(0), make_uid<Stage>(1)));

    const auto& bmap =
        eff.coeff_indices_at(make_uid<Scenario>(0), make_uid<Stage>(1));
    CHECK(bmap.size() == 2);  // 2 blocks
  }

  SUBCASE("update_lp modifies coefficients using the average volume")
  {
    // First solve to establish baseline
    auto result = lp.resolve();
    REQUIRE(result.has_value());
    CHECK(result.value() == 0);

    // update_lp evaluates the factor at the stage's AVERAGE solved volume
    // (eini + efin) / 2.  efin depends on which of the equally optimal
    // vertices the solver returns (HiGHS 1.16 ends lower than 1.15 / CPLEX),
    // so take the same average from the solution -- before update_lp, which
    // edits a coefficient and so invalidates the cached solution.
    auto& rsv_lp = system_lp.elements<ReservoirLP>().front();
    const auto& sc0 = system_lp.scene().scenarios().front();
    const auto& stages = system_lp.phase().stages();
    const auto stg_it = std::ranges::find_if(
        stages, [](const auto& st) { return st.uid() == make_uid<Stage>(1); });
    REQUIRE(stg_it != stages.end());
    const auto volume = average_volume_from_cache(
        system_lp,
        sc0,
        *stg_it,
        make_reservoir_ref_cache(rsv_lp, sc0, *stg_it));
    CHECK(volume <= doctest::Approx(500.0));

    const auto updated = system_lp.update_lp();
    CHECK(updated > 0);

    // Verify the coefficient was changed (original was -1.0).
    auto& effs = system_lp.elements<ReservoirProductionFactorLP>();
    auto& eff = effs.front();
    // Concave-envelope min (PLP FRendimientos) at volume v:
    // seg1: 1.0 + 0.001*v, seg2: 1.5 + 0.0001*(v-800); 1.47 at v = 500.
    const auto expected_rate = eff.compute_production_factor(volume);
    CHECK(expected_rate > 0.0);

    // Check that the LP coefficient matches
    const auto& bmap =
        eff.coeff_indices_at(make_uid<Scenario>(0), make_uid<Stage>(1));
    for (const auto& [buid, ci] : bmap) {
      const auto coeff = lp.get_coeff(ci.row, ci.col);
      CHECK(coeff == doctest::Approx(-expected_rate));
    }

    // Re-solve with the updated coefficient
    auto result2 = lp.resolve();
    REQUIRE(result2.has_value());
    CHECK(result2.value() == 0);
  }
}

TEST_CASE("ReservoirProductionFactorLP - update_lp with different eini segment")
{
  using namespace gtopt;

  // eini=100 → seg1 (volume < 800). update_lp iter=0/phase=0 uses eini.
  // The initial production_factor=1.0 from Turbine will be overwritten by
  // the production factor evaluated at eini=100.
  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };

  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };

  const Array<Junction> junction_array = {
      {
          .uid = Uid {1},
          .name = "j_upstream",
      },
      {
          .uid = Uid {2},
          .name = "j_downstream",
          .drain = true,
      },
  };

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };

  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 100.0,
      },
  };

  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };

  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.001, .constant = 1.0},
                  {.volume = 800.0, .slope = 0.0001, .constant = 1.5},
              },
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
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

  const System system = {
      .name = "PFDiffSegTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto&& lp = system_lp.linear_interface();
  auto result = lp.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // update_lp uses vavg = (eini + efin_from_solution) / 2.
  // physical_eini returns eini=100 (first stage, first phase fallback).
  // physical_efin reads from the LP solution.
  const auto updated = system_lp.update_lp();
  CHECK(updated > 0);

  auto& effs = system_lp.elements<ReservoirProductionFactorLP>();
  auto& eff = effs.front();

  // The coefficient is updated using vavg = (eini + efin_from_solution) / 2.
  // eini = 100 (first-stage fallback), efin comes from the LP solution.
  // With eini=100, seg1 applies: rate ≈ 1.0 + 0.001 * vavg (near 1.1).
  const auto& bmap =
      eff.coeff_indices_at(make_uid<Scenario>(0), make_uid<Stage>(1));
  for (const auto& [buid, ci] : bmap) {
    const auto coeff = lp.get_coeff(ci.row, ci.col);
    // Coefficient is negative rate; should be close to -1.1
    CHECK(coeff == doctest::Approx(-1.1).epsilon(0.01));
  }

  // Re-solve succeeds
  auto result2 = lp.resolve();
  REQUIRE(result2.has_value());
  CHECK(result2.value() == 0);
}

TEST_CASE(
    "ReservoirProductionFactorLP - update_lp with empty segments is "
    "no-op")
{
  using namespace gtopt;

  // Empty segments → the turbine's production_factor stays, no update_lp
  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };

  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };

  const Array<Junction> junction_array = {
      {
          .uid = Uid {1},
          .name = "j_upstream",
      },
      {
          .uid = Uid {2},
          .name = "j_downstream",
          .drain = true,
      },
  };

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };

  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 500.0,
      },
  };

  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };

  // No segments → update_lp should not change coefficients
  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff_noseg",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 2.0,
          .segments = {},
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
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

  const System system = {
      .name = "PFNoOpTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto&& lp = system_lp.linear_interface();
  auto result = lp.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Empty segments → no curve: the turbine keeps its own factor.
  CHECK(system_lp.update_lp() == 0);
}

TEST_CASE(  // NOLINT
    "ReservoirProductionFactorLP - add_to_output via write_out")
{
  // Exercises ReservoirProductionFactorLP::add_to_output (no-op) by calling
  // write_out after the solve. Ensures the pipeline completes without error.

  const Array<Bus> bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };

  const Array<Demand> demand_array = {
      {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 50.0},
  };

  const Array<Junction> junction_array = {
      {.uid = Uid {1}, .name = "j_up"},
      {.uid = Uid {2}, .name = "j_down", .drain = true},
  };

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };

  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 500.0,
      },
  };

  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };

  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          // mean_production_factor unset: every LP consumer reads 1.0.
          .segments =
              {
                  {.volume = 0.0, .slope = 0.001, .constant = 1.0},
                  {.volume = 800.0, .slope = 0.0001, .constant = 1.5},
              },
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 1},
          },
      .scenario_array =
          {
              {.uid = Uid {0}},
          },
  };

  const auto tmpdir = gtopt::test::unique_test_path("gtopt_test_pf_out");
  std::filesystem::create_directories(tmpdir);

  const System system = {
      .name = "PFOutputTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  PlanningOptions opts;
  opts.output_directory = tmpdir.string();
  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto&& lp = system_lp.linear_interface();
  auto result = lp.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Verify objective is non-negative: demand=50 MW served by hydro at gcost=5
  CHECK(lp.get_obj_value_raw() >= 0.0);

  // Verify the production factor element has stored coeff indices for the
  // (scenario, stage) pair — this confirms add_to_lp populated the
  // per-block row/col data that add_to_output would serialize.
  const auto& rpf_lps = system_lp.elements<ReservoirProductionFactorLP>();
  REQUIRE(rpf_lps.size() == 1);
  const auto& rpf_lp = rpf_lps.front();
  const auto& scenario_lp = simulation_lp.scenarios().front();
  const auto& stage_lp = simulation_lp.stages().front();
  CHECK(rpf_lp.has_coeff_indices(scenario_lp.uid(), stage_lp.uid()));

  // The production factor at eini=500 is the min across segments:
  //   seg0: 1.0 + 0.001×(500-0)   = 1.5
  //   seg1: 1.5 + 0.0001×(500-800) = 1.47
  // → min(1.5, 1.47) = 1.47
  const auto pf = rpf_lp.compute_production_factor(500.0);
  CHECK(pf == doctest::Approx(1.47).epsilon(0.01));

  // Unset mean_production_factor: the LP accessor sees the 1.0 default.
  CHECK_FALSE(rpf_lp.production_factor().mean_production_factor.has_value());
  CHECK(rpf_lp.mean_production_factor() == doctest::Approx(1.0));

  // Exercises ReservoirProductionFactorLP::add_to_output (no-op, always true)
  CHECK_NOTHROW(system_lp.write_out());

  std::filesystem::remove_all(tmpdir);
}

// ─── Primal solution verification: generation = production_factor × flow
// ─────
TEST_CASE(
    "ReservoirProductionFactorLP - primal col_sol respects generation = "
    "production_factor * flow")
{
  using namespace gtopt;

  // Constant production factor pf = 2.0 (slope=0, constant=2.0).  Using a
  // flat segment makes the expected coefficient independent of the volume
  // the engine chooses (eini vs. vavg), so the primal check is robust.
  //
  // Turbine conversion row: generation − pf × flow = 0  ⇒  gen = 2 × flow.
  // Demand = 50 MW, hydro is the only generator ⇒ generation = 50 MW and
  // flow = 50 / 2 = 25 hm³/h.  Ratio generation/flow must equal pf = 2.0.
  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };

  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };

  const Array<Junction> junction_array = {
      {
          .uid = Uid {1},
          .name = "j_upstream",
      },
      {
          .uid = Uid {2},
          .name = "j_downstream",
          .drain = true,
      },
  };

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };

  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 500.0,
      },
  };

  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };

  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff_const",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 2.0,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.0, .constant = 2.0},
              },
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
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

  const System system = {
      .name = "PFPrimalTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  // A non-zero demand_fail_cost is required to install the load-balance row
  // (load + fail == capacity).  Without it, the load variable is free on
  // [0, capacity] with no cost, so the optimizer leaves it at 0 and hydro
  // never dispatches (flow == 0).  The penalty (1000 $/MWh) far exceeds the
  // hydro gcost (5 $/MWh), so the optimizer prefers to dispatch hydro.
  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1000.0;
  const PlanningOptionsLP options {opts};
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto&& lp = system_lp.linear_interface();

  // Initial solve to populate a primal so update_lp has an efin to read.
  auto result0 = lp.resolve();
  REQUIRE(result0.has_value());
  CHECK(result0.value() == 0);

  // Install the reservoir-dependent production factor (pf=2.0) on the
  // turbine conversion row and re-solve with the corrected coefficient.
  const auto updated = system_lp.update_lp();
  CHECK(updated > 0);

  auto result = lp.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Locate the generation and flow columns for (scenario=0, stage=1, block=1).
  const auto& scenario_lp = simulation_lp.scenarios().front();
  const auto& stage_lp = simulation_lp.stages().front();
  const auto block_uid = stage_lp.blocks().front().uid();

  const auto& gen_lp = system_lp.elements<GeneratorLP>().front();
  const auto& gcols = gen_lp.generation_cols_at(scenario_lp, stage_lp);
  const auto gen_col_it = gcols.find(block_uid);
  REQUIRE(gen_col_it != gcols.end());

  // Built-in waterway turbine: the carried flow lives on the Turbine's own
  // flow column (the production factor links generation to it directly).
  const auto& tur_lp = system_lp.elements<TurbineLP>().front();
  const auto& fcols = tur_lp.flow_cols_at(scenario_lp, stage_lp);
  const auto flow_col_it = fcols.find(block_uid);
  REQUIRE(flow_col_it != fcols.end());

  const auto gen_val = lp.get_col_sol()[gen_col_it->second];
  const auto flow_val = lp.get_col_sol()[flow_col_it->second];

  // With a 50 MW demand and pf=2.0, generation = 50 MW and flow = 25.
  CHECK(gen_val == doctest::Approx(50.0).epsilon(0.01));
  CHECK(flow_val == doctest::Approx(25.0).epsilon(0.01));
  // And the conversion row must hold: generation ≈ pf × flow.
  CHECK(gen_val == doctest::Approx(2.0 * flow_val).epsilon(1e-6));
}

// ─── INVARIANT: add_to_lp produces a valid LP without update_lp ──────────────
//
// The horizon's first stage starts from the case `eini`, which is data:
// the conversion row is built with the curve's factor there, as PLP does
// for its first stage (plp-leecenre.f: RendProm(IRen, 1)).  Later stages
// keep the turbine's `production_factor` until `update_lp` has a volume.
TEST_CASE(  // NOLINT
    "ReservoirProductionFactor: first stage built with the factor at eini")
{
  using namespace gtopt;

  // Set up a single-reservoir hydro-only system.  The PF curve's value
  // at eini=500 is min(1.0+0.001*500, 1.5+0.0001*(500-800)) = min(1.5, 1.47)
  // = 1.47: the factor of stage 1.  Stage 2 keeps the mean, 2.0.
  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };
  const Array<Junction> junction_array = {
      {.uid = Uid {1}, .name = "j_up"},
      {.uid = Uid {2}, .name = "j_dn", .drain = true},
  };
  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };
  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .eini = 500.0,
      },
  };
  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .generator = Uid {1},
          // Mean PF = 2.0 (from cenre): the factor of the later stages.
          .production_factor = 2.0,
          .main_reservoir = Uid {1},
      },
  };
  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 2.0,
          .segments =
              {
                  // 1.47 at eini=500, distinct from the mean 2.0.
                  {.volume = 0.0, .slope = 0.001, .constant = 1.0},
                  {.volume = 800.0, .slope = 0.0001, .constant = 1.5},
              },
      },
  };
  const Simulation simulation = {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1},
              {.uid = Uid {2}, .duration = 1},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 1},
              {.uid = Uid {2}, .first_block = 1, .count_block = 1},
          },
      .scenario_array = {{.uid = Uid {0}}},
  };
  const System system = {
      .name = "AddToLpInvariant",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  // Conversion coefficient of a stage, before any solve or update_lp.
  const auto built_coeff = [&](const System& sys, const char* mode, int stage)
  {
    PlanningOptions po;
    po.model_options.production_factor_mode = mode;
    const PlanningOptionsLP options {po};
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(sys, simulation_lp);
    auto& lp = system_lp.linear_interface();
    const auto& eff = system_lp.elements<ReservoirProductionFactorLP>().front();
    const auto& bmap =
        eff.coeff_indices_at(make_uid<Scenario>(0), make_uid<Stage>(stage));
    REQUIRE(bmap.size() == 1);
    const auto& ci = bmap.begin()->second;
    const auto coeff = lp.get_coeff(ci.row, ci.col);
    // Solvable without any prior update_lp call.
    const auto result = lp.resolve();
    REQUIRE(result.has_value());
    CHECK(result.value() == 0);
    return coeff;
  };

  SUBCASE("iterative and taylor: curve at eini, then the mean")
  {
    for (const auto* mode : {"iterative", "taylor"}) {
      CAPTURE(mode);
      CHECK(built_coeff(system, mode, 1) == doctest::Approx(-1.47));
      CHECK(built_coeff(system, mode, 2) == doctest::Approx(-2.0));
    }
  }
  SUBCASE("fixed: the turbine's production_factor everywhere")
  {
    CHECK(built_coeff(system, "fixed", 1) == doctest::Approx(-2.0));
    CHECK(built_coeff(system, "fixed", 2) == doctest::Approx(-2.0));
  }
  SUBCASE("the turbine efficiency still multiplies the factor")
  {
    auto sys = system;
    sys.turbine_array.front().efficiency = 0.5;
    CHECK(built_coeff(sys, "iterative", 1) == doctest::Approx(-0.735));
  }
  SUBCASE("no eini: no known volume, the mean stays")
  {
    auto sys = system;
    sys.reservoir_array.front().eini.reset();
    CHECK(built_coeff(sys, "iterative", 1) == doctest::Approx(-2.0));
  }
  SUBCASE("no segments: no curve, the mean stays")
  {
    auto sys = system;
    sys.reservoir_production_factor_array.front().segments.clear();
    CHECK(built_coeff(sys, "iterative", 1) == doctest::Approx(-2.0));
  }
}

TEST_CASE(  // NOLINT
    "ReservoirProductionFactorLP - waterway-coupled turbine is updated")
{
  // A curve on a classic Turbine → Waterway coupling turbine (no built-in
  // junction arc) used to find no flow column and was never applied: the
  // conversion coefficient stayed at the turbine's production_factor.
  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 200.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };
  const Array<Junction> junction_array = {
      {
          .uid = Uid {1},
          .name = "j_up",
      },
      {
          .uid = Uid {2},
          .name = "j_down",
          .drain = true,
      },
  };
  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 100.0,
      },
  };
  const Array<Reservoir> reservoir_array = {
      {
          .uid = Uid {1},
          .name = "rsv1",
          .junction = Uid {1},
          .capacity = 1000.0,
          .emin = 0.0,
          .emax = 1000.0,
          .eini = 100.0,
      },
  };
  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .waterway = Uid {1},
          .generator = Uid {1},
          .production_factor = 1.0,
          .main_reservoir = Uid {1},
      },
  };
  const Array<ReservoirProductionFactor> reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "eff1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.001, .constant = 1.0},
              },
      },
  };
  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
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
  const System system = {
      .name = "PFWaterwayTurbine",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .reservoir_production_factor_array = reservoir_production_factor_array,
  };

  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());

  auto& eff = system_lp.elements<ReservoirProductionFactorLP>().front();
  const auto suid = make_uid<Scenario>(0);
  const auto tuid = make_uid<Stage>(1);
  REQUIRE(eff.has_coeff_indices(suid, tuid));
  const auto& bmap = eff.coeff_indices_at(suid, tuid);
  REQUIRE(bmap.size() == 1);

  CHECK(system_lp.update_lp() > 0);
  for (const auto& [buid, ci] : bmap) {
    // pf((eini + efin) / 2) with eini = 100: 1.0 + 0.001·V ≈ 1.1, not the
    // turbine's 1.0.
    CHECK(lp.get_coeff(ci.row, ci.col) == doctest::Approx(-1.1).epsilon(0.01));
  }
}
