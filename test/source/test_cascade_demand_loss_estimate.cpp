// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_demand_loss_estimate.cpp
 * @brief     `transition.demand_loss_estimate`: the analytic line losses of
 *            a lossless cascade level served as demand by the next one
 * @date      2026-12-21
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Radial case, so every line flow is known by hand: all the thermal units
 * and a battery at b1, loads at b2 / b3 / b4, a solar unit at b3 whose
 * output depends on the scenario and the block.
 *
 *   b1 --l12 (R)--> b2 --l23 (lossfactor, DC)--> b3
 *                   b2 <--l42 (R)-- b4    (flow is negative: b2 -> b4)
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/demand_loss_estimate.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "fixture_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double dle_p1 = 0.7;
constexpr double dle_p2 = 0.3;
constexpr double dle_kv = 220.0;
constexpr double dle_r12 = 10.0;
constexpr double dle_r42 = 5.0;
constexpr double dle_lf23 = 0.02;
constexpr double dle_d2 = 60.0;
constexpr double dle_d3 = 40.0;
constexpr double dle_d4 = 10.0;
constexpr double dle_own_d4 = 0.03;  ///< d4's own distribution loss
constexpr double dle_solar = 20.0;

/// Solar capacity factor of (scenario, stage, block), 0-based.
[[nodiscard]] double dle_profile(int scen, int stage, int block)
{
  return (scen == 0 ? 0.2 : 0.9) * (block == 0 ? 1.0 : 0.5)
      * (stage == 0 ? 1.0 : 0.8);
}

/// Σ_l analytic loss [MW] of one (scenario, stage, block), by hand.
[[nodiscard]] double dle_loss(int scen, int stage, int block)
{
  const double f23 = dle_d3 - (dle_solar * dle_profile(scen, stage, block));
  const double f24 = dle_d4 * (1.0 + dle_own_d4);
  const double f12 = dle_d2 + f23 + f24;
  const double v2 = dle_kv * dle_kv;
  return (dle_r12 / v2 * f12 * f12) + (dle_r42 / v2 * f24 * f24)
      + (dle_lf23 * f23);
}

/// The factor of (stage, block): expected loss over served demand.  The
/// battery's forced charge (5 MW) is not in the denominator.
[[nodiscard]] double dle_factor(int stage, int block)
{
  return ((dle_p1 * dle_loss(0, stage, block))
          + (dle_p2 * dle_loss(1, stage, block)))
      / (dle_d2 + dle_d3 + dle_d4);
}

