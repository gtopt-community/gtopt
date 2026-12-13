// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_lindistflow_tiny.cpp
 * @brief     LinDistFlow zero-impedance ties (`tiny_reactance_mode = tie`)
 *
 * Three-bus radial feeder at 23 kV: slack `s` —line `l1` (1 + j2 Ω)→ `m`
 * —line `l2` (r + jx)→ `b` with a 5 MW, pf 0.8 load at `b`.  The lines
 * carry no `voltage` (the LinDistFlow rows use the bus voltage, 23 kV),
 * as the Santiago MV feeders do.  A 23 kV segment of 0.000171 + j0.0003 Ω
 * has |R|/V² = 3.2e-7 and |X|/V² = 5.7e-7, both below the default
 * `dc_line_reactance_threshold` 1e-6: under `tie` its drop row is
 * w_m/t² − w_b = 0 and it is lossless; the feeder then equals the
 * two-bus feeder with `m` and `b` merged.  `dc` keeps the full row.
 */

#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/ac_network.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kTinyR = 0.000171;  ///< Ω, a Santiago 23 kV segment
constexpr double kTinyX = 0.0003;  ///< Ω
constexpr double kV = 23.0;  ///< kV
constexpr double kV2 = kV * kV;

struct Spec
{
  std::string opts {};  ///< extra model options (leading comma)
  double r2 {kTinyR};
  double x2 {kTinyX};
  std::string line2 {};  ///< extra fields of l2 (leading comma)
  bool merged {false};  ///< two-bus feeder, load at m, no l2
  bool losses {false};
};

std::string spec_json(const Spec& s)
{
  const std::string loss_opts = s.losses
      ? R"("use_line_losses": true, "line_losses_mode": "piecewise",
           "loss_segments": 4)"
      : R"("use_line_losses": false)";
  // The line-loss model sizes R / V² by the line voltage (none: 1 kV,
  // the feeder could not be served): the loss cases give it.
  const std::string vfield = s.losses ? R"("voltage": 23, )" : "";
  const std::string bus_b = s.merged
      ? std::string {}
      : std::string {R"(, {"uid": 3, "name": "b", "voltage": 23})"};
  const std::string line2 = s.merged
      ? std::string {}
      : std::format(
            R"(, {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3,
                 {}"resistance": {}, "reactance": {},
                 "tmax_ab": 100,
                 "tmax_ba": 100{}}})",
            vfield,
            s.r2,
            s.x2,
            s.line2);
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000, {}{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_tiny",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 23, "reference_theta": 0}},
      {{"uid": 2, "name": "m", "voltage": 23}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": {}, "lmax": 5, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, {}
        "resistance": 1.0, "reactance": 2.0, "tmax_ab": 100,
        "tmax_ba": 100}}{}
    ]
  }}
}})",
      loss_opts,
      s.opts,
      bus_b,
      s.merged ? 2 : 3,
      vfield,
      line2);
}

struct Out
{
  double obj {0.0};
  double min_abs {0.0};
  int nrows {0};
  int ncols {0};
  std::map<std::string, double> w {};  ///< bus name → w
  std::map<std::string, double> p {};  ///< line name → P
  std::map<std::string, double> q {};  ///< line name → Q
  std::map<std::string, int> nloss {};  ///< line name → loss columns
  /// line name → {flow coefficient, Q coefficient, w_a, w_b} of its
  /// drop row (physical), absent when the line has no drop row
  struct Drop
  {
    double kp {0.0};
    double kq {0.0};
    double wa {0.0};
    double wb {0.0};
  };
  std::map<std::string, Drop> drop {};
  std::map<std::string, bool> lp_tie {};  ///< acpf::is_lp_tie (5-arg)
  std::map<std::string, bool> merged_ac {};  ///< in the AC merge set
};

