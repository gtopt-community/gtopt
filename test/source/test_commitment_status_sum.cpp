// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_status_sum.cpp
 * @brief     Machine commitment: the status is a sum of other statuses
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `Commitment.status_sum` gives a machine (gas turbine TG, steam turbine
 * TV) the status `u = sum_c coefficient_c * u_c` of the configurations
 * that use it.  Every case below has, on one bus:
 *
 *   OC  open cycle      (TG)       10 ..  50 MW   60 $/MWh
 *   CC  combined cycle  (TG + TV)  40 .. 100 MW   40 $/MWh
 *   P   peaker, no commitment       0 .. 500 MW  300 $/MWh
 *
 * so 30 MW cost 1800 $ (OC) or 9000 $ (P), and 100 MW cost 4000 $ (CC).
 * A start of TG costs 1000 $, one of TV 500 $.
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

struct SumCase
{
  std::vector<double> demand {30.0};
  /// Blocks of each stage; empty: one stage with every block.
  std::vector<std::size_t> stages {};
  bool chronological {true};
  /// Extra fields of the commitment of OC / CC (leading comma).
  std::string oc_extra {};
  std::string cc_extra {};
  double oc_gcost {60.0};
  /// Extra generators and system members (leading / trailing comma).
  std::string generators {};
  std::string extra {};
  /// The machine commitments (JSON, no brackets, no comma at the ends).
  std::string machines {};
};

/// TG with extra fields @p fields (leading comma).
[[nodiscard]] std::string tg_machine(std::string_view fields = "")
{
  return std::format(
      R"({{"uid": 1, "name": "TG", "startup_cost": 1000,
          "status_sum": [{{"commitment": "uc_OC"}},
                         {{"commitment": "uc_CC"}}]{}}})",
      fields);
}

constexpr std::string_view tv_machine =
    R"({"uid": 2, "name": "TV", "startup_cost": 500,
        "status_sum": [{"commitment": "uc_CC"}]})";

[[nodiscard]] std::string both_machines(std::string_view tg_fields = "")
{
  return std::format("{}, {}", tg_machine(tg_fields), tv_machine);
}

[[nodiscard]] std::string sum_json(const SumCase& c)
{
  std::string blocks;
  for (std::size_t i = 0; i < c.demand.size(); ++i) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", i == 0 ? "" : ", ", i + 1);
  }
  const auto stages =
      c.stages.empty() ? std::vector<std::size_t> {c.demand.size()} : c.stages;
  std::string stage_array;
  std::string lmax;
  std::size_t first = 0;
  for (std::size_t s = 0; s < stages.size(); ++s) {
    const auto* const sep = s == 0 ? "" : ", ";
    stage_array += std::format(
        R"({}{{"uid": {}, "first_block": {}, "count_block": {},
             "chronological": {}}})",
        sep,
        s + 1,
        first,
        stages[s],
        c.chronological);
    std::string row;
    for (std::size_t i = 0; i < stages[s]; ++i) {
      row += std::format("{}{}", i == 0 ? "" : ", ", c.demand[first + i]);
    }
    lmax += std::format("{}[{}]", sep, row);
    first += stages[s];
  }
  // The machines are listed FIRST: the LP puts them after their terms.
  return std::format(
      R"({{
  "options": {{
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1.0e5,
                      "scale_objective": 1}}}},
  "simulation": {{"annual_discount_rate": 0.0, "block_array": [{}],
    "stage_array": [{}], "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "machine_commitment",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": [{}]}}],
    "generator_array": [
      {{"uid": 1, "name": "OC", "bus": 1, "gcost": {}, "pmax": 50}},
      {{"uid": 2, "name": "CC", "bus": 1, "gcost": 40, "pmax": 100}},
      {{"uid": 3, "name": "P", "bus": 1, "gcost": 300, "pmax": 500}}{}],
    {}
    "commitment_array": [{}{}
      {{"uid": 10, "name": "uc_OC", "generator": "OC", "pmin": 10{}}},
      {{"uid": 11, "name": "uc_CC", "generator": "CC", "pmin": 40{}}}]
  }}
}})",
      blocks,
      stage_array,
      lmax,
      c.oc_gcost,
      c.generators,
      c.extra,
      c.machines,
      c.machines.empty() ? "" : ",",
      c.oc_extra,
      c.cc_extra);
}