/// 2 scenes x 2 phases x 2 blocks (1 h and 3 h).  @p mesh: AC loop
/// b1-b2-b3 instead of the DC link, so Kirchhoff moves the flows.
/// @p drop: the production default, the cells drop their element wrappers
/// after the build; false keeps them readable by the checks below.
/// Buses are referenced by NAME, as the converters do.
[[nodiscard]] auto dle_planning(const std::string& out_dir,
                                bool mesh = false,
                                bool drop = false) -> Planning
{
  Simulation simulation = {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 3.0},
              {.uid = Uid {3}, .duration = 1.0},
              {.uid = Uid {4}, .duration = 3.0},
          },
      .stage_array = test_fixtures::make_uniform_stages(2, 2),
      .scenario_array =
          {
              {.uid = Uid {1}, .probability_factor = dle_p1},
              {.uid = Uid {2}, .probability_factor = dle_p2},
          },
      .phase_array = test_fixtures::make_single_stage_phases(2),
      .scene_array =
          {
              {.uid = Uid {1},
               .name = "s1",
               .active = true,
               .first_scenario = 0,
               .count_scenario = 1},
              {.uid = Uid {2},
               .name = "s2",
               .active = true,
               .first_scenario = 1,
               .count_scenario = 1},
          },
  };

  std::vector<std::vector<std::vector<double>>> profile(2);
  for (int s = 0; s < 2; ++s) {
    for (int t = 0; t < 2; ++t) {
      profile[static_cast<std::size_t>(s)].push_back(
          {dle_profile(s, t, 0), dle_profile(s, t, 1)});
    }
  }

  System system = {
      .name = "dle",
      .bus_array =
          {
              {.uid = Uid {1}, .name = "b1"},
              {.uid = Uid {2}, .name = "b2"},
              {.uid = Uid {3}, .name = "b3"},
              {.uid = Uid {4}, .name = "b4"},
          },
      .demand_array =
          {
              {.uid = Uid {1},
               .name = "d2",
               .bus = Name {"b2"},
               .capacity = dle_d2},
              {.uid = Uid {2},
               .name = "d3",
               .bus = Name {"b3"},
               .capacity = dle_d3},
              {.uid = Uid {3},
               .name = "d4",
               .bus = Name {"b4"},
               .lossfactor = dle_own_d4,
               .capacity = dle_d4},
          },
      .generator_array =
          {
              {.uid = Uid {1},
               .name = "g_cheap",
               .bus = Name {"b1"},
               .gcost = 20.0,
               .capacity = 80.0},
              {.uid = Uid {2},
               .name = "g_dear",
               .bus = Name {"b1"},
               .gcost = 50.0,
               .capacity = 300.0},
              {.uid = Uid {3},
               .name = "solar",
               .bus = Name {"b3"},
               .gcost = 0.0,
               .capacity = dle_solar},
          },
      .line_array =
          {
              {.uid = Uid {1},
               .name = "l12",
               .bus_a = Name {"b1"},
               .bus_b = Name {"b2"},
               .voltage = dle_kv,
               .resistance = dle_r12,
               .reactance = 60.0,
               .tmax_ba = 400.0,
               .tmax_ab = 400.0},
              {.uid = Uid {2},
               .name = "l23",
               .bus_a = Name {"b2"},
               .bus_b = Name {"b3"},
               .voltage = dle_kv,
               .lossfactor = dle_lf23,
               .tmax_ba = 400.0,
               .tmax_ab = 400.0},
              {.uid = Uid {3},
               .name = "l42",
               .bus_a = Name {"b4"},
               .bus_b = Name {"b2"},
               .voltage = dle_kv,
               .resistance = dle_r42,
               .reactance = 60.0,
               .tmax_ba = 400.0,
               .tmax_ab = 400.0},
          },
      .generator_profile_array =
          {
              {.uid = Uid {1},
               .name = "solar_p",
               .generator = Name {"solar"},
               .profile = STBRealFieldSched {profile}},
          },
      .battery_array =
          {
              {.uid = Uid {1},
               .name = "bat",
               .bus = Name {"b1"},
               .input_efficiency = 1.0,
               .output_efficiency = 1.0,
               .emin = 0.0,
               .emax = 1000.0,
               .eini = 0.0,
               .pmax_charge = 10.0,
               .pmax_discharge = 20.0,
               .pmin_charge = 5.0,
               .capacity = 1000.0},
          },
  };
  if (mesh) {
    auto& l23 = system.line_array[1];
    l23.lossfactor.reset();
    l23.resistance = 8.0;
    l23.reactance = 60.0;
    system.line_array.push_back({.uid = Uid {4},
                                 .name = "l13",
                                 .bus_a = Name {"b1"},
                                 .bus_b = Name {"b3"},
                                 .voltage = dle_kv,
                                 .resistance = 10.0,
                                 .reactance = 60.0,
                                 .tmax_ba = 400.0,
                                 .tmax_ab = 400.0});
  }

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {false};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.output_directory = out_dir;
  options.method = MethodType::cascade;  // monolithic never drops / compresses
  options.lp_matrix_options.drop_element_collections = OptBool {drop};
  options.sddp_options.low_memory_mode = LowMemoryMode::off;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

