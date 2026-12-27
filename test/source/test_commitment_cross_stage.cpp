// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_cross_stage.cpp
 * @brief     `model_options.commitment_cross_stage`: commitment status
 *            carried across consecutive stages of one phase
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * CommitmentLP used to restart every stage from `initial_status`
 * (`u₀ − v₀ + w₀ = initial_status`), so a daily case with one stage per
 * day paid a fresh start (or a free shutdown) at every midnight and cut
 * the min up / down windows and the ramps there.  With the option (default
 * on) a stage continues the previous stage of the same phase:
 *  - C1 links u₀ to the previous stage's last status;
 *  - a boundary inside a `commitment_breaks` cell has no start / stop;
 *  - min up / down windows and the ramps look back across the boundary;
 *  - a phase boundary (another LP) keeps `initial_status`.
 * Invariant: a 2-stage chronological case solves exactly like the same
 * hours as one stage (objective, status and dispatch per hour).
 */

#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace cross_stage_test
{
namespace
{

struct Case
{
  /// One load vector per stage (hourly blocks, 1 h each).
  std::vector<std::vector<double>> loads;
  std::string uc_extra {};  ///< extra commitment members
  std::string g1_extra {};  ///< extra g1 members
  std::string model_extra {};  ///< extra model_options members
  std::string stage_extra {};  ///< extra members of every stage
  bool one_phase_per_stage {false};
};

/// g1: cheap (1 $/MWh, 100 MW) with a 300 $/h no-load while committed;
/// g2: 10 $/MWh.  At 80 MW committing g1 saves 9·80 − 300 = 420 $/h, at
/// 20 MW it loses 300 − 180 = 120 $/h.
[[nodiscard]] std::string make_json(const Case& c)
{
  std::string blocks;
  std::string stages;
  std::string phases;
  std::string lmax;
  std::size_t uid = 0;
  for (std::size_t s = 0; s < c.loads.size(); ++s) {
    const auto first = uid;
    lmax += std::format("{}[", s == 0 ? "" : ", ");
    for (std::size_t k = 0; k < c.loads[s].size(); ++k) {
      blocks += std::format(
          R"({}{{"uid": {}, "duration": 1}})", uid == 0 ? "" : ", ", uid + 1);
      lmax += std::format("{}{}", k == 0 ? "" : ", ", c.loads[s][k]);
      ++uid;
    }
    lmax += ']';
    stages += std::format(
        R"({}{{"uid": {}, "first_block": {}, "count_block": {},
            "chronological": true{}}})",
        s == 0 ? "" : ", ",
        s + 1,
        first,
        c.loads[s].size(),
        c.stage_extra);
    phases += std::format(R"({}{{"uid": {}, "first_stage": {},
                              "count_stage": 1}})",
                          s == 0 ? "" : ", ",
                          s + 1,
                          s);
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1{}}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{}],{}
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "uc_cross_stage",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [{}]}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1,
        "capacity": 100{}}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 10,
        "capacity": 1000}}],
    "commitment_array": [{{"uid": 1, "name": "g1_uc", "generator": "g1",
                           "noload_cost": 300{}}}]}}
}})",
      c.model_extra,
      blocks,
      stages,
      c.one_phase_per_stage ? std::format(R"(
    "phase_array": [{}],)",
                                          phases)
                            : std::string {},
      lmax,
      c.g1_extra,
      c.uc_extra);
}

struct Result
{
  double obj {0.0};
  std::vector<double> u;  ///< status per block (global order)
  std::vector<double> g1;  ///< g1 dispatch per block
  double starts {0.0};  ///< Σ v
  std::size_t rows {0};  ///< LP rows (summed over the phase LPs)
  std::vector<double> first_v_uppb;  ///< v₀ upper bound per stage
};

