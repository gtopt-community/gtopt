// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_shared_root.cpp
 * @brief     `sddp_options.shared_root_phase`: solve phase 0 once
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Three scenes whose first phase is deterministic (same inflow, same
 * initial volume) and whose later phases follow different inflows.  With
 * `shared_root_phase = auto` the training forward pass solves phase 0 in
 * the first scene only; the bounds, the cuts and the simulation results
 * must be those of `off`, under `multicut` for any scene probabilities
 * (M4 pricing keeps the phase-0 LPs proportional).  When phase 0 differs
 * between the scenes (data or initial state) the start-up check refuses
 * and the run is the `off` run.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// Hydro-thermal, 3 phases of one block, 3 scenes.  Phase-0 inflow is
/// @p root_inflow[s] (all equal: deterministic root); phases 1-2 use
/// @p levels[s].
///
/// The phase-0 thermal cost is 0.97, not 1: the water value at the end of
/// phase 0 is exactly 1 between 10.33 and 15 (equal apertures, later costs
/// 2 and 3), so at cost 1 any end storage in between is optimal.  The
/// simulation pass solves phase 0 in every scene, and scenes 1-2 of a
/// shared-root run get there without a warm basis: HiGHS then took 10.33
/// where the `off` run took 15.  At 0.97 storing up to 15 is the only
/// optimum.
[[nodiscard]] Planning shared_root_planning(
    const std::array<double, 3>& probs,
    const std::array<double, 3>& root_inflow,
    bool with_apertures,
    const std::array<double, 3>& levels = {0.0, 3.0, 10.0})
{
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
    });
  }
  std::vector<std::vector<std::vector<double>>> discharge;
  for (std::size_t a = 0; a < 3; ++a) {
    const auto uid = Uid {static_cast<int>(a) + 1};
    simulation.scenario_array.push_back({
        .uid = uid,
        .probability_factor = probs[a],
    });
    discharge.push_back({{root_inflow[a]}, {levels[a]}, {levels[a]}});
    if (with_apertures) {
      simulation.aperture_array.push_back({
          .uid = uid,
          .source_scenario = uid,
          .probability_factor = 1.0 / 3.0,
      });
    }
    simulation.scene_array.push_back({
        .uid = uid,
        .name = "path" + std::to_string(a),
        .active = {},
        .first_scenario = static_cast<Size>(a),
        .count_scenario = 1,
    });
  }

  using Vec = std::vector<double>;
  System system = {
      .name = "shared_root",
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
                  .gcost = std::vector<Vec> {{0.97}, {2.0}, {3.0}},
                  .capacity = 100.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_top",
              },
              {
                  .uid = Uid {2},
                  .name = "j_mid",
                  .drain = true,
              },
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

[[nodiscard]] SDDPOptions shared_root_opts(CutSharingMode mode,
                                           bool with_apertures,
                                           SharedRootPhase root)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 12;
  opts.convergence_tol = 1.0e-7;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = LowMemoryMode::off;
  opts.apertures =
      with_apertures ? std::optional<std::vector<Uid>> {} : std::vector<Uid> {};
  opts.cut_sharing = mode;
  opts.shared_root_phase = root;
  return opts;
}

/// One solve and what the shared-root tests compare.
struct SharedRootRun
{
  bool solved {false};
  bool enabled {false};
  std::size_t adoptions {0};
  std::size_t phase0_solves {0};  ///< forward-pass phase-0 visits
  std::vector<SDDPIterationResult> results {};
  /// Every (scene, phase) LP objective after the simulation pass.
  std::vector<double> cell_obj {};
  /// (scene uid, phase uid, rhs) of every stored cut, sorted.
  std::vector<std::tuple<int, int, double>> cuts {};
};

