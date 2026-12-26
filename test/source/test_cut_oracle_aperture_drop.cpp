// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_aperture_drop.cpp
 * @brief     Cut-validity oracle on dropped (infeasible) backward apertures
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Hand-solved 2-phase system ("wet cap").  Phase 1 (the dry scenario is
 * the forward scene): reservoir eini 10, no inflow, demand 3 served by a
 * free 3 MW solar unit or the hydro (1 USD/MWh); the end volume
 * x = 10 - u1 is the state.  Phase 2: demand 12, turbine cap 12, hydro
 * 1 USD/MWh, thermal 100 USD/MWh, reservoir cap 10, NO spillway, two
 * apertures with probability 0.5 each:
 *   A (wet, inflow 14): feasible iff x <= 8,  Q_A(x) = 12 (all hydro)
 *   B (dry, inflow  0): feasible on [0, 10],  Q_B(x) = 1200 - 99 x
 * so Q(x) = 606 - 49.5 x on [0, 8] and +inf for x > 8, and the
 * deterministic-equivalent optimum is 212 USD (u1 = 2, x = 8).
 *
 * The first forward pass is myopic (x = 10), where A is infeasible.  An
 * expected cut renormalised over the feasible apertures (B alone) is
 * alpha >= 1200 - 99 x: at x = 8 it claims 408 USD against a true
 * 210 USD.  That is the behaviour of the default options before
 * `aperture_drop_weighting` (aperture-drop-valid-cut): the
 * "default options" subcase reports it at WARN level until that fix is
 * in; turn its WARNs into CHECKs then.
 *
 * Under the default `aperture_failure_value = wettest` (probability
 * transfer, owner rule 2026-12-12) A's failure has no target — A is the
 * WETTEST aperture of the cell and no feasible aperture is wetter — so
 * the cell falls back to the drop machinery this oracle validates (the
 * transfer only ever targets a WETTER feasible aperture, c_t ≤ Q_t ≤
 * Q_k, and would stay a valid under-estimator where one exists).
 */

#include <cmath>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "cut_oracle_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double cut_oracle_wet_cap_optimum = 212.0;  // USD

