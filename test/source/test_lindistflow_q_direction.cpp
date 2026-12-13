// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_q_direction.cpp
 * @brief     `line_direction_mode`: the reactive-flow certificate of
 *            radial LinDistFlow lines
 *
 * Each bus is classed by the sign of the reactive injections it can
 * take (demand: withdraw at pf > 0; capacitor: inject; reactor:
 * withdraw; generator: by its Q range or fixed power factor; shunts by
 * sign).  `line_direction::classify` on those classes certifies the Q
 * direction of bridge lines, independently of the P direction.  Under
 * `structural` a certified `Line.qflow` is bounded to [0, Qmax] or
 * [−Qmax, 0] and its opposite reactive-loss piece is not built.
 *
 * Feeder: s (source, Q both) —l1— m (2 MW load, pf 0.9) —l2— b, where
 * b carries the elements of each case.
 */

#include <cmath>
#include <format>
#include <map>
#include <string>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/line_direction.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

using line_direction::Verdict;

struct QdSpec
{
  std::string mode {"structural"};  ///< line_direction_mode
  std::string at_b {};  ///< extra elements at bus b (JSON arrays)
  std::string opts {};  ///< extra model options (leading comma)
  std::string line2 {};  ///< extra fields of l2 (leading comma)
};

/// The case JSON: `at_b` holds `"generator_b": [...]`-style fragments
/// spliced into the generator / demand / capacitor arrays.
std::string qd_json(const QdSpec& s,
                    std::string_view gen_b,
                    std::string_view dem_b,
                    std::string_view cap_b)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "network_model": "lindistflow",
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "line_direction_mode": "{}"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "qd",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 12, "reference_theta": 0,
        "vmin_pu": 1.0, "vmax_pu": 1.0}},
      {{"uid": 2, "name": "m", "voltage": 12, "vmin_pu": 0.9,
        "vmax_pu": 1.1}},
      {{"uid": 3, "name": "b", "voltage": 12, "vmin_pu": 0.9,
        "vmax_pu": 1.1}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "dm", "bus": 2, "lmax": 2, "power_factor": 0.9}}{}
    ],
    "capacitor_array": [{}],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 12,
        "resistance": 0.5, "reactance": 0.8, "tmax_ab": 20,
        "tmax_ba": 20}},
      {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3, "voltage": 12,
        "resistance": 0.4, "reactance": 0.6, "tmax_ab": 10,
        "tmax_ba": 10{}}}
    ]
  }}
}})",
      s.mode,
      s.opts,
      gen_b,
      dem_b,
      cap_b,
      s.line2);
}

struct QdCase
{
  std::string gen_b {};
  std::string dem_b {};
  std::string cap_b {};
};

QdCase inductive()
{
  return QdCase {
      .dem_b = R"(, {"uid": 2, "name": "db", "bus": 3, "lmax": [[3, 4]],
                   "power_factor": 0.8})",
  };
}
QdCase cap_and_load()
{
  return QdCase {
      .dem_b = inductive().dem_b,
      .cap_b = R"({"uid": 1, "name": "cb", "bus": 3, "capacity": 1})",
  };
}
QdCase cap_only()
{
  return QdCase {
      .cap_b = R"({"uid": 1, "name": "cb", "bus": 3, "capacity": 1})",
  };
}
QdCase pv_unity()
{
  return QdCase {
      .gen_b = R"(, {"uid": 2, "name": "pv", "bus": 3, "gcost": 0,
                   "pmax": 6, "power_factor": 1.0})",
      .dem_b = inductive().dem_b,
  };
}
QdCase pv_inverter()
{
  return QdCase {
      .gen_b = R"(, {"uid": 2, "name": "pv", "bus": 3, "gcost": 0,
                   "pmax": 6, "capacity": 6, "q_capability_pu": 0.44})",
      .dem_b = inductive().dem_b,
  };
}

struct QdOut
{
  std::map<std::string, Verdict> p {};  ///< P verdict per line
  std::map<std::string, Verdict> q {};  ///< Q verdict per line
  std::map<std::string, std::pair<double, double>> qbox {};  ///< block 1
  double obj {0.0};
  std::map<std::string, double> w {};  ///< bus w, block 2
  int free_cols {0};
  int qlossdir_cols {0};
};

