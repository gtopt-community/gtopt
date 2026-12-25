// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reliability_radial.cpp
 * @brief     Unit tests of the radial reliability rows
 *            (`model_options.reliability_mode = "radial_flow"`)
 *
 * Every expected value is a closed-form FMEA number: on a radial feeder,
 * a failure of section l interrupts every customer of its feeder; the
 * customers upstream of l are restored after the switching time t_sw,
 * the ones downstream after the repair time t_r (no back-feeding):
 *
 *   ENS_l = λ_l (t_r D_l + t_sw (F − D_l)),  CI_l = λ_l N_F,
 *
 * D_l = average load below l, F = load of the feeder (D of the head
 * section), N_F = customers of the feeder.  One 8760 h block, so the
 * yearly costs of the zone enter the objective unscaled.
 */

#include <algorithm>
#include <bit>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reliability_zone_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct RelLine
{
  int uid {};
  int a {};
  int b {};
  double length {1.0};  ///< km (failure_rate is per km)
  bool switchable {false};
};

struct RelCase
{
  std::vector<RelLine> lines {};
  std::map<int, double> load {};  ///< MW per bus
  std::map<int, double> cust {};  ///< customers per bus
  int nbus {4};
  double failure_rate {0.1};  ///< 1/(km·yr)
  double repair_time {4.0};  ///< h
  double switching_time {1.0};  ///< h
  std::string zone {R"("eens_cost": 1, "saidi_incentive_rate": 1,
                       "saifi_incentive_rate": 1)"};
  std::string model {R"(, "reliability_mode": "radial_flow")"};
  bool with_zone {true};
};

std::string rel_json(const RelCase& c)
{
  std::string buses;
  for (int b = 1; b <= c.nbus; ++b) {
    buses += std::format(R"({}{{"uid": {}, "name": "b{}", "voltage": 10{}}})",
                         b == 1 ? "" : ",",
                         b,
                         b,
                         b == 1 ? R"(, "reference_theta": 0)" : "");
  }
  std::string demands;
  int duid = 0;
  for (const auto& [b, p] : c.load) {
    ++duid;
    demands += std::format(
        R"({}{{"uid": {}, "name": "d{}", "bus": {}, "lmax": {},
             "customers": {}}})",
        duid == 1 ? "" : ",",
        duid,
        b,
        b,
        p,
        c.cust.contains(b) ? c.cust.at(b) : 0.0);
  }
  std::string lines;
  for (const auto& l : c.lines) {
    lines += std::format(
        R"({}{{"uid": {}, "name": "l{}", "bus_a": {}, "bus_b": {},
             "voltage": 10, "resistance": 0.01, "reactance": 0.02,
             "tmax_ab": 100, "tmax_ba": 100, "length": {},
             "failure_rate": {}, "repair_time": {},
             "switching_time": {}{}}})",
        lines.empty() ? "" : ",",
        l.uid,
        l.uid,
        l.a,
        l.b,
        l.length,
        c.failure_rate,
        c.repair_time,
        c.switching_time,
        l.switchable ? R"(, "switchable": true)" : "");
  }
  const auto zone = c.with_zone ? std::format(R"(, "reliability_zone_array": [
           {{"uid": 1, "name": "z", {}}}])",
                                              c.zone)
                                : std::string {};
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "network_model": "lindistflow",
      "ldf_radiality": true{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 8760}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "rel",
    "bus_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 0, "pmax": 1000,
        "qmin": -1000, "qmax": 1000}}
    ],
    "demand_array": [{}],
    "line_array": [{}]{}
  }}
}})",
      c.model,
      buses,
      demands,
      lines,
      zone);
}

struct RelResult
{
  bool optimal {};
  double obj {};
  int ncols {};
  int nrows {};
  bool has_int {};
  double eens {-1.0};
  double saidi {-1.0};
  double saifi {-1.0};
  std::optional<double> inc_saidi {};
  std::optional<double> inc_saifi {};
  std::map<Uid, double> status {};  ///< switch column per line uid
};