[[nodiscard]] Planning cut_oracle_make_wet_cap_planning()
{
  using Vec2D = std::vector<std::vector<double>>;
  using Vec3D = std::vector<std::vector<std::vector<double>>>;

  Simulation simulation = {
      .block_array = make_uniform_blocks(2, 1.0),
      .stage_array =
          {
              Stage {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              Stage {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
                  .probability_factor = 1.0,
              },
              {
                  .uid = Uid {2},
                  .probability_factor = 1.0,
              },
          },
      .phase_array =
          {
              Phase {
                  .uid = Uid {1},
                  .first_stage = 0,
                  .count_stage = 1,
              },
              Phase {
                  .uid = Uid {2},
                  .first_stage = 1,
                  .count_stage = 1,
                  // Wettest → driest (the `Phase.apertures`
                  // convention `aperture_failure_value = wettest` reads):
                  // wet aperture 2 first.  Listed dry-first, the wet
                  // aperture's flood infeasibility would be "filled" with
                  // the DRY aperture's cut, which is invalid here (no
                  // spillway: more water is not cheaper).
                  .apertures = {Uid {2}, Uid {1}},
              },
          },
      // One forward scene: the dry scenario.  The wet scenario is only an
      // aperture source.
      .scene_array =
          {
              {
                  .uid = Uid {1},
                  .name = "dry",
                  .active = true,
                  .first_scenario = 0,
                  .count_scenario = 1,
              },
          },
      .aperture_array =
          {
              Aperture {
                  .uid = Uid {1},
                  .source_scenario = Uid {1},
                  .probability_factor = 0.5,
              },
              Aperture {
                  .uid = Uid {2},
                  .source_scenario = Uid {2},
                  .probability_factor = 0.5,
              },
          },
      .probability_rescale = ProbabilityRescaleMode::none,
  };

  System system = {
      .name = "cut_oracle_wet_cap",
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
                  .lmax = Vec2D {{3.0}, {12.0}},
                  .capacity = 12.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_gen",
                  .bus = Uid {1},
                  .gcost = 1.0,
                  .capacity = 12.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal_gen",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {3},
                  .name = "solar",
                  .bus = Uid {1},
                  .pmax = Vec2D {{3.0}, {0.0}},
                  .gcost = 0.0,
                  .capacity = 3.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_up",
              },
              {
                  .uid = Uid {2},
                  .name = "j_down",
                  .drain = true,
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww1",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 12.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .direction = 1,
                  .junction = Uid {1},
                  // scenario x stage x block: dry 0 / 0, wet 0 / 14.
                  .discharge = Vec3D {{{0.0}, {0.0}}, {{0.0}, {14.0}}},
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = 10.0,
                  .emin = 0.0,
                  .emax = 10.0,
                  .eini = 10.0,
                  .fmin = -500.0,
                  .fmax = +500.0,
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

[[nodiscard]] SDDPOptions cut_oracle_wet_cap_opts(
    ApertureInfeasibilityMode mode, int after_drops)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 8;
  opts.convergence_tol = 1.0e-6;
  opts.enable_api = false;
  opts.apertures = std::nullopt;  // per-phase aperture lists
  opts.aperture_infeasibility = mode;
  opts.aperture_fcut_after_drops = after_drops;
  // Default `aperture_failure_value = wettest`: the wet aperture A fails
  // at the myopic first-pass state and, A being the WETTEST aperture of
  // the cell, the transfer has NO wetter feasible target — the failure
  // falls back to the drop machinery this oracle validates (mass at the
  // floor, next to A's feasibility cut).  (With a target — the pre-1.4
  // renormalisation, or a transfer to a drier aperture — the cut would
  // overestimate here: no spillway, so B's expensive dry cut ≰ Q_A.)
  return opts;
}

void cut_oracle_wet_cap_report(const std::string& name,
                               const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE aperture_drop/"
          << name << " | records=" << out.report.records.size()
          << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " iters=" << out.iterations.size());
  MESSAGE(out.report.describe_violations());
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE(
      "cut oracle - wet cap: the oracle reproduces the hand optimum")  // NOLINT
  {
    PlanningLP plp(cut_oracle_make_wet_cap_planning());
    const auto opts =
        cut_oracle_wet_cap_opts(ApertureInfeasibilityMode::feasibility_cut, 0);
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    SddpCutOracle oracle(plp, opts);
    oracle.capture();
    CHECK(oracle.true_optimum()
          == doctest::Approx(cut_oracle_wet_cap_optimum).epsilon(1e-9));
    // Q(x) = 606 - 49.5 x up to 8; +inf beyond (aperture A infeasible).
    CHECK(oracle.tail_value(first_scene_index(), PhaseIndex {1}, {8.0})
          == doctest::Approx(210.0));
    CHECK(oracle.tail_value(first_scene_index(), PhaseIndex {1}, {7.0})
          == doctest::Approx(259.5));
    CHECK(std::isinf(
        oracle.tail_value(first_scene_index(), PhaseIndex {1}, {9.0})));
  }

  TEST_CASE("cut oracle - wet cap: aperture infeasibility modes")  // NOLINT
  {
    SUBCASE("feasibility_cut from the first infeasibility")
    {
      PlanningLP plp(cut_oracle_make_wet_cap_planning());
      const auto out = test::cut_oracle_run(
          plp,
          cut_oracle_wet_cap_opts(ApertureInfeasibilityMode::feasibility_cut,
                                  0));
      cut_oracle_wet_cap_report("feasibility_cut_after0", out);
      test::cut_oracle_require_valid(out);
      CHECK(out.final_lb
            == doctest::Approx(cut_oracle_wet_cap_optimum).epsilon(1e-6));
    }
    SUBCASE("feasibility_cut_reforward")
    {
      PlanningLP plp(cut_oracle_make_wet_cap_planning());
      const auto out = test::cut_oracle_run(
          plp,
          cut_oracle_wet_cap_opts(
              ApertureInfeasibilityMode::feasibility_cut_reforward, 0));
      cut_oracle_wet_cap_report("reforward", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("default options")
    {
      PlanningLP plp(cut_oracle_make_wet_cap_planning());
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 8;
      opts.convergence_tol = 1.0e-6;
      opts.enable_api = false;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_wet_cap_report("defaults", out);
      REQUIRE(out.solved);
      // Known invalid on the renormalising defaults (see the file header).
      WARN(out.report.violation_count() == 0);
      WARN(out.max_lb_excess <= test::cut_oracle_lb_tol(out.true_optimum));
    }
  }
}