[[nodiscard]] auto dle_level(std::string name,
                             ModelOptions model,
                             std::optional<CascadeTransition> transition = {})
    -> CascadeLevel
{
  return CascadeLevel {
      .name = OptName {std::move(name)},
      .model_options = std::move(model),
      .sddp_options =
          CascadeLevelMethod {
              .max_iterations = OptInt {6},
              .apertures = Array<Uid> {},
              .convergence_tol = OptReal {1e-7},
          },
      .transition = std::move(transition),
  };
}

[[nodiscard]] ModelOptions dle_lossless(bool kirchhoff = false)
{
  return ModelOptions {
      .use_single_bus = OptBool {false},
      .use_kirchhoff = OptBool {kirchhoff},
      .use_line_losses = OptBool {false},
  };
}

[[nodiscard]] CascadeTransition dle_transition(OptReal scale = {})
{
  return CascadeTransition {
      .demand_loss_estimate = OptName {"previous_level"},
      .demand_loss_scale = scale,
  };
}

/// transport -> transport + estimate.
[[nodiscard]] CascadeOptions dle_two_levels(
    std::optional<CascadeTransition> transition)
{
  CascadeOptions cascade;
  cascade.level_array = {
      dle_level("L0", dle_lossless()),
      dle_level("L1", dle_lossless(), std::move(transition)),
  };
  return cascade;
}

/// The LP of the last level.
[[nodiscard]] const PlanningLP* dle_final(const PlanningLP& plp)
{
  return plp.output_delegate() != nullptr ? plp.output_delegate() : &plp;
}

/// Loss factor of demand @p name, (scene 0) per (phase, block) in order;
/// nullopt cells when the demand has none.
[[nodiscard]] auto dle_factors(const PlanningLP& plp, std::string_view name)
    -> std::vector<std::optional<double>>
{
  std::vector<std::optional<double>> out;
  for (const auto& system : dle_final(plp)->systems().front()) {
    for (const auto& d : system.elements<DemandLP>()) {
      if (d.demand().name != name) {
        continue;
      }
      for (const auto& stage : system.phase().stages()) {
        for (const auto& block : stage.blocks()) {
          out.push_back(d.param_lossfactor(stage.uid(), block.uid()));
        }
      }
    }
  }
  return out;
}

/// Every matrix entry, bound and cost of the last level's cells.
[[nodiscard]] std::vector<double> dle_lp_data(const PlanningLP& plp)
{
  std::vector<double> data;
  for (const auto& scene : dle_final(plp)->systems()) {
    for (const auto& system : scene) {
      const auto& li = system.linear_interface();
      const auto nrows = li.get_numrows();
      const auto ncols = li.get_numcols();
      data.push_back(static_cast<double>(nrows));
      data.push_back(static_cast<double>(ncols));
      const auto append = [&](const auto& values)
      { data.insert(data.end(), values.begin(), values.end()); };
      append(li.get_col_low_raw());
      append(li.get_col_upp_raw());
      append(li.get_obj_coeff());
      append(li.get_row_low_raw());
      append(li.get_row_upp_raw());
      for (const auto c : iota_range<ColIndex>(0, ncols)) {
        for (const auto r : iota_range<RowIndex>(0, nrows)) {
          data.push_back(li.get_coeff(r, c));
        }
      }
    }
  }
  return data;
}

[[nodiscard]] std::filesystem::path dle_file(const std::filesystem::path& dir)
{
  return dir / "demand_loss_estimate_L1.csv";
}

void dle_check_factors(const PlanningLP& plp, double scale)
{
  const auto d2 = dle_factors(plp, "d2");
  const auto d4 = dle_factors(plp, "d4");
  const auto charge = dle_factors(plp, "bat_dem");
  REQUIRE(d2.size() == 4);
  REQUIRE(d4.size() == 4);
  REQUIRE(charge.size() == 4);
  for (int t = 0; t < 2; ++t) {
    for (int b = 0; b < 2; ++b) {
      CAPTURE(t);
      CAPTURE(b);
      const auto i =
          (2 * static_cast<std::size_t>(t)) + static_cast<std::size_t>(b);
      const double eps = scale * dle_factor(t, b);
      CHECK(eps > 0.0);
      CHECK(d2[i].value_or(-1.0) == doctest::Approx(eps).epsilon(1e-6));
      // d4 keeps its own physical loss on top
      CHECK(d4[i].value_or(-1.0)
            == doctest::Approx(dle_own_d4 + eps).epsilon(1e-6));
      // the battery's charge load gets nothing
      CHECK(charge[i].value_or(0.0) == doctest::Approx(0.0));
    }
  }
}

