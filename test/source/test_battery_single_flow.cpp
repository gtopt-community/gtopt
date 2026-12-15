// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Single-flow battery formulation (`model_options.battery_flow_mode =
// single`, battery_flow_mode.hpp) and its post-solve energy-spill check.
//
//   * LP structure: one signed column p per block, two SoC rows, no
//     synthetic Generator / Demand / Converter.
//   * Exactness at non-negative prices (Al Taha & Bitar, arXiv
//     2403.14010): same objective as `split`.
//   * Spill at negative prices — Prat, Lusby & Pinson (2025) Corollary 2
//     case (one 4 h block at −10 $/MWh, P = 10 MW, S̄ = 20 MWh, s_0 = 0,
//     η_c = η_d = 0.9): `single` charges at full power p = −10 MW, the
//     charge row allows e_1 ≤ η_c·Δ·10 = 36 MWh, the store holds 20 MWh,
//     so 16 MWh are spilled.
//   * Outputs (finp = max(−p, 0), fout = max(p, 0), flow, spill) and the
//     `battery_spill_check = error` failure.
//   * validate_planning rejections.

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// Named outer namespace: the test suite is a unity build.
namespace bat_single_flow_test
{
namespace
{

using Vec = std::vector<double>;

constexpr double k_eta = 0.9;
constexpr double k_p = 10.0;
constexpr double k_e = 20.0;
constexpr double k_dem = 50.0;

Simulation make_sim(const Vec& durations)
{
  Simulation sim;
  for (std::size_t i = 0; i < durations.size(); ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = durations[i],
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = durations.size(),
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

System make_system(const Vec& prices)
{
  return System {
      .name = "BatSingleFlow",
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
                  .lmax = k_dem,
              },
          },
      // Unlimited generator at the block price: the bus LMP is `price`.
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {prices},
                  .capacity = 1000.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bess",
                  .bus = Uid {1},
                  .input_efficiency = k_eta,
                  .output_efficiency = k_eta,
                  .annual_standing_loss = 0.0,
                  .emin = 0.0,
                  .emax = k_e,
                  .eini = 0.0,
                  .pmax_charge = k_p,
                  .pmax_discharge = k_p,
                  .capacity = k_e,
                  .use_state_variable = true,
                  .daily_cycle = false,
              },
          },
  };
}

PlanningOptions make_opts(std::string_view mode)
{
  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.battery_flow_mode = Name {mode};
  return opts;
}

struct Run
{
  double obj {0.0};
  std::size_t flow_cols {0};
  std::size_t finp_cols {0};
  std::size_t fout_cols {0};
  std::size_t charge_rows {0};
  std::size_t converters {0};
  std::size_t generators {0};
  Vec net {};  ///< discharge − charge [MW] per block
  SpillReport rep {};
};

Run solve(std::string_view mode,
          const Vec& durations,
          const Vec& prices,
          std::optional<double> spill_tol = {},
          std::optional<double> efin = {})
{
  System system = make_system(prices);
  if (efin) {
    system.battery_array.front().efin = efin;
  }
  PlanningOptions opts = make_opts(mode);
  opts.model_options.battery_spill_tol = spill_tol;
  system.expand_batteries(/*uniform_commitment=*/false,
                          opts.model_options.battery_flow_mode);

  const PlanningOptionsLP options {opts};
  const Simulation sim = make_sim(durations);
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  Run out;
  out.obj = li.get_obj_value();
  const auto& bat = sys_lp.elements<BatteryLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto& stg0 = sys_lp.phase().stages().front();
  const auto& sol = li.get_col_sol();
  const auto& flow = bat.flow_cols_at(sc0, stg0);
  const auto& finp = bat.finp_cols_at(sc0, stg0);
  const auto& fout = bat.fout_cols_at(sc0, stg0);
  out.flow_cols = flow.size();
  out.finp_cols = finp.size();
  out.fout_cols = fout.size();
  for (const auto& [key, rows] : bat.single_flow_charge_rows()) {
    out.charge_rows += rows.size();
  }
  out.converters = sys_lp.elements<ConverterLP>().size();
  out.generators = sys_lp.elements<GeneratorLP>().size();
  for (const auto& block : stg0.blocks()) {
    const auto b = block.uid();
    if (bat.single_flow()) {
      out.net.push_back(sol[flow.at(b)]);
    } else {
      out.net.push_back(sol[fout.at(b)] - sol[finp.at(b)]);
    }
  }
  out.rep = bat.spill_report([&](ColIndex c) { return sol[c]; },
                             [](ScenarioUid, StageUid, BlockUid)
                             { return std::optional<double> {}; },
                             options.battery_spill_tol());
  return out;
}

