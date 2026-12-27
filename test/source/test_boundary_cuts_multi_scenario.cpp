// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Boundary cuts in a scene that holds SEVERAL scenarios.
//
// Every scenario ends the horizon in its own state x_k, so the model is
//
//   min  Σ_k p_k (cost_k + alpha_k),   alpha_k >= rhs + g . x_k  per cut.
//
// Before the fix the loader resolved every state header to the column of the
// FIRST scenario and the scene had one alpha: the other scenarios emptied
// their reservoirs at no cost.
//
// Toy: demand 50 MW, 2 stages of 1 h, hydro 50 MW at 0 USD/MWh, thermal at
// 50 USD/MWh, one reservoir with initial volume 40, inflow per stage 0 (dry)
// or 30 (wet), future cost max(3000 - 60 x, 1200 - 20 x, 0) USD.  Water is
// worth 60 below the breakpoint x = 45 and 20 above it, thermal power 50, so
// each scenario stores up to 45:
//
//   dry: x = 40, thermal 100 MWh = 5000, future 600  ->  5600 USD
//   wet: x = 45, thermal  45 MWh = 2250, future 300  ->  2550 USD
//   0.25 dry + 0.75 wet = 3312.5 USD

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace bc_multi_scenario
{
// Cut files are CSV in a build without Arrow.
#if GTOPT_USE_ARROW
constexpr std::string_view k_cuts_name = "sddp_cuts.parquet";
#else
constexpr std::string_view k_cuts_name = "sddp_cuts.csv";
#endif

namespace
{

constexpr double dry_cost = 5600.0;
constexpr double wet_cost = 2550.0;
constexpr double dry_volume = 40.0;
constexpr double wet_volume = 45.0;

constexpr std::string_view three_cuts =
    "iteration,scene,rhs,rsv1\n"
    "1,1,3000,-60\n"
    "2,1,1200,-20\n"
    "3,1,0,0\n";

/// Cut file in the private temp dir of the test, removed at the end.
class CutFile
{
public:
  explicit CutFile(std::string_view text)
      : m_path_(gtopt::test::unique_test_path("bc_multi.csv").string())
  {
    std::ofstream ofs(m_path_);
    ofs << text;
  }
  CutFile(const CutFile&) = delete;
  CutFile(CutFile&&) = delete;
  CutFile& operator=(const CutFile&) = delete;
  CutFile& operator=(CutFile&&) = delete;
  ~CutFile() { gtopt::test::remove_test_path(m_path_); }

  [[nodiscard]] const std::string& path() const noexcept { return m_path_; }

private:
  std::string m_path_;
};

struct ToyScenario
{
  double probability {1.0};
  double inflow {0.0};
};

/// Scenario counts per scene, in order; empty = no scene_array (one scene).
using SceneSizes = std::vector<int>;

struct ToyOptions
{
  bool two_phases {false};
  bool two_reservoirs {false};
  double scale_objective {1000.0};
  std::optional<double> second_stage_discount {};
};

[[nodiscard]] Planning make_toy(const std::vector<ToyScenario>& scenarios,
                                const SceneSizes& scene_sizes,
                                const ToyOptions& toy = {})
{
  Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 1.0,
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
  };
  if (toy.second_stage_discount) {
    simulation.stage_array[1].discount_factor = toy.second_stage_discount;
  }
  if (toy.two_phases) {
    simulation.phase_array = {
        Phase {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = 1,
        },
        Phase {
            .uid = Uid {2},
            .first_stage = 1,
            .count_stage = 1,
        },
    };
  }

  using Vec3D = std::vector<std::vector<std::vector<double>>>;
  Vec3D inflow1;
  Vec3D inflow2;
  for (const auto& s : scenarios) {
    simulation.scenario_array.push_back(Scenario {
        .uid = Uid {static_cast<Uid>(simulation.scenario_array.size()) + 1},
        .probability_factor = s.probability,
    });
    inflow1.push_back({{s.inflow}, {s.inflow}});
    inflow2.push_back({{0.5 * s.inflow}, {0.5 * s.inflow}});
  }
  Size first = 0;
  for (const auto n : scene_sizes) {
    simulation.scene_array.push_back(Scene {
        .uid = Uid {static_cast<Uid>(simulation.scene_array.size()) + 1},
        .name = {},
        .active = {},
        .first_scenario = first,
        .count_scenario = static_cast<Size>(n),
    });
    first += static_cast<Size>(n);
  }

  System system = {
      .name = "bc_multi",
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
                  .capacity = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 50.0,
                  .capacity = 500.0,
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
                  .fmax = 100.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow1",
                  .direction = 1,
                  .junction = Uid {1},
                  .discharge = inflow1,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = 100.0,
                  .emin = 0.0,
                  .emax = 100.0,
                  .eini = 40.0,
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
  if (toy.two_reservoirs) {
    system.junction_array.push_back({
        .uid = Uid {3},
        .name = "j_up2",
    });
    system.waterway_array.push_back({
        .uid = Uid {2},
        .name = "ww2",
        .junction_a = Uid {3},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 100.0,
    });
    system.flow_array.push_back({
        .uid = Uid {2},
        .name = "inflow2",
        .direction = 1,
        .junction = Uid {3},
        .discharge = inflow2,
    });
    system.generator_array.push_back({
        .uid = Uid {3},
        .name = "hydro2",
        .bus = Uid {1},
        .gcost = 0.0,
        .capacity = 20.0,
    });
    system.turbine_array.push_back({
        .uid = Uid {2},
        .name = "tur2",
        .waterway = Uid {2},
        .generator = Uid {3},
        .production_factor = 1.0,
    });
    system.reservoir_array.push_back({
        .uid = Uid {2},
        .name = "rsv2",
        .junction = Uid {3},
        .capacity = 80.0,
        .emin = 0.0,
        .emax = 80.0,
        .eini = 30.0,
        .fmin = -1000.0,
        .fmax = +1000.0,
        .flow_conversion_rate = 1.0,
    });
  }

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {toy.scale_objective};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

[[nodiscard]] FutureCost future_cost(const CutFile& file,
                                     BoundaryCutsMode mode,
                                     bool mean_shift = true)
{
  return FutureCost {
      .uid = Uid {1},
      .name = "fcf",
      .cuts_file = file.path(),
      .mean_shift = mean_shift,
      .mode = mode,
  };
}

struct Outcome
{
  double cost {0.0};
  std::vector<double> scene_costs {};
  /// End volume, scenario by scenario; within one, reservoir by reservoir.
  std::vector<double> volumes {};
};

[[nodiscard]] Outcome read_outcome(PlanningLP& planning_lp)
{
  Outcome out;
  const auto& sim = planning_lp.simulation();
  const auto last_phase = sim.last_phase_index();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    auto& sys = planning_lp.system(si, last_phase);
    const auto& li = sys.linear_interface();
    out.scene_costs.push_back(li.get_obj_value());
    out.cost += out.scene_costs.back();
    const auto& stage = sys.phase().stages().back();
    for (const auto& scenario : sys.scene().scenarios()) {
      for (const auto& rsv : sys.elements<ReservoirLP>()) {
        out.volumes.push_back(rsv.physical_efin(li, scenario, stage, -1.0));
      }
    }
  }
  return out;
}

[[nodiscard]] Outcome solve_monolithic(Planning planning, FutureCost fcf)
{
  planning.system.future_cost_array = {
      std::move(fcf),
  };
  PlanningLP planning_lp(std::move(planning));
  MonolithicMethod solver;
  const auto result = solver.solve(planning_lp, {});
  REQUIRE(result.has_value());
  return read_outcome(planning_lp);
}

/// Σ_k p_k · (the LP of scenario k alone), and the end volumes of each.
[[nodiscard]] Outcome weighted_singles(
    const std::vector<ToyScenario>& scenarios,
    const FutureCost& fcf,
    const ToyOptions& toy = {})
{
  // Explicit scene 1: the default scene has uid 0, so the cuts of source
  // scene 1 would be dropped (with a warning) under `multicut`.
  Outcome out;
  for (const auto& s : scenarios) {
    const auto one = solve_monolithic(make_toy(
                                          {
                                              {
                                                  .probability = 1.0,
                                                  .inflow = s.inflow,
                                              },
                                          },
                                          {1},
                                          toy),
                                      fcf);
    out.cost += s.probability * one.cost;
    out.volumes.insert(
        out.volumes.end(), one.volumes.begin(), one.volumes.end());
  }
  return out;
}

void check_same(const Outcome& a, const Outcome& b)
{
  CHECK(a.cost == doctest::Approx(b.cost).epsilon(1e-9));
  REQUIRE(a.volumes.size() == b.volumes.size());
  for (std::size_t i = 0; i < a.volumes.size(); ++i) {
    CAPTURE(i);
    CHECK(a.volumes[i] == doctest::Approx(b.volumes[i]).epsilon(1e-7));
  }
}

[[nodiscard]] std::vector<ToyScenario> dry_wet()
{
  return {
      {
          .probability = 0.25,
          .inflow = 0.0,
      },
      {
          .probability = 0.75,
          .inflow = 30.0,
      },
  };
}

}  // namespace
}  // namespace bc_multi_scenario

