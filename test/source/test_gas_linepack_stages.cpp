// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gas_linepack_stages.cpp
 * @brief     GasPipe line pack carried across stages (mass conservation)
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fixture: the tiny_linepack network of test_gas_network.cpp (one 80 km
 * pipe S → T, a gas plant and a city load at T) over 8 hourly blocks
 * with city peaks in blocks 5 and 7.  The same 8 blocks are cut into 1,
 * 2 (4 + 4) or 4 (2 + 2 + 2 + 2) stages of one phase.
 *
 * The line pack is a stock: splitting the horizon into stages must not
 * change the model.  Before the fix every stage restarted from
 * `linepack_ini` — a cyclic pack lost its end-of-stage surplus, an open
 * one refilled for free at each stage boundary.  Checked here:
 *
 *   * per block, across the stage boundaries,
 *     Δt (flow_in − flow_out) = LP[b] − LP[b−1], LP[0] = linepack_ini;
 *   * over the horizon, Σ Δt (flow_in − flow_out) = LP_end − linepack_ini;
 *   * the objective of every split equals the single-stage objective,
 *     in both `linepack_cyclic` modes;
 *   * the pack is a StorageLP stock: `eini` pinned at linepack_ini,
 *     `efin` = the last block's pack, and under SDDP (one stage per
 *     phase) an `efin` state whose cuts reproduce the monolithic optimum.
 */

#include <array>
#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gas_physics.hpp>
#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system_lp.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

// clang-format off

/// STAGES / LOAD / CYCLIC are substituted.
constexpr std::string_view linepack_stages_case = R"({
 "options": {"output_format": "csv",
             "model_options": {"demand_fail_cost": 1000,
                               "scale_objective": 1000},
             "gas_options": {"linepack_cyclic": CYCLIC}},
 "simulation": {
  "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                  {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1},
                  {"uid": 5, "duration": 1}, {"uid": 6, "duration": 1},
                  {"uid": 7, "duration": 1}, {"uid": 8, "duration": 1}],
  "stage_array": STAGES,PHASES
  "scenario_array": [{"uid": 1}]},
 "system": {
  "name": "tiny_linepack_stages", "bus_array": [{"uid": 1, "name": "B"}],
  "generator_array": [
   {"uid": 1, "name": "G_T", "bus": "B", "pmax": 600, "capacity": 600,
    "gcost": 0},
   {"uid": 2, "name": "DIESEL", "bus": "B", "pmax": 2000,
    "capacity": 2000, "gcost": 220}],
  "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 500}],
  "gas_node_array": [
   {"uid": 1, "name": "S", "pmin": 30, "pmax": 60, "p_init": 55,
    "pressure_cost": -0.0001},
   {"uid": 2, "name": "T", "pmin": 35, "pmax": 60, "p_init": 40,
    "pressure_cost": -0.0001}],
  "gas_supply_array": [{"uid": 1, "name": "SUPPLY", "gas_node": "S",
                        "fmax": 1000, "cost": 300}],
  "gas_demand_array": [{"uid": 1, "name": "CITY", "gas_node": "T",
                        "load": LOAD, "fail_cost": 3000}],
  "gas_pipe_array": [{"uid": 1, "name": "S_T", "gas_node_a": "S",
                      "gas_node_b": "T", "length": 80, "diameter": 406,
                      "fmax": 300, "segments": 8, "linepack": true}],
  "gas_turbine_array": [{"uid": 1, "name": "G_T_gas", "generator": "G_T",
                         "gas_node": "T", "heat_rate": 0.2}]}
})";

// clang-format on

/// City load of the 8 blocks: peaks in blocks 5 and 7.
constexpr std::array<int, 8> city_load {40, 40, 40, 40, 160, 40, 160, 40};

