// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_initial_carry.cpp
 * @brief     Min up / down time carried in from before the horizon
 *            (`Commitment.initial_hours`, `LineCommitment.initial_hours`)
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A unit online for `initial_hours` < `min_up_time` at t = 0 stays ON
 * (u = 1) over the first `min_up_time − initial_hours` hours; an offline
 * unit with `initial_hours` < `min_down_time` stays OFF (u = 0) over the
 * first `min_down_time − initial_hours` hours.  Hours count the real
 * period durations; a period that starts inside the window is fixed
 * whole.  Explicit data contradicting the window (fixed_status,
 * must_run, Generator.pmin, zero pmax, a first-block ramp from
 * initial_power) cuts it at that period with a warning — never an
 * infeasible LP.  `initial_hours` unset → no carry-over.
 */

#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_commitment.hpp>
#include <gtopt/line_commitment_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "log_capture.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace initial_carry_test
{
namespace
{

/// One-bus case: g1 (the committed unit, fields @p g1) and g2 (always
/// available, 10 $/MWh, 1000 MW), demand @p load in every block.
struct CarryCase
{
  std::vector<double> dur {1.0, 1.0, 1.0, 1.0};
  /// Blocks per stage; empty = one stage holding every block.
  std::vector<std::size_t> stages {};
  /// `Block.commitment_cell` per block (0 = unset).
  std::vector<int> cells {};
  double load {50.0};
  std::string g1 {R"("gcost": 50, "capacity": 100)"};
  /// commitment_array body.
  std::string uc {};
  /// extra model_options members (leading comma).
  std::string model_extra {};
};

[[nodiscard]] std::string carry_json(const CarryCase& c)
{
  // One expression: g++-15 -O2 warns (free-nonheap-object) on a push_back
  // into the copy.
  const auto sizes =
      c.stages.empty() ? std::vector<std::size_t> {c.dur.size()} : c.stages;
  std::string blocks;
  for (std::size_t i = 0; i < c.dur.size(); ++i) {
    const int cell = i < c.cells.size() ? c.cells[i] : 0;
    blocks +=
        std::format(R"({}{{"uid": {}, "duration": {:.17g}{}}})",
                    i == 0 ? "" : ", ",
                    i + 1,
                    c.dur[i],
                    cell > 0 ? std::format(R"(, "commitment_cell": {})", cell)
                             : std::string {});
  }
  std::string stages;
  std::size_t first = 0;
  for (std::size_t s = 0; s < sizes.size(); ++s) {
    stages += std::format(
        R"({}{{"uid": {}, "first_block": {}, "count_block": {},
            "chronological": true}})",
        s == 0 ? "" : ", ",
        s + 1,
        first,
        sizes[s]);
    first += sizes[s];
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1{}}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "uc_initial_carry",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "capacity": {}}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", {}}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 10,
        "capacity": 1000}}],
    "commitment_array": [{}]}}
}})",
      c.model_extra,
      blocks,
      stages,
      c.load,
      c.g1,
      c.uc);
}

/// Status column bounds and solution, per block of the horizon.
struct CarryResult
{
  std::vector<double> lowb;
  std::vector<double> uppb;
  std::vector<double> u;
  double obj {};
};

/// Status columns of commitment @p uc_name per block of the horizon.
[[nodiscard]] std::vector<std::size_t> carry_status_cols(
    SystemLP& sys, std::string_view uc_name)
{
  const CommitmentLP* uc = nullptr;
  for (const auto& e : sys.elements<CommitmentLP>()) {
    if (e.commitment().name == uc_name) {
      uc = &e;
    }
  }
  REQUIRE(uc != nullptr);
  const auto& scen = sys.scene().scenarios().front();
  std::vector<std::size_t> cols;
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& block : stage.blocks()) {
      const auto col = uc->lookup_status_col(scen, stage, block.uid());
      REQUIRE(col.has_value());
      cols.push_back(
          static_cast<std::size_t>(value_of(col.value_or(ColIndex {}))));
    }
  }
  return cols;
}

