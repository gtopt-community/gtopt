// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Throughput cost ε_b of a single-flow battery (`Battery.cost_eps` /
// `model_options.battery_cost_eps` under `battery_flow_mode = single`,
// battery_flow_mode.hpp): one column u ≥ |p| per block priced ε_b, built
// only when ε_b > 0.  Charging x MW only to spill it earns
// (−π − ε_b)·Δ·x, so the spill stops once the bus price π ≥ −ε_b.
//
// Case of test_battery_single_flow.cpp: one 4 h block, P = 10 MW,
// E = 20 MWh, s_0 = 0, efin = 20 MWh, η_c = η_d = 0.9.  At π = −10 the
// ε = 0 relaxation charges 10 MW and spills 0.9·4·10 − 20 = 16 MWh.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// Named outer namespace: the test suite is a unity build.
namespace bat_single_eps_test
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
      .name = "BatSingleEps",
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

struct Case
{
  Vec durations {};
  Vec prices {};
  std::optional<double> global_eps {};  ///< model_options.battery_cost_eps
  std::optional<double> own_eps {};  ///< Battery.cost_eps
  std::optional<double> efin {};
  std::string_view mode {"single"};
};

struct Run
{
  double obj {0.0};
  std::size_t rows {0};
  std::size_t cols {0};
  std::vector<std::string> col_names {};
  std::vector<std::string> row_names {};
  std::size_t throughput_cols {0};
  Vec net {};  ///< p [MW] per block (+ = discharge)
  Vec u {};  ///< throughput u [MW] per block (empty when not built)
  double abs_mwh {0.0};  ///< Σ |p|·Δ [MWh]
  SpillReport rep {};
};

Run solve(const Case& c)
{
  System system = make_system(c.prices);
  system.battery_array.front().efin = c.efin;
  system.battery_array.front().cost_eps = c.own_eps;
  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.battery_flow_mode = Name {c.mode};
  opts.model_options.battery_cost_eps = c.global_eps;
  system.expand_batteries(/*uniform_commitment=*/false,
                          opts.model_options.battery_flow_mode);

  const PlanningOptionsLP options {opts};
  const Simulation sim = make_sim(c.durations);
  SimulationLP sim_lp(sim, options);
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.row_with_names = true;
  SystemLP sys_lp(system, sim_lp, flat_opts);

  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  Run out;
  out.obj = li.get_obj_value();
  out.rows = static_cast<std::size_t>(li.get_numrows());
  out.cols = static_cast<std::size_t>(li.get_numcols());
  li.materialize_labels();
  const auto& cn = li.col_index_to_name();
  const auto& rn = li.row_index_to_name();
  out.col_names.assign(cn.begin(), cn.end());
  out.row_names.assign(rn.begin(), rn.end());
  const auto& bat = sys_lp.elements<BatteryLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto& stg0 = sys_lp.phase().stages().front();
  const auto& sol = li.get_col_sol();
  const auto& flow = bat.flow_cols_at(sc0, stg0);
  const auto& tput = bat.throughput_cols_at(sc0, stg0);
  out.throughput_cols = tput.size();
  for (const auto& block : stg0.blocks()) {
    const auto b = block.uid();
    const double p = bat.single_flow() ? sol[flow.at(b)]
                                       : sol[bat.fout_cols_at(sc0, stg0).at(b)]
            - sol[bat.finp_cols_at(sc0, stg0).at(b)];
    out.net.push_back(p);
    out.abs_mwh += std::abs(p) * block.duration();
    if (const auto it = tput.find(b); it != tput.end()) {
      out.u.push_back(sol[it->second]);
    }
  }
  out.rep = bat.spill_report([&](ColIndex col) { return sol[col]; },
                             [](ScenarioUid, StageUid, BlockUid)
                             { return std::optional<double> {}; },
                             options.battery_spill_tol());
  return out;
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

[[nodiscard]] std::size_t count_containing(const std::vector<std::string>& v,
                                           std::string_view what)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      v, [&](const std::string& s) { return s.contains(what); }));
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

}  // namespace

TEST_CASE("Battery single flow eps - LP unchanged at eps = 0")  // NOLINT
{
  const Vec hours(24, 1.0);
  const auto prices = daily_prices();

  const auto unset = solve({.durations = hours, .prices = prices});
  const auto zero =
      solve({.durations = hours, .prices = prices, .global_eps = 0.0});

  // ε = 0 (explicit) is the default model: same rows, columns and names.
  CHECK(zero.rows == unset.rows);
  CHECK(zero.cols == unset.cols);
  CHECK(zero.col_names == unset.col_names);
  CHECK(zero.row_names == unset.row_names);
  CHECK(zero.obj == doctest::Approx(unset.obj).epsilon(1e-12));
  CHECK(unset.throughput_cols == 0);
  CHECK(unset.u.empty());
  CHECK(count_containing(unset.col_names, "throughput") == 0);
  CHECK(count_containing(unset.row_names, "throughput") == 0);

  // ε > 0: exactly one column and two rows per block, all named.
  const auto eps =
      solve({.durations = hours, .prices = prices, .global_eps = 0.1});
  CHECK(eps.cols == unset.cols + 24);
  CHECK(eps.rows == unset.rows + 48);
  CHECK(eps.throughput_cols == 24);
  CHECK(count_containing(eps.col_names, "throughput") == 24);
  CHECK(count_containing(eps.row_names, "throughput_pos") == 24);
  CHECK(count_containing(eps.row_names, "throughput_neg") == 24);

  // Per-battery cost_eps = 0 beats the global ε: nothing built.
  const auto own_off = solve({
      .durations = hours,
      .prices = prices,
      .global_eps = 0.1,
      .own_eps = 0.0,
  });
  CHECK(own_off.cols == unset.cols);
  CHECK(own_off.rows == unset.rows);
  CHECK(own_off.throughput_cols == 0);

  // Per-battery cost_eps > 0 alone builds it too.
  const auto own_on =
      solve({.durations = hours, .prices = prices, .own_eps = 0.1});
  CHECK(own_on.throughput_cols == 24);
  CHECK(own_on.cols == eps.cols);
}

