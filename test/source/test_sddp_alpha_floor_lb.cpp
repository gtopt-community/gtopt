// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_alpha_floor_lb.cpp
 * @brief     SDDP α floor (`alpha_floor_mode`) and reported LB
 * (`lower_bound_mode`)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two-phase hydro toy: a reservoir of 100 starts full and phase 1 has
 * more demand than water, so iteration 1 (α pinned at 0) drains it.  The
 * phase-2 trial state is the empty reservoir, where the water value is
 * the failure cost: the first cut is steep, and its box minimum
 * `rhs − c·emax` is far below 0.  Phase 1 has a cheap thermal unit, so
 * storing water costs little and the iteration-2 master takes the box
 * corner: the raw LB drops below the iteration-1 LB (the CEN collapse of
 * #947 in miniature).
 *
 * The second fixture (`make_caudal_soft_floor`) is the stronger #947
 * repro: the three-stage Hydro_thermal example of SDDP.jl (reservoir
 * [5, 15], x0 = 10, inflow {0, 3, 10} per stage, thermal cost 1/2/3,
 * demand 7.5) with a soft Tennant environmental flow (fmin = 26/15,
 * fmin_fcost = 1000), one forward path (the driest, p000) and the three
 * apertures {p000, p111, p222}.  Under box_min the raw LB stalls at
 * −1189.84 for every iteration: the wet aperture of phase 2 fills the
 * reservoir to emax = 15, where the only phase-3 cut (built at the dry
 * forward state 6.53) extrapolates to −2763.6; the forward path never
 * visits that state, so no cut ever corrects it, the phase-1 cut is the
 * same every iteration and the LB is a fixed point.  `auto` floors α at
 * 0 (the costs are provably >= 0) and the LB reaches 36.81.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

constexpr double alpha_floor_toy_emax = 100.0;
constexpr double alpha_floor_toy_fail_cost = 1000.0;

/// The #947 toy.  @p negative_cost adds a phase-2 unit with a negative
/// generation cost (the proof behind `auto` must then fail).
[[nodiscard]] Planning make_alpha_floor_toy(bool negative_cost = false,
                                            double negative_capacity = 1.0)
{
  Simulation simulation = {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 4.0},
              {.uid = Uid {2}, .duration = 4.0},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 1},
              {.uid = Uid {2}, .first_block = 1, .count_block = 1},
          },
      .scenario_array =
          {
              {.uid = Uid {1}, .probability_factor = 1.0},
          },
      .phase_array =
          {
              {.uid = Uid {1}, .first_stage = 0, .count_stage = 1},
              {.uid = Uid {2}, .first_stage = 1, .count_stage = 1},
          },
  };

  System system = {
      .name = "alpha_floor_toy",
      .bus_array =
          {
              {.uid = Uid {1}, .name = "b1"},
          },
      .demand_array =
          {
              // Phase 1: 30 MW x 4 h = 120 MWh > 100 of water.
              {
                  .uid = Uid {1},
                  .name = "d_p1",
                  .active = std::vector<IntBool> {True, False},
                  .bus = Uid {1},
                  .capacity = 30.0,
              },
              // Phase 2: 10 MW x 4 h = 40 MWh, water or failure only.
              {
                  .uid = Uid {2},
                  .name = "d_p2",
                  .active = std::vector<IntBool> {False, True},
                  .bus = Uid {1},
                  .capacity = 10.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_gen",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "cheap_thermal_p1",
                  .active = std::vector<IntBool> {True, False},
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 100.0,
              },
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_up"},
              {.uid = Uid {2}, .name = "j_down", .drain = true},
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww1",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 100.0,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = alpha_floor_toy_emax,
                  .emin = 0.0,
                  .emax = alpha_floor_toy_emax,
                  .eini = alpha_floor_toy_emax,
                  .fmin = -1000.0,
                  .fmax = +1000.0,
                  .flow_conversion_rate = 1.0,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur1",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };
  if (negative_cost) {
    system.generator_array.push_back(Generator {
        .uid = Uid {3},
        .name = "negative_cost_p2",
        .active = std::vector<IntBool> {False, True},
        .bus = Uid {1},
        .gcost = -5.0,
        .capacity = negative_capacity,
    });
  }

  PlanningOptions options;
  options.model_options.demand_fail_cost = alpha_floor_toy_fail_cost;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

[[nodiscard]] SDDPOptions alpha_floor_toy_sddp_options(int max_iterations,
                                                       LowerBoundMode lb_mode)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.min_iterations = max_iterations;
  opts.convergence_tol = 0.0;  // run every iteration
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};  // pure Benders backward
  opts.enable_api = false;
  opts.lower_bound_mode = lb_mode;
  return opts;
}