/// The bounds are read as built, before the solve (the post-MIP dual
/// pass fixes every integer column at its value).
[[nodiscard]] CarryResult run_carry(const std::string& json,
                                    std::string_view uc_name = "g1_uc")
{
  Planning base;
  base.merge(parse_planning_json(json));
  PlanningLP plp(std::move(base));
  CarryResult out;
  {
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto low = li.get_col_low();
    const auto upp = li.get_col_upp();
    for (const auto i : carry_status_cols(sys, uc_name)) {
      out.lowb.push_back(low[i]);
      out.uppb.push_back(upp[i]);
    }
  }
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  out.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  for (const auto i : carry_status_cols(sys, uc_name)) {
    out.u.push_back(sol[i]);
  }
  return out;
}

/// Expensive g1 (50 $/MWh vs g2 10 $/MWh) with a 20 MW committed floor:
/// left free it is never committed.
[[nodiscard]] std::string on_unit(std::string_view fields)
{
  return std::format(
      R"({{"uid": 1, "name": "g1_uc", "generator": 1, "pmin": 20, {}}})",
      fields);
}

/// Cheap g1 (1 $/MWh): left free it is committed in every block.
constexpr std::string_view kCheapG1 = R"("gcost": 1, "capacity": 100)";

}  // namespace
}  // namespace initial_carry_test

using namespace initial_carry_test;

TEST_CASE("Commitment::initial_carry_hours")  // NOLINT
{
  Commitment c;
  c.min_up_time = 4.0;
  c.min_down_time = 3.0;
  CHECK(c.initial_carry_hours() == doctest::Approx(0.0));  // unset hours

  c.initial_status = 1.0;
  c.initial_hours = 1.5;
  CHECK(c.initial_carry_hours() == doctest::Approx(2.5));
  c.initial_hours = 6.0;  // min up already served
  CHECK(c.initial_carry_hours() == doctest::Approx(0.0));

  c.initial_status = 0.0;
  c.initial_hours = 1.0;
  CHECK(c.initial_carry_hours() == doctest::Approx(2.0));
  c.initial_hours = -1.0;  // former signed convention: magnitude
  CHECK(c.initial_carry_hours() == doctest::Approx(2.0));

  c.min_down_time.reset();
  CHECK(c.initial_carry_hours() == doctest::Approx(0.0));

  c.min_down_time = 3.0;
  c.cycle = "stage";  // cyclic: no initial state
  CHECK(c.initial_carry_hours() == doctest::Approx(0.0));

  LineCommitment lc;
  lc.min_up_time = 2.0;
  lc.initial_hours = 0.5;
  CHECK(lc.initial_carry_hours() == doctest::Approx(0.0));  // no status
  lc.initial_status = 1.0;
  CHECK(lc.initial_carry_hours() == doctest::Approx(1.5));
}

TEST_CASE("Initial min up: an online unit stays on (1 h blocks)")  // NOLINT
{
  const auto r = run_carry(carry_json({
      .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                       "initial_hours": 1)"),
  }));
  // 3 h left: blocks 1-3 pinned on, block 4 free (and off: expensive).
  CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 0.0});
  CHECK(r.uppb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
  CHECK(r.u[0] == doctest::Approx(1.0));
  CHECK(r.u[2] == doctest::Approx(1.0));
  CHECK(r.u[3] == doctest::Approx(0.0));
  // 3 blocks × (20 MW × 50 + 30 MW × 10) + 50 MW × 10 = 4400 USD
  CHECK(r.obj == doctest::Approx(4400.0));
}

TEST_CASE("Initial min up: no carry-over without initial_hours")  // NOLINT
{
  const auto r = run_carry(carry_json({
      .uc = on_unit(R"("min_up_time": 4, "initial_status": 1)"),
  }));
  CHECK(r.lowb == std::vector<double> {0.0, 0.0, 0.0, 0.0});
  CHECK(r.u[0] == doctest::Approx(0.0));
  CHECK(r.obj == doctest::Approx(2000.0));  // 4 × 50 MW × 10 USD/MWh
}

TEST_CASE("Initial min up: min up already served")  // NOLINT
{
  const auto r = run_carry(carry_json({
      .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                       "initial_hours": 5)"),
  }));
  CHECK(r.lowb == std::vector<double> {0.0, 0.0, 0.0, 0.0});
}