Out run(const Spec& s)
{
  auto planning = gtopt::test_json::planning_from_json_strict(spec_json(s));
  LpMatrixOptions flat_opts;
  flat_opts.compute_stats = OptBool {true};
  PlanningLP planning_lp(std::move(planning), flat_opts);
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());

  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& sim = sys.system_context().simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto& opts = sys.system_context().options();

  Out out;
  out.obj = li.get_obj_value();
  out.min_abs = li.lp_stats_min_abs();
  out.nrows = static_cast<int>(li.get_numrows());
  out.ncols = static_cast<int>(li.get_numcols());
  const auto sol = li.get_col_sol();
  std::map<Uid, std::optional<ColIndex>> wcol;
  std::map<Uid, const Bus*> bus_of;
  for (const auto& bus : sys.elements<BusLP>()) {
    bus_of[bus.uid()] = &bus.bus();
    const auto& w = bus.vsq_cols_at(scenario, stage);
    if (const auto it = w.find(buid); it != w.end()) {
      wcol[bus.uid()] = it->second;
      out.w[bus.bus().name] = sol[it->second];
    }
  }
  const auto net = acpf::network_from_system(
      sys,
      stage,
      {
          .s_base_mva = 1.0,
          .pu_base_mva = 1.0,
          .zero_impedance = acpf::ZeroImpedanceMode::merge,
      });
  const auto& lines = sys.elements<LineLP>();
  for (const auto& lb : net.merged) {
    out.merged_ac[lines[lb.line].line().name] = true;
  }
  for (const auto& line : lines) {
    const auto& name = line.line().name;
    const auto ua = std::get<Uid>(line.line().bus_a);
    const auto ub = std::get<Uid>(line.line().bus_b);
    out.lp_tie[name] =
        acpf::is_lp_tie(line, stage, opts, *bus_of.at(ua), *bus_of.at(ub));
    std::optional<ColIndex> pcol;
    double p = 0.0;
    if (const auto& fp = line.flowp_cols_at(scenario, stage); fp.contains(buid))
    {
      pcol = fp.at(buid);
      p += sol[fp.at(buid)];
    }
    if (const auto& fn = line.flown_cols_at(scenario, stage); fn.contains(buid))
    {
      p -= sol[fn.at(buid)];
    }
    out.p[name] = p;
    std::optional<ColIndex> qcol;
    if (const auto& q = line.qflow_cols_at(scenario, stage); q.contains(buid)) {
      qcol = q.at(buid);
      out.q[name] = sol[q.at(buid)];
    }
    int nloss = 0;
    nloss += line.lossp_cols_at(scenario, stage).contains(buid) ? 1 : 0;
    out.nloss[name] = nloss;
    const auto& rows = line.vdrop_rows_at(scenario, stage);
    if (const auto it = rows.find(buid); it != rows.end()) {
      Out::Drop d;
      if (pcol) {
        d.kp = li.get_coeff(it->second, *pcol);
      }
      if (qcol) {
        d.kq = li.get_coeff(it->second, *qcol);
      }
      if (const auto wa = wcol[ua]) {
        d.wa = li.get_coeff(it->second, *wa);
      }
      if (const auto wb = wcol[ub]) {
        d.wb = li.get_coeff(it->second, *wb);
      }
      out.drop[name] = d;
    }
  }
  return out;
}

constexpr auto kTie = R"(, "tiny_reactance_mode": "tie")";
constexpr auto kDc = R"(, "tiny_reactance_mode": "dc")";

}  // namespace