/// The written table holds the hand factors and the 110 MW of real demand.
void dle_check_file(const std::filesystem::path& dir, double scale)
{
  const auto csv = read_csv_strings_file(dle_file(dir));
  REQUIRE(csv.has_value());
  if (!csv) {
    return;
  }
  REQUIRE(csv->rows.size() == 4);
  for (std::size_t row = 0; row < 4; ++row) {
    const int t = row < 2 ? 0 : 1;
    const int b = static_cast<int>(row % 2);
    CAPTURE(row);
    CHECK(std::stod(csv->at(row, "lossfactor"))
          == doctest::Approx(scale * dle_factor(t, b)).epsilon(1e-6));
    CHECK(std::stod(csv->at(row, "demand_mw"))
          == doctest::Approx(dle_d2 + dle_d3 + dle_d4));
  }
}

}  // namespace

TEST_CASE("line_losses::analytic_loss - quadratic, else lossfactor")  // NOLINT
{
  CHECK(line_losses::quadratic_loss_coeff(10.0, 220.0 * 220.0)
        == doctest::Approx(10.0 / 48400.0));
  CHECK(line_losses::quadratic_loss_coeff(10.0, 0.0) == doctest::Approx(0.0));
  // sign of the flow does not matter; R wins over the lumped factor
  CHECK(line_losses::analytic_loss(10.0, 48400.0, 0.5)(-100.0)
        == doctest::Approx(10.0 / 48400.0 * 1e4));
  CHECK(line_losses::analytic_loss(0.0, 48400.0, 0.02)(-100.0)
        == doctest::Approx(2.0));
  CHECK(line_losses::analytic_loss(0.0, 48400.0, 0.0)(100.0)
        == doctest::Approx(0.0));
}

TEST_CASE("DemandLossEstimate - factors, summary and file")  // NOLINT
{
  const auto s1 = make_uid<Stage>(1);
  const auto b1 = make_uid<Block>(1);
  const auto b2 = make_uid<Block>(2);
  const auto b3 = make_uid<Block>(3);
  const std::vector<DemandLossCell> cells {
      {.stage = s1,
       .block = b1,
       .probability = 0.7,
       .duration = 1.0,
       .loss = 2.0,
       .demand = 100.0,
       .flows = 2},
      {.stage = s1,
       .block = b1,
       .probability = 0.3,
       .duration = 1.0,
       .loss = 4.0,
       .demand = 200.0,
       .flows = 2},
      {.stage = s1,
       .block = b2,
       .probability = 0.7,
       .duration = 3.0,
       .loss = 5.0,
       .demand = 100.0,
       .flows = 2},
      // nothing served: no factor, never a division by zero
      {.stage = s1, .block = b3, .probability = 1.0, .duration = 1.0},
  };
  DemandLossEstimate est {2.0};
  CHECK(est.empty());
  est.add(cells);
  CHECK(est.has_flows());
  // loss 0.7*2 + 0.3*4 = 2.6 MW over 0.7*100 + 0.3*200 = 130 MW
  const double f1 = 2.0 * 2.6 / 130.0;
  CHECK(est.factor(s1, b1) == doctest::Approx(f1));
  CHECK(est.factor(s1, b2) == doctest::Approx(0.10));
  CHECK(est.factor(s1, b3) == doctest::Approx(0.0));
  CHECK(est.factor(make_uid<Stage>(9), b1) == doctest::Approx(0.0));

  const auto s = est.summary();
  CHECK(s.min == doctest::Approx(f1));
  CHECK(s.max == doctest::Approx(0.10));
  // 2.6 MW * 1 h + 3.5 MW * 3 h over 130 MW * 1 h + 70 MW * 3 h
  CHECK(s.mean == doctest::Approx(2.0 * 13.1 / 340.0));
  CHECK(DemandLossEstimate {}.summary().max == doctest::Approx(0.0));
  CHECK(est.with_scale(1.0).factor(s1, b2) == doctest::Approx(0.05));

  const auto dir = gtopt::test::unique_test_dir("dle_file");
  const auto path = dir / "f.csv";
  REQUIRE(est.write_csv(path).has_value());
  // the scale of the reader wins: a restart may change it
  const auto back = DemandLossEstimate::load_csv(path, 1.0);
  REQUIRE(back.has_value());
  if (back) {
    CHECK(back->has_flows());
    CHECK(back->entries().size() == 3);
    CHECK(back->factor(s1, b1) == doctest::Approx(f1 / 2.0));
    CHECK(back->factor(s1, b2) == doctest::Approx(0.05));
    CHECK(back->summary().mean == doctest::Approx(s.mean / 2.0));
  }
  CHECK_FALSE(DemandLossEstimate::load_csv(dir / "none.csv", 1.0).has_value());

  CsvTable bad {{{.name = "stage"}, {.name = "block"}}};
  bad.add_row({"1", "1"});
  REQUIRE(bad.write(dir / "bad.csv").has_value());
  CHECK_FALSE(DemandLossEstimate::load_csv(dir / "bad.csv", 1.0).has_value());
}