/// Planning of the 8 blocks in `nstages` equal stages; one phase, or
/// one phase per stage with `phase_per_stage`.
Planning linepack_stages_planning(int nstages,
                                  bool cyclic,
                                  bool phase_per_stage = false)
{
  const int per_stage = 8 / nstages;
  std::string stages = "[";
  std::string load = "[";
  for (int s = 0; s < nstages; ++s) {
    stages +=
        std::format(R"({}{{"uid": {}, "first_block": {}, "count_block": {}}})",
                    s == 0 ? "" : ", ",
                    s + 1,
                    s * per_stage,
                    per_stage);
    load += s == 0 ? "[" : ", [";
    for (int b = 0; b < per_stage; ++b) {
      const int idx = (s * per_stage) + b;
      load += std::format("{}{}",
                          b == 0 ? "" : ", ",
                          city_load.at(static_cast<std::size_t>(idx)));
    }
    load += ']';
  }
  stages += ']';
  load += ']';
  std::string phases;
  if (phase_per_stage) {
    phases = R"(
  "phase_array": [)";
    for (int s = 0; s < nstages; ++s) {
      phases +=
          std::format(R"({}{{"uid": {}, "first_stage": {}, "count_stage": 1}})",
                      s == 0 ? "" : ", ",
                      s + 1,
                      s);
    }
    phases += "],";
  }

  std::string json {linepack_stages_case};
  json.replace(json.find("STAGES"), 6, stages);
  json.replace(json.find("LOAD"), 4, load);
  json.replace(json.find("CYCLIC"), 6, cyclic ? "true" : "false");
  json.replace(json.find("PHASES"), 6, phases);
  Planning base;
  base.merge(parse_planning_json(json));
  return base;
}

/// Initial line pack of the fixture (end-node p_init 55 / 40 bar).
double fixture_linepack_ini()
{
  const double c = gas::linepack_coeff(80.0, 406.0);
  const double pr = 0.25 * (30.0 + 60.0 + 35.0 + 60.0);
  return (c / (4.0 * pr) * ((55.0 * 55.0) + (40.0 * 40.0))) + (c * pr / 2.0);
}

struct PackRun
{
  bool optimal {false};
  double obj {0.0};
  /// Per block over the whole horizon (stage order).
  std::vector<double> pack;
  std::vector<double> flow_in;
  std::vector<double> flow_out;
};

PackRun solve_linepack_stages(int nstages, bool cyclic)
{
  PlanningLP plp(linepack_stages_planning(nstages, cyclic));
  const auto res = plp.resolve();
  PackRun run;
  if (!res.has_value() || *res != 1) {
    return run;
  }
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  run.optimal = true;
  run.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& pipe = sys.elements<GasPipeLP>().front();
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& [buid, col] : pipe.linepack_cols_at(scenario, stage)) {
      run.pack.push_back(sol[col]);
    }
    for (const auto& [buid, col] : pipe.flow_in_cols_at(scenario, stage)) {
      run.flow_in.push_back(sol[col]);
    }
    for (const auto& [buid, col] : pipe.flow_out_cols_at(scenario, stage)) {
      run.flow_out.push_back(sol[col]);
    }
  }
  return run;
}

/// Per-block and horizon mass balance of the pack (Δt = 1 h).
void check_pack_conserved(const PackRun& run)
{
  REQUIRE(run.pack.size() == 8);
  REQUIRE(run.flow_in.size() == 8);
  REQUIRE(run.flow_out.size() == 8);
  const double ini = fixture_linepack_ini();
  double prev = ini;
  double net = 0.0;
  for (std::size_t b = 0; b < 8; ++b) {
    CAPTURE(b);
    const double inflow = run.flow_in[b] - run.flow_out[b];
    CHECK(inflow == doctest::Approx(run.pack[b] - prev).epsilon(1e-7));
    net += inflow;
    prev = run.pack[b];
  }
  CHECK(net == doctest::Approx(run.pack.back() - ini).epsilon(1e-7));
}

}  // namespace

TEST_CASE("GasPipe line pack is carried across stages")  // NOLINT
{
  const double ini = fixture_linepack_ini();
  for (const bool cyclic : {true, false}) {
    CAPTURE(cyclic);
    const auto one = solve_linepack_stages(1, cyclic);
    REQUIRE(one.optimal);
    check_pack_conserved(one);
    for (const int nstages : {2, 4}) {
      CAPTURE(nstages);
      const auto split = solve_linepack_stages(nstages, cyclic);
      REQUIRE(split.optimal);
      // Mass balance holds through every stage boundary.
      check_pack_conserved(split);
      // Cutting the horizon into stages does not change the model.
      CHECK(split.obj == doctest::Approx(one.obj).epsilon(1e-9));
    }
    if (cyclic) {
      // The horizon closes at least at the initial pack.
      CHECK(one.pack.back() >= ini - 1e-6);
    }
  }
  // Without the cycle the pack may end drawn down: never dearer.
  CHECK(solve_linepack_stages(2, false).obj
        <= solve_linepack_stages(2, true).obj + 1e-6);
}