TEST_CASE("Battery single flow eps - spill threshold at -eps")  // NOLINT
{
  const Vec hours {4.0};
  const Vec prices {-10.0};
  const double spill_e0 = (k_eta * 4.0 * k_p) - k_e;  // 16 MWh

  SUBCASE("eps = 0: spills (the plain relaxation, pinned)")
  {
    const auto r = solve({
        .durations = hours,
        .prices = prices,
        .global_eps = 0.0,
        .efin = k_e,
    });
    REQUIRE(r.net.size() == 1);
    CHECK(r.net[0] == doctest::Approx(-k_p));
    REQUIRE(r.rep.blocks == 1);
    CHECK(r.rep.spill_mwh == doctest::Approx(spill_e0));
  }
  SUBCASE("eps = 20 > |price|: no spill, only the physical need")
  {
    const auto r = solve({
        .durations = hours,
        .prices = prices,
        .global_eps = 20.0,
        .efin = k_e,
    });
    REQUIRE(r.net.size() == 1);
    // efin = 20 MWh needs exactly 20 / (η_c·Δ) MW of charge.
    const double need = k_e / (k_eta * 4.0);
    CHECK(r.net[0] == doctest::Approx(-need));
    CHECK(r.rep.empty());
    CHECK(r.rep.spill_mwh == doctest::Approx(0.0));
    REQUIRE(r.u.size() == 1);
    CHECK(r.u[0] == doctest::Approx(need));
    // Objective: −10·Δ·(50 − need) energy from g1, ε·Δ·need throughput.
    CHECK(r.obj
          == doctest::Approx((-10.0 * 4.0 * (k_dem + need))
                             + (20.0 * 4.0 * need)));
  }
  SUBCASE("eps = 5 < |price|: spilling still pays")
  {
    const auto r = solve({
        .durations = hours,
        .prices = prices,
        .global_eps = 5.0,
        .efin = k_e,
    });
    REQUIRE(r.net.size() == 1);
    CHECK(r.net[0] == doctest::Approx(-k_p));
    REQUIRE(r.rep.blocks == 1);
    CHECK(r.rep.spill_mwh == doctest::Approx(spill_e0));
    REQUIRE(r.u.size() == 1);
    CHECK(r.u[0] == doctest::Approx(k_p));
  }
  SUBCASE("per-battery cost_eps = 20 beats a global 5")
  {
    const auto r = solve({
        .durations = hours,
        .prices = prices,
        .global_eps = 5.0,
        .own_eps = 20.0,
        .efin = k_e,
    });
    CHECK(r.rep.empty());
  }
}

TEST_CASE("Battery single flow eps - non-negative prices")  // NOLINT
{
  const Vec hours(24, 1.0);
  const auto prices = daily_prices();
  constexpr double eps = 0.1;

  const auto base = solve({.durations = hours, .prices = prices});
  const auto with = solve({
      .durations = hours,
      .prices = prices,
      .global_eps = eps,
  });

  // Same dispatch; the objective only adds ε·Σ|p|·Δ; u = |p|.
  REQUIRE(with.net.size() == base.net.size());
  for (std::size_t i = 0; i < base.net.size(); ++i) {
    CHECK(with.net[i] == doctest::Approx(base.net[i]));
    REQUIRE(i < with.u.size());
    CHECK(with.u[i] == doctest::Approx(std::abs(with.net[i])));
  }
  CHECK(base.abs_mwh > 1.0);  // the battery does arbitrage
  CHECK(with.obj == doctest::Approx(base.obj + (eps * base.abs_mwh)));
  CHECK(with.rep.empty());

  // Same objective as split with the same ε on charge + discharge:
  // |p| = c + d whenever c·d = 0.
  const auto split = solve({
      .durations = hours,
      .prices = prices,
      .global_eps = eps,
      .mode = "split",
  });
  CHECK(with.obj == doctest::Approx(split.obj).epsilon(1e-9));
}

TEST_CASE("Battery single flow eps - throughput output")  // NOLINT
{
  const auto run =
      [](std::optional<double> eps, const std::filesystem::path& dir)
  {
    System system = make_system(daily_prices());
    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 1.0e4;
    opts.model_options.use_single_bus = true;
    opts.model_options.scale_objective = 1.0;
    opts.model_options.battery_flow_mode = Name {"single"};
    opts.model_options.battery_cost_eps = eps;
    opts.output_directory = dir.string();
    opts.output_format = DataFormat::csv;
    system.expand_batteries(/*uniform_commitment=*/false,
                            opts.model_options.battery_flow_mode);
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim(Vec(24, 1.0));
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    const auto result = sys_lp.linear_interface().resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    sys_lp.write_out();
  };

  SUBCASE("eps > 0: throughput_sol written")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_eps_on");
    run(0.1, dir);
    CHECK(has_file_prefix(dir / "Battery", "flow_sol"));
    CHECK(has_file_prefix(dir / "Battery", "throughput_sol"));
    std::filesystem::remove_all(dir);
  }
  SUBCASE("eps = 0: no throughput output")
  {
    const auto dir = gtopt::test::unique_test_dir("bat_single_eps_off");
    run(0.0, dir);
    CHECK(has_file_prefix(dir / "Battery", "flow_sol"));
    CHECK_FALSE(has_file_prefix(dir / "Battery", "throughput_sol"));
    std::filesystem::remove_all(dir);
  }
}

}  // namespace bat_single_eps_test