TEST_CASE("Initial min up: real block durations, partial block")  // NOLINT
{
  // Blocks of 0.5 / 2 / 1 / 3 h start at 0, 0.5, 2.5, 3.5 h.
  SUBCASE("window 2.5 h: the block starting at 2.5 h is outside")
  {
    const auto r = run_carry(carry_json({
        .dur = {0.5, 2.0, 1.0, 3.0},
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1.5)"),
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 0.0, 0.0});
  }
  SUBCASE("window 2.6 h: the block partly inside counts as inside")
  {
    const auto r = run_carry(carry_json({
        .dur = {0.5, 2.0, 1.0, 3.0},
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1.4)"),
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 0.0});
  }
}

TEST_CASE("Initial min down: an offline unit stays off")  // NOLINT
{
  const auto r = run_carry(carry_json({
      .g1 = std::string {kCheapG1},
      .uc = R"({"uid": 1, "name": "g1_uc", "generator": 1,
                "min_down_time": 3, "initial_status": 0,
                "initial_hours": 1})",
  }));
  // 2 h left: blocks 1-2 pinned off, then the cheap unit starts.
  CHECK(r.uppb == std::vector<double> {0.0, 0.0, 1.0, 1.0});
  CHECK(r.lowb == std::vector<double> {0.0, 0.0, 0.0, 0.0});
  CHECK(r.u[0] == doctest::Approx(0.0));
  CHECK(r.u[1] == doctest::Approx(0.0));
  CHECK(r.u[2] == doctest::Approx(1.0));
  // 2 × 50 MW × 10 + 2 × 50 MW × 1 = 1100 USD
  CHECK(r.obj == doctest::Approx(1100.0));
}

TEST_CASE("Initial carry-over continues into the next linked stage")  // NOLINT
{
  // Two stages of 2 × 1 h; 3 h left: stage 1 whole + first block of 2.
  const auto r = run_carry(carry_json({
      .stages = {2, 2},
      .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                       "initial_hours": 1)"),
  }));
  CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 0.0});
}

TEST_CASE("Initial carry-over on commitment periods and cells")  // NOLINT
{
  SUBCASE("Block.commitment_cell: a cell starting inside is fixed whole")
  {
    // cells [0, 2) [2, 4) [4, 6) h; 3 h left → cells 1 and 2 pinned.
    const auto r = run_carry(carry_json({
        .dur = {1.0, 1.0, 1.0, 1.0, 1.0, 1.0},
        .cells = {1, 1, 2, 2, 3, 3},
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1)"),
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 1.0, 0.0, 0.0});
  }
  SUBCASE("commitment_period: 2 h periods")
  {
    const auto r = run_carry(carry_json({
        .dur = {1.0, 1.0, 1.0, 1.0, 1.0, 1.0},
        .uc = on_unit(R"("min_up_time": 3, "initial_status": 1,
                         "initial_hours": 1, "commitment_period": 2)"),
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 0.0, 0.0, 0.0, 0.0});
  }
}

TEST_CASE("Initial carry-over on a configuration commitment")  // NOLINT
{
  // Two fuel variants of one unit share the configuration status y;
  // the carry-over pins y, the members follow it.
  const std::string json = std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 3,
                     "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "cfg_carry",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "capacity": 80}}],
    "generator_array": [
      {{"uid": 1, "name": "A_DIE", "bus": 1, "gcost": 100, "capacity": 100}},
      {{"uid": 2, "name": "A_GNL", "bus": 1, "gcost": 90, "capacity": 100}},
      {{"uid": 3, "name": "P", "bus": 1, "gcost": 10, "capacity": 500}}],
    "commitment_array": [{}]}}
}})",
      R"({"uid": 10, "name": "A", "min_up_time": 3, "initial_status": 1,
          "initial_hours": 1,
          "members": [{"generator": "A_DIE", "pmin": 40},
                      {"generator": "A_GNL", "pmin": 60}]})");
  const auto r = run_carry(json, "A");
  CHECK(r.lowb == std::vector<double> {1.0, 1.0, 0.0});
  CHECK(r.u[0] == doctest::Approx(1.0));
  CHECK(r.u[1] == doctest::Approx(1.0));
  CHECK(r.u[2] == doctest::Approx(0.0));
  // 2 h at the cheaper committed floor (DIE 40 MW × 100 + P 40 MW × 10,
  // vs GNL 60 MW × 90 + P 20 MW × 10), then P alone: 80 MW × 10 USD/MWh
  CHECK(r.obj
        == doctest::Approx((2.0 * ((40.0 * 100.0) + (40.0 * 10.0))) + 800.0));
}