/// Objective and LP size of an arbitrary (system, options, simulation).
struct Size
{
  double obj {0.0};
  std::size_t rows {0};
  std::size_t cols {0};
  std::vector<bool> single {};  ///< BatteryLP::single_flow() per battery
  std::size_t converters {0};
  std::size_t spill_blocks {0};
};

Size solve_any(System system,
               const PlanningOptions& opts,
               const Simulation& sim)
{
  system.expand_batteries(/*uniform_commitment=*/false,
                          opts.model_options.battery_flow_mode);
  const PlanningOptionsLP options {opts};
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);
  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);
  Size out {
      .obj = li.get_obj_value(),
      .rows = static_cast<std::size_t>(li.get_numrows()),
      .cols = static_cast<std::size_t>(li.get_numcols()),
  };
  const auto& sol = li.get_col_sol();
  for (const auto& bat : sys_lp.elements<BatteryLP>()) {
    out.single.push_back(bat.single_flow());
    out.spill_blocks += bat.spill_report([&](ColIndex c) { return sol[c]; },
                                         [](ScenarioUid, StageUid, BlockUid)
                                         { return std::optional<double> {}; },
                                         options.battery_spill_tol())
                            .blocks;
  }
  out.converters = sys_lp.elements<ConverterLP>().size();
  return out;
}