TEST_CASE(  // NOLINT
    "Boundary cuts, several scenarios per scene: hand values")
{
  using namespace bc_multi_scenario;
  const CutFile cuts(three_cuts);
  const double expected = (0.25 * dry_cost) + (0.75 * wet_cost);

  const auto check_hand = [&](const Outcome& res)
  {
    CHECK(res.cost == doctest::Approx(expected).epsilon(1e-9));
    REQUIRE(res.volumes.size() == 2);
    CHECK(res.volumes[0] == doctest::Approx(dry_volume));
    CHECK(res.volumes[1] == doctest::Approx(wet_volume));
  };

  for (const double scale : {1.0, 1000.0}) {
    for (const bool mean_shift : {false, true}) {
      for (const auto mode :
           {
               BoundaryCutsMode::combined,
               BoundaryCutsMode::separated,
               BoundaryCutsMode::average,
               BoundaryCutsMode::phi_expectation,
           })
      {
        CAPTURE(scale);
        CAPTURE(mean_shift);
        CAPTURE(static_cast<int>(mode));
        const ToyOptions toy {
            .scale_objective = scale,
        };
        check_hand(solve_monolithic(make_toy(dry_wet(), {2}, toy),
                                    future_cost(cuts, mode, mean_shift)));
      }
    }
  }

  SUBCASE("no scene_array: the default scene holds every scenario")
  {
    // The default scene has uid 0, so no `separated` cut would match it.
    check_hand(solve_monolithic(make_toy(dry_wet(), {}),
                                future_cost(cuts, BoundaryCutsMode::combined)));
  }
}

