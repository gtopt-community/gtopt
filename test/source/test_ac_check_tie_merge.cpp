// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_check_tie_merge.cpp
 * @brief     `ac_check_tie_mode`: the AC check merges the LP's
 *            zero-impedance ties (one classification, no second floor)
 *
 * A 220 kV ring b1 – b2 = b3 – b4 – b1 where b2 = b3 is an X = 0 tie
 * (the LP's θ_2 = θ_3 row).  With `merge` the power flow solves the
 * LP's network (b2 and b3 one bus) and reports the tie flow from the
 * bus balance; with `floor` the tie is stamped at |z| = 1e-9 p.u. and
 * Newton cannot reach its tolerance.
 */

#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_network.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ac_tie_merge_test
{
namespace
{

/// The ring with the X = 0 tie t23; @p mode is `ac_check_tie_mode`
/// ("" = unset, the default).
std::string tie_case(std::string_view mode)
{
  const std::string opt = mode.empty()
      ? std::string {}
      : std::string {R"(, "ac_check_tie_mode": ")"} + std::string {mode} + "\"";
  return std::string {R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ac_check": "report", "ac_check_blocks": "all",
      "ac_check_emit_operating_points": true)"}
  + opt + R"(
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "tie",
    "bus_array": [
      {"uid": 1, "name": "b1", "voltage": 220, "reference_theta": 0},
      {"uid": 2, "name": "b2", "voltage": 220},
      {"uid": 3, "name": "b3", "voltage": 220},
      {"uid": 4, "name": "b4", "voltage": 220}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 900,
       "vset": 1.02},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 5, "pmin": 80,
       "pmax": 80}
    ],
    "demand_array": [
      {"uid": 3, "name": "d3", "bus": 3, "lmax": [[320]], "qload": [[60]]},
      {"uid": 4, "name": "d4", "bus": 4, "lmax": [[200]], "qload": [[40]]}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
       "resistance": 2, "reactance": 20, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 2, "name": "t23", "bus_a": 2, "bus_b": 3, "voltage": 220,
       "resistance": 0, "reactance": 0, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 3, "name": "l34", "bus_a": 3, "bus_b": 4, "voltage": 220,
       "resistance": 2, "reactance": 20, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 4, "name": "l14", "bus_a": 1, "bus_b": 4, "voltage": 220,
       "resistance": 3, "reactance": 30, "tmax_ab": 900, "tmax_ba": 900}
    ]
  }
})";
}

using TieOpRows = std::map<std::string, std::vector<std::string>>;

TieOpRows tie_read_op(const std::filesystem::path& dir, std::string_view cls)
{
  const auto prefix = std::string {"ac_check_op_"} + std::string {cls} + "_";
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (!name.starts_with(prefix)) {
      continue;
    }
    const auto t = read_csv_table_file(e.path());
    REQUIRE(t.has_value());
    const auto& table = *t.value_or(nullptr);
    TieOpRows rows;
    for (int c = 0; c < table.num_columns(); ++c) {
      auto& col = rows[table.field(c)->name()];
      const auto& chunked = *table.column(c);
      for (std::int64_t r = 0; r < chunked.length(); ++r) {
        const auto sc = chunked.GetScalar(r);
        col.push_back(sc.ok() && (*sc)->is_valid ? (*sc)->ToString() : "nan");
      }
    }
    return rows;
  }
  FAIL("no table " << prefix);
  return {};
}

double tie_op_at(const TieOpRows& rows,
                 const std::string& col,
                 std::string_view uid)
{
  const auto& uids = rows.at("uid");
  for (std::size_t r = 0; r < uids.size(); ++r) {
    if (uids[r] == uid) {
      return std::stod(rows.at(col).at(r));
    }
  }
  FAIL("no row uid " << uid);
  return 0.0;
}

struct TieRun
{
  TieOpRows meta;
  TieOpRows bus;
  TieOpRows line;
  TieOpRows dem;
};

TieRun run_tie_case(std::string_view mode, std::string_view tag)
{
  auto planning = gtopt::test_json::planning_from_json_strict(tie_case(mode));
  const auto dir = gtopt::test::unique_test_dir(tag);
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  REQUIRE(ac_check_refine(system_lp, SolverOptions {}).has_value());
  TieRun run {
      .meta = tie_read_op(dir, "meta"),
      .bus = {},
      .line = {},
      .dem = {},
  };
  if (run.meta.at("converged").at(0) == "1") {
    run.bus = tie_read_op(dir, "bus");
    run.line = tie_read_op(dir, "line");
    run.dem = tie_read_op(dir, "demand");
  }
  std::filesystem::remove_all(dir);
  return run;
}