RelResult solve_rel(const RelCase& c)
{
  auto planning = gtopt::test_json::planning_from_json_strict(rel_json(c));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  RelResult r;
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  r.has_int = lp.has_integer_cols();
  const auto res = lp.resolve();
  r.optimal = res.has_value() && lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  for (const auto& z : system_lp.elements<ReliabilityZoneLP>()) {
    if (const auto ic = z.index_cols(scenario, stage)) {
      r.eens = sol[ic->eens];
      r.saidi = sol[ic->saidi];
      r.saifi = sol[ic->saifi];
    }
    if (const auto col = z.incentive_col(scenario, stage, /*saidi=*/true)) {
      r.inc_saidi = sol[*col];
    }
    if (const auto col = z.incentive_col(scenario, stage, /*saidi=*/false)) {
      r.inc_saifi = sol[*col];
    }
  }
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (const auto x = line.ldf_switch_col(scenario, stage)) {
      r.status[line.uid()] = sol[*x];
    }
  }
  return r;
}

/// The FMEA indices of one spanning tree rooted at bus 1.
struct Fmea
{
  double eens {};
  double saidi {};
  double saifi {};
};

std::optional<Fmea> fmea(const RelCase& c, const std::vector<RelLine>& tree)
{
  // Parent of every bus by BFS from the root.
  std::map<int, std::pair<int, const RelLine*>> parent;
  std::vector<int> order {1};
  std::set<int> seen {1};
  for (std::size_t k = 0; k < order.size(); ++k) {
    const int x = order[k];
    for (const auto& l : tree) {
      int y = 0;
      if (l.a == x) {
        y = l.b;
      } else if (l.b == x) {
        y = l.a;
      }
      if (y != 0 && !seen.contains(y)) {
        seen.insert(y);
        parent[y] = {x, &l};
        order.push_back(y);
      }
    }
  }
  if (std::cmp_not_equal(seen.size(), c.nbus)) {
    return std::nullopt;  // not spanning
  }
  // Subtree totals, leaves first.
  std::map<int, double> down_p;
  std::map<int, double> down_n;
  for (const auto& [b, p] : c.load) {
    down_p[b] += b == 1 ? 0.0 : p;
  }
  for (const auto& [b, n] : c.cust) {
    down_n[b] += b == 1 ? 0.0 : n;
  }
  for (const int b : std::views::reverse(order)) {
    if (b != 1) {
      down_p[parent.at(b).first] += down_p[b];
      down_n[parent.at(b).first] += down_n[b];
    }
  }
  double total_n = 0.0;
  for (const auto& [b, n] : c.cust) {
    total_n += n;
  }
  const auto head = [&](int b)
  {
    while (parent.at(b).first != 1) {
      b = parent.at(b).first;
    }
    return b;
  };
  Fmea f;
  for (const auto& [b, pl] : parent) {
    const double lam = c.failure_rate * pl.second->length;
    const int h = head(b);
    const double up_p = down_p[h] - down_p[b];
    const double up_n = down_n[h] - down_n[b];
    f.eens += lam * ((c.repair_time * down_p[b]) + (c.switching_time * up_p));
    f.saidi += lam * ((c.repair_time * down_n[b]) + (c.switching_time * up_n));
    f.saifi += lam * down_n[h];
  }
  f.saidi /= total_n;
  f.saifi /= total_n;
  return f;
}

/// Three sections S(1)–2–3–4; loads 1, 2, 3 MW; customers 10, 20, 30;
/// λ 0.1, 0.2, 0.3 1/yr; t_r 4 h, t_sw 1 h.
RelCase three_sections()
{
  return RelCase {
      .lines =
          {
              {.uid = 1, .a = 1, .b = 2, .length = 1.0},
              {.uid = 2, .a = 2, .b = 3, .length = 2.0},
              {.uid = 3, .a = 3, .b = 4, .length = 3.0},
          },
      .load = {{2, 1.0}, {3, 2.0}, {4, 3.0}},
      .cust = {{2, 10.0}, {3, 20.0}, {4, 30.0}},
  };
}