[[nodiscard]] Result solve(const Case& c)
{
  Planning base;
  base.merge(parse_planning_json(make_json(c)));
  PlanningLP plp(std::move(base));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  Result r;
  for (auto& phase_systems : plp.systems()) {
    for (auto& sys : phase_systems) {
      auto& li = sys.linear_interface();
      r.obj += li.get_obj_value();
      r.rows += static_cast<std::size_t>(li.get_numrows());
      const auto sol = li.get_col_sol();
      const auto uppb = li.get_col_upp();
      const auto& scenario = sys.scene().scenarios().front();
      const auto& uc = sys.elements<CommitmentLP>().front();
      const auto& g1 = sys.elements<GeneratorLP>().front();
      for (const auto& stage : sys.phase().stages()) {
        for (const auto& block : stage.blocks()) {
          const auto ucol = uc.lookup_status_col(scenario, stage, block.uid());
          r.u.push_back(ucol ? sol[value_of(*ucol)] : 0.0);
          const auto gcol =
              g1.lookup_generation_col(scenario, stage, block.uid());
          r.g1.push_back(gcol ? sol[value_of(*gcol)] : 0.0);
        }
        if (const auto* v = uc.find_startup_cols(scenario, stage); v) {
          for (const auto& [buid, col] : *v) {
            r.starts += sol[value_of(col)];
          }
          const auto first = stage.blocks().front().uid();
          if (const auto it = v->find(first); it != v->end()) {
            r.first_v_uppb.push_back(uppb[value_of(it->second)]);
          }
        }
      }
    }
  }
  return r;
}

void check_same(const Result& a, const Result& b)
{
  CHECK(a.obj == doctest::Approx(b.obj));
  CHECK(a.starts == doctest::Approx(b.starts));
  REQUIRE(a.u.size() == b.u.size());
  for (std::size_t i = 0; i < a.u.size(); ++i) {
    CAPTURE(i);
    CHECK(a.u[i] == doctest::Approx(b.u[i]));
    CHECK(a.g1[i] == doctest::Approx(b.g1[i]));
  }
}

[[nodiscard]] std::vector<double> concat(
    const std::vector<std::vector<double>>& parts)
{
  std::vector<double> all;
  for (const auto& p : parts) {
    all.insert(all.end(), p.begin(), p.end());
  }
  return all;
}

constexpr std::string_view kOff = R"(, "commitment_cross_stage": false)";

}  // namespace

TEST_CASE(  // NOLINT
    "commitment_cross_stage: 2 stages solve like the same hours as 1 stage")
{
  // Peak across the boundary, a binding ramp (30 MW/h from 20 to 80) and
  // min up / down windows that straddle it.
  const std::vector<std::vector<double>> loads {
      {20, 20, 80, 80},
      {80, 80, 20, 20},
  };
  const std::string uc = R"(, "startup_cost": 1000, "min_up_time": 3,
      "min_down_time": 2, "ramp_up": 30, "ramp_down": 30,
      "initial_status": 0)";
  const auto one = solve({.loads = {concat(loads)}, .uc_extra = uc});
  const auto two = solve({.loads = loads, .uc_extra = uc});
  check_same(two, one);
  CHECK(one.starts == doctest::Approx(1.0));

  // The old per-stage restart: stage 2 starts from initial_status = 0,
  // so keeping g1 on over midnight pays a second start.
  const auto off = solve(
      {.loads = loads, .uc_extra = uc, .model_extra = std::string {kOff}});
  CHECK(off.obj > two.obj + 1.0);
}

TEST_CASE("commitment_cross_stage: min up time spans midnight")  // NOLINT
{
  // One peak hour at the end of day 1: the start pays (420 > 2 · 120), and
  // min up 3 h keeps g1 on for the first two hours of day 2 (20 MW: −120
  // $/h each) rather than starting it two hours early (10 MW: −210 $/h).
  const std::vector<std::vector<double>> loads {
      {10, 10, 10, 80},
      {20, 20, 20, 20},
  };
  const std::string uc = R"(, "min_up_time": 3, "initial_status": 0)";
  const auto two = solve({.loads = loads, .uc_extra = uc});
  const std::vector<double> expect {0, 0, 0, 1, 1, 1, 0, 0};
  REQUIRE(two.u.size() == expect.size());
  for (std::size_t i = 0; i < expect.size(); ++i) {
    CAPTURE(i);
    CHECK(two.u[i] == doctest::Approx(expect[i]));
  }
  check_same(two, solve({.loads = {concat(loads)}, .uc_extra = uc}));

  // Per-stage restart: the window is cut at midnight.
  const auto off = solve(
      {.loads = loads, .uc_extra = uc, .model_extra = std::string {kOff}});
  CHECK(off.u[4] == doctest::Approx(0.0));
  CHECK(off.obj < two.obj);
}