QdOut qd_run(const QdCase& c, const QdSpec& s, bool solve = true)
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      qd_json(s, c.gen_b, c.dem_b, c.cap_b));
  LpMatrixOptions mopts;
  mopts.col_with_names = true;
  mopts.col_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), mopts);
  QdOut out;
  auto& sys = planning_lp.systems().front().front();
  const auto& ctx = sys.system_context();
  for (const auto& line : sys.elements<LineLP>()) {
    const auto d = ctx.line_decision(line.uid());
    out.p[line.line().name] = d.verdict;
    out.q[line.line().name] = d.q_verdict;
  }
  if (!solve) {
    return out;
  }
  REQUIRE(planning_lp.resolve().has_value());
  auto& li = sys.linear_interface();
  const auto& sim = ctx.simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  out.obj = li.get_obj_value();
  const auto lo = li.get_col_low();
  const auto up = li.get_col_upp();
  const double inf = li.infinity();
  for (std::size_t c = 0; std::cmp_less(c, li.get_numcols()); ++c) {
    if (lo[c] <= -inf && up[c] >= inf) {
      ++out.free_cols;
    }
  }
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains("qlossdir")) {
      ++out.qlossdir_cols;
    }
  }
  const auto b1 = stage.blocks().front().uid();
  for (const auto& line : sys.elements<LineLP>()) {
    const auto& qc = line.qflow_cols_at(scenario, stage);
    if (const auto it = qc.find(b1); it != qc.end()) {
      const auto k = static_cast<std::size_t>(it->second.value_of());
      out.qbox[line.line().name] = {lo[k], up[k]};
    }
  }
  const auto sol = li.get_col_sol();
  const auto b2 = stage.blocks().back().uid();
  for (const auto& bus : sys.elements<BusLP>()) {
    const auto& wc = bus.vsq_cols_at(scenario, stage);
    if (const auto it = wc.find(b2); it != wc.end()) {
      out.w[bus.bus().name] =
          sol[static_cast<std::size_t>(it->second.value_of())];
    }
  }
  return out;
}

void check_same_optimum(const QdOut& off, const QdOut& on)
{
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  for (const auto& [bus, w] : off.w) {
    CAPTURE(bus);
    CHECK(on.w.at(bus) == doctest::Approx(w).epsilon(1e-7));
  }
  CHECK(on.free_cols <= off.free_cols);
}

}  // namespace

TEST_CASE("LDF Q direction: inductive leaf is one-way")  // NOLINT
{
  const auto off = qd_run(inductive(), QdSpec {.mode = "off"});
  const auto on = qd_run(inductive(), QdSpec {});
  CHECK(off.q.at("l1") == Verdict::both);
  CHECK(on.q.at("l1") == Verdict::ab);
  CHECK(on.q.at("l2") == Verdict::ab);
  // the P certificate is the same one
  CHECK(on.p.at("l1") == Verdict::ab);
  CHECK(on.p.at("l2") == Verdict::ab);
  // Q ∈ [0, Qmax], Qmax the polygon box (n = 8 circumscribed: 1·rating)
  CHECK(on.qbox.at("l2").first == 0.0);
  CHECK(on.qbox.at("l2").second == doctest::Approx(10.0));
  CHECK(on.qbox.at("l1").second == doctest::Approx(20.0));
  CHECK(off.qbox.at("l2").first <= -1e20);
  check_same_optimum(off, on);
  CHECK(on.free_cols < off.free_cols);
}

TEST_CASE("LDF Q direction: capacitor leaf")  // NOLINT
{
  SUBCASE("capacitor + load: both")
  {
    const auto on = qd_run(cap_and_load(), QdSpec {});
    CHECK(on.q.at("l2") == Verdict::both);
    CHECK(on.q.at("l1") == Verdict::both);
    CHECK(on.p.at("l2") == Verdict::ab);
    check_same_optimum(qd_run(cap_and_load(), QdSpec {.mode = "off"}), on);
  }
  SUBCASE("capacitor alone: Q flows out of the leaf")
  {
    const auto on = qd_run(cap_only(), QdSpec {});
    CHECK(on.q.at("l2") == Verdict::ba);
    CHECK(on.qbox.at("l2").second == 0.0);
    CHECK(on.qbox.at("l2").first == doctest::Approx(-10.0));
    // P dead end: kept under LinDistFlow (no P decision)
    CHECK(on.p.at("l2") == Verdict::both);
    CHECK(on.q.at("l1") == Verdict::both);  // m loads, b injects
    check_same_optimum(qd_run(cap_only(), QdSpec {.mode = "off"}), on);
  }
  SUBCASE("a reactor (q_step < 0) withdraws")
  {
    const QdCase reactor {
        .cap_b = R"({"uid": 1, "name": "rb", "bus": 3, "capacity": 1,
                     "q_step": -1})",
    };
    CHECK(qd_run(reactor, QdSpec {}, /*solve=*/false).q.at("l2")
          == Verdict::ab);
  }
}