struct SumResult
{
  bool solved {};
  double obj {};
  std::vector<double> u {};  ///< status of TG
  double starts {};  ///< starts of TG
  double stops {};  ///< shutdowns of TG
  double oc_starts {};  ///< starts of the open-cycle configuration
  std::size_t rows {};
  std::size_t cols {};
};

[[nodiscard]] const CommitmentLP& sum_cmt(const SystemLP& sys,
                                          std::string_view name)
{
  const auto& all = sys.elements<CommitmentLP>();
  const auto it = std::ranges::find_if(
      all, [&](const CommitmentLP& c) { return c.commitment().name == name; });
  REQUIRE(it != all.end());
  return *it;
}

[[nodiscard]] SumResult sum_solve(const SumCase& c)
{
  PlanningLP plp(parse_planning_json(sum_json(c)));
  if (!plp.resolve().has_value()) {
    return {};
  }
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  SumResult r {
      .solved = true,
      .obj = li.get_obj_value(),
      .rows = li.flatten_row_count(),
      .cols = li.flatten_col_count(),
  };
  const auto& scen = sys.scene().scenarios().front();
  const auto total = [&](const BIndexHolder<ColIndex>* cols)
  {
    double s = 0.0;
    if (cols != nullptr) {
      for (const auto& [buid, col] : *cols) {
        s += sol[value_of(col)];
      }
    }
    return s;
  };
  for (const auto& stage : sys.phase().stages()) {
    if (!c.machines.empty()) {
      const auto& tg = sum_cmt(sys, "TG");
      for (const auto& block : stage.blocks()) {
        const auto col = tg.lookup_status_col(scen, stage, block.uid());
        r.u.push_back(col ? sol[value_of(*col)] : 0.0);
      }
      r.starts += total(tg.find_startup_cols(scen, stage));
      r.stops += total(tg.find_shutdown_cols(scen, stage));
    }
    r.oc_starts += total(sum_cmt(sys, "uc_OC").find_startup_cols(scen, stage));
  }
  return r;
}

[[nodiscard]] bool has_error(const std::string& json, std::string_view text)
{
  auto planning = parse_planning_json(json);
  const auto res = validate_planning(planning);
  return std::ranges::any_of(
      res.errors, [&](const std::string& e) { return e.contains(text); });
}

[[nodiscard]] bool has_warning(const std::string& json, std::string_view text)
{
  auto planning = parse_planning_json(json);
  const auto res = validate_planning(planning);
  return std::ranges::any_of(
      res.warnings, [&](const std::string& e) { return e.contains(text); });
}

}  // namespace

TEST_CASE("machine commitment: JSON round trip")
{
  const auto cm = daw::json::from_json<Commitment>(std::string_view {
      R"({"uid": 1, "name": "TG", "status_sum": [
            {"commitment": "uc_OC"}, {"commitment": 11, "coefficient": 0.5}
         ]})"});
  CHECK(cm.is_machine());
  CHECK_FALSE(cm.has_generator());
  CHECK_FALSE(cm.targets_generator());
  REQUIRE(cm.status_sum.size() == 2);
  CHECK(std::get<Name>(cm.status_sum[0].commitment) == "uc_OC");
  CHECK_FALSE(cm.status_sum[0].coefficient.has_value());
  CHECK(std::get<Uid>(cm.status_sum[1].commitment) == 11);
  const auto json = daw::json::to_json(cm);
  CHECK_FALSE(json.contains("\"generator\""));
  const auto back = daw::json::from_json<Commitment>(json);
  REQUIRE(back.status_sum.size() == 2);
  CHECK(back.status_sum[1].coefficient.value_or(0.0) == doctest::Approx(0.5));

  // Without the field nothing changes.
  const Commitment plain {.uid = 1, .name = "g", .generator = Name {"G"}};
  CHECK_FALSE(plain.is_machine());
  CHECK(plain.targets_generator());
  const auto plain_back =
      daw::json::from_json<Commitment>(daw::json::to_json(plain));
  CHECK(plain_back.status_sum.empty());
  CHECK(plain_back.targets_generator());
}