[[nodiscard]] SharedRootRun shared_root_run(Planning planning,
                                            const SDDPOptions& opts)
{
  SharedRootRun run;
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, opts);
  std::atomic<std::size_t> phase0 {0};
  sddp.set_forward_phase_observer(
      [&phase0](SceneIndex /*scene*/, PhaseIndex phase)
      {
        if (phase == PhaseIndex {0}) {
          phase0.fetch_add(1);
        }
      });
  auto res = sddp.solve();
  run.solved = res.has_value();
  if (!run.solved) {
    MESSAGE("solve failed: " << res.error().message);
    return run;
  }
  run.results = std::move(*res);
  run.enabled = sddp.shared_root_enabled();
  run.adoptions = sddp.shared_root_adoptions();
  run.phase0_solves = phase0.load();
  const auto& sim = plp.simulation();
  for (const auto s : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto p : iota_range<PhaseIndex>(0, sim.phase_count())) {
      run.cell_obj.push_back(
          plp.system(s, p).linear_interface().get_obj_value());
    }
  }
  for (const auto& c : sddp.stored_cuts()) {
    run.cuts.emplace_back(
        static_cast<int>(c.scene_uid), static_cast<int>(c.phase_uid), c.rhs);
  }
  std::ranges::sort(run.cuts);
  return run;
}

void shared_root_require_same(const SharedRootRun& off, const SharedRootRun& on)
{
  REQUIRE(off.solved);
  REQUIRE(on.solved);
  REQUIRE_FALSE(off.results.empty());
  REQUIRE(on.results.size() == off.results.size());
  for (std::size_t i = 0; i < off.results.size(); ++i) {
    CAPTURE(i);
    CHECK(on.results[i].lower_bound
          == doctest::Approx(off.results[i].lower_bound).epsilon(1e-9));
    CHECK(on.results[i].upper_bound
          == doctest::Approx(off.results[i].upper_bound).epsilon(1e-9));
    REQUIRE(on.results[i].scene_upper_bounds.size()
            == off.results[i].scene_upper_bounds.size());
    for (std::size_t s = 0; s < off.results[i].scene_upper_bounds.size(); ++s) {
      CAPTURE(s);
      CHECK(on.results[i].scene_upper_bounds[s]
            == doctest::Approx(off.results[i].scene_upper_bounds[s])
                   .epsilon(1e-9));
    }
  }
  // Simulation pass: every scene solved every phase, with the same result.
  REQUIRE(on.cell_obj.size() == off.cell_obj.size());
  for (std::size_t k = 0; k < off.cell_obj.size(); ++k) {
    CAPTURE(k);
    CHECK(on.cell_obj[k] == doctest::Approx(off.cell_obj[k]).epsilon(1e-9));
  }
  // The same cuts.
  REQUIRE(on.cuts.size() == off.cuts.size());
  for (std::size_t k = 0; k < off.cuts.size(); ++k) {
    CAPTURE(k);
    CHECK(std::get<0>(on.cuts[k]) == std::get<0>(off.cuts[k]));
    CHECK(std::get<1>(on.cuts[k]) == std::get<1>(off.cuts[k]));
    CHECK(std::get<2>(on.cuts[k])
          == doctest::Approx(std::get<2>(off.cuts[k])).epsilon(1e-9));
  }
}

constexpr std::array<double, 3> shared_root_uniform {
    1.0 / 3.0,
    1.0 / 3.0,
    1.0 / 3.0,
};
constexpr std::array<double, 3> shared_root_same_root {5.0, 5.0, 5.0};

/// The gtopt_daily shape: phase 0 lists no aperture (deterministic first
/// week), phases 1-2 draw from apertures 1-3.
[[nodiscard]] Planning shared_root_sampled_planning()
{
  auto planning = shared_root_planning(shared_root_uniform,
                                       shared_root_same_root,
                                       /*with_apertures=*/true);
  auto& phases = planning.simulation.phase_array;
  for (std::size_t p = 1; p < phases.size(); ++p) {
    phases[p].apertures = {Uid {1}, Uid {2}, Uid {3}};
  }
  return planning;
}

[[nodiscard]] SDDPOptions shared_root_sampled_opts(ForwardSamplingMode mode,
                                                   SharedRootPhase root)
{
  auto opts = shared_root_opts(CutSharingMode::multicut,
                               /*with_apertures=*/true,
                               root);
  opts.forward_sampling = mode;
  return opts;
}