/// The three tie sets of @p json: the LP's (`acpf::is_lp_tie`, with the
/// LP holding θ_a = θ_b on each), the AC check's merge set and the floor
/// network's tie flags (s_base 1 MVA, per-unit base 100 MVA, as the
/// check).
struct TieSets
{
  std::set<Uid> lp;
  std::set<Uid> merged;
  std::set<Uid> flagged;
};

TieSets tie_sets(std::string_view json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto& stage = simulation_lp.stages().front();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& block = stage.blocks().front();
  const auto& lines = system_lp.elements<LineLP>();
  const auto sol = system_lp.linear_interface().get_col_sol();
  const auto theta = [&](const SingleId& id) -> double
  {
    for (const auto& bus : system_lp.elements<BusLP>()) {
      if (std::get<Uid>(id) == bus.uid()) {
        const auto c = bus.lookup_theta_col(scenario, stage, block.uid());
        return c ? sol[*c] : 0.0;
      }
    }
    return std::nan("");
  };
  TieSets out;
  for (const auto& line : lines) {
    if (acpf::is_lp_tie(line, stage, system_lp.options())) {
      out.lp.insert(line.uid());
      CHECK(theta(line.line().bus_a)
            == doctest::Approx(theta(line.line().bus_b)));
    }
  }
  const auto net = acpf::network_from_system(
      system_lp,
      stage,
      {
          .s_base_mva = 1.0,
          .pu_base_mva = 100.0,
          .zero_impedance = acpf::ZeroImpedanceMode::merge,
      });
  for (const auto& lb : net.merged) {
    out.merged.insert(lines[lb.line].uid());
  }
  const auto kept = acpf::network_from_system(
      system_lp, stage, {.s_base_mva = 1.0, .pu_base_mva = 100.0});
  for (const auto& lb : kept.branches) {
    if (lb.tie) {
      out.flagged.insert(lines[lb.line].uid());
    }
  }
  return out;
}

/// A chain b1-b2-b3-b4-b5 with tie floor 1e-5 p.u.  @p v_line is the
/// "voltage" member of the kV lines ("" = voltage-less, per-unit).
/// p12: X = 0.05 p.u. (AC); t23: X = 0 (tie); t34: X = 5e-6 p.u. (tie:
/// below the floor at V = 1); a45: X = 5e-4 p.u. (AC: above the floor
/// in p.u., although X/S_base = 5e-6 is below it — the classification
/// reads X in p.u., not on the #968 impedance base).
std::string pu_chain(std::string_view kv_lines)
{
  return std::string {R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "dc_line_reactance_threshold": 1e-5,
      "tiny_reactance_rel_threshold": 0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "pu_ties",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"}, {"uid": 3, "name": "b3"},
      {"uid": 4, "name": "b4"}, {"uid": 5, "name": "b5"},
      {"uid": 6, "name": "b6", "voltage": 220},
      {"uid": 7, "name": "b7", "voltage": 220}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 900}
    ],
    "demand_array": [
      {"uid": 5, "name": "d5", "bus": 5, "lmax": [[100]]},
      {"uid": 7, "name": "d7", "bus": 7, "lmax": [[50]]}
    ],
    "line_array": [
      {"uid": 1, "name": "p12", "bus_a": 1, "bus_b": 2,
       "reactance": 0.05, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 2, "name": "t23", "bus_a": 2, "bus_b": 3,
       "reactance": 0, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 3, "name": "t34", "bus_a": 3, "bus_b": 4,
       "reactance": 5e-6, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 4, "name": "a45", "bus_a": 4, "bus_b": 5,
       "reactance": 5e-4, "tmax_ab": 900, "tmax_ba": 900})"}
  + std::string {kv_lines} + R"(
    ]
  }
})";
}
}  // namespace
}  // namespace ac_tie_merge_test

using namespace ac_tie_merge_test;