TEST_CASE(  // NOLINT
    "Boundary cuts, several scenarios per scene: one scene = one scene per "
    "scenario = weighted single-scenario runs")
{
  using namespace bc_multi_scenario;

  SUBCASE("combined")
  {
    const CutFile cuts(three_cuts);
    const auto fcf = future_cost(cuts, BoundaryCutsMode::combined);
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}), fcf);
    check_same(joint, solve_monolithic(make_toy(dry_wet(), {1, 1}), fcf));
    check_same(joint, weighted_singles(dry_wet(), fcf));
  }

  SUBCASE("phi_expectation, cuts of one source scenario")
  {
    const CutFile cuts(three_cuts);
    const auto fcf = future_cost(cuts, BoundaryCutsMode::phi_expectation);
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}), fcf);
    check_same(joint, solve_monolithic(make_toy(dry_wet(), {1, 1}), fcf));
    check_same(joint, weighted_singles(dry_wet(), fcf));
  }

  SUBCASE("phi_expectation, two source scenarios")
  {
    const CutFile cuts(
        "iteration,scene,rhs,rsv1\n"
        "1,1,3000,-60\n"
        "2,1,1200,-20\n"
        "1,2,4000,-90\n"
        "2,2,1000,-10\n");
    const auto fcf = future_cost(cuts, BoundaryCutsMode::phi_expectation);
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}), fcf);
    check_same(joint, solve_monolithic(make_toy(dry_wet(), {1, 1}), fcf));
    check_same(joint, weighted_singles(dry_wet(), fcf));
  }

  SUBCASE("multicut, cuts of one source scenario")
  {
    // The scene is the source: one scene is the whole future (weight 1),
    // while with two scenes the file bounds the future of source 1 only
    // (weight p_1 = 0.25; varphi_2 has no cut and stays 0).  So the two
    // runs agree when the one-scene file holds 0.25 times the cuts.
    const CutFile cuts(three_cuts);
    const CutFile quarter(
        "iteration,scene,rhs,rsv1\n"
        "1,1,750,-15\n"
        "2,1,300,-5\n"
        "3,1,0,0\n");
    auto fcf =
        future_cost(cuts, BoundaryCutsMode::separated, /*mean_shift=*/false);
    fcf.sharing = BoundaryCutSharingMode::multicut;
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}), fcf);
    CHECK(joint.cost == doctest::Approx((0.25 * dry_cost) + (0.75 * wet_cost)));
    check_same(joint, weighted_singles(dry_wet(), fcf));

    auto fcf_quarter = fcf;
    fcf_quarter.cuts_file = quarter.path();
    check_same(solve_monolithic(make_toy(dry_wet(), {2}), fcf_quarter),
               solve_monolithic(make_toy(dry_wet(), {1, 1}), fcf));
  }

  SUBCASE("two scenes of two scenarios, combined / phi / multicut")
  {
    const std::vector<ToyScenario> four = {
        {
            .probability = 0.1,
            .inflow = 0.0,
        },
        {
            .probability = 0.2,
            .inflow = 30.0,
        },
        {
            .probability = 0.3,
            .inflow = 10.0,
        },
        {
            .probability = 0.4,
            .inflow = 20.0,
        },
    };
    // The same cuts for both source scenes: the future is the same
    // function in every mode.
    const CutFile cuts(
        "iteration,scene,rhs,rsv1\n"
        "1,1,3000,-60\n"
        "2,1,1200,-20\n"
        "3,1,0,0\n"
        "1,2,3000,-60\n"
        "2,2,1200,-20\n"
        "3,2,0,0\n");
    const auto reference =
        weighted_singles(four, future_cost(cuts, BoundaryCutsMode::combined));
    for (const bool mean_shift : {false, true}) {
      CAPTURE(mean_shift);
      check_same(solve_monolithic(
                     make_toy(four, {2, 2}),
                     future_cost(cuts, BoundaryCutsMode::combined, mean_shift)),
                 reference);
      check_same(
          solve_monolithic(
              make_toy(four, {2, 2}),
              future_cost(cuts, BoundaryCutsMode::phi_expectation, mean_shift)),
          reference);
      auto multicut =
          future_cost(cuts, BoundaryCutsMode::separated, mean_shift);
      multicut.sharing = BoundaryCutSharingMode::multicut;
      check_same(solve_monolithic(make_toy(four, {2, 2}), multicut), reference);
    }
    // Scenes of different size have different columns: the states of every
    // scene are resolved in that scene.
    check_same(solve_monolithic(make_toy(four, {1, 3}),
                                future_cost(cuts, BoundaryCutsMode::combined)),
               reference);
  }

  SUBCASE("two reservoirs")
  {
    const CutFile cuts(
        "iteration,scene,rhs,rsv1,rsv2\n"
        "1,1,5000,-60,-55\n"
        "2,1,3000,-20,-30\n"
        "3,1,500,-1,-2\n");
    const ToyOptions toy {
        .two_reservoirs = true,
    };
    const auto fcf = future_cost(cuts, BoundaryCutsMode::combined);
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}, toy), fcf);
    const auto singles = weighted_singles(dry_wet(), fcf, toy);
    CHECK(joint.volumes.size() == 4);
    CHECK(joint.cost == doctest::Approx(singles.cost).epsilon(1e-9));
  }

  SUBCASE("discount of the last stage, present-value cuts")
  {
    const CutFile cuts(three_cuts);
    const ToyOptions toy {
        .second_stage_discount = 0.5,
    };
    auto fcf = future_cost(cuts, BoundaryCutsMode::combined);
    fcf.valuation = BoundaryCutsValuation::present_value;
    const auto joint = solve_monolithic(make_toy(dry_wet(), {2}, toy), fcf);
    const auto singles = weighted_singles(dry_wet(), fcf, toy);
    CHECK(joint.cost == doctest::Approx(singles.cost).epsilon(1e-9));
  }
}

