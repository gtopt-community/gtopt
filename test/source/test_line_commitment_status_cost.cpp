// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_commitment_status_cost.cpp — ``LineCommitment.status_cost``,
// the energised-hour cost [$/h] that prices every hour a switchable line
// stays CLOSED (public safety power shutoff, wildfire ignition risk):
//
//   objective += status_cost[s,t,b] · duration_b · u_l[s,t,b]
//
// Tests pin:
//   1) JSON round-trip (scalar and per-(scenario, stage, block) array)
//   2) Validation: negative rejected, zero accepted
//   3) Unused field leaves the LP unchanged (same columns, rows, costs)
//   4) 1-line feeder, analytic: the line opens iff status_cost > VOLL·D
//      (also with a 2 h block: the threshold is per hour)
//   5) Per-block and per-scenario schedules open the line only in the
//      expensive block / scenario
//   6) Meshed 3-bus ring, both Kirchhoff modes: the priced line is a
//      true open circuit (flow 0, KVL dropped, the other two lines carry
//      the whole transfer) — unlike a zero rating, which keeps the KVL
//      row and blocks the parallel path
//   6b) B→A-oriented lossless line: the signed flow is gated both ways
//   7) Rhodes-Ntaimo-Roald optimal power shutoff on PowerModelsWildfire's
//      case5_risk_sys2: same shutoff set and served load as the
//      reference implementation's published test
//
// Skipped (solve subset) when no MIP solver is loaded.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_line_commitment.hpp>
#include <gtopt/line_commitment.hpp>
#include <gtopt/line_commitment_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool tlsc_mip_available()
{
  auto& reg = SolverRegistry::instance();
  if (!reg.has_mip_solver()) {
    return false;
  }
  for (const auto& name : reg.available_solvers()) {
    if (reg.supports_mip(name)) {
      return true;
    }
  }
  return false;
}

// ── 1-line feeder ────────────────────────────────────────────────────
//
// Free generator g1 at b1 serves a 100 MW load at b2 through l1_2
// (transport mode).  VOLL = demand_fail_cost = 1000 $/MWh.  Keeping the
// line closed costs ``status_cost`` $/h; opening it sheds the load at
// 1000 · 100 = 100 000 $/h.  ``extra_lc`` is spliced into the
// LineCommitment object, ``sim`` replaces the simulation block.
[[nodiscard]] std::string tlsc_feeder_json(std::string_view extra_lc,
                                           std::string_view sim = {})
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": false,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "continuous_phases": "none"
      }
    },
    "simulation": )";
  if (sim.empty()) {
    out += R"({
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    })";
  } else {
    out += sim;
  }
  out += R"(,
    "system": {
      "name": "psps_feeder",
      "bus_array": [
        { "uid": 1, "name": "b1" },
        { "uid": 2, "name": "b2" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 0, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d2", "bus": "b2", "lmax": 100.0 }
      ],
      "line_array": [
        { "uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2",
          "tmax_ab": 200, "tmax_ba": 200 }
      ],
      "line_commitment_array": [
        { "uid": 1, "name": "l1_2_psps", "line": "l1_2")";
  out += extra_lc;
  out += R"( }
      ]
    }
  })";
  return out;
}

/// Replace the first occurrence of ``from`` by ``to``.
[[nodiscard]] std::string tlsc_replace(std::string s,
                                       std::string_view from,
                                       std::string_view to)
{
  const auto pos = s.find(from);
  REQUIRE(pos != std::string::npos);
  s.replace(pos, from.size(), to);
  return s;
}

struct FeederResult
{
  double obj {};
  std::optional<double> u;
};

/// Solve the feeder and return the objective and ``u_l`` of
/// (scenario ``si``, block ``bi``) of the single stage.
[[nodiscard]] FeederResult tlsc_solve(const std::string& json,
                                      std::size_t si = 0,
                                      std::size_t bi = 0)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  PlanningLP planning_lp(solver_test::with_mip_solver(std::move(planning)));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  FeederResult res {
      .obj = sys.linear_interface().get_obj_value(),
      .u = std::nullopt,
  };
  const auto& scenario = sys.scene().scenarios()[si];
  const auto& stage = sys.phase().stages()[0];
  const auto buid = stage.blocks()[bi].uid();
  const auto& lcs = sys.elements<LineCommitmentLP>();
  REQUIRE(lcs.size() == 1);
  if (const auto col = lcs.front().lookup_status_col(scenario, stage, buid)) {
    res.u = sys.linear_interface().get_col_sol()[*col];
  }
  return res;
}