TEST_CASE("Initial carry-over conflicts: explicit data wins")  // NOLINT
{
  SUBCASE("ON window vs fixed_status 0")
  {
    const test::LogCapture logs;
    const auto r = run_carry(carry_json({
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1,
                         "fixed_status": [[-1, 0, -1, -1]])"),
    }));
    // block 1 pinned, block 2 off by data, the rest of the window cut
    CHECK(r.lowb == std::vector<double> {1.0, 0.0, 0.0, 0.0});
    CHECK(r.uppb == std::vector<double> {1.0, 0.0, 1.0, 1.0});
    CHECK(logs.contains("Commitment 'g1_uc'"));
    CHECK(logs.contains("carry-over window is cut at stage 1 blocks 2..3"));
    CHECK(logs.contains("fixed_status = 0"));
  }
  SUBCASE("ON window vs zero pmax (unit unavailable)")
  {
    const test::LogCapture logs;
    const auto r = run_carry(carry_json({
        .g1 = R"("gcost": 50, "capacity": 100, "pmax": [[100, 100, 0, 100]])",
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1)"),
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 0.0, 0.0});
    CHECK(logs.contains("carry-over window is cut at stage 1 blocks 3..3"));
    CHECK(logs.contains("block 3"));
  }
  SUBCASE("ON window vs a first-block ramp from initial_power")
  {
    const test::LogCapture logs;
    // p[0] ≤ initial_power 0 + ramp_up 10 < pmin 20: the unit cannot be
    // on in block 1 — the window is cut, the LP stays feasible.
    const auto r = run_carry(carry_json({
        .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                         "initial_hours": 1, "ramp_up": 10,
                         "initial_power": 0)"),
    }));
    CHECK(r.lowb == std::vector<double> {0.0, 0.0, 0.0, 0.0});
    CHECK(logs.contains("cannot reach the pmin"));
  }
  SUBCASE("OFF window vs must_run")
  {
    const test::LogCapture logs;
    const auto r = run_carry(carry_json({
        .g1 = std::string {kCheapG1},
        .uc = R"({"uid": 1, "name": "g1_uc", "generator": 1,
                  "min_down_time": 3, "initial_status": 0,
                  "initial_hours": 1, "must_run": true})",
    }));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
    CHECK(r.uppb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
    CHECK(logs.contains("must_run"));
    CHECK(logs.contains("carry-over window is cut at stage 1 blocks 1..2"));
  }
  SUBCASE("OFF window vs fixed_status 1 later in the window")
  {
    const test::LogCapture logs;
    const auto r = run_carry(carry_json({
        .g1 = std::string {kCheapG1},
        .uc = R"({"uid": 1, "name": "g1_uc", "generator": 1,
                  "min_down_time": 4, "initial_status": 0,
                  "initial_hours": 1,
                  "fixed_status": [[-1, 1, -1, -1]]})",
    }));
    CHECK(r.uppb == std::vector<double> {0.0, 1.0, 1.0, 1.0});
    CHECK(logs.contains("blocks 2..3"));
  }
  SUBCASE("OFF window vs Generator.pmin > 0")
  {
    const test::LogCapture logs;
    const auto r = run_carry(carry_json({
        .g1 = R"("gcost": 1, "capacity": 100, "pmin": 10)",
        .uc = R"({"uid": 1, "name": "g1_uc", "generator": 1,
                  "min_down_time": 3, "initial_status": 0,
                  "initial_hours": 1})",
    }));
    CHECK(r.uppb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
    CHECK(logs.contains("Generator.pmin > 0"));
  }
}