TEST_CASE(  // NOLINT
    "Boundary cuts, several scenarios per scene: single cut as equality")
{
  using namespace bc_multi_scenario;
  // alpha_k = 3000 - 60 x_k, also below zero: water is always worth more
  // than thermal power, so the wet scenario fills the reservoir.
  //   dry: x = 40,  5000 + 600  = 5600;  wet: x = 100, 5000 - 3000 = 2000
  const CutFile cuts("iteration,scene,rhs,rsv1\n1,1,3000,-60\n");
  for (const bool mean_shift : {false, true}) {
    CAPTURE(mean_shift);
    const auto res = solve_monolithic(
        make_toy(dry_wet(), {2}),
        future_cost(cuts, BoundaryCutsMode::combined, mean_shift));
    CHECK(res.cost == doctest::Approx((0.25 * 5600.0) + (0.75 * 2000.0)));
    REQUIRE(res.volumes.size() == 2);
    CHECK(res.volumes[0] == doctest::Approx(40.0));
    CHECK(res.volumes[1] == doctest::Approx(100.0));
  }
}

TEST_CASE(  // NOLINT
    "Boundary cuts, several scenarios per scene: feasibility rows")
{
  using namespace bc_multi_scenario;
  // x_k >= 30 for every scenario, no future cost.
  //   dry: thermal 100 - 10 = 90 MWh = 4500;  wet: 100 - 70 = 30 = 1500
  const CutFile cuts(
      "iteration,scene,type,rhs,rsv1\n"
      "1,1,0,0,0\n"
      "2,1,1,30,-1\n");
  for (const auto mode :
       {BoundaryCutsMode::combined, BoundaryCutsMode::separated})
  {
    CAPTURE(static_cast<int>(mode));
    auto fcf = future_cost(cuts, mode);
    fcf.load_feasibility_cuts = true;
    const auto res = solve_monolithic(make_toy(dry_wet(), {2}), fcf);
    CHECK(res.cost == doctest::Approx((0.25 * 4500.0) + (0.75 * 1500.0)));
    REQUIRE(res.volumes.size() == 2);
    CHECK(res.volumes[0] == doctest::Approx(30.0));
    CHECK(res.volumes[1] == doctest::Approx(30.0));
  }
}