/// Six buses: two feeders 1–2–3–4 and 1–5–6, ties 4–6, 3–6, 2–5.
RelCase six_bus()
{
  return RelCase {
      .lines =
          {
              {.uid = 1, .a = 1, .b = 2, .length = 1.0},
              {.uid = 2, .a = 2, .b = 3, .length = 2.0},
              {.uid = 3, .a = 3, .b = 4, .length = 1.5},
              {.uid = 4, .a = 1, .b = 5, .length = 2.5},
              {.uid = 5, .a = 5, .b = 6, .length = 1.0},
              {.uid = 6, .a = 4, .b = 6, .length = 0.5},
              {.uid = 7, .a = 3, .b = 6, .length = 3.0},
              {.uid = 8, .a = 2, .b = 5, .length = 2.0},
          },
      .load = {{2, 1.0}, {3, 0.5}, {4, 2.0}, {5, 1.5}, {6, 0.8}},
      .cust = {{2, 40.0}, {3, 10.0}, {4, 70.0}, {5, 30.0}, {6, 25.0}},
      .nbus = 6,
      .repair_time = 5.0,
      .switching_time = 0.5,
  };
}

}  // namespace

TEST_CASE("Reliability radial_flow three-section feeder")  // NOLINT
{
  const auto c = three_sections();

  SUBCASE("EENS, SAIDI and SAIFI are the FMEA values")
  {
    const auto r = solve_rel(c);
    REQUIRE(r.optimal);
    CHECK(r.eens == doctest::Approx(11.1));  // MWh/yr
    CHECK(r.saidi == doctest::Approx(1.85));  // h/(cust·yr)
    CHECK(r.saifi == doctest::Approx(0.6));  // int./(cust·yr)
    CHECK(r.obj == doctest::Approx(11.1 + 1.85 + 0.6));
  }

  SUBCASE("no switching time: upstream customers are not interrupted long")
  {
    auto c0 = c;
    c0.switching_time = 0.0;
    const auto r = solve_rel(c0);
    REQUIRE(r.optimal);
    // SAIDI = sum_l lambda_l t_r N_l / N with N_l the customers below l:
    // (0.1*4*60 + 0.2*4*50 + 0.3*4*30) / 60 = 100 / 60 h/(cust*yr).
    CHECK(r.eens == doctest::Approx(10.0));
    CHECK(r.saidi == doctest::Approx(100.0 / 60.0));
    CHECK(r.saifi == doctest::Approx(0.6));
  }

  SUBCASE("the first_branch form gives the same indices")
  {
    auto c1 = c;
    c1.model += R"(, "reliability_upstream_form": "first_branch")";
    const auto r = solve_rel(c1);
    REQUIRE(r.optimal);
    CHECK(r.eens == doctest::Approx(11.1));
    CHECK(r.saidi == doctest::Approx(1.85));
    CHECK(r.saifi == doctest::Approx(0.6));
  }

  SUBCASE("linear incentive: benchmark enters as a constant")
  {
    auto c1 = c;
    c1.zone = R"("eens_cost": 2, "saidi_incentive_rate": 10,
                 "saidi_benchmark": 2, "saifi_incentive_rate": 5,
                 "saifi_benchmark": 0.5)";
    const auto r = solve_rel(c1);
    REQUIRE(r.optimal);
    // 2·11.1 + 10·(1.85 − 2) + 5·(0.6 − 0.5) $/yr
    CHECK(r.obj == doctest::Approx(22.2 - 1.5 + 0.5));
  }

  SUBCASE("the option off leaves the LP unchanged")
  {
    auto off = c;
    off.model = "";
    auto bare = off;
    bare.with_zone = false;
    const auto a = solve_rel(off);
    const auto b = solve_rel(bare);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    CHECK(a.ncols == b.ncols);
    CHECK(a.nrows == b.nrows);
    CHECK(a.obj == doctest::Approx(b.obj));
    CHECK(a.eens == doctest::Approx(-1.0));  // no index columns
  }
}

