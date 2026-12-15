// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_operating_point.cpp
 * @brief     `ac_check_emit_operating_points`: the AC operating point of
 *            every checked block, the hand-off to gtopt-stability
 * (P0-4; round-trip test T1, gtopt side)
 *
 * Three 220 kV buses in a ring (the AC check fixture): b1 reference with
 * g1 at vset 1.02, b2 load 150 / 100 MW with qload 60 / 40 MVAr, b3 g2
 * fixed at 50 MW, vset 1.0, Q in ±80 MVAr, a 20 MVAr bank at b2.  The
 * emitted point, put back on the network of `network_from_system`,
 * must solve to the emitted voltages (|ΔV| < 1e-8 p.u.) with the slack
 * at the emitted P / Q of its unit.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_network.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ac_operating_point_test
{
namespace
{

constexpr std::string_view k_op_case = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ac_check": "report", "ac_check_blocks": "all",
      "ac_check_emit_operating_points": true, "f_base": 50.0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "op",
    "bus_array": [
      {"uid": 1, "name": "b1", "voltage": 220, "reference_theta": 0},
      {"uid": 2, "name": "b2", "voltage": 220, "vmin_pu": 0.9},
      {"uid": 3, "name": "b3", "voltage": 220}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500,
       "vset": 1.02},
      {"uid": 2, "name": "g2", "bus": 3, "gcost": 20, "vset": 1.0,
       "pmin": 50, "pmax": 50, "qmin": -80, "qmax": 80}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": 2, "lmax": [[150, 100]],
       "qload": [[60, 40]]}
    ],
    "capacitor_array": [
      {"uid": 7, "name": "c7", "bus": 2, "capacity": 20}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
       "resistance": 5, "reactance": 40, "shunt_q": 20,
       "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "voltage": 220,
       "resistance": 5, "reactance": 40, "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, "voltage": 220,
       "resistance": 8, "reactance": 60, "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 4, "name": "hvdc13", "bus_a": 1, "bus_b": 3,
       "tmax_ab": 20, "tmax_ba": 20}
    ]
  }
})";

/// The rows of one `ac_check_op_<cls>_*` table: column name → per-row
/// text.
using OpRows = std::map<std::string, std::vector<std::string>>;

OpRows read_op(const std::filesystem::path& dir, std::string_view cls)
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
    OpRows rows;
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

double op_num(const OpRows& rows, const std::string& col, std::size_t r)
{
  return std::stod(rows.at(col).at(r));
}

}  // namespace
}  // namespace ac_operating_point_test

using namespace ac_operating_point_test;