TEST_CASE(  // NOLINT
    "Boundary cuts: rows and alpha columns per scenario")
{
  using namespace bc_multi_scenario;
  const CutFile cuts(three_cuts);
  const auto last_rows =
      [&](const std::vector<ToyScenario>& scenarios, std::size_t n_scenarios)
  {
    auto planning = make_toy(scenarios, {static_cast<int>(scenarios.size())});
    planning.system.future_cost_array = {
        future_cost(cuts, BoundaryCutsMode::combined, /*mean_shift=*/false),
    };
    PlanningLP planning_lp(std::move(planning));
    MonolithicMethod solver;
    REQUIRE(solver.solve(planning_lp, {}).has_value());
    const auto& sim = planning_lp.simulation();
    const auto phase = sim.last_phase_index();
    CHECK(sim.terminal_alpha_scenarios(first_scene_index()) == n_scenarios);
    const auto alphas = alpha_cols_on_cell(sim, first_scene_index(), phase);
    REQUIRE(alphas.size() == n_scenarios);
    CHECK(alphas.front().second == sddp_alpha_uid);

    const auto& li =
        planning_lp.system(first_scene_index(), phase).linear_interface();
    REQUIRE(li.active_cuts_size() == 3 * n_scenarios);
    for (std::size_t c = 0; c < 3; ++c) {
      for (std::size_t k = 0; k < n_scenarios; ++k) {
        CAPTURE(c);
        CAPTURE(k);
        const auto& row = li.active_cuts()[(c * n_scenarios) + k];
        const double p = scenarios[k].probability;
        const double rhs = std::vector {3000.0, 1200.0, 0.0}[c];
        CHECK(row.lowb == doctest::Approx(rhs * p));
        REQUIRE(row.cmap.contains(alphas[k].first));
        CHECK(row.cmap.at(alphas[k].first) == doctest::Approx(1.0));
        // Its own alpha and its own end volume only.
        CHECK(row.cmap.size() == (c == 2 ? 1 : 2));
      }
    }
  };

  // One scenario: the layout and the rows of always.
  last_rows(
      {
          {
              .probability = 1.0,
              .inflow = 30.0,
          },
      },
      1);
  last_rows(dry_wet(), 2);
}

TEST_CASE(  // NOLINT
    "Boundary cuts, several scenarios per scene: SDDP without apertures")
{
  using namespace bc_multi_scenario;
  const CutFile cuts(three_cuts);
  const ToyOptions toy {
      .two_phases = true,
  };
  const auto lower_bound = [&](const SceneSizes& scenes, BoundaryCutsMode mode)
  {
    PlanningLP planning_lp(make_toy(dry_wet(), scenes, toy));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 20;
    opts.convergence_tol = 1.0e-8;
    opts.enable_api = false;
    opts.cut_sharing = CutSharingMode::none;
    opts.apertures = Array<Uid> {};
    opts.boundary_cuts_file = cuts.path();
    opts.boundary_cuts_mode = mode;
    SDDPMethod sddp(planning_lp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    const auto end = read_outcome(planning_lp);
    REQUIRE(end.volumes.size() == 2);
    CHECK(end.volumes[0] == doctest::Approx(dry_volume));
    CHECK(end.volumes[1] == doctest::Approx(wet_volume));
    return results->back().lower_bound;
  };
  const double expected = (0.25 * dry_cost) + (0.75 * wet_cost);
  for (const auto mode :
       {BoundaryCutsMode::combined, BoundaryCutsMode::phi_expectation})
  {
    CAPTURE(static_cast<int>(mode));
    CHECK(lower_bound({2}, mode) == doctest::Approx(expected).epsilon(1e-6));
    CHECK(lower_bound({1, 1}, mode) == doctest::Approx(expected).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "Several scenarios per scene: what SDDP refuses or warns about")
{
  using namespace bc_multi_scenario;
  const CutFile cuts(three_cuts);
  const ToyOptions toy {
      .two_phases = true,
  };
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.enable_api = false;
  opts.apertures = Array<Uid> {Uid {1}, Uid {2}};

  SUBCASE("apertures with boundary cuts: error")
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    opts.boundary_cuts_file = cuts.path();
    opts.boundary_cuts_mode = BoundaryCutsMode::combined;
    SDDPMethod sddp(planning_lp, opts);
    const auto results = sddp.solve();
    REQUIRE_FALSE(results.has_value());
    CHECK(results.error().code == ErrorCode::InvalidInput);
    CHECK(results.error().message.contains("boundary cuts"));
    CHECK(results.error().message.contains("one scene per scenario"));
  }

  SUBCASE("apertures without boundary cuts: no error")
  {
    const PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(validate_multi_scenario_sddp(planning_lp.simulation(), opts)
                    .has_value());
    CHECK(logs.contains("redraws the first scenario"));
  }

  SUBCASE("one scenario per scene: neither")
  {
    const PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
    opts.boundary_cuts_file = cuts.path();
    CHECK_FALSE(validate_multi_scenario_sddp(planning_lp.simulation(), opts)
                    .has_value());
    CHECK_FALSE(multi_scenario_cut_load_error(planning_lp.simulation(), "x")
                    .has_value());
  }

  SUBCASE("loading SDDP cuts: error")
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, opts);
    const auto loaded = sddp.load_cuts(cuts.path());
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().message.contains("without its scenario"));
  }

  SUBCASE("separated cuts of an unknown scene: warning")
  {
    const CutFile foreign(
        "iteration,scene,rhs,rsv1\n"
        "1,1,3000,-60\n"
        "1,2,1200,-20\n");
    const gtopt::test::LogCapture logs;
    std::ignore =
        solve_monolithic(make_toy(dry_wet(), {2}),
                         future_cost(foreign, BoundaryCutsMode::separated));
    CHECK(logs.contains("mode=separated dropped 1 cut(s)"));
  }
}