TEST_CASE("PlanningOptionsLP::ldf_tie classification")  // NOLINT
{
  PlanningOptions po;
  po.model_options.network_model = "lindistflow";
  po.model_options.use_single_bus = false;
  const PlanningOptionsLP tie(po);
  SUBCASE("both R and X below the floor at the bus voltage")
  {
    CHECK(tie.ldf_tie(kTinyR, kTinyX, std::nullopt, kV));
    // the line voltage wins over the bus voltage
    CHECK_FALSE(tie.ldf_tie(kTinyR, kTinyX, 1.0, kV));
    CHECK(tie.ldf_tie(kTinyR, kTinyX, kV, 1.0));
  }
  SUBCASE("one of R, X above the floor is not a tie")
  {
    CHECK_FALSE(tie.ldf_tie(1.0, kTinyX, std::nullopt, kV));
    CHECK_FALSE(tie.ldf_tie(kTinyR, 1.0, std::nullopt, kV));
    // just above: |X|/V² = 1.01e-6
    CHECK_FALSE(tie.ldf_tie(0.0, 1.01e-6 * kV2, std::nullopt, kV));
    CHECK(tie.ldf_tie(0.0, 0.99e-6 * kV2, std::nullopt, kV));
  }
  SUBCASE("exact zeros and unset impedances are ties")
  {
    CHECK(tie.ldf_tie(0.0, 0.0, std::nullopt, kV));
    CHECK(tie.ldf_tie(std::nullopt, std::nullopt, std::nullopt, kV));
    CHECK(tie.ldf_tie(std::nullopt, -kTinyX, std::nullopt, kV));
  }
  SUBCASE("threshold 0 keeps only exact zeros")
  {
    po.model_options.dc_line_reactance_threshold = 0.0;
    const PlanningOptionsLP o(po);
    CHECK_FALSE(o.ldf_tie(kTinyR, kTinyX, std::nullopt, kV));
    CHECK(o.ldf_tie(0.0, 0.0, std::nullopt, kV));
  }
  SUBCASE("a larger threshold widens the ties")
  {
    po.model_options.dc_line_reactance_threshold = 1e-2;
    const PlanningOptionsLP o(po);
    CHECK(o.ldf_tie(1.0, 2.0, std::nullopt, kV));
  }
  SUBCASE("dc mode never ties")
  {
    po.model_options.tiny_reactance_mode = "dc";
    const PlanningOptionsLP o(po);
    CHECK_FALSE(o.ldf_tie(0.0, 0.0, std::nullopt, kV));
    CHECK_FALSE(o.ldf_tie(kTinyR, kTinyX, std::nullopt, kV));
  }
}

TEST_CASE("PlanningOptionsLP::ldf_branch under the mixed model")  // NOLINT
{
  PlanningOptions po;
  po.model_options.network_model = "lindistflow";
  po.model_options.use_single_bus = false;
  po.model_options.ldf_voltage_max = 50.0;
  const PlanningOptionsLP o(po);
  const Bus hv1 {.uid = Uid {1}, .name = "h1", .voltage = 110.0};
  const Bus hv2 {.uid = Uid {2}, .name = "h2", .voltage = 110.0};
  const Bus mv {.uid = Uid {3}, .name = "m", .voltage = 23.0};
  CHECK_FALSE(o.ldf_branch(hv1, hv2));  // DC zone: θ line
  CHECK(o.ldf_branch(hv1, mv));  // boundary branch
  CHECK(o.ldf_branch(mv, mv));
  PlanningOptions dc;
  CHECK_FALSE(PlanningOptionsLP(dc).ldf_branch(mv, mv));
}