/// Two 24 h stages in one phase (state carried across the stage boundary).
Simulation two_day_sim()
{
  Simulation sim;
  for (int i = 0; i < 48; ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {i + 1},
        .duration = 1.0,
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 24,
      },
      {
          .uid = Uid {2},
          .first_block = 24,
          .count_block = 24,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

/// 24 hourly prices: cheap night, expensive evening (all > 0).
Vec daily_prices()
{
  Vec p(24, 30.0);
  for (std::size_t h = 0; h < 6; ++h) {
    p[h] = 10.0 + static_cast<double>(h);
  }
  for (std::size_t h = 17; h < 22; ++h) {
    p[h] = 80.0 + static_cast<double>(h);
  }
  return p;
}

[[nodiscard]] bool has_file_prefix(const std::filesystem::path& dir,
                                   std::string_view prefix)
{
  if (!std::filesystem::exists(dir)) {
    return false;
  }
  return std::ranges::any_of(
      std::filesystem::recursive_directory_iterator(dir),
      [&](const auto& e)
      { return e.path().filename().string().starts_with(prefix); });
}

[[nodiscard]] bool has_error(const ValidationResult& r, std::string_view what)
{
  return std::ranges::any_of(
      r.errors, [&](const std::string& e) { return e.contains(what); });
}

[[nodiscard]] bool has_warning(const ValidationResult& r, std::string_view what)
{
  return std::ranges::any_of(
      r.warnings, [&](const std::string& e) { return e.contains(what); });
}

}  // namespace

TEST_CASE("battery_flow_mode parsing and spill arithmetic")  // NOLINT
{
  CHECK(parse_battery_flow_mode("split") == BatteryFlowMode::split);
  CHECK(parse_battery_flow_mode("single") == BatteryFlowMode::single);
  CHECK_FALSE(parse_battery_flow_mode("both").has_value());
  CHECK(parse_battery_spill_check("warn") == BatterySpillCheck::warn);
  CHECK(parse_battery_spill_check("error") == BatterySpillCheck::error);
  CHECK(parse_battery_spill_check("off") == BatterySpillCheck::off);
  CHECK_FALSE(parse_battery_spill_check("loud").has_value());

  // Element beats global; unset → split.
  CHECK(resolve_battery_flow_mode(std::nullopt, std::nullopt)
        == BatteryFlowMode::split);
  CHECK(resolve_battery_flow_mode(std::nullopt, "single")
        == BatteryFlowMode::single);
  CHECK(resolve_battery_flow_mode("split", "single") == BatteryFlowMode::split);

  // φ(p) = max(p/η_d, η_c·p): discharge 10 MW for 1 h drains 11.11 MWh,
  // charge 10 MW stores 9 MWh.
  const SingleFlowBalance bal {
      .a = 1.0,
      .coef_d = 1.0 / k_eta,
      .coef_c = k_eta,
      .rhs = 0.0,
      .emax = k_e,
      .duration = 1.0,
  };
  CHECK(single_flow_spill(bal, 15.0, 15.0 - (10.0 / k_eta), 10.0)
        == doctest::Approx(0.0));
  CHECK(single_flow_spill(bal, 5.0, 14.0, -10.0) == doctest::Approx(0.0));
  // Charging 10 MW but keeping only 4 MWh: 5 MWh spilled.
  CHECK(single_flow_spill(bal, 5.0, 9.0, -10.0) == doctest::Approx(5.0));
  CHECK(single_flow_spill_tol(1e-6, k_e) == doctest::Approx(2e-5));
  CHECK(single_flow_spill_tol(1e-6, 0.5) == doctest::Approx(1e-6));
  CHECK(single_flow_spill_tol(1e-6, 1e30) == doctest::Approx(1e-6));

  SUBCASE("report keeps the worst blocks")
  {
    SpillReport rep;
    for (int i = 1; i <= 5; ++i) {
      rep.add(SpillBlock {.spill = static_cast<double>(i)});
    }
    CHECK(rep.blocks == 5);
    CHECK(rep.spill_mwh == doctest::Approx(15.0));
    REQUIRE(rep.worst.size() == SpillReport::max_worst);
    CHECK(rep.worst[0].spill == doctest::Approx(5.0));
    CHECK(rep.worst[2].spill == doctest::Approx(3.0));
  }
}

TEST_CASE("battery_flow_mode JSON and merge")  // NOLINT
{
  const auto m = daw::json::from_json<ModelOptions>(
      R"({"battery_flow_mode": "single", "battery_spill_check": "error",
          "battery_spill_tol": 1e-4})");
  CHECK(m.battery_flow_mode.value_or("") == "single");
  CHECK(m.battery_spill_check.value_or("") == "error");
  CHECK(m.battery_spill_tol.value_or(0.0) == doctest::Approx(1e-4));
  CHECK(m.has_any());
  ModelOptions base;
  base.merge(ModelOptions {m});
  CHECK(base.battery_flow_mode.value_or("") == "single");
  CHECK(base.battery_spill_check.value_or("") == "error");

  const auto bat = daw::json::from_json<Battery>(
      R"({"uid": 1, "name": "b", "flow_mode": "single"})");
  CHECK(bat.flow_mode.value_or("") == "single");
  const auto round = daw::json::from_json<Battery>(daw::json::to_json(bat));
  CHECK(round.flow_mode.value_or("") == "single");

  PlanningOptions po;
  CHECK(PlanningOptionsLP {po}.battery_flow_mode({}) == BatteryFlowMode::split);
  CHECK(PlanningOptionsLP {po}.battery_spill_check()
        == BatterySpillCheck::warn);
  CHECK(PlanningOptionsLP {po}.battery_spill_tol() == doctest::Approx(1e-6));
  po.model_options.battery_flow_mode = "single";
  CHECK(PlanningOptionsLP {po}.battery_flow_mode({})
        == BatteryFlowMode::single);
  CHECK(PlanningOptionsLP {po}.battery_flow_mode(Name {"split"})
        == BatteryFlowMode::split);
}