// ── Multicut over several scenes with mean shift ───────────────────────────
//
// Two scenes (dry p = 0.25, wet p = 0.75), the future of source scene r is
// varphi_r and scene s pays p_s (0.25 V_1(x_s) + 0.75 V_2(x_s)).
//
// Cuts of source 1 only, V_1 = max(3000 - 60 x, 1200 - 20 x, 0), V_2 = 0:
// water is worth at most 15 < 50, so both scenes end empty.
//   dry: 0.25 (60 * 50 + 0.25 * 3000) =  937.5
//   wet: 0.75 ( 0 * 50 + 0.25 * 3000) =  562.5          sum 1500
// The shift is 0.25 * mean(600, 400, 0) = 83.33 at the target x = 40; it
// moves varphi_1 only, so scene s gets p_s * 83.33 back.
//
// Cuts of both, V_2 = max(4000 - 90 x, 1000 - 10 x, 0): water is worth 82.5
// below x = 37.5 and 22.5 above it, V_1 = 750, V_2 = 625.
//   dry: 0.25 (97.5 * 50 + 656.25) = 1382.8125
//   wet: 0.75 (37.5 * 50 + 656.25) = 1898.4375          sum 3281.25

TEST_CASE(  // NOLINT
    "Boundary cuts, multicut over several scenes: mean shift keeps the cost")
{
  using namespace bc_multi_scenario;

  struct Expected
  {
    std::string_view cuts;
    std::vector<double> scene_costs;
    double volume;
    double restitution;
  };
  const std::vector<Expected> table = {
      {
          .cuts = three_cuts,
          .scene_costs = {937.5, 562.5},
          .volume = 0.0,
          .restitution = 0.25 * (600.0 + 400.0) / 3.0,
      },
      {
          .cuts = "iteration,scene,rhs,rsv1\n"
                  "1,1,3000,-60\n"
                  "2,1,1200,-20\n"
                  "3,1,0,0\n"
                  "1,2,4000,-90\n"
                  "2,2,1000,-10\n"
                  "3,2,0,0\n",
          .scene_costs = {1382.8125, 1898.4375},
          .volume = 37.5,
          // Mean of the 6 weighted cut values at x = 40, two shifted alphas.
          .restitution =
              2.0 * ((0.25 * (600.0 + 400.0)) + (0.75 * (400.0 + 600.0))) / 6.0,
      },
  };

  for (const auto& expected : table) {
    const CutFile cuts(expected.cuts);
    const double total = expected.scene_costs[0] + expected.scene_costs[1];
    for (const bool mean_shift : {false, true}) {
      CAPTURE(expected.volume);
      CAPTURE(mean_shift);

      auto fcf = future_cost(cuts, BoundaryCutsMode::separated, mean_shift);
      fcf.sharing = BoundaryCutSharingMode::multicut;
      const auto mono = solve_monolithic(make_toy(dry_wet(), {1, 1}), fcf);
      REQUIRE(mono.scene_costs.size() == 2);
      CHECK(mono.scene_costs[0] == doctest::Approx(expected.scene_costs[0]));
      CHECK(mono.scene_costs[1] == doctest::Approx(expected.scene_costs[1]));
      REQUIRE(mono.volumes.size() == 2);
      CHECK(mono.volumes[0] == doctest::Approx(expected.volume));
      CHECK(mono.volumes[1] == doctest::Approx(expected.volume));

      PlanningLP planning_lp(make_toy(dry_wet(),
                                      {1, 1},
                                      {
                                          .two_phases = true,
                                      }));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 20;
      opts.convergence_tol = 1.0e-8;
      opts.enable_api = false;
      opts.cut_sharing = CutSharingMode::none;
      opts.apertures = Array<Uid> {};
      opts.boundary_cuts_file = cuts.path();
      opts.boundary_cuts_mode = BoundaryCutsMode::separated;
      opts.boundary_cut_sharing = BoundaryCutSharingMode::multicut;
      opts.boundary_cuts_mean_shift = mean_shift;
      SDDPMethod sddp(planning_lp, opts);
      const auto results = sddp.solve();
      REQUIRE(results.has_value());
      REQUIRE_FALSE(results->empty());
      const auto& last = results->back();
      CHECK(last.lower_bound == doctest::Approx(total));
      REQUIRE(last.scene_lower_bounds.size() == 2);
      CHECK(last.scene_lower_bounds[0]
            == doctest::Approx(expected.scene_costs[0]));
      CHECK(last.scene_lower_bounds[1]
            == doctest::Approx(expected.scene_costs[1]));
      // The upper bound with the terminal term is the same cost.
      CHECK(last.boundary.corrected_upper_bound == doctest::Approx(total));
      CHECK(last.boundary.alpha_offset
            == doctest::Approx(mean_shift ? expected.restitution : 0.0));
    }
  }
}