TEST_CASE("Reliability radial_flow five-zone incentive")  // NOLINT
{
  // SAIDI = 1.85 h/(cust·yr) on the three-section feeder; IRR = 10,
  // IPR = 20 $/yr per h/(cust·yr).  Inc(x) = −IRR (RP − RCP)
  //   + IRR·clip(x − RCP, 0, RP − RCP) + IPR·clip(x − PP, 0, PCP − PP).
  struct Zone
  {
    double rcp, rp, pp, pcp, expected;
  };
  for (const auto& z :
       {
           Zone {.rcp = 2.0,
                 .rp = 3.0,
                 .pp = 4.0,
                 .pcp = 5.0,
                 .expected = -10.0},  // reward cap
           Zone {.rcp = 1.0,
                 .rp = 2.0,
                 .pp = 3.0,
                 .pcp = 4.0,
                 .expected = -1.5},  // reward slope
           Zone {.rcp = 0.5,
                 .rp = 1.0,
                 .pp = 3.0,
                 .pcp = 4.0,
                 .expected = 0.0},  // dead zone
           Zone {.rcp = 0.5,
                 .rp = 1.0,
                 .pp = 1.5,
                 .pcp = 2.0,
                 .expected = 7.0},  // penalty slope
           Zone {.rcp = 0.2,
                 .rp = 0.4,
                 .pp = 0.6,
                 .pcp = 1.0,
                 .expected = 8.0},  // penalty cap
       })
  {
    CAPTURE(z.rcp);
    auto c = three_sections();
    c.zone = std::format(
        R"("eens_cost": 1, "saidi_reward_rate": 10,
           "saidi_penalty_rate": 20, "saidi_reward_cap_point": {},
           "saidi_reward_point": {}, "saidi_penalty_point": {},
           "saidi_penalty_cap_point": {})",
        z.rcp,
        z.rp,
        z.pp,
        z.pcp);
    const auto r = solve_rel(c);
    REQUIRE(r.optimal);
    CHECK(r.has_int);
    // Only the incentive prices SAIDI: in a flat zone the index may sit
    // anywhere in it at no cost (the objective is what is exact).
    CHECK(r.saidi >= 1.85 - 1e-6);
    CHECK(r.inc_saidi.value_or(-999.0) == doctest::Approx(z.expected));
    CHECK_FALSE(r.inc_saifi.has_value());
    CHECK(r.obj == doctest::Approx(11.1 + z.expected));
  }
}

TEST_CASE("Reliability radial_flow continuous_phases")  // NOLINT
{
  SUBCASE("continuous_phases relaxes the zone binaries")
  {
    auto c = three_sections();
    c.model += R"(, "continuous_phases": "all")";
    c.zone = R"("eens_cost": 1, "saifi_reward_rate": 10,
                "saifi_penalty_rate": 20, "saifi_reward_cap_point": 0.2,
                "saifi_reward_point": 0.4, "saifi_penalty_point": 0.5,
                "saifi_penalty_cap_point": 1.0)";
    const auto r = solve_rel(c);
    REQUIRE(r.optimal);
    CHECK_FALSE(r.has_int);
    CHECK(r.inc_saifi.has_value());
  }
}

TEST_CASE("Reliability radial_flow six-bus brute force")  // NOLINT
{
  const auto base = six_bus();
  const auto& all = base.lines;

  // Every spanning tree: both upstream forms must give its FMEA indices.
  std::optional<double> best;
  int ntrees = 0;
  for (unsigned mask = 0; mask < (1U << all.size()); ++mask) {
    if (std::popcount(mask) != base.nbus - 1) {
      continue;
    }
    std::vector<RelLine> tree;
    for (std::size_t i = 0; i < all.size(); ++i) {
      if ((mask & (1U << i)) != 0U) {
        tree.push_back(all[i]);
      }
    }
    const auto f = fmea(base, tree);
    if (!f) {
      continue;
    }
    ++ntrees;
    const double value = f->eens + f->saidi + f->saifi;
    best = best ? std::min(*best, value) : value;
    for (const std::string_view form : {"feeder_label", "first_branch"}) {
      CAPTURE(mask);
      CAPTURE(form);
      auto c = base;
      c.lines = tree;
      c.model += std::format(R"(, "reliability_upstream_form": "{}")", form);
      const auto r = solve_rel(c);
      REQUIRE(r.optimal);
      CHECK(r.eens == doctest::Approx(f->eens));
      CHECK(r.saidi == doctest::Approx(f->saidi));
      CHECK(r.saifi == doctest::Approx(f->saifi));
    }
  }
  CHECK(ntrees > 10);
  REQUIRE(best.has_value());

  SUBCASE("reconfiguration finds the best tree")
  {
    for (const std::string_view form : {"feeder_label", "first_branch"}) {
      CAPTURE(form);
      auto c = base;
      for (auto& l : c.lines) {
        l.switchable = true;
      }
      c.model += std::format(R"(, "reliability_upstream_form": "{}")", form);
      const auto r = solve_rel(c);
      REQUIRE(r.optimal);
      CHECK(r.obj == doctest::Approx(best.value_or(0.0)));
      CHECK(r.eens + r.saidi + r.saifi == doctest::Approx(best.value_or(0.0)));
    }
  }
}