TEST_CASE("commitment_cross_stage: min down time spans midnight")  // NOLINT
{
  // On at the start of day 1 (initial_status 1), off in its last hour,
  // and min down 3 h keeps it off for the first two hours of day 2 even
  // though they are peak hours.
  const std::vector<std::vector<double>> loads {
      {80, 80, 80, 20},
      {80, 80, 80, 80},
  };
  const std::string uc =
      R"(, "min_down_time": 3, "startup_cost": 0, "initial_status": 1)";
  const auto two = solve({.loads = loads, .uc_extra = uc});
  check_same(two, solve({.loads = {concat(loads)}, .uc_extra = uc}));
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: no start at a boundary inside a daily cell")
{
  // Daily cells [8, 23) and [23, 8): the stage boundary at 00:00 lies
  // inside the night cell, so the two pieces share one status — one
  // start for the night cell, none at midnight.
  std::vector<double> day1(24, 20.0);
  std::vector<double> day2(24, 20.0);
  day1[23] = 80.0;
  for (int k = 0; k < 8; ++k) {
    day2[static_cast<std::size_t>(k)] = 80.0;
  }
  const std::string uc = R"(, "startup_cost": 1000, "initial_status": 0,
      "commitment_breaks": [8, 23])";
  const std::vector<std::vector<double>> loads {day1, day2};
  const auto two = solve({.loads = loads, .uc_extra = uc});
  const auto one = solve({.loads = {concat(loads)}, .uc_extra = uc});
  check_same(two, one);
  CHECK(two.starts == doctest::Approx(1.0));
  REQUIRE(two.first_v_uppb.size() == 2);
  CHECK(two.first_v_uppb[1] == doctest::Approx(0.0));  // no start at 00:00

  const auto off = solve(
      {.loads = loads, .uc_extra = uc, .model_extra = std::string {kOff}});
  // Per-stage restart: the 1 h piece before midnight cannot pay a start
  // (420 < 1000), so g2 serves hour 23 (+420 $) and day 2 starts anew.
  CHECK(off.starts == doctest::Approx(1.0));
  CHECK(off.obj == doctest::Approx(two.obj + 420.0));
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: a stage with the unit out comes in OFF")
{
  // g1 has pmax = 0 over day 1 (no dispatch column under lp_reduction,
  // so no commitment there).  Day 2 must start it although
  // initial_status = 1: the old restart skipped that start.
  const std::vector<std::vector<double>> loads {
      {80, 80},
      {80, 80},
  };
  const std::string uc = R"(, "startup_cost": 100, "initial_status": 1)";
  const std::string g1 = R"(, "pmax": [[0, 0], [100, 100]])";
  const std::string model = R"(, "lp_reduction": true)";
  const auto on = solve(
      {.loads = loads, .uc_extra = uc, .g1_extra = g1, .model_extra = model});
  const auto off = solve({.loads = loads,
                          .uc_extra = uc,
                          .g1_extra = g1,
                          .model_extra = model + std::string {kOff}});
  CHECK(on.starts == doctest::Approx(1.0));
  CHECK(off.starts == doctest::Approx(0.0));
  CHECK(on.obj == doctest::Approx(off.obj + 100.0));
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: off = independent stages (old restart)")
{
  // With the option off the two stages share nothing: the 2-stage
  // objective is the sum of each stage solved alone.
  const std::vector<std::vector<double>> loads {
      {20, 80, 80, 80},
      {80, 80, 20, 20},
  };
  const std::string uc = R"(, "startup_cost": 1000, "min_up_time": 3,
      "ramp_up": 30, "ramp_down": 30, "initial_status": 0)";
  const std::string model {kOff};
  const auto two =
      solve({.loads = loads, .uc_extra = uc, .model_extra = model});
  const auto s1 =
      solve({.loads = {loads[0]}, .uc_extra = uc, .model_extra = model});
  const auto s2 =
      solve({.loads = {loads[1]}, .uc_extra = uc, .model_extra = model});
  CHECK(two.obj == doctest::Approx(s1.obj + s2.obj));

  // One stage: nothing to link, the option changes nothing.
  const auto single_on = solve({.loads = {loads[0]}, .uc_extra = uc});
  CHECK(single_on.obj == doctest::Approx(s1.obj));
  CHECK(single_on.rows == s1.rows);
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: never across a phase boundary")
{
  // One phase per stage (separate LPs, as SDDP / cascade phases): each
  // phase restarts from initial_status whatever the option.
  const std::vector<std::vector<double>> loads {
      {20, 20, 80, 80},
      {80, 80, 20, 20},
  };
  const std::string uc = R"(, "startup_cost": 1000, "min_up_time": 3,
      "ramp_up": 30, "initial_status": 0)";
  const auto on =
      solve({.loads = loads, .uc_extra = uc, .one_phase_per_stage = true});
  const auto off = solve({.loads = loads,
                          .uc_extra = uc,
                          .model_extra = std::string {kOff},
                          .one_phase_per_stage = true});
  CHECK(on.obj == doctest::Approx(off.obj));
  CHECK(on.rows == off.rows);
  CHECK(on.starts == doctest::Approx(off.starts));
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: a short outage across the boundary is a hot "
    "start (#1214)")
{
  // Initially on; three 20 MW hours at the end of day 1 (staying on costs
  // 3 · 120 = 360 $) and a peak at the start of day 2.  The restart after
  // 3 h offline is HOT (100 $ < 360 $: shut down), as in one stage.  The
  // start tiers used to look back inside the stage only and price a
  // first-hour start from initial_status (on): cold, 1000 $ — so the
  // 2-stage case kept g1 on.
  const std::vector<std::vector<double>> loads {
      {80, 80, 80, 20, 20, 20},
      {80, 80, 80},
  };
  const std::string uc = R"(, "initial_status": 1,
      "hot_start_cost": 100, "warm_start_cost": 500, "cold_start_cost": 1000,
      "hot_start_time": 4, "cold_start_time": 8)";
  const auto one = solve({.loads = {concat(loads)}, .uc_extra = uc});
  const auto two = solve({.loads = loads, .uc_extra = uc});
  CHECK(one.starts == doctest::Approx(1.0));
  check_same(two, one);
  // 6 · 80 · 1 + 6 · 300 (on) + 3 · 20 · 10 (g2) + 100 (hot start)
  CHECK(two.obj == doctest::Approx(480.0 + 1800.0 + 600.0 + 100.0));

  // Five low hours: off for all of them needs a 500 $ warm start, so g1
  // runs in one of them and restarts hot twice.  The 25 MW hour makes that
  // hour unique (with 20 MW in all five, several plans cost the same), and
  // the second outage crosses the boundary.
  const std::vector<std::vector<double>> low {
      {80, 20, 25, 20},
      {20, 20, 80},
  };
  const auto low_two = solve({.loads = low, .uc_extra = uc});
  check_same(low_two, solve({.loads = {concat(low)}, .uc_extra = uc}));
  // g1: (80 + 25 + 80) · 1 + 3 · 300; g2: 4 · 20 · 10; two hot starts
  CHECK(low_two.obj == doctest::Approx(185.0 + 900.0 + 800.0 + 200.0));
}

TEST_CASE(  // NOLINT
    "commitment_cross_stage: an inactive stage leaves the unit off "
    "(#1214)")
{
  // initial_status = 1 and the commitment inactive on day 2 (g1 then a
  // plain generator).  Day 3 comes in OFF: committing g1 for its one
  // 80 MW hour saves 420 $ < the 1000 $ start, so g2 serves it.  Before,
  // day 3 restarted from initial_status = 1 — a free start.
  const std::vector<std::vector<double>> loads {{80}, {80}, {80}};
  const std::string uc = R"(, "startup_cost": 1000, "initial_status": 1,
      "active": [1, 0, 1])";
  const auto r = solve({.loads = loads, .uc_extra = uc});
  REQUIRE(r.u.size() == 3);
  CHECK(r.u[0] == doctest::Approx(1.0));
  CHECK(r.u[2] == doctest::Approx(0.0));
  // day 1: 80 + 300; day 2: 80 (no commitment); day 3: 80 · 10 by g2
  CHECK(r.obj == doctest::Approx(380.0 + 80.0 + 800.0));
}

}  // namespace cross_stage_test