TEST_CASE("AC check tie merge: converges, floor does not")  // NOLINT
{
  SUBCASE("merge (default): the LP's network, tie flow from the balance")
  {
    const auto run = run_tie_case("", "ac_tie_merge");
    REQUIRE(run.meta.at("converged").at(0) == "1");
    // b2 and b3 are one bus: the same voltage [p.u., rad]
    CHECK(tie_op_at(run.bus, "vm", "2")
          == doctest::Approx(tie_op_at(run.bus, "vm", "3")));
    CHECK(tie_op_at(run.bus, "va", "2")
          == doctest::Approx(tie_op_at(run.bus, "va", "3")));
    // the tie's AC flow [MW]: what b3 draws minus what it sends to b4
    // over l34 (its a end is b3), exactly; close to the LP's flow
    const double p_tie = tie_op_at(run.line, "p_ac", "2");
    const double d3 = tie_op_at(run.dem, "p", "3");
    const double p34 = tie_op_at(run.line, "p_ac", "3");
    CHECK(p_tie == doctest::Approx(d3 + p34).epsilon(1e-9));
    CHECK(std::abs(p_tie - tie_op_at(run.line, "p_lp", "2")) < 15.0);
    CHECK(p_tie > 100.0);
    // its Q is not determined by the merge
    CHECK(std::isnan(tie_op_at(run.line, "q_ac", "2")));
  }

  SUBCASE("floor: the 1e-9 p.u. stamp does not reach the tolerance")
  {
    const auto run = run_tie_case("floor", "ac_tie_floor");
    CHECK(run.meta.at("converged").at(0) == "0");
  }
}

TEST_CASE("AC check tie merge: the LP tie set is the merge set")  // NOLINT
{
  // ties: X = 0 (t23) and |X/V²| = 0.2 / 220² ≈ 4.1e-6 below the floor
  // 1e-5 (t56; |z| = 4.1e-6 p.u. on 1 MVA, so no |z| < 1e-9 test would
  // catch it); AC: |X/V²| = 1 / 220² ≈ 2.1e-5 (l67) and the rest; DC:
  // no reactance (hvdc)
  constexpr std::string_view k_case = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "dc_line_reactance_threshold": 1e-5,
      "tiny_reactance_rel_threshold": 0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ties",
    "bus_array": [
      {"uid": 1, "name": "b1", "voltage": 220, "reference_theta": 0},
      {"uid": 2, "name": "b2", "voltage": 220},
      {"uid": 3, "name": "b3", "voltage": 220},
      {"uid": 5, "name": "b5", "voltage": 220},
      {"uid": 6, "name": "b6", "voltage": 220},
      {"uid": 7, "name": "b7", "voltage": 220}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 900}
    ],
    "demand_array": [
      {"uid": 3, "name": "d3", "bus": 3, "lmax": [[120]]},
      {"uid": 6, "name": "d6", "bus": 6, "lmax": [[80]]},
      {"uid": 7, "name": "d7", "bus": 7, "lmax": [[60]]}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
       "resistance": 2, "reactance": 20, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 2, "name": "t23", "bus_a": 2, "bus_b": 3, "voltage": 220,
       "reactance": 0, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 3, "name": "l35", "bus_a": 3, "bus_b": 5, "voltage": 220,
       "resistance": 2, "reactance": 20, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 4, "name": "t56", "bus_a": 5, "bus_b": 6, "voltage": 220,
       "reactance": 0.2, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 5, "name": "l67", "bus_a": 6, "bus_b": 7, "voltage": 220,
       "reactance": 1, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 6, "name": "l17", "bus_a": 1, "bus_b": 7, "voltage": 220,
       "resistance": 3, "reactance": 30, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 7, "name": "hvdc", "bus_a": 2, "bus_b": 7,
       "tmax_ab": 50, "tmax_ba": 50}
    ]
  }
})";
  auto planning = gtopt::test_json::planning_from_json_strict(k_case);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto& stage = simulation_lp.stages().front();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& block = stage.blocks().front();
  const auto& lines = system_lp.elements<LineLP>();
  const auto& opts = system_lp.options();

  // the LP's ties: is_lp_tie, and the LP holds θ_a = θ_b on them
  std::set<Uid> lp_ties;
  const auto sol = system_lp.linear_interface().get_col_sol();
  const auto theta = [&](const SingleId& id) -> double
  {
    for (const auto& bus : system_lp.elements<BusLP>()) {
      if (std::get<Uid>(id) == bus.uid()) {
        const auto c = bus.lookup_theta_col(scenario, stage, block.uid());
        return c ? sol[*c] : 0.0;
      }
    }
    return std::nan("");
  };
  for (const auto& line : lines) {
    if (acpf::is_lp_tie(line, stage, opts)) {
      lp_ties.insert(line.uid());
      CHECK(theta(line.line().bus_a)
            == doctest::Approx(theta(line.line().bus_b)));
    }
  }
  CHECK(lp_ties == std::set<Uid> {Uid {2}, Uid {4}});

  // the AC check's merge (s_base 1 MVA, as the check) joins exactly them
  const auto net = acpf::network_from_system(
      system_lp,
      stage,
      {
          .s_base_mva = 1.0,
          .pu_base_mva = 100.0,
          .zero_impedance = acpf::ZeroImpedanceMode::merge,
      });
  std::set<Uid> merged;
  for (const auto& lb : net.merged) {
    merged.insert(lines[lb.line].uid());
  }
  CHECK(merged == lp_ties);
  for (const auto& lb : net.branches) {
    CHECK_FALSE(lb.tie);
  }
  // b2 = b3 and b5 = b6 (index order of the bus array)
  CHECK(net.bus_map == std::vector<int> {0, 1, 1, 3, 3, 5});

  // the floor network keeps them, flagged as ties
  const auto kept = acpf::network_from_system(
      system_lp, stage, {.s_base_mva = 1.0, .pu_base_mva = 100.0});
  std::set<Uid> flagged;
  for (const auto& lb : kept.branches) {
    if (lb.tie) {
      flagged.insert(lines[lb.line].uid());
    }
  }
  CHECK(flagged == lp_ties);
  CHECK(kept.merged.empty());

  SUBCASE("voltage-less per-unit lines ")
  {
    // b6 / b7 stay isolated islands without lines here: only the chain
    const auto sets = tie_sets(pu_chain(""));
    CHECK(sets.lp == std::set<Uid> {Uid {2}, Uid {3}});
    CHECK(sets.merged == sets.lp);
    CHECK(sets.flagged == sets.lp);
  }
  SUBCASE("kV lines next to voltage-less per-unit lines")
  {
    // k56 / k67 at 220 kV: X = 0.2 Ω → X/V² ≈ 4.1e-6 (tie); X = 20 Ω
    // (AC).  The p.u. chain keeps its own classification.
    const auto sets = tie_sets(pu_chain(R"(,
      {"uid": 5, "name": "k56", "bus_a": 5, "bus_b": 6, "voltage": 220,
       "reactance": 0.2, "tmax_ab": 900, "tmax_ba": 900},
      {"uid": 6, "name": "k67", "bus_a": 6, "bus_b": 7, "voltage": 220,
       "reactance": 20, "tmax_ab": 900, "tmax_ba": 900})"));
    CHECK(sets.lp == std::set<Uid> {Uid {2}, Uid {3}, Uid {5}});
    CHECK(sets.merged == sets.lp);
    CHECK(sets.flagged == sets.lp);
  }
}