TEST_CASE("Reliability radial_flow tie switching")  // NOLINT
{
  // On the three-section feeder, the switchable tie 2–4 offers a second
  // path to bus 4: closing it instead of 3–4 hangs bus 4 from bus 2.
  auto c = three_sections();
  c.lines.push_back({.uid = 4, .a = 2, .b = 4, .length = 0.5});
  c.lines[2].switchable = true;
  c.lines[3].switchable = true;
  const auto r = solve_rel(c);
  REQUIRE(r.optimal);
  REQUIRE(r.status.size() == 2);
  CHECK(r.status.at(Uid {3}) + r.status.at(Uid {4}) == doctest::Approx(1.0));
  // The short tie (λ 0.05) is better than the 3 km section (λ 0.3).
  CHECK(r.status.at(Uid {4}) == doctest::Approx(1.0));
  RelCase t = c;
  t.lines = {c.lines[0], c.lines[1], c.lines[3]};
  const auto f = fmea(t, t.lines);
  REQUIRE(f.has_value());
  CHECK(r.eens == doctest::Approx(f.value_or(Fmea {}).eens));
  CHECK(r.saidi == doctest::Approx(f.value_or(Fmea {}).saidi));
  CHECK(r.saifi == doctest::Approx(f.value_or(Fmea {}).saifi));
}

TEST_CASE("Reliability radial_flow validation")  // NOLINT
{
  const auto errors_of = [](const RelCase& c)
  {
    auto planning = gtopt::test_json::planning_from_json(rel_json(c));
    const auto v = validate_planning(planning);
    std::string all;
    for (const auto& e : v.errors) {
      all += e;
      all += '\n';
    }
    return all;
  };

  SUBCASE("a clean case has no reliability error")
  {
    CHECK(errors_of(three_sections()).find("reliability") == std::string::npos);
  }

  SUBCASE("parallel circuits are rejected naming the edge")
  {
    auto c = three_sections();
    c.lines.push_back({.uid = 9, .a = 2, .b = 3, .length = 2.0});
    const auto e = errors_of(c);
    CHECK(e.find("parallel circuits") != std::string::npos);
    CHECK(e.find("'l2'") != std::string::npos);
    CHECK(e.find("'l9'") != std::string::npos);
  }

  SUBCASE("the scf radiality form has no parent binaries")
  {
    auto c = three_sections();
    c.model += R"(, "ldf_radiality_form": "scf")";
    CHECK(errors_of(c).find("st_scf") != std::string::npos);
  }

  SUBCASE("exactly one zone")
  {
    auto c = three_sections();
    c.with_zone = false;
    CHECK(errors_of(c).find("exactly one ReliabilityZone")
          != std::string::npos);
  }

  SUBCASE("an unknown mode name")
  {
    auto c = three_sections();
    c.model = R"(, "reliability_mode": "monte_carlo")";
    CHECK(errors_of(c).find("reliability_mode") != std::string::npos);
  }

  SUBCASE("negative data")
  {
    auto c = three_sections();
    c.repair_time = -1.0;
    CHECK(errors_of(c).find("repair_time") != std::string::npos);
  }

  SUBCASE("a five-zone scheme with points out of order fails the build")
  {
    auto c = three_sections();
    c.zone = R"("saidi_reward_rate": 1, "saidi_penalty_rate": 1,
                "saidi_reward_cap_point": 2, "saidi_reward_point": 1,
                "saidi_penalty_point": 3, "saidi_penalty_cap_point": 4)";
    CHECK_THROWS(solve_rel(c));
  }
}