TEST_CASE(  // NOLINT
    "Several scenarios per scene: SDDP cut files are not written")
{
  using namespace bc_multi_scenario;
  const auto dir = gtopt::test::unique_test_dir("bc_multi_cuts");
  const auto file = (dir / k_cuts_name).string();
  const auto n_files = [&dir]
  {
    return std::ranges::distance(std::filesystem::directory_iterator(dir),
                                 std::filesystem::directory_iterator {});
  };
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  opts.enable_api = false;
  opts.apertures = Array<Uid> {};
  opts.cuts_output_file = file;
  const ToyOptions toy {
      .two_phases = true,
  };

  SUBCASE("several scenarios: warning, no file, the run is right")
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, opts);
    const gtopt::test::LogCapture logs;
    REQUIRE(sddp.solve().has_value());
    CHECK(logs.contains("SDDP cuts not written"));
    CHECK(n_files() == 0);

    // An explicit call is an error, and writes nothing.
    const auto saved = sddp.save_cuts(file);
    REQUIRE_FALSE(saved.has_value());
    CHECK(saved.error().message.contains("mix the scenarios"));
    CHECK_FALSE(
        sddp.save_scene_cuts(first_scene_index(), dir.string()).has_value());
    CHECK(n_files() == 0);
  }

  SUBCASE("one scenario per scene: written as always")
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
    SDDPMethod sddp(planning_lp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK(n_files() > 0);
  }
  gtopt::test::remove_test_path(dir);
}

// ── Cuts that a run asks for and cannot load ───────────────────────────────

TEST_CASE(  // NOLINT
    "Several scenarios per scene: a requested hot start is an error")
{
  using namespace bc_multi_scenario;
  const auto dir = gtopt::test::unique_test_dir("bc_multi_hot");
  const auto file = (dir / k_cuts_name).string();
  const ToyOptions toy {
      .two_phases = true,
  };
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  opts.enable_api = false;
  opts.apertures = Array<Uid> {};

  // A cut file of the same system, one scenario per scene.
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
    auto first = opts;
    first.cuts_output_file = file;
    SDDPMethod sddp(planning_lp, first);
    REQUIRE(sddp.solve().has_value());
    REQUIRE(std::filesystem::exists(file));
  }

  const auto check_refused = [&](const SDDPOptions& run, std::string_view what)
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, run);
    const auto results = sddp.solve();
    REQUIRE_FALSE(results.has_value());
    CHECK(results.error().code == ErrorCode::InvalidInput);
    const auto& message = results.error().message;
    CAPTURE(message);
    CHECK(message.contains(what));
    CHECK(message.contains("scene 1 holds 2 scenarios"));
    CHECK(message.contains("use one scene per scenario"));
  };

  SUBCASE("cuts_input_file: error")
  {
    opts.recovery_mode = RecoveryMode::cuts;
    opts.cuts_input_file = file;
    check_refused(opts, "hot start from cuts_input_file");
  }

  SUBCASE("cuts_input_file that is not read: no error")
  {
    opts.recovery_mode = RecoveryMode::none;
    opts.cuts_input_file = file;
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, opts);
    CHECK(sddp.solve().has_value());
  }

  SUBCASE("cut directory: error in every cut_recovery_mode but none")
  {
    opts.recovery_mode = RecoveryMode::cuts;
    opts.cuts_output_file = file;
    for (const auto mode :
         {HotStartMode::keep, HotStartMode::append, HotStartMode::replace})
    {
      opts.cut_recovery_mode = mode;
      check_refused(opts, "SDDP hot start (cut_recovery_mode = ");
    }
    opts.cut_recovery_mode = HotStartMode::none;
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, opts);
    CHECK(sddp.solve().has_value());
  }

  SUBCASE("cut directory without cut files: cold start")
  {
    const auto empty = gtopt::test::unique_test_dir("bc_multi_empty");
    opts.recovery_mode = RecoveryMode::cuts;
    opts.cut_recovery_mode = HotStartMode::replace;
    opts.cuts_output_file = (empty / k_cuts_name).string();
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    SDDPMethod sddp(planning_lp, opts);
    CHECK(sddp.solve().has_value());
    gtopt::test::remove_test_path(empty);
  }

  SUBCASE("one scenario per scene: loaded as always")
  {
    opts.recovery_mode = RecoveryMode::cuts;
    opts.cuts_input_file = file;
    PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
    SDDPMethod sddp(planning_lp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stored_cuts().empty());
  }
  gtopt::test::remove_test_path(dir);
}