TEST_CASE("GasPipe line pack pre-packs across a stage boundary")  // NOLINT
{
  // The first peak is the first block of stage 2: the pack built at the
  // end of stage 1 serves it.  A restart from linepack_ini would lose it.
  const double ini = fixture_linepack_ini();
  const auto two = solve_linepack_stages(2, /*cyclic=*/true);
  REQUIRE(two.optimal);
  REQUIRE(two.pack.size() == 8);
  CHECK(two.pack[3] > ini + 1e-3);  // stage 1 ends packed above ini
  CHECK(two.flow_out[4] > two.flow_in[4]);  // and the peak draws on it
}

TEST_CASE("GasPipe line pack is a StorageLP stock")  // NOLINT
{
  const double ini = fixture_linepack_ini();
  PlanningLP plp(linepack_stages_planning(2, /*cyclic=*/true));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto col_low = li.get_col_low();
  const auto col_upp = li.get_col_upp();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& pipe = sys.elements<GasPipeLP>().front();
  const auto& stages = sys.phase().stages();
  REQUIRE(stages.size() == 2);

  // eini: the horizon start, pinned at linepack_ini.
  const auto eini = pipe.eini_col_at(scenario, stages.front());
  CHECK(col_low[eini] == doctest::Approx(ini));
  CHECK(col_upp[eini] == doctest::Approx(ini));
  // efin of each stage is its last block's pack; stage 2 starts from it.
  for (const auto& stage : stages) {
    const auto& cols = pipe.linepack_cols_at(scenario, stage);
    REQUIRE_FALSE(cols.empty());
    ColIndex last_col {};
    for (const auto& [buid, col] : cols) {
      last_col = col;
    }
    CHECK(pipe.efin_col_at(scenario, stage) == last_col);
  }
  CHECK(pipe.eini_col_at(scenario, stages.back())
        == pipe.efin_col_at(scenario, stages.front()));
  // Cyclic: the base's `efin` row on the horizon's last stage only.
  CHECK_FALSE(pipe.find_efin_row(scenario, stages.front()).has_value());
  REQUIRE(pipe.find_efin_row(scenario, stages.back()).has_value());
  CHECK(sol[pipe.efin_col_at(scenario, stages.back())] >= ini - 1e-6);
  // Open pack: no terminal row at all.
  PlanningLP open(linepack_stages_planning(2, /*cyclic=*/false));
  REQUIRE(open.resolve().value_or(0) == 1);
  auto& osys = open.systems().front().front();
  const auto& opipe = osys.elements<GasPipeLP>().front();
  for (const auto& stage : osys.phase().stages()) {
    CHECK_FALSE(opipe.find_efin_row(osys.scene().scenarios().front(), stage)
                    .has_value());
  }
}

TEST_CASE("GasPipe line pack SDDP state across phases")  // NOLINT
{
  // One stage per phase: the pack crosses each phase boundary through
  // the `efin` state (`sini` of the next phase).  The cuts on it must
  // reproduce the monolithic optimum (before, every phase restarted
  // from linepack_ini).
  for (const bool cyclic : {true, false}) {
    CAPTURE(cyclic);
    const double mono = solve_linepack_stages(2, cyclic).obj;
    PlanningLP plp(
        linepack_stages_planning(2, cyclic, /*phase_per_stage=*/true));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 30;
    opts.convergence_tol = 1.0e-8;
    opts.stationary_tol = 0.0;
    opts.apertures = std::vector<Uid> {};
    opts.cut_sharing = CutSharingMode::none;
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    INFO("mono=",
         mono,
         " LB=",
         results->back().lower_bound,
         " UB=",
         results->back().upper_bound);
    CHECK(results->back().lower_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK(results->back().upper_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK_FALSE(sddp.stored_cuts().empty());
  }
}