TEST_CASE("machine commitment: the sums are built after their terms")
{
  std::vector<Commitment> in {
      Commitment {
          .uid = 1,
          .name = "TG",
          .status_sum = {CommitmentStatusTerm {.commitment = Name {"uc"}}},
      },
      Commitment {.uid = 2, .name = "uc", .generator = Name {"G"}},
      Commitment {.uid = 3, .name = "other", .generator = Name {"H"}},
  };
  const auto out = expand_commitment_members(in);
  REQUIRE(out.size() == 3);
  CHECK(out[0].name == "uc");
  CHECK(out[1].name == "other");
  CHECK(out[2].name == "TG");

  in.erase(in.begin());
  CHECK(expand_commitment_members(in).empty());
}

TEST_CASE("machine commitment: a configuration change is no start")
{
  // OC, CC, OC: 1800 + 4000 + 1800, one start of TG and one of TV.
  const auto r = sum_solve({
      .demand = {30.0, 100.0, 30.0},
      .machines = both_machines(),
  });
  REQUIRE(r.solved);
  CHECK(r.obj == doctest::Approx(7600.0 + 1000.0 + 500.0));
  REQUIRE(r.u.size() == 3);
  CHECK(std::ranges::all_of(r.u, [](double u) { return u > 0.999; }));
  CHECK(r.starts == doctest::Approx(1.0));
  CHECK(r.stops == doctest::Approx(0.0));
  // The open-cycle configuration itself starts twice.
  CHECK(r.oc_starts == doctest::Approx(2.0));
}

TEST_CASE("machine commitment: every real start is counted once")
{
  // Nothing runs in the second block (OC has 10 MW at least).
  SUBCASE("two starts")
  {
    const auto r = sum_solve({
        .demand = {30.0, 0.0, 30.0},
        .machines = both_machines(R"(, "shutdown_cost": 200)"),
    });
    REQUIRE(r.solved);
    CHECK(r.starts == doctest::Approx(2.0));
    CHECK(r.stops == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(3600.0 + 2000.0 + 200.0));
  }
  SUBCASE("max_starts = 1: the peaker covers one block")
  {
    const auto r = sum_solve({
        .demand = {30.0, 0.0, 30.0},
        .machines = both_machines(R"(, "max_starts": 1)"),
    });
    REQUIRE(r.solved);
    CHECK(r.starts == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(1800.0 + 1000.0 + 9000.0));
  }
  SUBCASE("max_starts = 1 allows a change of configuration")
  {
    const auto r = sum_solve({
        .demand = {30.0, 100.0, 30.0},
        .machines = both_machines(R"(, "max_starts": 1)"),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(9100.0));
  }
  SUBCASE("a user constraint reads the starts of the machine")
  {
    const auto r = sum_solve({
        .extra = R"("user_constraint_array": [
          {"uid": 1, "name": "no_start",
           "expression": "commitment('TG').startup <= 0"}],)",
        .machines = both_machines(),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(9000.0));
  }
}