namespace initial_carry_test
{
namespace
{
/// Two buses joined by l1_2 with a LineCommitment (start cost 1 USD so
/// the u/v/w rows exist); a cheap g1 at b1, an expensive g2 at b2.
[[nodiscard]] std::string line_json(std::string_view lc_fields)
{
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
    "model_options": {{"use_single_bus": false, "use_kirchhoff": false,
                      "demand_fail_cost": 10000, "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 4,
                     "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "lc_carry",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1, "capacity": 500}},
      {{"uid": 2, "name": "g2", "bus": "b2", "gcost": 50, "capacity": 500}}],
    "demand_array": [{{"uid": 1, "name": "d2", "bus": "b2",
                      "capacity": 100}}],
    "line_array": [{{"uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2",
                    "tmax_ab": 200, "tmax_ba": 200}}],
    "line_commitment_array": [{{"uid": 1, "name": "l1_2_ots", "line": "l1_2",
                               "startup_cost": 1, {}}}]}}
}})",
      lc_fields);
}

struct LineCarry
{
  std::vector<double> lowb;
  std::vector<double> uppb;
};

[[nodiscard]] LineCarry run_line(const std::string& json)
{
  Planning base;
  base.merge(parse_planning_json(json));
  PlanningLP plp(std::move(base));
  LineCarry out;
  {
    // bounds as built (the post-MIP dual pass fixes the integers)
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& lc = sys.elements<LineCommitmentLP>().front();
    const auto& scen = sys.scene().scenarios().front();
    const auto low = li.get_col_low();
    const auto upp = li.get_col_upp();
    for (const auto& stage : sys.phase().stages()) {
      for (const auto& block : stage.blocks()) {
        const auto col = lc.lookup_status_col(scen, stage, block.uid());
        REQUIRE(col.has_value());
        const auto i =
            static_cast<std::size_t>(value_of(col.value_or(ColIndex {})));
        out.lowb.push_back(low[i]);
        out.uppb.push_back(upp[i]);
      }
    }
  }
  REQUIRE(plp.resolve().has_value());
  return out;
}
}  // namespace
}  // namespace initial_carry_test

TEST_CASE("LineCommitment initial carry-over")  // NOLINT
{
  SUBCASE("open breaker stays open over the min down window")
  {
    const auto r = run_line(line_json(
        R"("min_down_time": 3, "initial_status": 0, "initial_hours": 1)"));
    CHECK(r.uppb == std::vector<double> {0.0, 0.0, 1.0, 1.0});
  }
  SUBCASE("closed breaker stays closed over the min up window")
  {
    const auto r = run_line(line_json(
        R"("min_up_time": 2.5, "initial_status": 1, "initial_hours": 0)"));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 0.0});
  }
  SUBCASE("no carry-over without initial_hours")
  {
    const auto r =
        run_line(line_json(R"("min_down_time": 3, "initial_status": 0)"));
    CHECK(r.uppb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
  }
  SUBCASE("must_run wins over an open window (warned)")
  {
    const test::LogCapture logs;
    const auto r = run_line(line_json(
        R"("min_down_time": 3, "initial_status": 0, "initial_hours": 1,
           "must_run": true)"));
    CHECK(r.lowb == std::vector<double> {1.0, 1.0, 1.0, 1.0});
    CHECK(logs.contains("LineCommitment 'l1_2_ots'"));
    CHECK(logs.contains("carry-over window is cut at stage 1 block 1"));
  }
}

TEST_CASE("gtopt_main: initial min up carry-over end to end")  // NOLINT
{
  const auto dir = test::unique_test_dir("uc_initial_carry");
  const auto out = dir / "out";
  auto json = carry_json({
      .uc = on_unit(R"("min_up_time": 4, "initial_status": 1,
                       "initial_hours": 1)"),
  });
  // input / output directories for the standalone run
  const std::string marker = R"("options": {)";
  json.replace(json.find(marker),
               marker.size(),
               std::format(R"("options": {{"output_directory": "{}",
                              "output_compression": "uncompressed",)",
                           out.generic_string()));
  {
    std::ofstream f(dir / "case.json");
    f << json;
  }
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "case").string()},
  });
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);
  auto table = read_csv_table_file(out / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(obj != nullptr);
  // same as the 1 h unit test: 3 forced hours of the expensive unit
  CHECK(test_helpers::chunk_value_at(obj->chunk(0), 0)
        == doctest::Approx(4400.0));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