// ── Meshed 3-bus ring ────────────────────────────────────────────────
//
// g1 at b1 (free, 500 MW) serves 90 MW at b3.  Lines l12, l23, l13 have
// equal reactance, so with every line closed KVL splits the transfer
// 2/3 on the direct path l13 (60 MW) and 1/3 on l12 → l23 (30 MW).
// l13 carries a LineCommitment; the other two lines are fixed.
[[nodiscard]] std::string tlsc_ring_json(std::string_view kirchhoff_mode,
                                         std::string_view l13_extra,
                                         std::string_view lc_extra,
                                         bool with_lc)
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": ")";
  out += kirchhoff_mode;
  out += R"(",
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "continuous_phases": "none"
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "psps_ring",
      "bus_array": [
        { "uid": 1, "name": "b1" },
        { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 0, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d3", "bus": "b3", "lmax": 90.0 }
      ],
      "line_array": [
        { "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 200, "tmax_ba": 200 },
        { "uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 200, "tmax_ba": 200 },
        { "uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
          "reactance": 0.1)";
  out += l13_extra;
  out += R"( }
      ])";
  if (with_lc) {
    out += R"(,
      "line_commitment_array": [
        { "uid": 1, "name": "l13_psps", "line": "l13")";
    out += lc_extra;
    out += R"( }
      ])";
  }
  out += R"(
    }
  })";
  return out;
}

struct RingResult
{
  double obj {};
  double f12 {};
  double f23 {};
  double f13 {};
};

[[nodiscard]] double tlsc_line_flow(SystemLP& sys, std::string_view name)
{
  const auto& scenario = sys.scene().scenarios()[0];
  const auto& stage = sys.phase().stages()[0];
  const auto buid = stage.blocks()[0].uid();
  const auto sol = sys.linear_interface().get_col_sol();
  for (const auto& line : sys.elements<LineLP>()) {
    if (line.line().name != name) {
      continue;
    }
    double flow = 0.0;
    const auto& fp = line.flowp_cols_at(scenario, stage);
    if (const auto it = fp.find(buid); it != fp.end()) {
      flow += sol[it->second];
    }
    const auto& fn = line.flown_cols_at(scenario, stage);
    if (const auto it = fn.find(buid); it != fn.end()) {
      flow -= sol[it->second];
    }
    return flow;
  }
  FAIL("line not found");
  return 0.0;
}

[[nodiscard]] RingResult tlsc_solve_ring(const std::string& json)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  PlanningLP planning_lp(solver_test::with_mip_solver(std::move(planning)));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  const auto obj = sys.linear_interface().get_obj_value();
  const auto f12 = tlsc_line_flow(sys, "l12");
  const auto f23 = tlsc_line_flow(sys, "l23");
  const auto f13 = tlsc_line_flow(sys, "l13");
  return RingResult {
      .obj = obj,
      .f12 = f12,
      .f23 = f23,
      .f13 = f13,
  };
}

}  // namespace

// ── (1) JSON round-trip ─────────────────────────────────────────────