TEST_CASE("machine commitment: minimum times of the machine")
{
  SUBCASE("minimum down time")
  {
    // Off only 1 h in block 2: a second start needs 2 h.
    const auto r = sum_solve({
        .demand = {30.0, 0.0, 30.0},
        .machines = both_machines(R"(, "min_down_time": 2)"),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(1800.0 + 1000.0 + 9000.0));
  }
  SUBCASE("minimum up time")
  {
    // A start in block 1 would last to block 2, which has no load.
    const auto r = sum_solve({
        .demand = {30.0, 0.0, 30.0, 30.0},
        .machines = both_machines(R"(, "min_up_time": 2)"),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(9000.0 + 1000.0 + 3600.0));
  }
  SUBCASE("two configurations share the minimum up time")
  {
    // OC runs 1 h and CC 1 h: TG has been on for 2 h.
    const auto r = sum_solve({
        .demand = {0.0, 30.0, 100.0, 0.0},
        .machines = both_machines(R"(, "min_up_time": 2)"),
    });
    REQUIRE(r.solved);
    CHECK(r.starts == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(1800.0 + 4000.0 + 1500.0));
  }
}

TEST_CASE("machine commitment: initial state")
{
  SUBCASE("initially on: no start")
  {
    const auto r = sum_solve({
        .demand = {30.0, 100.0},
        .oc_extra = R"(, "initial_status": 1)",
        .machines = both_machines(R"(, "initial_status": 1)"),
    });
    REQUIRE(r.solved);
    CHECK(r.starts == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(1800.0 + 4000.0 + 500.0));
  }
  SUBCASE("initially on with minimum up time left: on for 2 h")
  {
    // OC at 400 $/MWh is dearer than the peaker, and gives its 10 MW
    // only while TG has to stay on: 2 x (10 x 400 + 20 x 300) + 9000.
    const auto r = sum_solve({
        .demand = {30.0, 30.0, 30.0},
        .oc_extra = R"(, "initial_status": 1)",
        .oc_gcost = 400.0,
        .machines = both_machines(
            R"(, "initial_status": 1, "initial_hours": 1, "min_up_time": 3)"),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(10000.0 + 10000.0 + 9000.0));
    CHECK(r.stops == doctest::Approx(1.0));
  }
  SUBCASE("initially off with minimum down time left: off for 2 h")
  {
    const auto r = sum_solve({
        .demand = {30.0, 30.0, 30.0},
        .machines = both_machines(
            R"(, "initial_status": 0, "initial_hours": 1, "min_down_time": 3)"),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(9000.0 + 9000.0 + 1000.0 + 1800.0));
  }
}

TEST_CASE("machine commitment: at most one configuration at a time")
{
  // CC 100 MW + OC 50 MW would cost 7000 $; TG cannot be in both.
  const auto r = sum_solve({
      .demand = {150.0},
      .machines = both_machines(),
  });
  REQUIRE(r.solved);
  CHECK(r.obj == doctest::Approx(4000.0 + (50.0 * 300.0) + 1500.0));
}

TEST_CASE("machine commitment: coefficients")
{
  // 2 u_OC = u_TG <= 1: OC can never run.
  const auto r = sum_solve({
      .machines = R"({"uid": 1, "name": "TG", "startup_cost": 1000,
          "status_sum": [{"commitment": "uc_OC", "coefficient": 2},
                         {"commitment": "uc_CC"}]})",
  });
  REQUIRE(r.solved);
  CHECK(r.obj == doctest::Approx(9000.0));
}

TEST_CASE("machine commitment: load blocks without order")
{
  // No starts; the no-load cost of 7 $/h stays, and so does u <= 1.
  const auto r = sum_solve({
      .demand = {30.0, 100.0, 150.0},
      .chronological = false,
      .machines = both_machines(R"(, "noload_cost": 7)"),
  });
  REQUIRE(r.solved);
  CHECK(r.obj == doctest::Approx(1800.0 + 4000.0 + 19000.0 + (3.0 * 7.0)));
}

TEST_CASE("machine commitment: typical period")
{
  // On in blocks 3 and 1 of the cycle: one start.
  const auto r = sum_solve({
      .demand = {30.0, 0.0, 30.0},
      .oc_extra = R"(, "cycle": "stage")",
      .cc_extra = R"(, "cycle": "stage")",
      .machines = both_machines(R"(, "cycle": "stage", "min_up_time": 2)"),
  });
  REQUIRE(r.solved);
  CHECK(r.starts == doctest::Approx(1.0));
  CHECK(r.obj == doctest::Approx(3600.0 + 1000.0));
}

TEST_CASE("machine commitment: consecutive stages of one phase")
{
  const auto r = sum_solve({
      .demand = {30.0, 100.0},
      .stages = {1, 1},
      .machines = both_machines(),
  });
  REQUIRE(r.solved);
  CHECK(r.starts == doctest::Approx(1.0));
  CHECK(r.obj == doctest::Approx(1800.0 + 4000.0 + 1500.0));
}

TEST_CASE("machine commitment: relaxed")
{
  // 30 MW of a 50 MW unit: u = 0.6 and 0.6 of a start.
  const auto r = sum_solve({
      .oc_extra = R"(, "relax": true)",
      .cc_extra = R"(, "relax": true, "fixed_status": 0)",
      .machines = tg_machine(R"(, "relax": true)"),
  });
  REQUIRE(r.solved);
  REQUIRE(r.u.size() == 1);
  CHECK(r.u[0] == doctest::Approx(0.6));
  CHECK(r.obj == doctest::Approx(1800.0 + 600.0));
}

TEST_CASE("machine commitment: members of a configuration as terms")
{
  // The variants OC_A (60 $/MWh) and OC_B (55 $/MWh) of one unit.
  const auto r = sum_solve({
      .generators = R"(,
        {"uid": 4, "name": "OC_A", "bus": 1, "gcost": 60, "pmax": 50},
        {"uid": 5, "name": "OC_B", "bus": 1, "gcost": 55, "pmax": 50})",
      .machines = R"({"uid": 1, "name": "TG", "startup_cost": 1000,
          "status_sum": [{"commitment": "uc_A"}, {"commitment": "V:OC_B"},
                         {"commitment": "uc_OC"}, {"commitment": "uc_CC"}]},
        {"uid": 5, "name": "V", "members": [
          {"generator": "OC_A", "name": "uc_A", "pmin": 10},
          {"generator": "OC_B", "pmin": 10}]})",
  });
  REQUIRE(r.solved);
  CHECK(r.obj == doctest::Approx((30.0 * 55.0) + 1000.0));
}