TEST_CASE("LinDistFlow tiny segment collapses to a tie")  // NOLINT
{
  const auto tie = run(Spec {.opts = kTie});
  const auto dc = run(Spec {.opts = kDc});
  const auto merged = run(Spec {.opts = kTie, .merged = true});

  SUBCASE("tie row: w_m − w_b = 0, no R / X coefficients")
  {
    REQUIRE(tie.drop.contains("l2"));
    const auto& d = tie.drop.at("l2");
    CHECK(d.kp == 0.0);
    CHECK(d.kq == 0.0);
    CHECK(d.wa == doctest::Approx(1.0));
    CHECK(d.wb == doctest::Approx(-1.0));
    CHECK(tie.w.at("m") == doctest::Approx(tie.w.at("b")));
    // l1 is untouched
    REQUIRE(tie.drop.contains("l1"));
    CHECK(tie.drop.at("l1").kp == doctest::Approx(-2.0 / kV2));
    CHECK(tie.drop.at("l1").kq == doctest::Approx(-4.0 / kV2));
  }

  SUBCASE("dc mode keeps the full drop row (legacy, unchanged)")
  {
    REQUIRE(dc.drop.contains("l2"));
    const auto& d = dc.drop.at("l2");
    CHECK(d.kp == doctest::Approx(-2.0 * kTinyR / kV2).epsilon(1e-12));
    CHECK(d.kq == doctest::Approx(-2.0 * kTinyX / kV2).epsilon(1e-12));
    CHECK(d.wa == doctest::Approx(1.0));
    CHECK(d.wb == doctest::Approx(-1.0));
    // same LP shape: the tie only drops coefficients
    CHECK(dc.nrows == tie.nrows);
    CHECK(dc.ncols == tie.ncols);
    CHECK_FALSE(dc.lp_tie.at("l2"));
  }

  SUBCASE("tie feeder equals the merged-bus feeder")
  {
    CHECK(tie.obj == doctest::Approx(merged.obj));
    CHECK(tie.w.at("m") == doctest::Approx(merged.w.at("m")));
    CHECK(tie.w.at("b") == doctest::Approx(merged.w.at("m")));
    CHECK(tie.p.at("l1") == doctest::Approx(merged.p.at("l1")));
    CHECK(tie.q.at("l1") == doctest::Approx(merged.q.at("l1")));
    // the tie still carries the load, P and Q in both balances
    CHECK(tie.p.at("l2") == doctest::Approx(5.0));
    CHECK(tie.q.at("l2") == doctest::Approx(3.75));
    // closed form: w_m = 1 − 2(1·5 + 2·3.75)/23²
    CHECK(merged.w.at("m") == doctest::Approx(1.0 - (25.0 / kV2)));
  }

  SUBCASE("dc mode differs from the merged feeder by the tiny drop")
  {
    const double drop = 2.0 * ((kTinyR * 5.0) + (kTinyX * 3.75)) / kV2;
    CHECK(dc.w.at("m") - dc.w.at("b") == doctest::Approx(drop));
  }

  SUBCASE("LP min |coeff| rises")
  {
    CHECK(dc.min_abs <= 2.0 * kTinyR / kV2 * (1.0 + 1e-9));
    CHECK(tie.min_abs > 10.0 * dc.min_abs);
  }

  SUBCASE("the AC check merges the LinDistFlow tie, as a Kirchhoff tie")
  {
    CHECK(tie.lp_tie.at("l2"));
    CHECK_FALSE(tie.lp_tie.at("l1"));
    CHECK(tie.merged_ac.contains("l2"));
    CHECK_FALSE(tie.merged_ac.contains("l1"));
    CHECK_FALSE(dc.merged_ac.contains("l2"));
  }
}

TEST_CASE("LinDistFlow tie is the default mode")  // NOLINT
{
  const auto def = run(Spec {});
  const auto tie = run(Spec {.opts = kTie});
  REQUIRE(def.drop.contains("l2"));
  CHECK(def.drop.at("l2").kp == 0.0);
  CHECK(def.drop.at("l2").kq == 0.0);
  CHECK(def.obj == doctest::Approx(tie.obj));
}