/// `build_level_sddp_opts` is protected.
class SharedRootCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  [[nodiscard]] auto level_opts(
      const std::optional<CascadeLevelMethod>& level) const -> SDDPOptions
  {
    return build_level_sddp_opts(level, -1);
  }
};

}  // namespace

TEST_SUITE("sddp_shared_root")
{
  TEST_CASE(
      "SDDP shared_root_phase - auto matches off, phase 0 once")  // NOLINT
  {
    const auto off =
        shared_root_run(shared_root_planning(shared_root_uniform,
                                             shared_root_same_root,
                                             /*with_apertures=*/false),
                        shared_root_opts(CutSharingMode::multicut,
                                         /*with_apertures=*/false,
                                         SharedRootPhase::off));
    const auto on =
        shared_root_run(shared_root_planning(shared_root_uniform,
                                             shared_root_same_root,
                                             /*with_apertures=*/false),
                        shared_root_opts(CutSharingMode::multicut,
                                         /*with_apertures=*/false,
                                         SharedRootPhase::automatic));
    shared_root_require_same(off, on);
    CHECK_FALSE(off.enabled);
    CHECK(off.adoptions == 0);
    REQUIRE(on.enabled);

    // results = training iterations + the simulation pass.  The
    // simulation pass solves phase 0 in every scene in both runs.
    const auto n_train = off.results.size() - 1;
    REQUIRE(n_train >= 1);
    REQUIRE(off.phase0_solves >= 3 * n_train);
    const auto sim_phase0 = off.phase0_solves - (3 * n_train);
    CHECK(sim_phase0 >= 3);
    // `auto`: one phase-0 solve per training iteration, two adoptions.
    CHECK(on.phase0_solves == n_train + sim_phase0);
    CHECK(on.adoptions == 2 * n_train);
  }

  TEST_CASE(
      "SDDP shared_root_phase - one_phi, unequal probabilities")  // NOLINT
  {
    // one_phi: the scene LPs are proportional (probability ratio) and the
    // adopted results are rescaled.
    const std::array<double, 3> probs {0.5, 0.3, 0.2};
    const auto off =
        shared_root_run(shared_root_planning(probs,
                                             shared_root_same_root,
                                             /*with_apertures=*/true),
                        shared_root_opts(CutSharingMode::one_phi,
                                         /*with_apertures=*/true,
                                         SharedRootPhase::off));
    const auto on =
        shared_root_run(shared_root_planning(probs,
                                             shared_root_same_root,
                                             /*with_apertures=*/true),
                        shared_root_opts(CutSharingMode::one_phi,
                                         /*with_apertures=*/true,
                                         SharedRootPhase::automatic));
    shared_root_require_same(off, on);
    CHECK(on.enabled);
    CHECK(on.adoptions > 0);
  }

  TEST_CASE(
      "SDDP shared_root_phase - multicut, unequal probabilities")  // NOLINT
  {
    // M4 pricing: every varphi_r of scene s's LP costs p_s and carries the
    // same cut rows in every scene, so the phase-0 LPs are proportional
    // (probability ratio) and phase 0 is shared.  The adopted varphi_r
    // values are the leader's, unscaled (only one_phi's α scales).
    const std::array<double, 3> probs {0.5, 0.3, 0.2};
    const auto off =
        shared_root_run(shared_root_planning(probs,
                                             shared_root_same_root,
                                             /*with_apertures=*/false),
                        shared_root_opts(CutSharingMode::multicut,
                                         /*with_apertures=*/false,
                                         SharedRootPhase::off));
    const auto on =
        shared_root_run(shared_root_planning(probs,
                                             shared_root_same_root,
                                             /*with_apertures=*/false),
                        shared_root_opts(CutSharingMode::multicut,
                                         /*with_apertures=*/false,
                                         SharedRootPhase::automatic));
    shared_root_require_same(off, on);
    REQUIRE(on.enabled);
    const auto n_train = off.results.size() - 1;
    REQUIRE(n_train >= 1);
    CHECK(on.adoptions == 2 * n_train);
    CHECK(on.phase0_solves + (2 * n_train) == off.phase0_solves);
  }

  TEST_CASE(
      "SDDP shared_root_phase - forward sampling never draws phase 0")  // NOLINT
  {
    // `resampled` / `apertures` re-draw phases 1..T-1 only: phase 0 runs
    // on each scene's own (here identical) data, so it is shared, and
    // the draws of the later phases are the same pure function of
    // (iteration, scene, phase) in both runs.
    CHECK_FALSE(SDDPMethod::forward_sampling_draws_phase(PhaseIndex {0}));
    CHECK(SDDPMethod::forward_sampling_draws_phase(PhaseIndex {1}));

    for (const auto mode :
         {ForwardSamplingMode::apertures, ForwardSamplingMode::resampled})
    {
      CAPTURE(static_cast<int>(mode));
      const auto off =
          shared_root_run(shared_root_sampled_planning(),
                          shared_root_sampled_opts(mode, SharedRootPhase::off));
      const auto on = shared_root_run(
          shared_root_sampled_planning(),
          shared_root_sampled_opts(mode, SharedRootPhase::automatic));
      shared_root_require_same(off, on);
      CHECK_FALSE(off.enabled);
      REQUIRE(on.enabled);

      const auto n_train = off.results.size() - 1;
      REQUIRE(n_train >= 1);
      REQUIRE(off.phase0_solves >= 3 * n_train);
      const auto sim_phase0 = off.phase0_solves - (3 * n_train);
      CHECK(sim_phase0 >= 3);
      CHECK(on.phase0_solves == n_train + sim_phase0);
      CHECK(on.adoptions == 2 * n_train);
    }
  }

  TEST_CASE(
      "SDDP shared_root_phase - falls back when it cannot share")  // NOLINT
  {
    SUBCASE("phase 0 differs between the scenes")
    {
      const std::array<double, 3> root {1.0, 5.0, 9.0};
      const auto off =
          shared_root_run(shared_root_planning(shared_root_uniform,
                                               root,
                                               /*with_apertures=*/false),
                          shared_root_opts(CutSharingMode::multicut,
                                           /*with_apertures=*/false,
                                           SharedRootPhase::off));
      const auto on =
          shared_root_run(shared_root_planning(shared_root_uniform,
                                               root,
                                               /*with_apertures=*/false),
                          shared_root_opts(CutSharingMode::multicut,
                                           /*with_apertures=*/false,
                                           SharedRootPhase::automatic));
      shared_root_require_same(off, on);
      CHECK_FALSE(on.enabled);
      CHECK(on.adoptions == 0);
      CHECK(on.phase0_solves == off.phase0_solves);
    }
    SUBCASE("one scene's phase 0 differs, the others agree")
    {
      const std::array<double, 3> root {5.0, 5.0, 6.0};
      const auto on =
          shared_root_run(shared_root_planning(shared_root_uniform,
                                               root,
                                               /*with_apertures=*/false),
                          shared_root_opts(CutSharingMode::multicut,
                                           /*with_apertures=*/false,
                                           SharedRootPhase::automatic));
      REQUIRE(on.solved);
      CHECK_FALSE(on.enabled);
      CHECK(on.adoptions == 0);
    }
    SUBCASE("cut_sharing_mode = none")
    {
      const auto on =
          shared_root_run(shared_root_planning(shared_root_uniform,
                                               shared_root_same_root,
                                               /*with_apertures=*/false),
                          shared_root_opts(CutSharingMode::none,
                                           /*with_apertures=*/false,
                                           SharedRootPhase::automatic));
      REQUIRE(on.solved);
      CHECK_FALSE(on.enabled);
      CHECK(on.adoptions == 0);
    }
  }

  TEST_CASE("SDDP shared_root_phase - JSON, accessor and --set")  // NOLINT
  {
    SUBCASE("SddpOptions JSON round trip")
    {
      const auto so = daw::json::from_json<SddpOptions>(
          std::string_view {R"({"shared_root_phase":"auto"})"});
      CHECK(so.shared_root_phase == SharedRootPhase::automatic);
      const auto back =
          daw::json::from_json<SddpOptions>(daw::json::to_json(so));
      CHECK(back.shared_root_phase == SharedRootPhase::automatic);
      const auto none = daw::json::from_json<SddpOptions>(
          std::string_view {R"({"shared_root_phase":"off"})"});
      CHECK(none.shared_root_phase == SharedRootPhase::off);
      CHECK_THROWS(static_cast<void>(daw::json::from_json<SddpOptions>(
          std::string_view {R"({"shared_root_phase":"always"})"})));
    }
    SUBCASE("PlanningOptionsLP accessor: default off")
    {
      PlanningOptions po;
      CHECK(PlanningOptionsLP {po}.sddp_shared_root_phase()
            == SharedRootPhase::off);
      po.sddp_options.shared_root_phase = SharedRootPhase::automatic;
      CHECK(PlanningOptionsLP {po}.sddp_shared_root_phase()
            == SharedRootPhase::automatic);
    }
    SUBCASE("--set sddp_options.shared_root_phase")
    {
      auto planning = shared_root_planning(shared_root_uniform,
                                           shared_root_same_root,
                                           /*with_apertures=*/false);
      REQUIRE(
          apply_set_options(planning, {"sddp_options.shared_root_phase=auto"}));
      CHECK(planning.options.sddp_options.shared_root_phase
            == SharedRootPhase::automatic);
      CHECK_FALSE(apply_set_options(planning,
                                    {"sddp_options.shared_root_phase=never"}));
    }
    SUBCASE("--set cascade_options.level_array.N.sddp_options")
    {
      auto planning = shared_root_planning(shared_root_uniform,
                                           shared_root_same_root,
                                           /*with_apertures=*/false);
      REQUIRE(apply_set_options(
          planning,
          {"cascade_options.level_array.1.sddp_options.shared_root_phase="
           "auto"}));
      const auto& levels = planning.options.cascade_options.level_array;
      REQUIRE(levels.size() == 2);
      REQUIRE(levels[1].sddp_options.has_value());
      CHECK(levels[1]
                .sddp_options.value_or(CascadeLevelMethod {})
                .shared_root_phase.value_or("")
            == "auto");
    }
    SUBCASE("cascade level: inherit, cascade-global, level override")
    {
      SDDPOptions base = gtopt::test::engine_sddp_options();
      REQUIRE(base.shared_root_phase == SharedRootPhase::off);
      const SharedRootCascade inherit(base, CascadeOptions {});
      CHECK(inherit.level_opts(std::nullopt).shared_root_phase
            == SharedRootPhase::off);

      CascadeOptions cascade;
      cascade.sddp_options.shared_root_phase = SharedRootPhase::automatic;
      const SharedRootCascade global(base, std::move(cascade));
      CHECK(global.level_opts(std::nullopt).shared_root_phase
            == SharedRootPhase::automatic);
      CHECK(global
                .level_opts(CascadeLevelMethod {
                    .shared_root_phase = OptName {"off"},
                })
                .shared_root_phase
            == SharedRootPhase::off);
      CHECK_THROWS(static_cast<void>(global.level_opts(CascadeLevelMethod {
          .shared_root_phase = OptName {"never"},
      })));

      CascadeLevelMethod m {.shared_root_phase = OptName {"auto"}};
      m.merge(CascadeLevelMethod {});
      CHECK(m.shared_root_phase.value_or("") == "auto");
      m.merge(CascadeLevelMethod {.shared_root_phase = OptName {"off"}});
      CHECK(m.shared_root_phase.value_or("") == "off");
    }
    SUBCASE("CascadeLevelMethod JSON round trip")
    {
      const CascadeLevelMethod level {.shared_root_phase = OptName {"auto"}};
      const auto json = daw::json::to_json(level);
      CHECK(json.find("\"shared_root_phase\":\"auto\"") != std::string::npos);
      const auto back = daw::json::from_json<CascadeLevelMethod>(json);
      CHECK(back.shared_root_phase.value_or("") == "auto");
    }
  }
}