TEST_CASE("LDF Q direction: PV leaf")  // NOLINT
{
  SUBCASE("unity pf: P both, Q withdraw")
  {
    const auto off = qd_run(pv_unity(), QdSpec {.mode = "off"});
    const auto on = qd_run(pv_unity(), QdSpec {});
    CHECK(on.p.at("l2") == Verdict::both);
    CHECK(on.q.at("l2") == Verdict::ab);
    CHECK(on.q.at("l1") == Verdict::ab);
    check_same_optimum(off, on);
  }
  SUBCASE("inverter with Q capability (volt-var class): Q both")
  {
    const auto on = qd_run(pv_inverter(), QdSpec {}, /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::both);
    CHECK(on.q.at("l1") == Verdict::both);
  }
  SUBCASE("qmin >= 0: an injector")
  {
    const QdCase pv_q {
        .gen_b = R"(, {"uid": 2, "name": "pv", "bus": 3, "gcost": 0,
                       "pmax": 6, "qmin": 0, "qmax": 2})",
    };
    CHECK(qd_run(pv_q, QdSpec {}, /*solve=*/false).q.at("l2") == Verdict::ba);
  }
  SUBCASE("leading power factor absorbs")
  {
    const QdCase pv_lead {
        .gen_b = R"(, {"uid": 2, "name": "pv", "bus": 3, "gcost": 0,
                       "pmax": 6, "power_factor": -0.95})",
    };
    CHECK(qd_run(pv_lead, QdSpec {}, /*solve=*/false).q.at("l2")
          == Verdict::ab);
  }
}

TEST_CASE("LDF Q direction: shunts and booked losses")  // NOLINT
{
  SUBCASE("line charging injects at both ends")
  {
    const auto on = qd_run(
        inductive(), QdSpec {.line2 = R"(, "shunt_q": 0.5)"}, /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::both);  // b: load + charging
  }
  SUBCASE("a booked reactive loss withdraws")
  {
    const auto on = qd_run(cap_only(),
                           QdSpec {.line2 = R"(, "ldf_qloss_b": 0.1)"},
                           /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::both);  // b: capacitor + loss
  }
}

TEST_CASE("LDF Q direction: modes, overrides, protection")  // NOLINT
{
  SUBCASE("report logs, applies nothing")
  {
    const auto r =
        qd_run(inductive(), QdSpec {.mode = "report"}, /*solve=*/false);
    CHECK(r.q.at("l2") == Verdict::both);
    CHECK(r.p.at("l2") == Verdict::both);
  }
  SUBCASE("explicit flow_direction is P-only")
  {
    const auto on = qd_run(inductive(),
                           QdSpec {.line2 = R"(, "flow_direction": "both")"},
                           /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::ab);
  }
  SUBCASE("an AC correction loop turns the Q certificate off")
  {
    const auto on = qd_run(inductive(),
                           QdSpec {.opts = R"(, "ldf_ac_check": "slp")"},
                           /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::both);
    CHECK(on.p.at("l2") == Verdict::ab);
  }
  SUBCASE("a switchable line is not Q-certified")
  {
    const auto on = qd_run(inductive(),
                           QdSpec {.line2 = R"(, "switchable": true)"},
                           /*solve=*/false);
    CHECK(on.q.at("l2") == Verdict::both);
  }
}

TEST_CASE("LDF Q direction drops the opposite reactive-loss piece")  // NOLINT
{
  const std::string seg = R"(, "ldf_q_loss_segments": 4)";
  const auto off = qd_run(inductive(), QdSpec {.mode = "off", .opts = seg});
  const auto on = qd_run(inductive(), QdSpec {.opts = seg});
  // 2 lines × 2 blocks: one piece fewer per (line, block)
  CHECK(off.qlossdir_cols - on.qlossdir_cols == 4);
  check_same_optimum(off, on);
}