struct AlphaFloorToyRun
{
  std::vector<SDDPIterationResult> results;
  double alpha_low {};  ///< phase-1 α lower bound after the run [$]
  double box_min {};  ///< min over the phase-1 cuts of rhs − Σ max(c·x)
  std::size_t n_cuts {};
  bool proven {};  ///< PlanningLP::future_cost_nonnegative(phase 1)
};

[[nodiscard]] AlphaFloorToyRun run_alpha_floor_toy(
    AlphaFloorMode floor_mode,
    LowerBoundMode lb_mode,
    int max_iterations,
    bool negative_cost = false,
    double negative_capacity = 1.0)
{
  auto planning = make_alpha_floor_toy(negative_cost, negative_capacity);
  planning.options.sddp_options.alpha_floor_mode = floor_mode;
  PlanningLP plp(std::move(planning));

  SDDPMethod sddp(plp, alpha_floor_toy_sddp_options(max_iterations, lb_mode));
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  AlphaFloorToyRun run {
      .results = std::move(*results),
      .proven = plp.future_cost_nonnegative(PhaseIndex {0}),
  };

  const auto& sim = plp.simulation();
  const auto* alpha = find_alpha_state_var(sim, SceneIndex {0}, PhaseIndex {0});
  REQUIRE(alpha != nullptr);
  const auto alpha_col = alpha->col();
  auto& li = plp.system(SceneIndex {0}, PhaseIndex {0}).linear_interface();
  const auto low = li.get_col_low();
  const auto upp = li.get_col_upp();
  run.alpha_low = low[alpha_col];

  // Box minimum of every phase-1 cut, written out for the one state
  // column of the toy (the reservoir's efin): rhs − Σ max(c_j·x_j).
  std::optional<double> box_min;
  for (const auto& cut : li.active_cuts()) {
    if (!cut.cmap.contains(alpha_col)) {
      continue;
    }
    ++run.n_cuts;
    double sup = 0.0;
    for (const auto& [col, coef] : cut.cmap) {
      if (col == alpha_col || coef == 0.0) {
        continue;
      }
      sup += (coef > 0.0) ? coef * upp[col] : coef * low[col];
    }
    const double floor = cut.lowb - sup;
    box_min = box_min ? std::min(*box_min, floor) : floor;
  }
  run.box_min = box_min.value_or(0.0);
  return run;
}

