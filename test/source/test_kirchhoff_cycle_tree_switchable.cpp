// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_kirchhoff_cycle_tree_switchable.cpp — cycle_basis keeps every
// switchable line out of the spanning tree.
//
// A switchable line that is a TREE edge lies in several fundamental
// cycles.  Opening it relaxes all of them, and with them the loops
// their sum closes WITHOUT the line, so the flows of the remaining
// network no longer obey KVL.  As a co-tree edge the line lies only in
// its own cycle and the remaining cycles still span the loops of the
// network without it.  Below, l12 is the first line at the BFS root b1:
// before the fix it was a tree edge in the cycles of l23 and l24, and
// with l12 open the loop b2-b3-b4 was free.

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace cycle_tree_test
{
namespace
{

// x = 0.1 on every line.  l12 is switchable and forced open.  Cheap g2
// at b2 (10 $/MWh), dear g1 at b1 (100), load at b4.  l24 (60 MW)
// binds, so KVL limits what g2 can deliver and g1 covers the rest.
[[nodiscard]] std::string tree_json(double load,
                                    bool l12_open,
                                    std::string_view more_lc = "")
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "line_losses_mode": "none",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "active": 1, "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "cycle_tree_4bus",
      "bus_array": [
        { "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }, { "uid": 4, "name": "b4" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 100, "capacity": 500 },
        { "uid": 2, "name": "g2", "bus": "b2", "pmin": 0, "pmax": 500,
          "gcost": 10, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d4", "bus": "b4", "lmax": [[)"
      + std::to_string(load) + R"(]] }
      ],
      "line_array": [
        { "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 },
        { "uid": 2, "name": "l13", "bus_a": "b1", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 },
        { "uid": 3, "name": "l14", "bus_a": "b1", "bus_b": "b4",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 },
        { "uid": 4, "name": "l23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 },
        { "uid": 5, "name": "l24", "bus_a": "b2", "bus_b": "b4",
          "reactance": 0.1, "tmax_ab": 60, "tmax_ba": 60 },
        { "uid": 6, "name": "l34", "bus_a": "b3", "bus_b": "b4",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 }
      ],
      "line_commitment_array": [
        { "uid": 1, "name": "l12_ots", "line": "l12", "relax": true,
          "fixed_status": [[)"
      + std::string {l12_open ? "0" : "1"} + R"(]] })" + std::string {more_lc}
      + R"(
      ]
    }
  })";
  return out;
}

struct TreeRun
{
  bool ok {false};
  double obj {0.0};
  std::map<int, double> flow;  ///< line uid -> flow b_a -> b_b [MW]
};

[[nodiscard]] TreeRun tree_solve(std::string_view kirchhoff_mode,
                                 double load,
                                 bool l12_open)
{
  Planning planning;
  planning.merge(parse_planning_json(tree_json(load, l12_open)));
  planning.options.model_options.kirchhoff_mode = std::string {kirchhoff_mode};

  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  if (!planning_lp.resolve().has_value()) {
    return {};
  }
  auto& li = planning_lp.systems().front().front().linear_interface();

  TreeRun run;
  run.ok = true;
  run.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  for (const auto& [name, idx] : li.col_name_map()) {
    for (int uid = 1; uid <= 6; ++uid) {
      const auto p = std::format("line_flowp_{}_", uid);
      const auto n = std::format("line_flown_{}_", uid);
      if (name.starts_with(p)) {
        run.flow[uid] += sol[value_of(idx)];
      } else if (name.starts_with(n)) {
        run.flow[uid] -= sol[value_of(idx)];
      }
    }
  }
  return run;
}

/// KVL around b2 -> b3 -> b4 -> b2 (equal reactances): f23 + f34 - f24.
[[nodiscard]] double loop_234(const TreeRun& r)
{
  return r.flow.at(4) + r.flow.at(6) - r.flow.at(5);
}

}  // namespace
}  // namespace cycle_tree_test

using namespace cycle_tree_test;

TEST_CASE("cycle_basis keeps an open switchable line out of the tree")
{
  for (const double load : {50.0, 100.0, 150.0, 250.0}) {
    CAPTURE(load);
    const auto cb = tree_solve("cycle_basis", load, /*l12_open=*/true);
    const auto na = tree_solve("node_angle", load, /*l12_open=*/true);
    REQUIRE(cb.ok);
    REQUIRE(na.ok);
    CHECK(cb.obj == doctest::Approx(na.obj).epsilon(1e-9));
    // l12 open: no flow, and the loop it does not belong to obeys KVL.
    CHECK(std::abs(cb.flow.at(1)) <= 1e-6);
    CHECK(std::abs(loop_234(cb)) <= 1e-6);
    CHECK(std::abs(loop_234(na)) <= 1e-6);
  }
}

TEST_CASE("cycle_basis with a closed switchable line matches node_angle")
{
  for (const double load : {50.0, 150.0, 250.0}) {
    CAPTURE(load);
    const auto cb = tree_solve("cycle_basis", load, /*l12_open=*/false);
    const auto na = tree_solve("node_angle", load, /*l12_open=*/false);
    REQUIRE(cb.ok);
    REQUIRE(na.ok);
    CHECK(cb.obj == doctest::Approx(na.obj).epsilon(1e-9));
    CHECK(std::abs(loop_234(cb)) <= 1e-6);
  }
}

TEST_CASE("cycle_basis open-line optimum is above the KVL-free dispatch")
{
  // At 150 MW the KVL-free dispatch serves everything from g2 (cost
  // 1500); the pre-fix cycle_basis returned exactly that, with
  // f23 = 90, f34 = 60, f24 = 60 (loop b2-b3-b4 off by 90 MW).  With KVL
  // g2 delivers 82.5 MW and g1 67.5 MW: 825 + 6750 = 7575.
  const auto cb = tree_solve("cycle_basis", 150.0, /*l12_open=*/true);
  REQUIRE(cb.ok);
  CHECK(cb.obj == doctest::Approx(7575.0));
}

TEST_CASE("cycle_basis falls back to node_angle for a multi-cycle switch")
{
  // Every line of the K4 switchable: no firm path, so l12 stays a tree
  // edge in the cycles of l23 and l24 and cycle_basis cannot be exact.
  const std::string all_lc = R"(,
        { "uid": 2, "name": "l13_ots", "line": "l13", "relax": true },
        { "uid": 3, "name": "l14_ots", "line": "l14", "relax": true },
        { "uid": 4, "name": "l23_ots", "line": "l23", "relax": true },
        { "uid": 5, "name": "l24_ots", "line": "l24", "relax": true },
        { "uid": 6, "name": "l34_ots", "line": "l34", "relax": true })";
  Planning all;
  all.merge(parse_planning_json(tree_json(150.0, /*l12_open=*/true, all_lc)));
  all.options.model_options.kirchhoff_mode = OptName {"cycle_basis"};
  PlanningLP::resolve_candidate_kirchhoff_mode(all);
  CHECK(all.options.model_options.kirchhoff_mode.value_or("") == "node_angle");

  // One switchable line closed around by firm lines: cycle_basis stays.
  Planning one;
  one.merge(parse_planning_json(tree_json(150.0, /*l12_open=*/true)));
  one.options.model_options.kirchhoff_mode = OptName {"cycle_basis"};
  PlanningLP::resolve_candidate_kirchhoff_mode(one);
  CHECK(one.options.model_options.kirchhoff_mode.value_or("") == "cycle_basis");
}

TEST_CASE("cycle_basis fallback warning names the lines in line order")
{
  // The warning lists (up to five of) the switchable lines that lie in
  // more than one loop.  They are kept in an ordered set: the list must
  // follow the line array, not a hash order.
  const std::string all_lc = R"(,
        { "uid": 2, "name": "l13_ots", "line": "l13", "relax": true },
        { "uid": 3, "name": "l14_ots", "line": "l14", "relax": true },
        { "uid": 4, "name": "l23_ots", "line": "l23", "relax": true },
        { "uid": 5, "name": "l24_ots", "line": "l24", "relax": true },
        { "uid": 6, "name": "l34_ots", "line": "l34", "relax": true })";
  Planning all;
  all.merge(parse_planning_json(tree_json(150.0, /*l12_open=*/true, all_lc)));
  all.options.model_options.kirchhoff_mode = OptName {"cycle_basis"};
  const gtopt::test::LogCapture logs;
  PlanningLP::resolve_candidate_kirchhoff_mode(all);
  REQUIRE(all.options.model_options.kirchhoff_mode.value_or("")
          == "node_angle");

  std::string warning;
  for (const auto& m : logs.messages()) {
    if (m.contains("lie in more than one")) {
      warning = m;
    }
  }
  CAPTURE(warning);
  REQUIRE_FALSE(warning.empty());
  constexpr std::array<std::string_view, 6> kOrder {
      "'l12'",
      "'l13'",
      "'l14'",
      "'l23'",
      "'l24'",
      "'l34'",
  };
  std::vector<std::size_t> pos;
  for (const auto name : kOrder) {
    if (const auto p = warning.find(name); p != std::string::npos) {
      pos.push_back(p);
    }
  }
  REQUIRE(pos.size() >= 2);
  CHECK(std::ranges::is_sorted(pos));
}