TEST_CASE("acpf merged_tie_flows: tree sums, a loop tie carries 0")  // NOLINT
{
  // buses 0 = 1 = 2 merged (root 0) by ties 0-1, 1-2 and a loop tie 2-0;
  // bus 3 alone
  const std::vector<int> bus_map {0, 0, 0, 3};
  const std::vector<acpf::LineBranch> ties {
      {.line = 0, .orig_from = 0, .orig_to = 1},
      {.line = 1, .orig_from = 2, .orig_to = 1},
      {.line = 2, .orig_from = 2, .orig_to = 0},
  };
  // what each bus sends into the ties [MW]: 1 sends 30, 2 sends 20,
  // 0 takes the 50
  const std::vector<double> net_out {-50.0, 30.0, 20.0, 0.0};
  std::vector<char> loop;
  const auto f = acpf::merged_tie_flows(bus_map, ties, net_out, &loop);
  REQUIRE(f.size() == 3);
  // the BFS from 0 takes 0-1 and 2-0 into the tree; 2-1 closes the loop
  CHECK(loop == std::vector<char> {0, 1, 0});
  CHECK(f[0] == doctest::Approx(-30.0));  // 0 → 1: 1 sends 30 to 0
  CHECK(f[1] == doctest::Approx(0.0));
  CHECK(f[2] == doctest::Approx(20.0));  // 2 → 0
}

TEST_CASE("ac_check_tie_mode: parse, default merge")  // NOLINT
{
  ModelOptions mo;
  CHECK(AcCheckConfig::from(mo).tie_mode == acpf::ZeroImpedanceMode::merge);
  mo.ac_check_tie_mode = "floor";
  CHECK(AcCheckConfig::from(mo).tie_mode == acpf::ZeroImpedanceMode::floor);
  mo.ac_check_tie_mode = "open";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(mo), std::invalid_argument);
  mo.ac_check_tie_mode = "nonsense";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(mo), std::invalid_argument);
  CHECK(acpf::parse_zero_impedance_mode("merge")
        == acpf::ZeroImpedanceMode::merge);
  CHECK_FALSE(acpf::parse_zero_impedance_mode("x").has_value());
  ModelOptions merged;
  ModelOptions src;
  src.ac_check_tie_mode = "floor";
  merged.merge(src);
  CHECK(merged.ac_check_tie_mode.value_or("") == "floor");
}