TEST_CASE("AC operating point: emitted and re-solved (T1)")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(k_op_case);
  const auto dir = gtopt::test::unique_test_dir("ac_op");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());

  const auto meta = read_op(dir, "meta");
  const auto bus = read_op(dir, "bus");
  const auto gen = read_op(dir, "generator");
  const auto dem = read_op(dir, "demand");
  const auto line = read_op(dir, "line");
  const auto cap = read_op(dir, "capacitor");
  const auto dcl = read_op(dir, "dclink");
  // the DC link: one row per block, its two end injections [MW]
  REQUIRE(dcl.at("uid").size() == 2);
  CHECK(dcl.at("uid")[0] == "4");
  CHECK(dcl.at("bus_a")[0] == "1");
  CHECK(dcl.at("bus_b")[0] == "3");

  // one meta row per block, both converged, the stage's network hash,
  // and the nominal frequency carried for gtopt-stability
  REQUIRE(meta.at("block").size() == 2);
  const auto& stage = simulation_lp.stages().front();
  const auto fp = acpf::network_fingerprint(system_lp, stage, 100.0);
  for (std::size_t r = 0; r < 2; ++r) {
    CHECK(meta.at("converged")[r] == "1");
    CHECK(meta.at("network")[r] == "sha256:" + fp.sha256);
    CHECK(op_num(meta, "f_base", r) == doctest::Approx(50.0));
  }
  CHECK(bus.at("uid").size() == 6);  // 3 buses × 2 blocks
  CHECK(gen.at("uid").size() == 4);
  CHECK(dem.at("uid").size() == 2);
  CHECK(line.at("uid").size() == 6);
  // LP and AC flows of every branch [MW]: close on a lightly loaded ring
  for (std::size_t r = 0; r < 6; ++r) {
    CAPTURE(r);
    CHECK(std::isfinite(op_num(line, "p_lp", r)));
    CHECK(std::abs(op_num(line, "p_ac", r) - op_num(line, "p_lp", r)) < 15.0);
  }
  CHECK(cap.at("uid").size() == 2);
  CHECK(cap.at("steps")[0] == "1");
  CHECK(op_num(cap, "q", 0) == doctest::Approx(20.0));

  // T1 (gtopt side): the emitted point on the shared network
  const auto net0 = acpf::network_from_system(
      system_lp, stage, {.s_base_mva = 1.0, .pu_base_mva = 100.0});
  for (int blk = 1; blk <= 2; ++blk) {
    CAPTURE(blk);
    acpf::Network net;
    net.s_load.assign(3, acpf::Complex {});
    net.b_shunt.assign(3, 0.0);
    net.v_set.assign(3, std::nan(""));
    std::vector<double> vm(3, 0.0);
    std::vector<double> va(3, 0.0);
    int slack = -1;
    for (std::size_t r = 0; r < bus.at("uid").size(); ++r) {
      if (std::stoi(bus.at("block")[r]) != blk) {
        continue;
      }
      const auto i = static_cast<std::size_t>(std::stoi(bus.at("uid")[r]) - 1);
      vm[i] = op_num(bus, "vm", r);
      va[i] = op_num(bus, "va", r);
      net.b_shunt[i] = op_num(bus, "b_shunt", r);
      if (bus.at("slack")[r] == "1") {
        slack = static_cast<int>(i);
      }
    }
    REQUIRE(slack == 0);
    net.slack = slack;
    net.v_slack = vm[0];
    for (std::size_t r = 0; r < dem.at("uid").size(); ++r) {
      if (std::stoi(dem.at("block")[r]) == blk) {
        net.s_load[1] +=
            acpf::Complex {op_num(dem, "p", r), op_num(dem, "q", r)};
      }
    }
    double p_slack = 0.0;
    double q_slack = 0.0;
    double p_dc_slack = 0.0;  // the DC link's injection at the slack bus
    for (std::size_t r = 0; r < gen.at("uid").size(); ++r) {
      if (std::stoi(gen.at("block")[r]) != blk) {
        continue;
      }
      CHECK(gen.at("status")[r] == "1");
      const int uid = std::stoi(gen.at("uid")[r]);
      if (uid == 1) {
        p_slack = op_num(gen, "p", r);
        q_slack = op_num(gen, "q", r);
        continue;
      }
      // g2: PV at its vset, P as emitted
      CHECK(op_num(gen, "p", r) == doctest::Approx(50.0));
      CHECK(std::abs(op_num(gen, "q", r)) <= 80.0 + 1e-6);
      net.s_load[2] -= acpf::Complex {op_num(gen, "p", r), 0.0};
      net.v_set[2] = op_num(gen, "vset", r);
    }
    for (std::size_t r = 0; r < dcl.at("uid").size(); ++r) {
      if (std::stoi(dcl.at("block")[r]) == blk) {
        net.s_load[0] -= acpf::Complex {op_num(dcl, "p_a", r), 0.0};
        p_dc_slack += op_num(dcl, "p_a", r);
        net.s_load[2] -= acpf::Complex {op_num(dcl, "p_b", r), 0.0};
      }
    }
    for (const auto& lb : net0.branches) {
      net.branches.push_back(lb.br);
    }
    const auto res = acpf::solve(net,
                                 {
                                     .method = acpf::Method::newton,
                                     .tolerance = 1e-12,
                                 });
    REQUIRE(res.converged);
    for (std::size_t i = 0; i < 3; ++i) {
      CAPTURE(i);
      CHECK(std::abs(std::abs(res.v[i]) - vm[i]) < 1e-8);
      CHECK(std::abs(std::arg(res.v[i]) - va[i]) < 1e-8);
    }
    // the slack's P and Q are the emitted g1 values [MW / MVAr]
    CHECK(res.s_bus[0].real()
          == doctest::Approx(p_slack + p_dc_slack).epsilon(1e-6));
    CHECK(res.s_bus[0].imag() == doctest::Approx(q_slack).epsilon(1e-6));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "AC operating point: a controllable PST exports its solved angle")
{
  // gtopt-stability builds its network from these rows: a controllable
  // PST must carry the block's solved angle α, never the stage
  // template's 0 (`acpf::line_branch` leaves α to the caller).
  std::string text {k_op_case};
  const std::string l12_rating = R"("tmax_ab": 300, "tmax_ba": 300},
      {"uid": 2)";
  const auto pos = text.find(l12_rating);
  REQUIRE(pos != std::string::npos);
  text.replace(pos,
               l12_rating.size(),
               R"("tmax_ab": 60, "tmax_ba": 60, "phase_shift_mode":
       "controllable", "phase_shift_min_deg": -10,
       "phase_shift_max_deg": 10, "phase_shift_cost": 0.01},
      {"uid": 2)");
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const auto dir = gtopt::test::unique_test_dir("ac_op_pst");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());

  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto sol = system_lp.linear_interface().get_col_sol();
  std::map<int, double> alpha;  // block uid -> solved α [deg]
  for (const auto& l : system_lp.elements<LineLP>()) {
    if (l.uid() != Uid {1}) {
      continue;
    }
    REQUIRE(l.is_controllable_pst());
    for (const auto& [bu, col] : l.phase_shift_cols_at(scenario, stage)) {
      alpha[static_cast<int>(bu)] = sol[col];
    }
  }
  REQUIRE(alpha.size() == 2);

  const auto line = read_op(dir, "line");
  int seen = 0;
  for (std::size_t r = 0; r < line.at("uid").size(); ++r) {
    if (line.at("uid")[r] != "1") {
      CHECK(op_num(line, "shift_deg", r) == doctest::Approx(0.0));
      continue;
    }
    const int blk = std::stoi(line.at("block")[r]);
    CAPTURE(blk);
    const double a = alpha.at(blk);
    CHECK(op_num(line, "shift_deg", r) == doctest::Approx(a).epsilon(1e-9));
    // the AC flow of the PST follows its LP flow (the shift was used)
    CHECK(std::abs(op_num(line, "p_ac", r) - op_num(line, "p_lp", r)) < 5.0);
    ++seen;
  }
  CHECK(seen == 2);
  // at least one block needs a non-zero angle to hold the 60 MW cap
  CHECK(std::ranges::any_of(
      alpha, [](const auto& kv) { return std::abs(kv.second) > 0.1; }));
}