TEST_CASE(  // NOLINT
    "Several scenarios per scene: a cascade level that inherits cuts is an "
    "error")
{
  using namespace bc_multi_scenario;
  const ToyOptions toy {
      .two_phases = true,
  };
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 3;
  base.enable_api = false;
  base.apertures = Array<Uid> {};

  const auto level = [](std::string name)
  {
    CascadeLevel out;
    out.name = std::move(name);
    return out;
  };
  CascadeOptions cascade;
  cascade.level_array = {
      level("first"),
      level("second"),
      level("third"),
  };
  const auto inherit = [&cascade](std::size_t i, int opt, int feas)
  {
    CascadeTransition transition;
    transition.inherit_optimality_cuts = opt;
    transition.inherit_feasibility_cuts = feas;
    cascade.level_array[i].transition = transition;
  };

  const auto check_refused =
      [&](std::string_view level_text, std::string_view what)
  {
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    CascadePlanningMethod solver(base, cascade);
    const auto result = solver.solve(planning_lp, SolverOptions {});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::InvalidInput);
    const auto& message = result.error().message;
    CAPTURE(message);
    CHECK(message.contains(level_text));
    CHECK(message.contains(what));
    CHECK(message.contains("scene 1 holds 2 scenarios"));
    CHECK(message.contains("use one scene per scenario"));
    // Found before the first level was solved.
    CHECK(solver.level_stats().empty());
  };

  SUBCASE("optimality cuts, found at the third level: error")
  {
    inherit(1, 0, 0);
    inherit(2, -1, 0);
    check_refused("cascade level 'third' (level_array[2])",
                  "inherit_optimality_cuts = -1");
  }

  SUBCASE("feasibility cuts only: error")
  {
    inherit(1, 0, -1);
    check_refused("cascade level 'second' (level_array[1])",
                  "inherit_feasibility_cuts = -1");
  }

  SUBCASE("cut file of a level: error")
  {
    const CutFile cuts(three_cuts);
    CascadeLevelMethod method;
    method.cuts_input_file = cuts.path();
    cascade.level_array[1].sddp_options = method;
    check_refused("cascade level 'second' (level_array[1])",
                  "cuts_input_file '");
  }

  SUBCASE("no cuts inherited: valid")
  {
    inherit(1, 0, 0);
    inherit(2, 0, 0);
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    CascadePlanningMethod solver(base, cascade);
    REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
    CHECK(solver.level_stats().size() == 3);
  }

  SUBCASE("checkpoint found by --recover: warning and cold start")
  {
    const auto dir = gtopt::test::unique_test_dir("bc_multi_resume");
    const auto progress_path = dir / "cascade_progress.json";
    cascade.level_array.resize(1);
    base.cuts_output_file = (dir / k_cuts_name).string();
    {
      PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
      base.recovery_mode = RecoveryMode::none;
      CascadePlanningMethod solver(base, cascade);
      REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
    }
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    REQUIRE(checkpoint->levels.size() == 1);
    checkpoint->levels[0].status = CascadeLevelStatus::in_progress;
    REQUIRE(save_cascade_progress(*checkpoint, progress_path).has_value());

    base.recovery_mode = RecoveryMode::full;
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    CascadePlanningMethod solver(base, cascade);
    const gtopt::test::LogCapture logs;
    REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
    CHECK(logs.contains("the level starts without cuts"));
    gtopt::test::remove_test_path(dir);
  }

  SUBCASE("inactive levels do not count")
  {
    inherit(1, -1, 0);
    inherit(2, -1, 0);
    cascade.level_array[0].active = false;
    cascade.level_array[2].active = false;
    PlanningLP planning_lp(make_toy(dry_wet(), {2}, toy));
    CascadePlanningMethod solver(base, cascade);
    CHECK(solver.solve(planning_lp, SolverOptions {}).has_value());
  }

  SUBCASE("one scenario per scene: inherits as always")
  {
    inherit(1, -1, 0);
    inherit(2, -1, 0);
    PlanningLP planning_lp(make_toy(dry_wet(), {1, 1}, toy));
    CascadePlanningMethod solver(base, cascade);
    REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
    CHECK(solver.level_stats().size() == 3);
  }
}