TEST_CASE("LineCommitment status_cost JSON round-trip")  // NOLINT
{
  SUBCASE("scalar")
  {
    constexpr std::string_view json =
        R"({"uid":1,"name":"lc","line":"l1","status_cost":250.5})";
    const auto lc = daw::json::from_json<LineCommitment>(json);
    REQUIRE(lc.status_cost.has_value());
    CHECK(std::get<Real>(lc.status_cost.value_or(0.0))
          == doctest::Approx(250.5));
    const auto back = daw::json::to_json(lc);
    CHECK(back.contains(R"("status_cost":250.5)"));
  }

  SUBCASE("per (scenario, stage, block)")
  {
    constexpr std::string_view json =
        R"({"uid":1,"name":"lc","line":"l1",)"
        R"("status_cost":[[[10.0,20.0]],[[30.0,40.0]]]})";
    const auto lc = daw::json::from_json<LineCommitment>(json);
    REQUIRE(lc.status_cost.has_value());
    const auto back = daw::json::to_json(lc);
    const auto lc2 = daw::json::from_json<LineCommitment>(back);
    CHECK(lc2.status_cost.has_value());
  }

  SUBCASE("absent stays unset")
  {
    constexpr std::string_view json = R"({"uid":1,"name":"lc","line":"l1"})";
    const auto lc = daw::json::from_json<LineCommitment>(json);
    CHECK_FALSE(lc.status_cost.has_value());
    CHECK_FALSE(daw::json::to_json(lc).contains("status_cost"));
  }
}

// ── (2) Validation ──────────────────────────────────────────────────

TEST_CASE("LineCommitment status_cost validation")  // NOLINT
{
  SUBCASE("negative rejected")
  {
    Planning planning;
    planning.merge(
        parse_planning_json(tlsc_feeder_json(R"(, "status_cost": -1.0)")));
    const auto result = validate_planning(planning);
    bool found = false;
    for (const auto& err : result.errors) {
      found = found || err.contains("status_cost");
    }
    CHECK(found);
  }

  SUBCASE("zero accepted")
  {
    Planning planning;
    planning.merge(
        parse_planning_json(tlsc_feeder_json(R"(, "status_cost": 0.0)")));
    const auto result = validate_planning(planning);
    for (const auto& err : result.errors) {
      CHECK_FALSE(err.contains("status_cost"));
    }
  }
}

// ── (3) Unused field leaves the LP unchanged ────────────────────────

TEST_CASE("LineCommitment status_cost unset or zero: LP unchanged")  // NOLINT
{
  if (!tlsc_mip_available()) {
    MESSAGE("no MIP solver loaded; skipping");
    return;
  }
  const auto build = [](const std::string& json)
  {
    Planning planning;
    planning.merge(parse_planning_json(json));
    PlanningLP planning_lp(solver_test::with_mip_solver(std::move(planning)));
    REQUIRE(planning_lp.resolve().has_value());
    auto& li = planning_lp.systems().front().front().linear_interface();
    const auto costs = li.get_col_cost();
    return std::tuple {
        li.get_numcols(),
        li.get_numrows(),
        std::vector<double>(costs.begin(), costs.end()),
    };
  };

  const auto [nc0, nr0, c0] = build(tlsc_feeder_json(""));
  const auto [nc1, nr1, c1] = build(tlsc_feeder_json(R"(, "status_cost": 0)"));
  CHECK(nc0 == nc1);
  CHECK(nr0 == nr1);
  REQUIRE(c0.size() == c1.size());
  for (std::size_t i = 0; i < c0.size(); ++i) {
    CHECK(c0[i] == c1[i]);
  }

  // A positive price changes exactly one coefficient: u_l's.
  const auto [nc2, nr2, c2] =
      build(tlsc_feeder_json(R"(, "status_cost": 5000)"));
  CHECK(nc2 == nc0);
  CHECK(nr2 == nr0);
  REQUIRE(c2.size() == c0.size());
  int changed = 0;
  for (std::size_t i = 0; i < c0.size(); ++i) {
    changed += c0[i] != c2[i] ? 1 : 0;
  }
  CHECK(changed == 1);
}

// ── (4) Analytic 1-line feeder ──────────────────────────────────────