TEST_CASE("demand_loss_estimate - JSON round trip and validation")  // NOLINT
{
  const auto tr = daw::json::from_json<CascadeTransition>(
      R"({"demand_loss_estimate":"previous_level","demand_loss_scale":1.5})");
  CHECK(tr.demand_loss_estimate.value_or("") == "previous_level");
  CHECK(tr.demand_loss_scale.value_or(0.0) == doctest::Approx(1.5));
  CascadeTransition merged;
  merged.merge(tr);
  CHECK(merged.demand_loss_estimate.value_or("") == "previous_level");
  CHECK(merged.demand_loss_scale.value_or(0.0) == doctest::Approx(1.5));

  const auto errors = [](const CascadeTransition& t)
  {
    auto planning = dle_planning("");
    planning.options.cascade_options = dle_two_levels(t);
    int n = 0;
    for (const auto& e : validate_planning(planning).errors) {
      n += e.contains("demand_loss_") ? 1 : 0;
    }
    return n;
  };
  CHECK(errors(dle_transition(2.0)) == 0);
  CHECK(errors({.demand_loss_estimate = OptName {"guess"}}) == 1);
  CHECK(errors(dle_transition(-1.0)) == 1);
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - factors equal the hand calculation")
{
  struct Mode
  {
    LowMemoryMode mem;
    bool drop;  ///< element wrappers dropped after the build (production)
    bool reuse_caller;  ///< level 0 solves the caller's own LP
  };
  std::optional<double> ub_ref;
  for (const auto& mode :
       {
           Mode {
               .mem = LowMemoryMode::off, .drop = false, .reuse_caller = false},
           Mode {
               .mem = LowMemoryMode::off, .drop = true, .reuse_caller = false},
           Mode {.mem = LowMemoryMode::compress,
                 .drop = true,
                 .reuse_caller = false},
           Mode {.mem = LowMemoryMode::off, .drop = true, .reuse_caller = true},
           Mode {.mem = LowMemoryMode::compress,
                 .drop = true,
                 .reuse_caller = true},
       })
  {
    CAPTURE(static_cast<int>(mode.mem));
    CAPTURE(mode.drop);
    CAPTURE(mode.reuse_caller);
    const auto dir = gtopt::test::unique_test_dir("dle_hand");
    auto cascade = dle_two_levels(dle_transition());
    auto planning = dle_planning(dir.string(), /*mesh=*/false, mode.drop);
    planning.options.sddp_options.low_memory_mode = mode.mem;
    if (mode.reuse_caller) {
      // as `build_solve_and_output`: level 0's options pre-merged
      planning.options.cascade_options = cascade;
      planning.options.model_options.merge(dle_lossless());
    }
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.low_memory_mode = mode.mem;
    const gtopt::test::LogCapture logs(8192);
    PlanningLP plp(std::move(planning));
    if (mode.drop) {
      CHECK_FALSE(
          plp.systems().front().front().disposable_collections_resident());
    }
    CHECK((plp.systems().front().front().demand_loss_plan() != nullptr)
          == mode.reuse_caller);
    CascadePlanningMethod solver(base, std::move(cascade));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    CHECK(logs.contains("Cascade [L0]: reusing caller PlanningLP")
          == mode.reuse_caller);
    if (!mode.drop) {
      dle_check_factors(plp, 1.0);
    }
    CHECK(logs.contains("demand loss estimate from the previous level"));
    CHECK(logs.contains("own lossfactor of 1 demand(s)"));
    dle_check_file(dir, 1.0);
    // the factors reach the LP whether or not the wrappers are kept
    const double ub = solver.level_stats().back().upper_bound;
    CHECK(ub == doctest::Approx(ub_ref.value_or(ub)).epsilon(1e-6));
    ub_ref = ub;
    // the caller's planning never carries the estimate
    CHECK(plp.planning().options.demand_loss_estimate == nullptr);
  }
}

TEST_CASE("Cascade demand_loss_estimate - scale")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("dle_scale");
  PlanningLP plp(dle_planning(dir.string()));
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               dle_two_levels(dle_transition(2.25)));
  REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
  dle_check_factors(plp, 2.25);
  dle_check_file(dir, 2.25);
}