TEST_CASE("AC operating point: off by default")  // NOLINT
{
  ModelOptions mo;
  CHECK_FALSE(AcCheckConfig::from(mo).emit_operating_points);
  mo.ac_check_emit_operating_points = true;
  CHECK(AcCheckConfig::from(mo).emit_operating_points);
  ModelOptions merged;
  merged.merge(mo);
  CHECK(merged.ac_check_emit_operating_points.value_or(false));
}

TEST_CASE("AC operating point: f_base default, parse and merge")  // NOLINT
{
  ModelOptions mo;
  // unset: the config carries 0 (not fixed) and the meta emits NaN
  CHECK(AcCheckConfig::from(mo).f_base == 0.0);
  mo.f_base = 50.0;
  CHECK(AcCheckConfig::from(mo).f_base == doctest::Approx(50.0));
  ModelOptions merged;
  merged.merge(mo);
  REQUIRE(merged.f_base.has_value());
  CHECK(merged.f_base.value_or(-1.0) == doctest::Approx(50.0));
  // a negative frequency is rejected
  mo.f_base = -1.0;
  CHECK_THROWS_AS(static_cast<void>(AcCheckConfig::from(mo)),
                  std::invalid_argument);
}

TEST_CASE("AC operating point: f_base is NaN in the meta when unset")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(k_op_case);
  const auto pos = std::string {k_op_case}.find("\"f_base\": 50.0");
  REQUIRE(pos != std::string::npos);
  auto text = std::string {k_op_case};
  text.replace(pos, std::string {"\"f_base\": 50.0"}.size(), "\"f_base\": 0");
  planning = gtopt::test_json::planning_from_json_strict(text);
  const auto dir = gtopt::test::unique_test_dir("ac_op_nofbase");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());
  const auto meta = read_op(dir, "meta");
  REQUIRE(meta.at("block").size() == 2);
  for (std::size_t r = 0; r < 2; ++r) {
    CHECK(meta.at("f_base")[r] == "nan");
  }
}

TEST_CASE(  // NOLINT
    "AC operating point: a controllable PST is never exported at the "
    "template angle silently")
{
  const std::array<double, 2> block_shift {0.1, -0.2};
  // the block's angle wins, PST or not
  CHECK(ac_branch_shift_rad(block_shift, 1, 0.0, /*controllable=*/true)
            .value_or(9.0)
        == doctest::Approx(-0.2));
  CHECK(ac_branch_shift_rad(block_shift, 0, 0.5, /*controllable=*/false)
            .value_or(9.0)
        == doctest::Approx(0.1));
  // a fixed PST past the block's angles keeps its fixed angle
  CHECK(ac_branch_shift_rad(block_shift, 2, 0.5, /*controllable=*/false)
            .value_or(9.0)
        == doctest::Approx(0.5));
  CHECK(ac_branch_shift_rad({}, 0, 0.0, /*controllable=*/false).value_or(9.0)
        == doctest::Approx(0.0));
  // a controllable PST without a block angle has no exportable angle:
  // the caller warns (line + block) instead of writing the template's 0
  CHECK_FALSE(ac_branch_shift_rad(block_shift, 2, 0.0, /*controllable=*/true)
                  .has_value());
  CHECK_FALSE(
      ac_branch_shift_rad({}, 0, 0.0, /*controllable=*/true).has_value());
  static_assert(
      !ac_branch_shift_rad({}, 0, 0.0, /*controllable=*/true).has_value());
}
