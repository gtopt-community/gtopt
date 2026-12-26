// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_hydro_thermal.cpp
 * @brief     Cut-validity oracle on the SDDP.jl hydro-thermal example
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The three-stage hydro-thermal example of the SDDP.jl documentation
 * (Dowson & Kapelevich, "SDDP.jl: a Julia package for stochastic dual
 * dynamic programming", INFORMS J. Comput. 33(1), 2021): one reservoir
 * with volume in [5, 15], initial volume 10, inflow in {0, 3, 10} with
 * probability 1/3 each, a thermal unit costing 1 / 2 / 3 USD/MWh in
 * stages 1 / 2 / 3 and a demand of 7.5 MW.  Here the first stage takes
 * the inflow of the forward scene and stages 2 and 3 branch over the
 * three apertures (9 leaves per scene).
 *
 * `soft_river` adds a soft Tennant environmental flow downstream
 * (shortfall priced at 1000 USD per unit): with one dry forward path the
 * wet apertures reach states the forward pass never visits, where a
 * cut built at the dry state extrapolates far below zero.  Such cuts are VALID
 * — the oracle must accept them — but the lower bound they give is far from the
 * optimum; the test reports that distance.
 */

#include <array>
#include <cstddef>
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

/// @param forward_scenes  1 = the driest path only; 3 = dry, mid, wet.
[[nodiscard]] Planning cut_oracle_make_hydro_thermal(bool soft_river,
                                                     int forward_scenes)
{
  constexpr std::array<double, 3> levels {0.0, 3.0, 10.0};
  constexpr double tennant_fmin = 26.0 / 15.0;

  Simulation simulation;
  for (int t = 0; t < 3; ++t) {
    simulation.block_array.push_back({
        .uid = Uid {t + 1},
        .duration = 1.0,
    });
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
  // Three scenarios with a constant inflow each: dry, mid, wet.
  std::vector<std::vector<std::vector<double>>> discharge;
  for (std::size_t a = 0; a < 3; ++a) {
    simulation.scenario_array.push_back({
        .uid = Uid {static_cast<int>(a) + 1},
        .probability_factor = 1.0 / 3.0,
    });
    discharge.push_back({{levels[a]}, {levels[a]}, {levels[a]}});
    simulation.aperture_array.push_back({
        .uid = Uid {static_cast<int>(a) + 1},
        .source_scenario = Uid {static_cast<int>(a) + 1},
        .probability_factor = 1.0 / 3.0,
    });
  }
  for (int s = 0; s < forward_scenes; ++s) {
    simulation.scene_array.push_back({
        .uid = Uid {s + 1},
        .name = "path" + std::to_string(s),
        .active = {},
        .first_scenario = static_cast<Size>(s),
        .count_scenario = 1,
    });
  }

  using Vec = std::vector<double>;
  Array<Waterway> waterways = {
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
  };
  if (soft_river) {
    waterways.push_back({
        .uid = Uid {3},
        .name = "ww_river",
        .junction_a = Uid {2},
        .fmin = tennant_fmin,
        .fmin_fcost = 1000.0,
    });
  }
  Array<Junction> junctions = {
      {
          .uid = Uid {1},
          .name = "j_top",
      },
      {
          .uid = Uid {2},
          .name = "j_mid",
          .drain = !soft_river,
      },
  };

  System system = {
      .name = "cut_oracle_hydro_thermal",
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
                  .name = "d",
                  .bus = Uid {1},
                  .capacity = 7.5,
              },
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
      .junction_array = std::move(junctions),
      .waterway_array = std::move(waterways),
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

[[nodiscard]] SDDPOptions cut_oracle_hydro_thermal_opts()
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.apertures = std::nullopt;  // the per-phase aperture lists
  return opts;
}

void cut_oracle_hydro_thermal_report(const std::string& name,
                                     const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE hydro_thermal/"
          << name << " | records=" << out.report.records.size()
          << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " nodes=" << out.report.tree_nodes
          << " iters=" << out.iterations.size());
  std::string lbs;
  for (const auto& ir : out.iterations) {
    lbs += std::to_string(ir.lower_bound) + " ";
  }
  MESSAGE("  LB trajectory [USD]: " << lbs);
  if (out.report.violation_count() > 0) {
    MESSAGE(out.report.describe_violations(8));
  }
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("cut oracle - SDDP.jl hydro-thermal example")  // NOLINT
  {
    struct Variant
    {
      std::string name;
      bool soft_river;
      int forward_scenes;
    };
    const std::vector<Variant> variants = {
        {
            .name = "plain_3paths",
            .soft_river = false,
            .forward_scenes = 3,
        },
        {
            .name = "plain_dry_path",
            .soft_river = false,
            .forward_scenes = 1,
        },
        {
            .name = "soft_river_3paths",
            .soft_river = true,
            .forward_scenes = 3,
        },
        {
            .name = "soft_river_dry_path",
            .soft_river = true,
            .forward_scenes = 1,
        },
    };
    for (const auto& v : variants) {
      CAPTURE(v.name);
      PlanningLP plp(
          cut_oracle_make_hydro_thermal(v.soft_river, v.forward_scenes));
      const auto out =
          test::cut_oracle_run(plp, cut_oracle_hydro_thermal_opts());
      cut_oracle_hydro_thermal_report(v.name, out);
      test::cut_oracle_require_valid(out);
      // How far the final lower bound is from the optimum: informative
      // How far the final lower bound is from the optimum: informative
      // (a valid cut set may still give a useless bound).
      WARN(out.final_lb == doctest::Approx(out.true_optimum).epsilon(1.0e-3));
    }
  }
}