TEST_CASE(  // NOLINT
    "SystemLP::capture_demand_losses - no plan is an error, not zero losses")
{
  auto planning = dle_planning("");
  planning.options.capture_demand_losses = false;
  PlanningLP plain(planning);
  auto& cell = plain.system(first_scene_index(), first_phase_index());
  CHECK(cell.demand_loss_plan() == nullptr);
  CHECK_THROWS_AS(cell.capture_demand_losses(), std::logic_error);

  planning.options.capture_demand_losses = true;
  PlanningLP with_plan(std::move(planning));
  const auto* plan = with_plan.systems().front().front().demand_loss_plan();
  REQUIRE(plan != nullptr);
  CHECK(plan->bytes() > 0);
}

TEST_CASE("Cascade demand_loss_estimate - none is the unset LP")  // NOLINT
{
  const auto run = [](std::optional<CascadeTransition> tr)
  {
    const auto dir = gtopt::test::unique_test_dir("dle_none");
    PlanningLP plp(dle_planning(dir.string()));
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 dle_two_levels(std::move(tr)));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    CHECK_FALSE(std::filesystem::exists(dle_file(dir)));
    return std::pair {dle_lp_data(plp), solver.level_stats()[1].upper_bound};
  };
  const auto [lp_unset, ub_unset] = run(std::nullopt);
  const auto [lp_none, ub_none] =
      run(CascadeTransition {.demand_loss_estimate = OptName {"none"},
                             .demand_loss_scale = OptReal {3.0}});
  REQUIRE(lp_unset.size() > 100);
  CHECK(lp_none == lp_unset);
  CHECK(ub_none == doctest::Approx(ub_unset));
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - ignored where it cannot apply")
{
  const auto run = [](CascadeOptions cascade)
  {
    const auto dir = gtopt::test::unique_test_dir("dle_guard");
    PlanningLP plp(dle_planning(dir.string()));
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 std::move(cascade));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    const auto d2 = dle_factors(plp, "d2");
    REQUIRE_FALSE(d2.empty());
    CHECK(d2.front().value_or(0.0) == doctest::Approx(0.0));
    return solver.level_stats().back().upper_bound;
  };
  const ModelOptions lossy {
      .use_kirchhoff = OptBool {false},
      .use_line_losses = OptBool {true},
      .line_losses_mode = OptName {"piecewise"},
      .loss_segments = OptInt {10},
  };

  SUBCASE("a level whose lines model losses: no double count")
  {
    CascadeOptions plain;
    plain.level_array = {dle_level("L0", dle_lossless()),
                         dle_level("L1", lossy)};
    const double ub = run(plain);
    auto cascade = plain;
    cascade.level_array[1].transition = dle_transition();
    const gtopt::test::LogCapture logs(8192);
    CHECK(run(cascade) == doctest::Approx(ub));
    CHECK(logs.contains("would count twice"));
  }

  SUBCASE("a single-bus previous level has no flows")
  {
    auto cascade = dle_two_levels(dle_transition());
    cascade.level_array[0].model_options =
        ModelOptions {.use_single_bus = OptBool {true}};
    const gtopt::test::LogCapture logs(8192);
    CHECK(run(cascade) > 0.0);
    CHECK(logs.contains("no line flows"));
  }

  SUBCASE("the first level has no previous one")
  {
    auto cascade = dle_two_levels({});
    cascade.level_array.erase(cascade.level_array.begin() + 1);
    cascade.level_array[0].transition = dle_transition();
    CHECK(run(cascade) > 0.0);
  }
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - a level without iterations still gives "
    "its flows")
{
  const auto dir = gtopt::test::unique_test_dir("dle_fwd");
  auto cascade = dle_two_levels(dle_transition());
  cascade.level_array[0].sddp_options =
      CascadeLevelMethod {.max_iterations = OptInt {0}};
  PlanningLP plp(dle_planning(dir.string()));
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
  dle_check_factors(plp, 1.0);
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - transport, full lossless, full lossy")
{
  const auto run = [](std::optional<CascadeTransition> tr)
  {
    const auto dir = gtopt::test::unique_test_dir("dle_e2e");
    CascadeOptions cascade;
    cascade.level_array = {
        dle_level("transport", dle_lossless(/*kirchhoff=*/false)),
        dle_level("full", dle_lossless(/*kirchhoff=*/true), std::move(tr)),
        dle_level("lossy",
                  ModelOptions {
                      .use_kirchhoff = OptBool {true},
                      .use_line_losses = OptBool {true},
                      .line_losses_mode = OptName {"piecewise"},
                      .loss_segments = OptInt {40},
                  }),
    };
    auto planning = dle_planning(dir.string(), /*mesh=*/true);
    // Without a tcost the lossless transport level circulates power around
    // b1-b2-b3 at the line limits and R·f² gives a factor of 67 %.
    for (auto& line : planning.system.line_array) {
      line.tcost = 0.01;
    }
    PlanningLP plp(std::move(planning));
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 std::move(cascade));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    REQUIRE(solver.level_stats().size() == 3);
    // the estimate does not leak past its level
    const auto d2 = dle_factors(plp, "d2");
    REQUIRE_FALSE(d2.empty());
    CHECK(d2.front().value_or(0.0) == doctest::Approx(0.0));
    return std::tuple {solver.level_stats()[1].upper_bound,
                       solver.level_stats()[2].upper_bound,
                       dle_lp_data(plp)};
  };
  const auto [plain, lossy, lp_plain] = run(std::nullopt);
  const auto [with_estimate, lossy2, lp_estimate] = run(dle_transition());
  CAPTURE(plain);
  CAPTURE(with_estimate);
  CAPTURE(lossy);
  CHECK(plain < lossy);
  CHECK(with_estimate > plain);
  // much closer to the lossy cost than the plain lossless level
  CHECK(std::abs(with_estimate - lossy) < 0.5 * std::abs(plain - lossy));
  CHECK(lossy2 == doctest::Approx(lossy).epsilon(1e-6));
  // bounds, costs and every coefficient of the lossy level
  REQUIRE(lp_estimate.size() == lp_plain.size());
  for (std::size_t i = 0; i < lp_plain.size(); ++i) {
    if (std::abs(lp_estimate[i] - lp_plain[i])
        > 1e-9 * std::max(1.0, std::abs(lp_plain[i])))
    {
      CAPTURE(i);
      CHECK(lp_estimate[i] == doctest::Approx(lp_plain[i]));
    }
  }
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - an implausible factor is reported")
{
  for (const double r_scale : {1.0, 10.0}) {
    CAPTURE(r_scale);
    const auto dir = gtopt::test::unique_test_dir("dle_loop");
    auto planning = dle_planning(dir.string());
    planning.system.line_array[0].resistance = dle_r12 * r_scale;
    PlanningLP plp(std::move(planning));
    const gtopt::test::LogCapture logs(8192);
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 dle_two_levels(dle_transition()));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    CHECK(logs.contains("not plausible") == (r_scale > 1.0));
  }
}