TEST_CASE("Battery single flow - LP structure")  // NOLINT
{
  const Vec hours(24, 1.0);
  const auto prices = daily_prices();

  const auto single = solve("single", hours, prices);
  CHECK(single.flow_cols == 24);
  CHECK(single.finp_cols == 0);
  CHECK(single.fout_cols == 0);
  CHECK(single.charge_rows == 24);
  CHECK(single.converters == 0);
  CHECK(single.generators == 1);  // g1 only: no synthetic `bess_gen`

  const auto split = solve("split", hours, prices);
  CHECK(split.flow_cols == 0);
  CHECK(split.finp_cols == 24);
  CHECK(split.fout_cols == 24);
  CHECK(split.charge_rows == 0);
  CHECK(split.converters == 1);
  CHECK(split.generators == 2);
}

TEST_CASE("Battery single flow - exact at non-negative prices")  // NOLINT
{
  const Vec hours(24, 1.0);
  const auto prices = daily_prices();
  const auto single = solve("single", hours, prices);
  const auto split = solve("split", hours, prices);

  CHECK(single.obj == doctest::Approx(split.obj).epsilon(1e-9));
  CHECK(single.rep.empty());
  // The battery does arbitrage (charges at night, discharges at peak).
  const auto [mn, mx] = std::ranges::minmax(single.net);
  CHECK(mn < -1.0);
  CHECK(mx > 1.0);
}

TEST_CASE("Battery single flow - spill at a negative price")  // NOLINT
{
  // Prat, Lusby & Pinson (2025) Corollary 2 case (see file header).
  const Vec hours {4.0};
  const Vec prices {-10.0};
  // efin = E pins the end state: without it the end energy is free in
  // [0, E] (storing has no value after the last block), the optimum is
  // degenerate and the spill is anything in [16, 36] MWh (CPLEX returns
  // e = 0, spill 36).
  const auto single = solve("single", hours, prices, {}, k_e);
  REQUIRE(single.net.size() == 1);
  CHECK(single.net[0] == doctest::Approx(-k_p));
  REQUIRE(single.rep.blocks == 1);
  CHECK(single.rep.spill_mwh == doctest::Approx((k_eta * 4.0 * k_p) - k_e));
  REQUIRE(single.rep.worst.size() == 1);
  CHECK(single.rep.worst[0].flow == doctest::Approx(-k_p));

  // Positive price, same battery: nothing spilled.
  const auto pos = solve("single", hours, Vec {10.0});
  CHECK(pos.rep.empty());
}

TEST_CASE("Battery single flow - spill tolerance")  // NOLINT
{
  // Prat case: 16 MWh spilled, capacity 20 MWh → relative spill 0.8.
  const Vec hours {4.0};
  const Vec prices {-10.0};
  // efin = E: unique optimum, spill exactly 16 MWh.
  CHECK(solve("single", hours, prices, {}, k_e).rep.blocks == 1);  // 1e-6
  CHECK(solve("single", hours, prices, 0.5, k_e).rep.blocks == 1);  // 10<16
  CHECK(solve("single", hours, prices, 0.79, k_e).rep.blocks == 1);
  CHECK(solve("single", hours, prices, 0.81, k_e).rep.empty());  // 16.2>16
  CHECK(solve("single", hours, prices, 1.0, k_e).rep.empty());
}