TEST_CASE("LinDistFlow line just above the tie floor is unaffected")  // NOLINT
{
  // |R|/V² = 0 (tiny), |X|/V² = 2e-6: one side above → not a tie
  const double x = 2e-6 * kV2;
  const auto tie = run(Spec {.opts = kTie, .r2 = 0.0, .x2 = x});
  const auto dc = run(Spec {.opts = kDc, .r2 = 0.0, .x2 = x});
  REQUIRE(tie.drop.contains("l2"));
  CHECK(tie.drop.at("l2").kq == doctest::Approx(-2.0 * x / kV2));
  CHECK(tie.drop.at("l2").kq == doctest::Approx(dc.drop.at("l2").kq));
  CHECK(tie.obj == doctest::Approx(dc.obj));
  CHECK(tie.w.at("b") == doctest::Approx(dc.w.at("b")));
  CHECK_FALSE(tie.lp_tie.at("l2"));
  // R tiny, X normal
  const auto rx = run(Spec {.opts = kTie, .r2 = kTinyR, .x2 = 0.5});
  CHECK(rx.drop.at("l2").kp == doctest::Approx(-2.0 * kTinyR / kV2));
  CHECK(rx.drop.at("l2").kq == doctest::Approx(-1.0 / kV2));
}

TEST_CASE("LinDistFlow tie keeps the tap ratio")  // NOLINT
{
  const auto r = run(Spec {.opts = kTie, .line2 = R"(, "tap_ratio": 0.95)"});
  REQUIRE(r.drop.contains("l2"));
  CHECK(r.drop.at("l2").wa == doctest::Approx(1.0 / (0.95 * 0.95)));
  CHECK(r.drop.at("l2").kp == 0.0);
  CHECK(r.w.at("b") == doctest::Approx(r.w.at("m") / (0.95 * 0.95)));
}

TEST_CASE("LinDistFlow tie is lossless")  // NOLINT
{
  const auto tie = run(Spec {.opts = kTie, .losses = true});
  const auto merged = run(Spec {.opts = kTie, .merged = true, .losses = true});
  const auto dc = run(Spec {.opts = kDc, .losses = true});
  CHECK(tie.nloss.at("l2") == 0);
  CHECK(tie.nloss.at("l1") == 1);
  CHECK(dc.nloss.at("l2") == 1);
  // generation = load + l1's loss only: the merged feeder's cost (all
  // served: well below the 5000 of unserved load)
  CHECK(tie.obj == doctest::Approx(merged.obj));
  CHECK(tie.obj < 300.0);
  CHECK(tie.obj > 250.0);  // 5 MW at 50 $/MWh plus l1's loss
  CHECK(tie.p.at("l2") == doctest::Approx(5.0));
  SUBCASE("tie_line_losses = true keeps the loss model (legacy)")
  {
    const auto kept = run(Spec {
        .opts = R"(, "tiny_reactance_mode": "tie", "tie_line_losses": true)",
        .losses = true,
    });
    CHECK(kept.nloss.at("l2") == 1);
    REQUIRE(kept.drop.contains("l2"));
    CHECK(kept.drop.at("l2").kp == 0.0);  // the drop row is still a tie
  }
}

TEST_CASE("LinDistFlow open tiny line still decouples")  // NOLINT
{
  const auto r = run(Spec {.opts = kTie, .line2 = R"(, "in_service": 0)"});
  CHECK_FALSE(r.drop.contains("l2"));
  CHECK_FALSE(r.q.contains("l2"));
}

TEST_CASE("LinDistFlow tie on a candidate line")  // NOLINT
{
  // l2 is a candidate (no installed capacity): built, it must behave as
  // the tie; its hull rows have no drop terms and are not emitted.
  const std::string cand =
      R"(, "capacity": 0, "expcap": 100, "expmod": 1, "capmax": 100,
           "integer_expmod": true, "annual_capcost": 1)";
  const auto tie = run(Spec {.opts = kTie, .line2 = cand});
  const auto merged = run(Spec {.opts = kTie, .merged = true});
  CHECK(tie.p.at("l2") == doctest::Approx(5.0));
  CHECK(tie.w.at("b") == doctest::Approx(tie.w.at("m")));
  CHECK(tie.w.at("m") == doctest::Approx(merged.w.at("m")));
  CHECK(tie.obj >= merged.obj);
}