TEST_CASE(  // NOLINT
    "Cascade demand_loss_estimate - hot start restores the factors")
{
  const auto dir = gtopt::test::unique_test_dir("dle_hot");
  const auto cuts_dir = dir / "cuts";
  std::filesystem::create_directories(cuts_dir);
  const auto progress_path = cuts_dir / "cascade_progress.json";
  const auto options = [&](RecoveryMode recovery)
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 10;
    opts.apertures = std::vector<Uid> {};
    opts.cuts_output_file = (cuts_dir / "sddp_cuts.parquet").string();
    opts.recovery_mode = recovery;
    return opts;
  };

  double ub = 0.0;
  {
    PlanningLP plp(dle_planning((dir / "out").string()));
    CascadePlanningMethod first(options(RecoveryMode::none),
                                dle_two_levels(dle_transition()));
    REQUIRE(first.solve(plp, SolverOptions {}).has_value());
    ub = first.level_stats().back().upper_bound;
  }
  REQUIRE(std::filesystem::exists(dle_file(cuts_dir)));
  // L1 was interrupted: --hot-start skips L0 and enters L1.
  {
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    checkpoint->levels[1].status = CascadeLevelStatus::in_progress;
    REQUIRE(save_cascade_progress(*checkpoint, progress_path).has_value());
  }
  std::filesystem::remove(cuts_dir / "sddp_cuts.parquet");

  SUBCASE("same factors, same cost")
  {
    const gtopt::test::LogCapture logs(8192);
    PlanningLP plp(dle_planning((dir / "out2").string()));
    CascadePlanningMethod resumed(options(RecoveryMode::full),
                                  dle_two_levels(dle_transition()));
    REQUIRE(resumed.solve(plp, SolverOptions {}).has_value());
    REQUIRE(resumed.level_stats().size() == 1);
    CHECK(logs.contains("demand loss estimate restored from"));
    dle_check_factors(plp, 1.0);
    CHECK(resumed.level_stats()[0].upper_bound
          == doctest::Approx(ub).epsilon(1e-6));
  }

  SUBCASE("the scale of the restart applies")
  {
    PlanningLP plp(dle_planning((dir / "out3").string()));
    CascadePlanningMethod resumed(options(RecoveryMode::full),
                                  dle_two_levels(dle_transition(2.0)));
    REQUIRE(resumed.solve(plp, SolverOptions {}).has_value());
    dle_check_factors(plp, 2.0);
  }

  SUBCASE("a missing file is an error, never a silent zero")
  {
    std::filesystem::remove(dle_file(cuts_dir));
    PlanningLP plp(dle_planning((dir / "out4").string()));
    CascadePlanningMethod resumed(options(RecoveryMode::full),
                                  dle_two_levels(dle_transition()));
    const auto result = resumed.solve(plp, SolverOptions {});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.contains("demand loss estimate"));
  }
}