TEST_CASE("status_sum on the commitment of a generator")
{
  // S gives 5 MW for free, only while OC runs.  Its pmin keeps it off when
  // its pmax is 0, with and without `lp_reduction`.
  const std::string uc_s = R"({"uid": 1, "name": "TG", "generator": "S",
      "pmin": 1,
      "startup_cost": 1000, "status_sum": [{"commitment": "uc_OC"}]})";
  SUBCASE("the unit follows the sum")
  {
    const auto r = sum_solve({
        .generators =
            R"(, {"uid": 4, "name": "S", "bus": 1, "gcost": 0, "pmax": 5})",
        .machines = uc_s,
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx((25.0 * 60.0) + 1000.0));
  }
  SUBCASE("out of service: the terms stay off")
  {
    const auto r = sum_solve({
        .generators =
            R"(, {"uid": 4, "name": "S", "bus": 1, "gcost": 0, "pmax": 0})",
        .machines = uc_s,
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx(9000.0));
  }
}

TEST_CASE("machine commitment equals the shadow unit with an equality row")
{
  // The form of a converted PLEXOS case: a unit of 0.01 MW that carries
  // the start data, and a user constraint for its status.
  const std::string fields = R"("startup_cost": 1000, "shutdown_cost": 200,
      "min_up_time": 2, "min_down_time": 2)";
  const std::vector<double> demand {30.0, 100.0, 0.0, 30.0, 0.0, 30.0, 150.0};
  const std::string shadow =
      R"(, {"uid": 4, "name": "S", "bus": 1, "gcost": 0, "pmax": 0.01})";
  const auto row = sum_solve({
      .demand = demand,
      .generators = shadow,
      .extra = R"("user_constraint_array": [{"uid": 1, "name": "TG_conf",
        "expression": "commitment('uc_OC').status + commitment('uc_CC').status - commitment('TG').status = 0"}],)",
      .machines = std::format(
          R"({{"uid": 1, "name": "TG", "generator": "S", {}}})", fields),
  });
  const auto native = sum_solve({
      .demand = demand,
      .generators = shadow,
      .machines = std::format(
          R"({{"uid": 1, "name": "TG", "generator": "S", {},
              "status_sum": [{{"commitment": "uc_OC"}},
                             {{"commitment": "uc_CC"}}]}})",
          fields),
  });
  const auto machine = sum_solve({
      .demand = demand,
      .machines = std::format(
          R"({{"uid": 1, "name": "TG", {},
              "status_sum": [{{"commitment": "uc_OC"}},
                             {{"commitment": "uc_CC"}}]}})",
          fields),
  });
  REQUIRE(row.solved);
  REQUIRE(native.solved);
  REQUIRE(machine.solved);
  CHECK(native.obj == doctest::Approx(row.obj));
  CHECK(native.rows == row.rows);
  CHECK(native.cols == row.cols);
  // Without the unit of 0.01 MW: less than 0.01 MW x 300 $/MWh x 7 h.
  CHECK(machine.obj >= row.obj - 1e-6);
  CHECK(machine.obj <= row.obj + 21.0 + 1e-6);
  CHECK(machine.starts == doctest::Approx(row.starts));
}