TEST_CASE("Battery single flow - per-battery flow_mode override")  // NOLINT
{
  const auto prices = daily_prices();
  const auto two_batteries = [&](const OptName& own1, const OptName& own2)
  {
    System sys = make_system(prices);
    auto second = sys.battery_array.front();
    second.uid = Uid {2};
    second.name = "bess2";
    second.input_efficiency = 0.95;
    second.output_efficiency = 0.85;
    sys.battery_array.front().flow_mode = own1;
    second.flow_mode = own2;
    sys.battery_array.push_back(std::move(second));
    return sys;
  };
  const Simulation sim = make_sim(Vec(24, 1.0));

  // Global single, bess2 back to split.
  const auto mixed_a =
      solve_any(two_batteries({}, Name {"split"}), make_opts("single"), sim);
  REQUIRE(mixed_a.single.size() == 2);
  CHECK(mixed_a.single[0]);
  CHECK_FALSE(mixed_a.single[1]);
  CHECK(mixed_a.converters == 1);

  // Global split, bess to single.
  const auto mixed_b =
      solve_any(two_batteries(Name {"single"}, {}), make_opts("split"), sim);
  REQUIRE(mixed_b.single.size() == 2);
  CHECK(mixed_b.single[0]);
  CHECK_FALSE(mixed_b.single[1]);
  CHECK(mixed_b.converters == 1);

  // Reference: both split / both single.  All four agree at positive
  // prices (exact relaxation); single is the smallest LP.
  const auto all_split =
      solve_any(two_batteries({}, {}), make_opts("split"), sim);
  const auto all_single =
      solve_any(two_batteries({}, {}), make_opts("single"), sim);
  CHECK(all_split.converters == 2);
  CHECK(all_single.converters == 0);
  CHECK(mixed_a.obj == doctest::Approx(all_split.obj).epsilon(1e-9));
  CHECK(mixed_b.obj == doctest::Approx(all_split.obj).epsilon(1e-9));
  CHECK(all_single.obj == doctest::Approx(all_split.obj).epsilon(1e-9));
  CHECK(all_single.cols < mixed_a.cols);
  CHECK(mixed_a.cols < all_split.cols);
  CHECK(all_single.spill_blocks == 0);
}

TEST_CASE("Battery single flow - exact with losses over two stages")  // NOLINT
{
  // Asymmetric efficiencies, self-discharge, two stages linked by the
  // state, positive prices: single = split.
  Vec prices = daily_prices();
  const Vec day2 = daily_prices();
  prices.insert(prices.end(), day2.begin(), day2.end());
  const auto system = [&]
  {
    System sys = make_system(prices);
    auto& bat = sys.battery_array.front();
    bat.input_efficiency = 0.95;
    bat.output_efficiency = 0.85;
    bat.annual_standing_loss = 0.48;
    bat.eini = 5.0;
    bat.efin = 5.0;
    // gcost is [stage][block]: split the 48 prices per stage.
    sys.generator_array.front().gcost = std::vector<Vec> {
        Vec(prices.begin(), prices.begin() + 24),
        Vec(prices.begin() + 24, prices.end()),
    };
    return sys;
  };
  const auto sim = two_day_sim();
  const auto split = solve_any(system(), make_opts("split"), sim);
  const auto single = solve_any(system(), make_opts("single"), sim);
  CHECK(single.obj == doctest::Approx(split.obj).epsilon(1e-9));
  CHECK(single.spill_blocks == 0);
  CHECK(single.cols < split.cols);
}