/// The caudal repro of #947 (see the file header).  Inflow levels per
/// stage {0, 3, 10}; scenario `p<a><b><c>` (uid 9a + 3b + c + 1) takes
/// level a, b, c in stages 1, 2, 3.
[[nodiscard]] Planning make_caudal_soft_floor()
{
  constexpr std::array<double, 3> levels {0.0, 3.0, 10.0};
  constexpr double tennant_fmin = 26.0 / 15.0;

  Simulation simulation;
  for (int t = 0; t < 3; ++t) {
    simulation.block_array.push_back({.uid = Uid {t + 1}, .duration = 1.0});
    simulation.stage_array.push_back({
        .uid = Uid {t + 1},
        .first_block = static_cast<Size>(t),
        .count_block = 1,
    });
    simulation.phase_array.push_back({
        .uid = Uid {t + 1},
        .first_stage = static_cast<Size>(t),
        .count_stage = 1,
        .apertures = {Uid {1}, Uid {2}, Uid {3}},
    });
  }
  std::vector<std::vector<std::vector<double>>> discharge;
  for (std::size_t a = 0; a < 3; ++a) {
    for (std::size_t b = 0; b < 3; ++b) {
      for (std::size_t c = 0; c < 3; ++c) {
        const auto uid = static_cast<int>((9 * a) + (3 * b) + c + 1);
        simulation.scenario_array.push_back({
            .uid = Uid {uid},
            .probability_factor = 1.0 / 27.0,
        });
        discharge.push_back({{levels[a]}, {levels[b]}, {levels[c]}});
      }
    }
  }
  // One forward path: the driest scenario p000.
  simulation.scene_array = {
      {
          .uid = Uid {1},
          .name = "dry_path",
          .active = {},
          .first_scenario = 0,
          .count_scenario = 1,
      },
  };
  // Backward apertures p000, p111, p222.
  simulation.aperture_array = {
      {.uid = Uid {1},
       .source_scenario = Uid {1},
       .probability_factor = 1.0 / 3.0},
      {.uid = Uid {2},
       .source_scenario = Uid {14},
       .probability_factor = 1.0 / 3.0},
      {.uid = Uid {3},
       .source_scenario = Uid {27},
       .probability_factor = 1.0 / 3.0},
  };

  using Vec = std::vector<double>;
  System system = {
      .name = "caudal_soft_floor",
      .bus_array =
          {
              {.uid = Uid {1}, .name = "b1"},
          },
      .demand_array =
          {
              {.uid = Uid {1}, .name = "d", .bus = Uid {1}, .capacity = 7.5},
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g_hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "g_thermal",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {{1.0}, {2.0}, {3.0}},
                  .capacity = 100.0,
              },
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_top"},
              {.uid = Uid {2}, .name = "j_mid"},
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_turb",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_spill",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 10000.0,
              },
              // Soft Tennant river flow: no hard floor, shortfall priced.
              {
                  .uid = Uid {3},
                  .name = "ww_river",
                  .junction_a = Uid {2},
                  .fmin = tennant_fmin,
                  .fmin_fcost = 1000.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .direction = 1,
                  .junction = Uid {1},
                  .discharge = std::move(discharge),
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv",
                  .junction = Uid {1},
                  .capacity = 15.0,
                  .emin = 5.0,
                  .emax = 15.0,
                  .eini = 10.0,
                  .flow_conversion_rate = 1.0,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "t",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

struct CaudalSoftFloorRun
{
  std::vector<SDDPIterationResult> results;
  bool proven {};  ///< PlanningLP::future_cost_nonnegative(phase 1)
};

[[nodiscard]] CaudalSoftFloorRun run_caudal_soft_floor(
    AlphaFloorMode floor_mode, LowerBoundMode lb_mode, int max_iterations)
{
  auto planning = make_caudal_soft_floor();
  planning.options.sddp_options.alpha_floor_mode = floor_mode;
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.min_iterations = max_iterations;
  opts.convergence_tol = 0.0;  // run every iteration
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.lower_bound_mode = lb_mode;  // apertures: the per-phase lists

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  return {
      .results = std::move(*results),
      .proven = plp.future_cost_nonnegative(PhaseIndex {0}),
  };
}

constexpr double caudal_stall_lb = -1189.8407407407;  ///< box_min fixed point
constexpr double caudal_auto_lb = 36.805854;  ///< auto, = alpha_min 0

}  // namespace

TEST_CASE("reported_lower_bound — best is the running maximum")  // NOLINT
{
  CHECK(reported_lower_bound(5.0, std::nullopt, LowerBoundMode::best)
        == doctest::Approx(5.0));
  CHECK(reported_lower_bound(-2.87e9, 42.27e6, LowerBoundMode::best)
        == doctest::Approx(42.27e6));
  CHECK(reported_lower_bound(86.42e6, 42.27e6, LowerBoundMode::best)
        == doctest::Approx(86.42e6));
  CHECK(reported_lower_bound(-2.87e9, 42.27e6, LowerBoundMode::last)
        == doctest::Approx(-2.87e9));
}

TEST_CASE(
    "objective_terms_nonnegative — box-minimum proof of alpha floor auto")  // NOLINT
{
  const std::vector<double> low {
      0.0,
      0.0,
      -5.0,
      -10.0,
  };
  const std::vector<double> upp {
      1.0,
      1.0,
      5.0,
      0.0,
  };

  SUBCASE("positive costs on non-negative columns")
  {
    const std::vector<double> obj {
        1.0,
        2.0,
        0.0,
        0.0,
    };
    CHECK(objective_terms_nonnegative(obj, low, upp));
  }
  SUBCASE("negative cost on a non-positive column is a positive term")
  {
    const std::vector<double> obj {
        1.0,
        0.0,
        0.0,
        -3.0,
    };
    CHECK(objective_terms_nonnegative(obj, low, upp));
  }
  SUBCASE("negative generation cost fails")
  {
    const std::vector<double> obj {
        -1.0,
        0.0,
        0.0,
        0.0,
    };
    CHECK_FALSE(objective_terms_nonnegative(obj, low, upp));
  }
  SUBCASE("priced column with a negative lower bound fails")
  {
    const std::vector<double> obj {
        0.0,
        0.0,
        1.0,
        0.0,
    };
    CHECK_FALSE(objective_terms_nonnegative(obj, low, upp));
  }
  SUBCASE("skipped columns (alpha) are not checked")
  {
    const std::vector<double> obj {
        0.0,
        0.0,
        1.0,
        0.0,
    };
    const std::vector<ColIndex> skip {ColIndex {2}};
    CHECK(objective_terms_nonnegative(obj, low, upp, skip));
  }
  SUBCASE("demand-failure substitution: -fail*load plus the constant")
  {
    // load in [0, 10], cost -4000 (fail 1000 x 4 h), constant +40000.
    const std::vector<double> d_obj {
        -4000.0,
    };
    const std::vector<double> d_low {
        0.0,
    };
    const std::vector<double> d_upp {
        10.0,
    };
    CHECK(objective_terms_nonnegative(d_obj, d_low, d_upp, {}, 40000.0));
    CHECK_FALSE(objective_terms_nonnegative(d_obj, d_low, d_upp, {}, 39000.0));
    const auto m = objective_box_minimum(d_obj, d_low, d_upp, {}, 39000.0);
    CHECK(m.value == doctest::Approx(-1000.0));
    CHECK((m.most_negative && *m.most_negative == ColIndex {0}));
  }
  SUBCASE("unbounded priced column fails")
  {
    const std::vector<double> u_obj {
        -1.0,
    };
    const std::vector<double> u_low {
        0.0,
    };
    const std::vector<double> u_upp {
        std::numeric_limits<double>::infinity(),
    };
    CHECK_FALSE(objective_terms_nonnegative(u_obj, u_low, u_upp, {}, 1.0e30));
  }
}

TEST_CASE("alpha_floor_mode / lower_bound_mode — enum + JSON wiring")  // NOLINT
{
  CHECK(enum_from_name<AlphaFloorMode>("auto") == AlphaFloorMode::auto_nonneg);
  CHECK(enum_from_name<AlphaFloorMode>("box_min") == AlphaFloorMode::box_min);
  CHECK(enum_from_name<LowerBoundMode>("best") == LowerBoundMode::best);
  CHECK(enum_from_name<LowerBoundMode>("last") == LowerBoundMode::last);
  CHECK_FALSE(enum_from_name<LowerBoundMode>("bogus").has_value());

  const std::string_view js =
      R"({"alpha_floor_mode": "box_min", "lower_bound_mode": "last"})";
  const auto so = daw::json::from_json<SddpOptions>(js);
  CHECK(
      (so.alpha_floor_mode && *so.alpha_floor_mode == AlphaFloorMode::box_min));
  CHECK((so.lower_bound_mode && *so.lower_bound_mode == LowerBoundMode::last));
  const auto rt = daw::json::from_json<SddpOptions>(daw::json::to_json(so));
  CHECK(
      (rt.alpha_floor_mode && *rt.alpha_floor_mode == AlphaFloorMode::box_min));
  CHECK((rt.lower_bound_mode && *rt.lower_bound_mode == LowerBoundMode::last));

  SddpOptions base;
  SddpOptions over;
  over.alpha_floor_mode = AlphaFloorMode::box_min;
  base.merge(std::move(over));
  CHECK((base.alpha_floor_mode
         && *base.alpha_floor_mode == AlphaFloorMode::box_min));

  // Defaults: auto / best.
  const PlanningOptionsLP popts {PlanningOptions {}};
  CHECK(popts.sddp_alpha_floor_mode() == AlphaFloorMode::auto_nonneg);
  CHECK(popts.sddp_lower_bound_mode() == LowerBoundMode::best);
}

TEST_CASE(  // NOLINT
    "SDDP alpha floor box_min — first cut floors alpha at rhs - c*emax")
{
  const auto run =
      run_alpha_floor_toy(AlphaFloorMode::box_min, LowerBoundMode::last, 1);
  REQUIRE(run.n_cuts >= 1);
  // The hole of #947: a steep cut built at the empty reservoir,
  // extrapolated to emax, floors α far below zero.
  CHECK(run.box_min < 0.0);
  CHECK(run.alpha_low == doctest::Approx(run.box_min).epsilon(1e-9));
  // The proof runs in every mode (the reported lower bound reads it);
  // box_min does not use it for the floor.
  CHECK(run.proven);
}

TEST_CASE(  // NOLINT
    "SDDP alpha floor auto — non-negative toy floors alpha at 0")
{
  const auto run =
      run_alpha_floor_toy(AlphaFloorMode::auto_nonneg, LowerBoundMode::last, 1);
  REQUIRE(run.n_cuts >= 1);
  CHECK(run.proven);
  CHECK(run.box_min < 0.0);
  CHECK(run.alpha_low >= 0.0);
  CHECK(run.alpha_low == doctest::Approx(0.0));
}

TEST_CASE(  // NOLINT
    "SDDP alpha floor auto — negative-cost generation keeps box_min")
{
  const auto run = run_alpha_floor_toy(AlphaFloorMode::auto_nonneg,
                                       LowerBoundMode::last,
                                       1,
                                       /*negative_cost=*/true);
  REQUIRE(run.n_cuts >= 1);
  CHECK_FALSE(run.proven);
  CHECK(run.box_min < 0.0);
  CHECK(run.alpha_low == doctest::Approx(run.box_min).epsilon(1e-9));
}

TEST_CASE(  // NOLINT
    "SDDP lower_bound_mode — best is monotone, raw kept, last unchanged")
{
  constexpr int iterations = 4;

  // box_min + last: the raw LB of the toy drops at iteration 2 (the
  // master stores water against the steep first cut's box corner).
  const auto last = run_alpha_floor_toy(
      AlphaFloorMode::box_min, LowerBoundMode::last, iterations);
  REQUIRE(last.results.size() >= 2);
  for (const auto& r : last.results) {
    CHECK(r.lower_bound == doctest::Approx(r.lower_bound_raw));
  }
  CHECK(last.results[1].lower_bound_raw
        < last.results[0].lower_bound_raw - 1.0);

  // box_min + best: same raw values, reported LB = running maximum.
  const auto best = run_alpha_floor_toy(
      AlphaFloorMode::box_min, LowerBoundMode::best, iterations);
  REQUIRE(best.results.size() == last.results.size());
  std::optional<double> running;
  for (std::size_t i = 0; i < best.results.size(); ++i) {
    const auto& r = best.results[i];
    INFO("iteration ", i, " lb=", r.lower_bound, " raw=", r.lower_bound_raw);
    CHECK(r.lower_bound_raw
          == doctest::Approx(last.results[i].lower_bound_raw));
    running =
        running ? std::max(*running, r.lower_bound_raw) : r.lower_bound_raw;
    CHECK(r.lower_bound == doctest::Approx(*running));
    CHECK(r.lower_bound >= r.lower_bound_raw);
    if (i > 0) {
      CHECK(r.lower_bound >= best.results[i - 1].lower_bound);
    }
  }
  CHECK(best.results[1].lower_bound
        == doctest::Approx(best.results[0].lower_bound));

  // auto + best (the defaults): α >= 0 removes the drop at the source.
  const auto dflt = run_alpha_floor_toy(
      AlphaFloorMode::auto_nonneg, LowerBoundMode::best, iterations);
  REQUIRE(dflt.results.size() >= 2);
  for (std::size_t i = 1; i < dflt.results.size(); ++i) {
    CHECK(dflt.results[i].lower_bound_raw
          >= dflt.results[i - 1].lower_bound_raw - 1e-6);
  }
  // Both floors are valid: the final LBs agree and stay below the UB.
  CHECK(dflt.results.back().lower_bound
        <= dflt.results.back().upper_bound + 1e-6);
  CHECK(best.results.back().lower_bound
        <= best.results.back().upper_bound + 1e-6);
}

TEST_CASE(  // NOLINT
    "SDDP lower_bound_mode best — a bootstrap value above the optimum is "
    "not remembered")
{
  // Phase 2 has a 20 MW unit at -5 USD/MWh that serves the whole 10 MW
  // demand: the cost-to-go is negative whatever the water.  Iteration 1
  // solves phase 1 with α pinned at 0, so its master value is ABOVE the
  // optimum.  `best` must not remember it — in either floor mode.
  for (const auto mode : {AlphaFloorMode::box_min, AlphaFloorMode::auto_nonneg})
  {
    CAPTURE(static_cast<int>(mode));
    const auto best = run_alpha_floor_toy(mode,
                                          LowerBoundMode::best,
                                          8,
                                          /*negative_cost=*/true,
                                          /*negative_capacity=*/20.0);
    REQUIRE(best.results.size() >= 2);
    CHECK_FALSE(best.proven);
    // One scenario: every upper bound is the cost of a feasible policy.
    double min_ub = std::numeric_limits<double>::infinity();
    for (const auto& r : best.results) {
      min_ub = std::min(min_ub, r.upper_bound);
    }
    // Not vacuous: the bootstrap value does exceed the optimum.
    CHECK(best.results.front().lower_bound_raw > min_ub + 1.0);
    for (std::size_t i = 1; i < best.results.size(); ++i) {
      const auto& r = best.results[i];
      INFO("iteration ", i, " lb=", r.lower_bound, " raw=", r.lower_bound_raw);
      CHECK(r.lower_bound <= min_ub + (1e-6 * std::max(1.0, std::abs(min_ub))));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP alpha floor — caudal soft-floor repro: box_min stalls, auto 36.81")
{
  constexpr int iterations = 8;

  // box_min + last: the raw LB is a fixed point far below zero from
  // iteration 3 on (identical trial states, identical cuts).
  const auto stall = run_caudal_soft_floor(
      AlphaFloorMode::box_min, LowerBoundMode::last, iterations);
  REQUIRE(stall.results.size() >= static_cast<std::size_t>(iterations));
  CHECK(stall.proven);  // proven in every mode; box_min ignores it
  for (std::size_t i = 2; i < stall.results.size(); ++i) {
    INFO("iteration ", i, " lb=", stall.results[i].lower_bound_raw);
    CHECK(stall.results[i].lower_bound_raw
          == doctest::Approx(caudal_stall_lb).epsilon(1e-6));
  }

  // box_min + best: the reported LB never goes below iteration 1.
  const auto stall_best = run_caudal_soft_floor(
      AlphaFloorMode::box_min, LowerBoundMode::best, iterations);
  REQUIRE_FALSE(stall_best.results.empty());
  CHECK(stall_best.results.back().lower_bound_raw
        == doctest::Approx(caudal_stall_lb).epsilon(1e-6));
  CHECK(stall_best.results.back().lower_bound
        == doctest::Approx(stall_best.results.front().lower_bound_raw));

  // auto (default) + best: α >= 0 is proven, the LB climbs to 36.81
  // and every raw LB is >= 0.
  const auto fixed = run_caudal_soft_floor(
      AlphaFloorMode::auto_nonneg, LowerBoundMode::best, iterations);
  REQUIRE_FALSE(fixed.results.empty());
  CHECK(fixed.proven);
  for (const auto& r : fixed.results) {
    CHECK(r.lower_bound_raw >= 0.0);
    CHECK(r.lower_bound == doctest::Approx(r.lower_bound_raw));
  }
  CHECK(fixed.results.back().lower_bound
        == doctest::Approx(caudal_auto_lb).epsilon(1e-6));
  CHECK(fixed.results.back().lower_bound
        <= fixed.results.back().upper_bound + 1e-6);
}