TEST_CASE("machine commitment: one row per change of the status columns")
{
  // Both sides on a 2 h grid: 4 blocks, 2 rows.
  const std::string grid = R"(, "commitment_period": 2)";
  PlanningLP plp(parse_planning_json(sum_json({
      .demand = {30.0, 30.0, 100.0, 100.0},
      .oc_extra = grid,
      .cc_extra = grid,
      .machines = tg_machine(grid),
  })));
  const auto& sys = plp.systems().front().front();
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& tg = sum_cmt(sys, "TG");
  std::vector<bool> found;
  for (const auto& block : stage.blocks()) {
    found.push_back(
        tg.lookup_status_sum_row(scen, stage, block.uid()).has_value());
  }
  CHECK(found == std::vector<bool> {true, false, true, false});
}

TEST_CASE("machine commitment: validation")
{
  const auto json = [](std::string_view machine)
  { return sum_json({.machines = std::string {machine}}); };

  CHECK_FALSE(has_error(json(both_machines()), "status_sum"));
  CHECK_FALSE(has_error(json(both_machines()), "exactly one of"));
  CHECK(has_error(json(R"({"uid": 1, "name": "TG"})"), "exactly one of"));
  CHECK(has_error(json(R"({"uid": 1, "name": "TG",
               "status_sum": [{"commitment": "nope"}]})"),
                  "commitment 'name=\"nope\"' not found"));
  CHECK(has_error(json(R"({"uid": 1, "name": "TG",
               "status_sum": [{"commitment": "uc_OC"},
                              {"commitment": "uc_OC"}]})"),
                  "listed twice"));
  CHECK(has_error(json(R"({"uid": 1, "name": "TG",
               "status_sum": [{"commitment": "uc_OC", "coefficient": 0}]})"),
                  "must be a number > 0"));
  CHECK(has_error(json(R"({"uid": 1, "name": "TG",
               "status_sum": [{"commitment": "TG"}]})"),
                  "has a status_sum itself"));
  CHECK(has_error(json(tg_machine(R"(, "pmin": 5)")), "has no output"));
  CHECK(has_error(json(tg_machine(R"(, "ramp_up": 5)")), "has no output"));
  CHECK(has_error(
      sum_json({
          .oc_extra = R"(, "cycle": "stage", "long_transition": "no_uc")",
          .machines = both_machines(),
      }),
      "can lose its status"));
  CHECK(has_warning(json(R"({"uid": 1, "name": "TG", "initial_status": 1,
               "status_sum": [{"commitment": "uc_OC"}]})"),
                    "initial_status")
        == false);  // uc_OC gives no initial status
  CHECK(has_warning(sum_json({
                        .oc_extra = R"(, "initial_status": 0)",
                        .cc_extra = R"(, "initial_status": 0)",
                        .machines = tg_machine(R"(, "initial_status": 1)"),
                    }),
                    "add up to 0"));
}