TEST_CASE("Battery single flow - outputs and spill_check modes")  // NOLINT
{
  const auto run = [](std::string_view check,
                      const Vec& hours,
                      const Vec& prices,
                      const std::filesystem::path& dir)
  {
    System system = make_system(prices);
    PlanningOptions opts = make_opts("single");
    opts.output_directory = dir.string();
    opts.output_format = DataFormat::csv;
    opts.model_options.battery_spill_check = Name {check};
    system.expand_batteries(/*uniform_commitment=*/false,
                            opts.model_options.battery_flow_mode);
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim(hours);
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    const auto result = sys_lp.linear_interface().resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    sys_lp.write_out();
  };

  SUBCASE("positive prices: finp / fout / flow, no spill")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_out");
    run("warn", Vec(24, 1.0), daily_prices(), dir);
    CHECK(has_file_prefix(dir / "Battery", "finp_sol"));
    CHECK(has_file_prefix(dir / "Battery", "fout_sol"));
    CHECK(has_file_prefix(dir / "Battery", "flow_sol"));
    CHECK_FALSE(has_file_prefix(dir / "Battery", "spill_sol"));
    std::filesystem::remove_all(dir);
  }
  SUBCASE("negative price, warn: spill_sol written")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_warn");
    run("warn", Vec {4.0}, Vec {-10.0}, dir);
    CHECK(has_file_prefix(dir / "Battery", "spill_sol"));
    std::filesystem::remove_all(dir);
  }
  SUBCASE("negative price, off: no spill_sol")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_off");
    run("off", Vec {4.0}, Vec {-10.0}, dir);
    CHECK_FALSE(has_file_prefix(dir / "Battery", "spill_sol"));
    std::filesystem::remove_all(dir);
  }
  SUBCASE("negative price, error: the run fails")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_err");
    CHECK_THROWS_WITH(run("error", Vec {4.0}, Vec {-10.0}, dir),
                      doctest::Contains("battery_spill_check = error"));
    // The run fails AFTER the cell's output is written: the spill that
    // explains the failure is on disk (it used to throw mid write-out).
    CHECK(has_file_prefix(dir / "Battery", "spill_sol"));
    CHECK(has_file_prefix(dir / "Battery", "flow_sol"));
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE("Battery single flow - zero-price spills are degenerate")  // NOLINT
{
  SUBCASE("SpillReport keeps zero-price spills apart")
  {
    SpillReport rep;
    rep.add(SpillBlock {.spill = 5.0, .lmp = 0.0});
    rep.add(SpillBlock {.spill = 2.0, .lmp = -0.0});
    rep.add(SpillBlock {.spill = 1.0, .lmp = 1e-7});
    CHECK(rep.empty());
    CHECK(rep.zero_price_blocks == 3);
    CHECK(rep.zero_price_mwh == doctest::Approx(8.0));
    rep.add(SpillBlock {.spill = 3.0, .lmp = -10.0});
    rep.add(SpillBlock {.spill = 4.0});  // no duals: counted as priced
    CHECK(rep.blocks == 2);
    CHECK(rep.spill_mwh == doctest::Approx(7.0));
    REQUIRE(rep.worst.size() == 2);
    CHECK_FALSE(rep.worst[0].lmp.has_value());
    CHECK(spill_at_zero_price(0.0));
    CHECK_FALSE(spill_at_zero_price(std::nullopt));
    CHECK_FALSE(spill_at_zero_price(-1e-3));
  }

  // A 2-year SDDP case: every spill of its 28 single-flow BESS
  // was at bus LMP = 0 (free solar surplus): charging and spilling there
  // costs the same as not charging, so it is an alternative optimum.
  // Miniature with the attributes of a spilling battery of that case
  // (16.4 MW / 82 MWh, eta 0.95 both ways, default self-discharge,
  // daily cycle, no eini/efin) on one PLP-style stage (blocks of 21-63 h, two
  // of them at a zero price): single = split whatever vertex the solver
  // returns, and battery_spill_check = error must not fail the run.
  const auto run = [](std::string_view mode,
                      std::string_view check,
                      const std::filesystem::path& dir)
  {
    const Vec prices {0.0, 0.0, 30.0, 50.0, 40.0};
    System system = make_system(prices);
    auto& bat = system.battery_array.front();
    bat.input_efficiency = 0.95;
    bat.output_efficiency = 0.95;
    bat.annual_standing_loss = {};
    bat.emax = 82.0;
    bat.capacity = 82.0;
    bat.pmax_charge = 16.4;
    bat.pmax_discharge = 16.4;
    bat.eini = {};
    bat.use_state_variable = {};
    bat.daily_cycle = {};
    PlanningOptions opts = make_opts(mode);
    opts.output_directory = dir.string();
    opts.output_format = DataFormat::csv;
    opts.model_options.battery_spill_check = Name {check};
    system.expand_batteries(/*uniform_commitment=*/false,
                            opts.model_options.battery_flow_mode);
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim(Vec {21.0, 21.0, 35.0, 63.0, 28.0});
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    auto& li = sys_lp.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    sys_lp.write_out();
    return li.get_obj_value();
  };
  SUBCASE("error mode does not fail on zero-price spill")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_zero");
    double single = 0.0;
    CHECK_NOTHROW(single = run("single", "error", dir));
    const auto dir2 = gtopt::test::unique_test_dir("bat_split_zero");
    const double split = run("split", "warn", dir2);
    CHECK(single == doctest::Approx(split).epsilon(1e-9));
    std::filesystem::remove_all(dir);
    std::filesystem::remove_all(dir2);
  }

  SUBCASE("a spill labelled zero-price leaves the priced report empty")
  {
    // Prat case (spill 16 MWh at price -10) read with a zero LMP: the
    // classification follows the price, not the spill.
    System system = make_system(Vec {-10.0});
    system.battery_array.front().efin = k_e;
    PlanningOptions opts = make_opts("single");
    system.expand_batteries(/*uniform_commitment=*/false,
                            opts.model_options.battery_flow_mode);
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim(Vec {4.0});
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    auto& li = sys_lp.linear_interface();
    REQUIRE(li.resolve().value_or(-1) == 0);
    const auto& sol = li.get_col_sol();
    const auto& bat = sys_lp.elements<BatteryLP>().front();
    const auto zero = bat.spill_report([&](ColIndex c) { return sol[c]; },
                                       [](ScenarioUid, StageUid, BlockUid)
                                       { return std::optional {0.0}; },
                                       options.battery_spill_tol());
    CHECK(zero.empty());
    CHECK(zero.zero_price_blocks == 1);
    CHECK(zero.zero_price_mwh == doctest::Approx((k_eta * 4.0 * k_p) - k_e));
    const auto priced = bat.spill_report([&](ColIndex c) { return sol[c]; },
                                         [](ScenarioUid, StageUid, BlockUid)
                                         { return std::optional {-10.0}; },
                                         options.battery_spill_tol());
    CHECK(priced.blocks == 1);
    CHECK(priced.zero_price_blocks == 0);
  }
}