TEST_CASE("LineCommitment status_cost: feeder opens iff price > VOLL x load")
{
  if (!tlsc_mip_available()) {
    MESSAGE("Skipping MIP solve — no MIP solver available");
    return;
  }

  // VOLL · D = 1000 $/MWh · 100 MW = 100 000 $/h.
  SUBCASE("below the threshold: energised, pays status_cost")
  {
    const auto r = tlsc_solve(tlsc_feeder_json(R"(, "status_cost": 99000)"));
    CHECK(r.u.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(99'000.0).epsilon(1e-6));
  }

  SUBCASE("above the threshold: de-energised, sheds the load")
  {
    const auto r = tlsc_solve(tlsc_feeder_json(R"(, "status_cost": 101000)"));
    CHECK(r.u.value_or(-1.0) == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(100'000.0).epsilon(1e-6));
  }

  SUBCASE("2 h block: the threshold is per hour, the cost doubles")
  {
    constexpr std::string_view sim = R"({
      "block_array": [{ "uid": 1, "duration": 2 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    })";
    const auto closed =
        tlsc_solve(tlsc_feeder_json(R"(, "status_cost": 99000)", sim));
    CHECK(closed.u.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(closed.obj == doctest::Approx(198'000.0).epsilon(1e-6));
    const auto open =
        tlsc_solve(tlsc_feeder_json(R"(, "status_cost": 101000)", sim));
    CHECK(open.u.value_or(-1.0) == doctest::Approx(0.0));
    CHECK(open.obj == doctest::Approx(200'000.0).epsilon(1e-6));
  }

  SUBCASE("B->A oriented line: the signed lossless flow is gated too")
  {
    // l2_1 runs b2 → b1, so the served flow is negative.  A lossless
    // line has one signed flow column; an open breaker must pin it to 0
    // in both directions (regression: only f ≤ F·u was stamped).
    const auto json =
        tlsc_replace(tlsc_feeder_json(R"(, "status_cost": 101000)"),
                     R"("bus_a": "b1", "bus_b": "b2")",
                     R"("bus_a": "b2", "bus_b": "b1")");
    const auto r = tlsc_solve(json);
    CHECK(r.u.value_or(-1.0) == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(100'000.0).epsilon(1e-6));
  }

  SUBCASE("status_cost 0 with a LineCommitment: same as no price")
  {
    const auto r = tlsc_solve(tlsc_feeder_json(R"(, "status_cost": 0)"));
    CHECK(r.u.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(0.0).epsilon(1e-6));
  }
}

// ── (5) Per-block and per-scenario schedules ────────────────────────

TEST_CASE("LineCommitment status_cost: block and scenario schedules")
{
  if (!tlsc_mip_available()) {
    MESSAGE("Skipping MIP solve — no MIP solver available");
    return;
  }

  SUBCASE("two blocks: open only in the high-risk block")
  {
    constexpr std::string_view sim = R"({
      "block_array": [{ "uid": 1, "duration": 1 },
                      { "uid": 2, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 2,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    })";
    const auto json =
        tlsc_feeder_json(R"(, "status_cost": [[[50000, 150000]]])", sim);
    const auto b1 = tlsc_solve(json, 0, 0);
    const auto b2 = tlsc_solve(json, 0, 1);
    CHECK(b1.u.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(b2.u.value_or(-1.0) == doctest::Approx(0.0));
    // 50 000 (closed, block 1) + 100 000 (shed, block 2).
    CHECK(b1.obj == doctest::Approx(150'000.0).epsilon(1e-6));
  }

  SUBCASE("two scenarios: open only in the fire-weather scenario")
  {
    constexpr std::string_view sim = R"({
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 0.5 },
                         { "uid": 2, "probability_factor": 0.5 }]
    })";
    const auto json =
        tlsc_feeder_json(R"(, "status_cost": [[[50000]], [[150000]]])", sim);
    const auto s1 = tlsc_solve(json, 0, 0);
    const auto s2 = tlsc_solve(json, 1, 0);
    CHECK(s1.u.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(s2.u.value_or(-1.0) == doctest::Approx(0.0));
    // 0.5 · 50 000 + 0.5 · 100 000.
    CHECK(s1.obj == doctest::Approx(75'000.0).epsilon(1e-6));
  }
}

// ── (6) Meshed ring, both Kirchhoff modes ───────────────────────────

TEST_CASE("LineCommitment status_cost: meshed ring opens a true circuit")
{
  if (!tlsc_mip_available()) {
    MESSAGE("Skipping MIP solve — no MIP solver available");
    return;
  }

  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);

    // Baseline: all closed, KVL splits 60 / 30 MW.
    const auto base = tlsc_solve_ring(tlsc_ring_json(
        mode, R"(, "tmax_ab": 200, "tmax_ba": 200)", "", /*with_lc=*/false));
    CHECK(base.f13 == doctest::Approx(60.0).epsilon(1e-6));
    CHECK(base.f12 == doctest::Approx(30.0).epsilon(1e-6));
    CHECK(base.obj == doctest::Approx(0.0).epsilon(1e-6));

    // Priced l13: opening it costs nothing (the l12 → l23 path carries
    // all 90 MW) and saves the price, so the breaker opens.  The open
    // line decouples θ1 from θ3: KVL row dropped, full transfer moves.
    const auto open =
        tlsc_solve_ring(tlsc_ring_json(mode,
                                       R"(, "tmax_ab": 200, "tmax_ba": 200)",
                                       R"(, "status_cost": 1)",
                                       /*with_lc=*/true));
    CHECK(open.f13 == doctest::Approx(0.0));
    CHECK(open.f12 == doctest::Approx(90.0).epsilon(1e-6));
    CHECK(open.f23 == doctest::Approx(90.0).epsilon(1e-6));
    CHECK(open.obj == doctest::Approx(0.0).epsilon(1e-6));

    // The "rating zero" workaround is NOT an outage: the KVL row stays,
    // f13 = 0 forces θ1 = θ3, so θ1 − θ2 = θ2 − θ3 = 0 and the parallel
    // path carries nothing either — the whole load is shed.
    const auto derated = tlsc_solve_ring(tlsc_ring_json(
        mode, R"(, "tmax_ab": 0, "tmax_ba": 0)", "", /*with_lc=*/false));
    CHECK(derated.f13 == doctest::Approx(0.0));
    CHECK(derated.f12 == doctest::Approx(0.0));
    CHECK(derated.obj == doctest::Approx(90'000.0).epsilon(1e-6));
  }
}

// ── (7) Rhodes-Ntaimo-Roald OPS on case5_risk_sys2 ──────────────────
//
// PowerModelsWildfire.jl test network ``case5_risk_sys2.m`` (PGLib-OPF
// case5, CC BY 4.0; risk data by N. Rhodes, MIT-style licence; commit
// b6ea428f), converted by ``tools/psps_ops_benchmark.py`` at the
// default risk weight α = 0.5 with K = 1000 $ per risk unit:
//   * every line, generator and bus has power risk 1 (base risk 1);
//   * loads (300 / 300 / 400 MW at b2 / b3 / b4) default to risk 0.1,
//     so a served MWh is worth K·((1−α)/α/100 − 0.1/D) $;
//   * the bus indicators are integer DecisionVariables linked to the
//     line / unit / load statuses by UserConstraints.
// The published optimum (PowerModelsWildfire ``test/ops.jl``): only
// branch 5 (b3–b4) energised, 7.0 pu served, total risk 24.5.

namespace
{

[[nodiscard]] std::string tlsc_case5_sys2_json(std::string_view mode)
{
  std::string out = R"({
 "options": {"annual_discount_rate": 0.0, "output_format": "csv",
  "output_compression": "uncompressed",
  "model_options": {"use_single_bus": false, "use_kirchhoff": true,
   "kirchhoff_mode": ")";
  out += mode;
  out += R"(", "demand_fail_cost": 0.0, "scale_objective": 1000,
   "continuous_phases": "none"}},
 "simulation": {"block_array": [{"uid": 1, "duration": 1}],
  "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1,
   "chronological": true}],
  "scenario_array": [{"uid": 1}]},
 "system": {"name": "case5_risk_sys2",
  "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
   {"uid": 3, "name": "b3"}, {"uid": 4, "name": "b4"},
   {"uid": 5, "name": "b5"}],
  "generator_array": [
   {"uid": 1, "name": "g1", "bus": 1, "gcost": 0, "pmin": 0, "pmax": 40, "capacity": 40},
   {"uid": 2, "name": "g2", "bus": 1, "gcost": 0, "pmin": 0, "pmax": 170, "capacity": 170},
   {"uid": 3, "name": "g3", "bus": 3, "gcost": 0, "pmin": 0, "pmax": 520, "capacity": 520},
   {"uid": 4, "name": "g4", "bus": 4, "gcost": 0, "pmin": 0, "pmax": 200, "capacity": 200},
   {"uid": 5, "name": "g5", "bus": 5, "gcost": 0, "pmin": 0, "pmax": 600, "capacity": 600}],
  "commitment_array": [
   {"uid": 1, "name": "uc1", "generator": "g1", "pmin": 0, "noload_cost": 1000, "relax": false},
   {"uid": 2, "name": "uc2", "generator": "g2", "pmin": 0, "noload_cost": 1000, "relax": false},
   {"uid": 3, "name": "uc3", "generator": "g3", "pmin": 0, "noload_cost": 1000, "relax": false},
   {"uid": 4, "name": "uc4", "generator": "g4", "pmin": 0, "noload_cost": 1000, "relax": false},
   {"uid": 5, "name": "uc5", "generator": "g5", "pmin": 0, "noload_cost": 1000, "relax": false}],
  "demand_array": [
   {"uid": 2, "name": "d2", "bus": 2, "lmax": 300, "fcost": 9.666666666666666},
   {"uid": 3, "name": "d3", "bus": 3, "lmax": 300, "fcost": 9.666666666666666},
   {"uid": 4, "name": "d4", "bus": 4, "lmax": 400, "fcost": 9.75}],
  "line_array": [
   {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "reactance": 0.00028381, "tmax_ab": 400, "tmax_ba": 400},
   {"uid": 2, "name": "l2", "bus_a": 1, "bus_b": 4, "reactance": 0.00030704, "tmax_ab": 426, "tmax_ba": 426},
   {"uid": 3, "name": "l3", "bus_a": 1, "bus_b": 5, "reactance": 0.00006464, "tmax_ab": 426, "tmax_ba": 426},
   {"uid": 4, "name": "l4", "bus_a": 2, "bus_b": 3, "reactance": 0.00010908, "tmax_ab": 426, "tmax_ba": 426},
   {"uid": 5, "name": "l5", "bus_a": 3, "bus_b": 4, "reactance": 0.00029997, "tmax_ab": 426, "tmax_ba": 426},
   {"uid": 6, "name": "l6", "bus_a": 4, "bus_b": 5, "reactance": 0.00029997, "tmax_ab": 240, "tmax_ba": 240}],
  "line_commitment_array": [
   {"uid": 1, "name": "lc1", "line": "l1", "status_cost": 1000},
   {"uid": 2, "name": "lc2", "line": "l2", "status_cost": 1000},
   {"uid": 3, "name": "lc3", "line": "l3", "status_cost": 1000},
   {"uid": 4, "name": "lc4", "line": "l4", "status_cost": 1000},
   {"uid": 5, "name": "lc5", "line": "l5", "status_cost": 1000},
   {"uid": 6, "name": "lc6", "line": "l6", "status_cost": 1000}],
  "decision_variable_array": [
   {"uid": 1, "name": "zb1", "lower_bound": 0, "upper_bound": 1, "integer": true, "cost": 1000, "cost_type": "power"},
   {"uid": 2, "name": "zb2", "lower_bound": 0, "upper_bound": 1, "integer": true, "cost": 1000, "cost_type": "power"},
   {"uid": 3, "name": "zb3", "lower_bound": 0, "upper_bound": 1, "integer": true, "cost": 1000, "cost_type": "power"},
   {"uid": 4, "name": "zb4", "lower_bound": 0, "upper_bound": 1, "integer": true, "cost": 1000, "cost_type": "power"},
   {"uid": 5, "name": "zb5", "lower_bound": 0, "upper_bound": 1, "integer": true, "cost": 1000, "cost_type": "power"}],
  "user_constraint_array": [
   {"uid": 1, "name": "zg1", "expression": "commitment('uc1').status <= decision_variable('zb1').value"},
   {"uid": 2, "name": "zg2", "expression": "commitment('uc2').status <= decision_variable('zb1').value"},
   {"uid": 3, "name": "zg3", "expression": "commitment('uc3').status <= decision_variable('zb3').value"},
   {"uid": 4, "name": "zg4", "expression": "commitment('uc4').status <= decision_variable('zb4').value"},
   {"uid": 5, "name": "zg5", "expression": "commitment('uc5').status <= decision_variable('zb5').value"},
   {"uid": 6, "name": "zl1a", "expression": "line_commitment('lc1').status <= decision_variable('zb1').value"},
   {"uid": 7, "name": "zl1b", "expression": "line_commitment('lc1').status <= decision_variable('zb2').value"},
   {"uid": 8, "name": "zl2a", "expression": "line_commitment('lc2').status <= decision_variable('zb1').value"},
   {"uid": 9, "name": "zl2b", "expression": "line_commitment('lc2').status <= decision_variable('zb4').value"},
   {"uid": 10, "name": "zl3a", "expression": "line_commitment('lc3').status <= decision_variable('zb1').value"},
   {"uid": 11, "name": "zl3b", "expression": "line_commitment('lc3').status <= decision_variable('zb5').value"},
   {"uid": 12, "name": "zl4a", "expression": "line_commitment('lc4').status <= decision_variable('zb2').value"},
   {"uid": 13, "name": "zl4b", "expression": "line_commitment('lc4').status <= decision_variable('zb3').value"},
   {"uid": 14, "name": "zl5a", "expression": "line_commitment('lc5').status <= decision_variable('zb3').value"},
   {"uid": 15, "name": "zl5b", "expression": "line_commitment('lc5').status <= decision_variable('zb4').value"},
   {"uid": 16, "name": "zl6a", "expression": "line_commitment('lc6').status <= decision_variable('zb4').value"},
   {"uid": 17, "name": "zl6b", "expression": "line_commitment('lc6').status <= decision_variable('zb5').value"},
   {"uid": 18, "name": "zd2", "expression": "demand('d2').load <= 300 * decision_variable('zb2').value"},
   {"uid": 19, "name": "zd3", "expression": "demand('d3').load <= 300 * decision_variable('zb3').value"},
   {"uid": 20, "name": "zd4", "expression": "demand('d4').load <= 400 * decision_variable('zb4').value"}]
 }
})";
  return out;
}

}  // namespace

TEST_CASE("LineCommitment status_cost: Rhodes OPS case5_risk_sys2")  // NOLINT
{
  if (!tlsc_mip_available()) {
    MESSAGE("Skipping MIP solve — no MIP solver available");
    return;
  }

  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    Planning planning;
    planning.merge(parse_planning_json(tlsc_case5_sys2_json(mode)));
    PlanningLP planning_lp(solver_test::with_mip_solver(std::move(planning)));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys = planning_lp.systems().front().front();
    const auto& scenario = sys.scene().scenarios()[0];
    const auto& stage = sys.phase().stages()[0];
    const auto buid = stage.blocks()[0].uid();
    const auto sol = sys.linear_interface().get_col_sol();

    // Shutoff set: only branch 5 (b3–b4) stays energised.
    for (const auto& lc : sys.elements<LineCommitmentLP>()) {
      const auto col = lc.lookup_status_col(scenario, stage, buid);
      REQUIRE(col.has_value());
      const double expected = lc.line_commitment().uid == Uid {5} ? 1.0 : 0.0;
      CAPTURE(lc.line_commitment().name);
      CHECK(sol[col.value_or(ColIndex {0})] == doctest::Approx(expected));
    }

    // Objective (min form, K = 1000 $/risk): risk of b3, b4, g3, g4
    // and l5 (5 · 1000) minus the served-load value
    // 9.666… · 300 + 9.75 · 400 = 6800, plus the unserved b2 load
    // 9.666… · 300 = 2900 charged at its fcost:
    //   obj = 5000 + Σ fcost·lmax − Σ fcost·served = 5000 + 2900.
    // Served load 700 MW = 7.0 pu (the published optimum).
    CHECK(sys.linear_interface().get_obj_value()
          == doctest::Approx(7900.0).epsilon(1e-6));
  }
}