TEST_CASE("Battery single flow - references to split-only names")  // NOLINT
{
  // Under `single` the battery has no `bess_gen` / `bess_dem` / `bess_conv`
  // / `uc_bess_gen` and no charge / discharge columns: a user constraint
  // naming them fails at build with a message naming the battery and the
  // mode.  The signed `flow` variable resolves.
  const auto build_error = [](std::string_view expr) -> std::string
  {
    System system = make_system(daily_prices());
    system.user_constraint_array = {
        {
            .uid = Uid {1},
            .name = "uc_ref",
            .expression = std::string {expr},
        },
    };
    const PlanningOptions opts = make_opts("single");
    system.expand_batteries(/*uniform_commitment=*/false,
                            opts.model_options.battery_flow_mode);
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim(Vec(24, 1.0));
    SimulationLP sim_lp(sim, options);
    try {
      SystemLP sys_lp(system, sim_lp);
    } catch (const std::exception& e) {
      return e.what();
    }
    return {};
  };
  for (const auto* expr :
       {
           "generator('bess_gen').generation <= 5",
           "demand('bess_dem').load <= 5",
           "converter('bess_conv').flow <= 5",
           "commitment('uc_bess_gen').status <= 1",
           "battery('bess').charge <= 5",
           "battery('bess').discharge <= 5",
           "sum(battery(all).discharge) <= 5",
       })
  {
    CAPTURE(expr);
    const auto err = build_error(expr);
    CHECK(err.contains("Battery 'bess'"));
    CHECK(err.contains("battery_flow_mode=single"));
    CHECK(err.contains("battery_flow_mode=split"));
    CHECK(err.contains("battery(\"bess\").flow"));
  }
  CHECK(build_error("battery('bess').flow <= 5").empty());
}

TEST_CASE("validate_planning: battery_flow_mode")  // NOLINT
{
  const auto base = []
  {
    Planning p;
    p.system.bus_array = {{.uid = Uid {1}, .name = "b1"}};
    p.system.demand_array = {{.uid = Uid {1}, .name = "d1", .bus = Uid {1}}};
    p.system.generator_array = {
        {.uid = Uid {1}, .name = "g1", .bus = Uid {1}, .capacity = 10.0},
    };
    p.system.battery_array = {
        {.uid = Uid {1}, .name = "bat1", .bus = Uid {1}, .emax = 10.0},
    };
    p.simulation.block_array = {{.uid = Uid {1}, .duration = 1.0}};
    p.simulation.stage_array = {{.uid = Uid {1}, .count_block = 1}};
    p.options.model_options.battery_flow_mode = "single";
    return p;
  };
  constexpr std::string_view k_msg = "flow_mode = single does not support";

  SUBCASE("plain single battery is valid")
  {
    auto p = base();
    const auto r = validate_planning(p);
    CHECK_FALSE(has_error(r, k_msg));
  }
  SUBCASE("bad names")
  {
    auto p = base();
    p.options.model_options.battery_flow_mode = "both";
    p.options.model_options.battery_spill_check = "loud";
    p.options.model_options.battery_spill_tol = -1.0;
    p.system.battery_array.front().flow_mode = "neither";
    const auto r = validate_planning(p);
    CHECK(has_error(r, "battery_flow_mode 'both'"));
    CHECK(has_error(r, "battery_spill_check 'loud'"));
    CHECK(has_error(r, "battery_spill_tol"));
    CHECK(has_error(r, "flow_mode 'neither'"));
  }
  SUBCASE("per-battery split override is not checked")
  {
    auto p = base();
    p.system.battery_array.front().flow_mode = "split";
    p.system.battery_array.front().commitment = true;
    CHECK_FALSE(has_error(validate_planning(p), k_msg));
  }
  SUBCASE("rejected features")
  {
    const auto rejects = [&](auto&& mutate, std::string_view what)
    {
      auto p = base();
      mutate(p.system.battery_array.front(), p);
      const auto r = validate_planning(p);
      CHECK(has_error(r, k_msg));
      CHECK(has_error(r, what));
    };
    rejects([](Battery& b, Planning&) { b.bus.reset(); }, "multi-element");
    rejects([](Battery& b, Planning&) { b.source_generator = Name {"g1"}; },
            "source_generator");
    rejects([](Battery& b, Planning&) { b.commitment = true; }, "commitment");
    rejects([](Battery& b, Planning&) { b.pmin_charge = 1.0; }, "pmin_charge");
    rejects([](Battery& b, Planning&) { b.discharge_cost = 1.0; },
            "discharge_cost");
    rejects([](Battery& b, Planning&) { b.max_cycles_day = 1.0; },
            "max_cycles_day");
    rejects([](Battery& b, Planning&) { b.reserve_sustain_hours = 1.0; },
            "reserve_");
    rejects([](Battery& b, Planning&) { b.power_expcap = 5.0; }, "power-axis");
    rejects([](Battery& b, Planning&)
            { b.storage_integration = Name {"trapezoid"}; },
            "storage_integration");
    rejects(
        [](Battery&, Planning& p)
        {
          p.system.commitment_array = {
              {.uid = Uid {1},
               .name = "cm",
               .battery = SingleId {Name {"bat1"}},
               .mode = Name {"charge"}},
          };
        },
        "battery-mode Commitment");
    rejects(
        [](Battery&, Planning& p)
        {
          p.system.reserve_zone_array = {
              {.uid = Uid {1},
               .name = "rz",
               .contingency_generators = {SingleId {Name {"bat1_gen"}}}},
          };
        },
        "ReserveZone 'rz'");
    rejects(
        [](Battery&, Planning& p)
        {
          p.system.commitment_array = {
              {.uid = Uid {1},
               .name = "cg",
               .generator = SingleId {Name {"bat1_gen"}}},
          };
        },
        "Commitment 'cg' on bat1_gen");
  }
  SUBCASE("cost_eps applies: no warning, no error")
  {
    auto p = base();
    p.options.model_options.battery_cost_eps = 0.1;
    const auto r = validate_planning(p);
    CHECK_FALSE(has_warning(r, "cost_eps"));
    CHECK_FALSE(has_error(r, "cost_eps"));
  }
}

}  // namespace bat_single_flow_test
