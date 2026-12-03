// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_der_prosumer.cpp
 * @brief     Distributed energy resources in VAD studies: inverter
 *            capability / volt-var, per-day flexible energy, battery
 *            offtake, prosumer tie (T1–T4 of the DER design)
 *
 * Two-bus LinDistFlow feeder (10 kV, r = 1 Ω, x = 2 Ω):
 *   w_b = w_s + 2(r·P + x·Q)/V² = 1 + 0.02·P + 0.04·Q
 * for P, Q injected at b and exported to the slack s, so every expected
 * value is closed-form.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/battery_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// A built and solved planning, kept alive for column lookups.
struct Solved
{
  Planning planning;
  std::unique_ptr<PlanningOptionsLP> options;
  std::unique_ptr<SimulationLP> sim;
  std::unique_ptr<SystemLP> sys;
  bool optimal {};
  double obj {};

  [[nodiscard]] auto& lp() const { return sys->linear_interface(); }
  [[nodiscard]] const auto& scenario() const
  {
    return sim->scenarios().front();
  }
  [[nodiscard]] const auto& stage(std::size_t t = 0) const
  {
    return sim->stages()[t];
  }
  [[nodiscard]] double col(ColIndex c) const { return lp().get_col_sol()[c]; }
  [[nodiscard]] double at(const BIndexHolder<ColIndex>& h,
                          std::size_t k,
                          std::size_t t = 0) const
  {
    const auto buid = stage(t).blocks()[k].uid();
    const auto it = h.find(buid);
    return it == h.end() ? 0.0 : col(it->second);
  }
  template<typename T>
  [[nodiscard]] const T& elem(int uid) const
  {
    for (const auto& e : sys->template elements<T>()) {
      if (e.uid() == Uid {uid}) {
        return e;
      }
    }
    FAIL("element not found");
    return sys->template elements<T>().front();
  }
  [[nodiscard]] double gen(int uid, std::size_t k = 0, std::size_t t = 0) const
  {
    const auto& g = elem<GeneratorLP>(uid);
    return at(g.generation_cols_at(scenario(), stage(t)), k, t);
  }
  [[nodiscard]] double qgen(int uid, std::size_t k = 0, std::size_t t = 0) const
  {
    const auto& g = elem<GeneratorLP>(uid);
    return at(g.qgen_cols_at(scenario(), stage(t)), k, t);
  }
  [[nodiscard]] double vsq(int uid, std::size_t k = 0, std::size_t t = 0) const
  {
    const auto& b = elem<BusLP>(uid);
    return at(b.vsq_cols_at(scenario(), stage(t)), k, t);
  }
  [[nodiscard]] double load(int uid, std::size_t k = 0, std::size_t t = 0) const
  {
    const auto& d = elem<DemandLP>(uid);
    return at(d.load_cols_at(scenario(), stage(t)), k, t);
  }
  /// Signed active flow a→b of a line.
  [[nodiscard]] double flow(int uid, std::size_t k = 0, std::size_t t = 0) const
  {
    const auto& l = elem<LineLP>(uid);
    return at(l.flowp_cols_at(scenario(), stage(t)), k, t)
        - at(l.flown_cols_at(scenario(), stage(t)), k, t);
  }
  [[nodiscard]] double energy(int uid, std::size_t k, std::size_t t = 0) const
  {
    const auto& b = elem<BatteryLP>(uid);
    return at(b.energy_cols_at(scenario(), stage(t)), k, t);
  }
  template<typename T>
  [[nodiscard]] double capainst(int uid, std::size_t t = 0) const
  {
    const auto c = elem<T>(uid).capacity_col_at(stage(t));
    return c ? col(*c) : -1.0;
  }
};

std::unique_ptr<Solved> solve_json(const std::string& json)
{
  auto s = std::make_unique<Solved>();
  s->planning = daw::json::from_json<Planning>(json, StrictParsePolicy);
  // batteries need their charge / discharge links (as PlanningLP does)
  s->planning.system.expand_batteries();
  s->options = std::make_unique<PlanningOptionsLP>(s->planning.options);
  s->sim = std::make_unique<SimulationLP>(s->planning.simulation, *s->options);
  s->sys = std::make_unique<SystemLP>(s->planning.system, *s->sim);
  // an infeasible LP returns an error: `optimal` stays false
  auto res = s->lp().resolve();
  s->optimal = res.has_value() && s->lp().is_optimal();
  s->obj = s->optimal ? s->lp().get_obj_value_raw() : 0.0;
  return s;
}

/// `nstages` chronological stages of `nblocks` hourly blocks each.
std::string simulation_json(int nblocks, int nstages = 1)
{
  std::string blocks;
  for (int b = 0; b < nblocks * nstages; ++b) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", b == 0 ? "" : ", ", b + 1);
  }
  std::string stages;
  for (int t = 0; t < nstages; ++t) {
    stages += std::format(
        R"({}{{"uid": {}, "first_block": {}, "count_block": {},
            "chronological": true}})",
        t == 0 ? "" : ", ",
        t + 1,
        t * nblocks,
        nblocks);
  }
  return std::format(
      R"("simulation": {{
    "block_array": [{}],
    "stage_array": [{}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}],
    "annual_discount_rate": 0.0
  }})",
      blocks,
      stages);
}

/// Full planning: model options extra (leading comma) + system body.
std::string planning_json(const std::string& model_extra,
                          const std::string& system,
                          int nblocks = 1,
                          int nstages = 1)
{
  return std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000{}
    }}
  }},
  {},
  "system": {{"name": "der", {}}}
}})",
      model_extra,
      simulation_json(nblocks, nstages),
      system);
}

constexpr auto ldf = R"(, "network_model": "lindistflow")";

/// T1 feeder: slack s (gen 50 $/MWh, sink demand 100 MW), PV at b.
std::string t1_system(const std::string& pv_extra,
                      const std::string& extra_lines = {})
{
  return std::format(
      R"(
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10, "vmin_pu": 0.95,
        "vmax_pu": 1.05}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 200,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "pv", "bus": 2, "gcost": 0{}}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "sink", "bus": 1, "lmax": 100}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}{}
    ])",
      pv_extra,
      extra_lines);
}

// Hosting limit at unity power factor: 1 + 0.02·P = 1.05² → P* = 5.125.
constexpr double w_max = 1.05 * 1.05;
constexpr double p_host = (w_max - 1.0) / 0.02;

}  // namespace

TEST_CASE(
    "DER T1 — PV hosting limit and inverter reactive capability")  // NOLINT
{
  SUBCASE("unity power factor: P* = (w_max − w0)·V²/(2R)")
  {
    const auto s = solve_json(
        planning_json(ldf, t1_system(R"(, "capacity": 20, "pmax": 20)")));
    REQUIRE(s->optimal);
    CHECK(s->gen(2) == doctest::Approx(p_host));
    CHECK(s->vsq(2) == doctest::Approx(w_max));
  }

  SUBCASE("q_capability_pu: Q absorbed at the capability")
  {
    // |Q| ≤ 0.2·20 = 4: 1 + 0.02·P − 0.04·4 = w_max → P = P* + 8.
    const auto s = solve_json(planning_json(
        ldf,
        t1_system(R"(, "capacity": 20, "pmax": 20, "q_capability_pu": 0.2)")));
    REQUIRE(s->optimal);
    CHECK(s->qgen(2) == doctest::Approx(-4.0));
    CHECK(s->gen(2) == doctest::Approx(p_host + 8.0));
  }

  SUBCASE("fixed power factor: P* / (1 − (X/R)·tan φ)")
  {
    // Absorbing pf 0.98: Q = −tan φ·P → w = 1 + 0.02·P·(1 − 2·tan φ).
    // s_rating_pu with a fixed pf keeps Q = ratio·P (no column).
    const double tphi = std::tan(std::acos(0.98));
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 20, "pmax": 20, "power_factor": -0.98,
                     "s_rating_pu": 1.0)")));
    REQUIRE(s->optimal);
    CHECK(s->gen(2) == doctest::Approx(p_host / (1.0 - (2.0 * tphi))));
    // first-order reading of the same gain: ≈ ×(1 + (X/R)·tan φ)
    CHECK(s->gen(2) > p_host * (1.0 + (2.0 * tphi)));
  }

  SUBCASE("s_rating_pu caps P under a fixed power factor")
  {
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 8, "pmax": 20, "power_factor": -0.98,
                     "s_rating_pu": 1.0)")));
    REQUIRE(s->optimal);
    CHECK(s->gen(2) == doctest::Approx(8.0));
  }

  SUBCASE("s_rating_pu with a free Q stays inside the octagon")
  {
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 10, "pmax": 10, "s_rating_pu": 1.0)")));
    REQUIRE(s->optimal);
    const double p = s->gen(2);
    const double q = s->qgen(2);
    CHECK(p > p_host + 1e-6);
    for (int k = 0; k < 8; ++k) {
      const double th = 2.0 * std::numbers::pi * k / 8;
      CHECK((std::cos(th) * p) + (std::sin(th) * q) <= 10.0 + 1e-6);
    }
    // the voltage limit holds: 0.02·P + 0.04·Q ≤ w_max − 1
    CHECK((0.02 * p) + (0.04 * q) <= w_max - 1.0 + 1e-9);
  }

  SUBCASE("capability scales with the expansion column")
  {
    // Candidate PV, |Q| ≤ 0.2·C: on the voltage limit P = P* + 0.4·C,
    // and P ≤ C.  Below C = P*/0.6 a MW of C is worth a MW of P (50 $);
    // above, only 0.4 MW (20 $).  At 30 $/MW-h the optimum is the kink.
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 0, "expcap": 1, "expmod": 30,
                     "annual_capcost": 262800, "q_capability_pu": 0.2)")));
    REQUIRE(s->optimal);
    const double c = p_host / 0.6;
    CHECK(s->gen(2) == doctest::Approx(c));
    CHECK(s->capainst<GeneratorLP>(2) == doctest::Approx(c));
    CHECK(s->qgen(2) == doctest::Approx(-0.2 * c));
  }

  SUBCASE("night block: the inverter keeps its reactive capability")
  {
    const auto s = solve_json(planning_json(
        ldf,
        t1_system(R"(, "capacity": 10, "pmax": 0, "q_capability_pu": 0.3)")));
    REQUIRE(s->optimal);
    CHECK(s->gen(2) == doctest::Approx(0.0));
    CHECK(s->elem<GeneratorLP>(2).qgen_cols_at(s->scenario(), s->stage()).size()
          == 1);
  }

  SUBCASE("capacity is required")
  {
    CHECK_THROWS(solve_json(
        planning_json(ldf, t1_system(R"(, "pmax": 10, "s_rating_pu": 1)"))));
  }

  SUBCASE("ignored under the DC model (no reactive balance)")
  {
    const auto s = solve_json(planning_json(
        "",
        t1_system(R"(, "capacity": 20, "pmax": 20, "q_capability_pu": 0.2)")));
    REQUIRE(s->optimal);
    CHECK(s->gen(2) == doctest::Approx(20.0));
  }
}

TEST_CASE("DER T1 — volt-var droop")  // NOLINT
{
  // Q = −slope·C·(w − 1)/2.  slope 2, C = 10 → Q = −10·(w − 1).
  // On the voltage limit: 1 + 0.02·P + 0.04·Q = w_max with
  // Q = −10·(w_max − 1) = −1.025 → P = P* + 2.05.
  SUBCASE("linear droop (no dead band)")
  {
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 10, "pmax": 10, "q_capability_pu": 0.44,
                     "volt_var": {"slope": 2.0})")));
    REQUIRE(s->optimal);
    const double w = s->vsq(2);
    CHECK(s->qgen(2) == doctest::Approx(-10.0 * (w - 1.0)));
    CHECK(w == doctest::Approx(w_max));
    CHECK(s->gen(2) == doctest::Approx(p_host + 2.05));
  }

  SUBCASE("droop is a bound on optimal Q: free Q hosts more")
  {
    const auto vv = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 10, "pmax": 10, "q_capability_pu": 0.44,
                     "volt_var": {"slope": 2.0})")));
    const auto opt = solve_json(planning_json(
        ldf,
        t1_system(R"(, "capacity": 10, "pmax": 10, "q_capability_pu": 0.44)")));
    REQUIRE(vv->optimal);
    REQUIRE(opt->optimal);
    CHECK(opt->gen(2) >= vv->gen(2) - 1e-9);
    CHECK(opt->obj <= vv->obj + 1e-9);
  }

  SUBCASE("dead band (MIP): no Q inside, droop beyond it")
  {
    // δ = 0.01: d = (w − 1)/2 = 0.05125 at w_max →
    // Q = −20·(0.05125 − 0.01) = −0.825 → P = P* + 1.65.
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 10, "pmax": 10, "q_capability_pu": 0.44,
                     "volt_var": {"slope": 2.0, "deadband": 0.01})")));
    REQUIRE(s->optimal);
    CHECK(s->qgen(2) == doctest::Approx(-0.825));
    CHECK(s->gen(2) == doctest::Approx(p_host + 1.65));
  }

  SUBCASE("dead band: inside the band Q = 0")
  {
    // PV limited to 1 MW: w = 1.02 → d = 0.01 ≤ δ = 0.02 → Q = 0.
    const auto s = solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 10, "pmax": 1, "q_capability_pu": 0.44,
                     "volt_var": {"slope": 2.0, "deadband": 0.02})")));
    REQUIRE(s->optimal);
    CHECK(s->qgen(2) == doctest::Approx(0.0));
    CHECK(s->vsq(2) == doctest::Approx(1.02));
  }

  SUBCASE("rejected on an expansion candidate")
  {
    CHECK_THROWS(solve_json(planning_json(
        ldf, t1_system(R"(, "capacity": 0, "expcap": 1, "expmod": 5,
                     "volt_var": {"slope": 1.0})"))));
  }
}

TEST_CASE("DER T1 — curtailment vs reconductoring break-even")  // NOLINT
{
  // 10 MW of PV, hosting P* = 5.125 MW on l.  A parallel candidate
  // l2 (same r, x) halves the drop: P* doubles to 10.25 ≥ 10.  The
  // curtailed energy 10 − 5.125 = 4.875 MWh is worth 50 $/MWh (it
  // displaces the slack): break-even annual cost = 4.875·50·8760.
  const double be = 4.875 * 50.0 * 8760.0;
  const auto run = [&](double annual)
  {
    return solve_json(planning_json(
        ldf,
        t1_system(R"(, "capacity": 10, "pmax": 10)",
                  std::format(R"(, {{"uid": 2, "name": "l2", "bus_a": 1,
                    "bus_b": 2, "voltage": 10, "resistance": 1.0,
                    "reactance": 2.0, "capacity": 0, "expcap": 20,
                    "expmod": 1, "integer_expmod": true,
                    "annual_capcost": {}}})",
                              annual / 20.0))));
  };
  const auto cheap = run(0.9 * be);
  const auto dear = run(1.1 * be);
  REQUIRE(cheap->optimal);
  REQUIRE(dear->optimal);
  CHECK(cheap->capainst<LineLP>(2) == doctest::Approx(20.0));
  CHECK(cheap->gen(2) == doctest::Approx(10.0));
  CHECK(dear->capainst<LineLP>(2) == doctest::Approx(0.0));
  CHECK(dear->gen(2) == doctest::Approx(p_host));
}

namespace
{

/// T2: hourly base load at bus b behind a 1 MW transformer (s → b) with
/// one 1 MW integer expansion module; EV cohort at b.
std::string t2_system(const std::string& ev, int days)
{
  // base 0.4 MW, evening peak 0.7 MW (hours 18–21)
  std::string base;
  std::string price;
  for (int d = 0; d < days; ++d) {
    for (int h = 0; h < 24; ++h) {
      base += std::format(
          "{}{}", (d + h) == 0 ? "" : ", ", (h >= 18 && h < 22) ? 0.7 : 0.4);
      // day 2 nights are cheaper (exposes a stage-wide energy pool)
      price += std::format(
          "{}{}", (d + h) == 0 ? "" : ", ", (d == 1 && h < 6) ? 30 : 50);
    }
  }
  return std::format(
      R"(
    "bus_array": [
      {{"uid": 1, "name": "s", "reference_theta": 0}},
      {{"uid": 2, "name": "b"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": [[{}]], "pmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "base", "bus": 2, "lmax": [[{}]]}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "tr", "bus_a": 1, "bus_b": 2, "reactance": 0.01,
        "capacity": 1.0, "expcap": 1.0,
        "expmod": 1, "integer_expmod": true, "annual_capcost": 87600}}
    ])",
      price,
      base,
      ev);
}

/// Hourly profile string `[[...]]` over `days` days.
template<typename F>
std::string profile(int days, const F& f)
{
  std::string s;
  for (int d = 0; d < days; ++d) {
    for (int h = 0; h < 24; ++h) {
      s += std::format("{}{}", (d + h) == 0 ? "" : ", ", f(d, h));
    }
  }
  return "[[" + s + "]]";
}

}  // namespace

TEST_CASE("DER T2 — EV cohort: uncontrolled vs managed charging")  // NOLINT
{
  // Cohort: 2 MWh/day, chargers 0.5 MW, plugged in 18:00–07:00.
  constexpr double e_day = 2.0;
  const auto plugged = [](int /*d*/, int h) { return h >= 18 || h < 7; };

  SUBCASE("uncontrolled 18–22 peak buys the transformer module")
  {
    const auto ev = std::format(
        R"(, {{"uid": 2, "name": "ev", "bus": 2, "lmax": {}}})",
        profile(1, [](int, int h) { return (h >= 18 && h < 22) ? 0.5 : 0.0; }));
    const auto s = solve_json(planning_json("", t2_system(ev, 1), 24));
    REQUIRE(s->optimal);
    CHECK(s->capainst<LineLP>(1) == doctest::Approx(2.0));
  }

  SUBCASE("managed (emin_period = day) charges at night, no module")
  {
    const auto ev = std::format(
        R"(, {{"uid": 2, "name": "ev", "bus": 2, "fcost": 0,
              "lmax": {}, "emin": {}, "emin_period": "day"}})",
        profile(1, [&](int d, int h) { return plugged(d, h) ? 0.5 : 0.0; }),
        e_day);
    const auto s = solve_json(planning_json("", t2_system(ev, 1), 24));
    REQUIRE(s->optimal);
    CHECK(s->capainst<LineLP>(1) == doctest::Approx(1.0));
    double e = 0.0;
    for (std::size_t k = 0; k < 24; ++k) {
      e += s->load(2, k);
      CHECK(s->load(2, k) + s->load(1, k) <= 1.0 + 1e-9);
    }
    CHECK(e == doctest::Approx(e_day));
  }

  SUBCASE("two-day stage: day windows vs a stage pool vs PAMPL")
  {
    const auto ev = [&](std::string_view period, double emin)
    {
      return std::format(
          R"(, {{"uid": 2, "name": "ev", "bus": 2, "fcost": 0,
                "lmax": {}, "emin": {}, "emin_period": "{}"}})",
          profile(2, [&](int d, int h) { return plugged(d, h) ? 0.5 : 0.0; }),
          emin,
          period);
    };
    const auto day =
        solve_json(planning_json("", t2_system(ev("day", e_day), 2), 48));
    const auto pool =
        solve_json(planning_json("", t2_system(ev("stage", 2 * e_day), 2), 48));
    REQUIRE(day->optimal);
    REQUIRE(pool->optimal);
    const auto daily = [](const Solved& s, std::size_t d)
    {
      double e = 0.0;
      for (std::size_t k = 24 * d; k < 24 * (d + 1); ++k) {
        e += s.load(2, k);
      }
      return e;
    };
    CHECK(daily(*day, 0) == doctest::Approx(e_day));
    CHECK(daily(*day, 1) == doctest::Approx(e_day));
    // the stage pool moves energy to the cheap nights of day 2
    CHECK(daily(*pool, 0) + daily(*pool, 1) == doctest::Approx(2 * e_day));
    CHECK(daily(*pool, 1) > e_day + 0.5);
    CHECK(pool->obj < day->obj);

    // Same requirement written as a PAMPL accumulator (reset each day).
    const auto acc = std::format(
        R"json(,
    "decision_variable_array": [
      {{"uid": 1, "name": "acc", "scope": "block", "lower_bound": 0,
        "upper_bound": 1000, "block_state": true, "link": true,
        "initial_value": 0}}
    ],
    "user_constraint_array": [
      {{"uid": 1, "name": "acc_bal",
        "expression": "decision_variable('acc').value - demand('ev').load * block.duration - (if block != 25 then (prev(decision_variable('acc').value))) = 0"}},
      {{"uid": 2, "name": "acc_day",
        "expression": "decision_variable('acc').value = {}, for(block in {{24, 48}})"}}
    ])json",
        e_day);
    const auto ev_plain = std::format(
        R"(, {{"uid": 2, "name": "ev", "bus": 2, "fcost": 0, "lmax": {}}})",
        profile(2, [&](int d, int h) { return plugged(d, h) ? 0.5 : 0.0; }));
    const auto pampl =
        solve_json(planning_json("", t2_system(ev_plain, 2) + acc, 48));
    REQUIRE(pampl->optimal);
    CHECK(pampl->obj == doctest::Approx(day->obj));
    CHECK(daily(*pampl, 0) == doctest::Approx(e_day));
  }

  SUBCASE("soft requirement: ecost prices the shortfall")
  {
    // Only 1 h plugged at 0.5 MW: 0.5 of 2 MWh served, 1.5 short.
    const auto ev = std::format(
        R"(, {{"uid": 2, "name": "ev", "bus": 2, "fcost": 0,
              "lmax": {}, "emin": {}, "emin_period": "day", "ecost": 300}})",
        profile(1, [](int, int h) { return h == 3 ? 0.5 : 0.0; }),
        e_day);
    const auto s = solve_json(planning_json("", t2_system(ev, 1), 24));
    REQUIRE(s->optimal);
    CHECK(s->load(2, 3) == doctest::Approx(0.5));
    // 300 $/MWh × 1.5 MWh of shortfall is in the objective
    CHECK(s->obj > 1.5 * 300.0);
  }

  SUBCASE("hard requirement beyond the availability is infeasible")
  {
    const auto ev = std::format(
        R"(, {{"uid": 2, "name": "ev", "bus": 2, "fcost": 0,
              "lmax": {}, "emin": {}, "emin_period": "day"}})",
        profile(1, [](int, int h) { return h == 3 ? 0.5 : 0.0; }),
        e_day);
    const auto s = solve_json(planning_json("", t2_system(ev, 1), 24));
    CHECK_FALSE(s->optimal);
  }

  SUBCASE("unknown emin_period is rejected")
  {
    const std::string ev =
        R"(, {"uid": 2, "name": "ev", "bus": 2, "lmax": 0.5, "emin": 1,
             "emin_period": "week"})";
    CHECK_THROWS(solve_json(planning_json("", t2_system(ev, 1), 24)));
  }
}

TEST_CASE("DER — Battery.offtake (EV driving drain)")  // NOLINT
{
  // V2G fleet: away 08–17 (no charger), 1 MWh driven over those hours,
  // must leave at 08:00 with ≥ 1.2 MWh (emin on block 8).
  const auto sys = [](const std::string& extra)
  {
    return std::format(
        R"(
    "bus_array": [{{"uid": 1, "name": "b", "reference_theta": 0}}],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": {}, "pmax": 10}}
    ],
    "demand_array": [{{"uid": 1, "name": "d", "bus": 1, "lmax": 0.2}}],
    "battery_array": [
      {{"uid": 1, "name": "ev", "bus": 1, "emax": 3, "eini": 0.5,
        "input_efficiency": 1, "output_efficiency": 1,
        "annual_standing_loss": 0,
        "pmax_charge": {}, "pmax_discharge": {}{}}}
    ])",
        profile(1, [](int, int h) { return h < 6 ? 20 : 60; }),
        profile(1, [](int, int h) { return (h >= 8 && h < 17) ? 0.0 : 1.0; }),
        profile(1, [](int, int h) { return (h >= 8 && h < 17) ? 0.0 : 1.0; }),
        extra);
  };
  const auto drive =
      profile(1, [](int, int h) { return (h >= 8 && h < 17) ? 1.0 / 9 : 0.0; });

  const auto s = solve_json(
      planning_json("", sys(std::format(R"(, "offtake": {})", drive)), 24));
  REQUIRE(s->optimal);
  // during the trip the SoC falls exactly by the drain
  for (std::size_t k = 8; k < 17; ++k) {
    CHECK(s->energy(1, k) - s->energy(1, k - 1) == doctest::Approx(-1.0 / 9));
  }

  // Without the offtake the LP is the legacy one (no RHS on the rows).
  const auto base = solve_json(planning_json("", sys(""), 24));
  REQUIRE(base->optimal);
  CHECK(base->energy(1, 12) == doctest::Approx(base->energy(1, 8)));
  // the driven energy is bought (cheaply at night) on top
  CHECK(s->obj > base->obj);
}

namespace
{

/// T3/T4: home with load, PV and battery at a prosumer bus p tied to
/// the grid bus g by a zero-impedance line (import/export limits);
/// g sits behind a feeder line from the slack s.
struct Home
{
  std::vector<double> load;
  std::vector<double> pv;
  std::string battery {};  ///< battery object body (empty = none)
  std::string extra_gens {};
  std::string extra_demands {};
  double import_limit {10.0};
  double export_limit {10.0};
  bool tie {true};  ///< false: everything at g, no prosumer bus
};

std::string vec(const std::vector<double>& v)
{
  std::string s;
  for (std::size_t i = 0; i < v.size(); ++i) {
    s += std::format("{}{}", i == 0 ? "" : ", ", v[i]);
  }
  return "[[" + s + "]]";
}

std::string home_system(const Home& h, const std::vector<double>& price)
{
  const int pb = h.tie ? 3 : 2;
  return std::format(
      R"(
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "g", "voltage": 10, "vmin_pu": 0.9,
        "vmax_pu": 1.1}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": {}, "pmax": 100,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "pv", "bus": {}, "capacity": 10, "pmax": {}}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "home", "bus": {}, "lmax": {}}},
      {{"uid": 9, "name": "sink", "bus": 1, "lmax": 100, "fcost": 1}}{}
    ],
    "battery_array": [{}],
    "line_array": [
      {{"uid": 1, "name": "feeder", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 0.5, "reactance": 0.5}}{}
    ])",
      h.tie ? R"(, {"uid": 3, "name": "p", "voltage": 10})" : "",
      vec(price),
      pb,
      vec(h.pv),
      h.extra_gens,
      pb,
      vec(h.load),
      h.extra_demands,
      h.battery.empty() ? std::string {}
                        : std::vformat(h.battery, std::make_format_args(pb)),
      h.tie ? std::format(
                  R"(, {{"uid": 2, "name": "tie", "bus_a": 2, "bus_b": 3,
                        "voltage": 10, "tmax_ab": {}, "tmax_ba": {}}})",
                  h.import_limit,
                  h.export_limit)
            : std::string {});
}

std::vector<double> t3_load()
{
  return {
      0.5, 0.5, 0.5, 0.5, 0.5, 0.6, 0.8, 1.0, 0.8, 0.6, 0.6, 0.6,
      0.6, 0.6, 0.6, 0.6, 0.8, 1.2, 1.6, 1.8, 1.6, 1.2, 0.8, 0.6,
  };
}
std::vector<double> t3_pv()
{
  return {
      0,   0,   0,   0,   0,   0,   0.2, 0.8, 1.6, 2.4, 3.0, 3.2,
      3.2, 3.0, 2.4, 1.6, 0.8, 0.2, 0,   0,   0,   0,   0,   0,
  };
}
std::vector<double> t3_price()
{
  std::vector<double> p(24, 60.0);
  for (int h = 17; h < 22; ++h) {
    p[h] = 150.0;
  }
  for (int h = 9; h < 16; ++h) {
    p[h] = 20.0;
  }
  return p;
}

/// Greedy self-consumption: charge the PV surplus, discharge to cover
/// the net load, SoC in [0, E], no grid charging.
struct Greedy
{
  std::vector<double> charge;
  std::vector<double> discharge;
};
Greedy self_consumption(double e_max, double p_max)
{
  Greedy g {
      .charge = std::vector<double>(24, 0.0),
      .discharge = std::vector<double>(24, 0.0),
  };
  double soc = 0.0;
  for (std::size_t k = 0; k < 24; ++k) {
    const double net = t3_load()[k] - t3_pv()[k];
    if (net < 0.0) {
      g.charge[k] = std::min({-net, p_max, e_max - soc});
      soc += g.charge[k];
    } else {
      g.discharge[k] = std::min({net, p_max, soc});
      soc -= g.discharge[k];
    }
  }
  return g;
}

constexpr auto opt_battery =
    R"({{"uid": 1, "name": "bess", "bus": {}, "emax": 4, "eini": 0,
        "input_efficiency": 1, "output_efficiency": 1,
        "annual_standing_loss": 0, "pmax_charge": 2,
        "pmax_discharge": 2}})";

}  // namespace

TEST_CASE("DER T3 — home battery: optimal vs self-consumption")  // NOLINT
{
  // The self-consumption schedule is fixed (forced charge demand +
  // discharge generator pmin = pmax).  The optimal battery can
  // replicate it, so inside the SAME tie envelope (import ≤ the fixed
  // schedule's peak, export ≤ its peak reverse flow) it is feasible
  // and never costlier: never worse on peak and reverse flow.
  const auto price = t3_price();
  const auto g = self_consumption(4.0, 2.0);
  Home fixed {
      .load = t3_load(),
      .pv = t3_pv(),
      .extra_gens = std::format(
          R"(, {{"uid": 3, "name": "bess_dis", "bus": 3, "capacity": 2,
                "pmin": {0}, "pmax": {0}}})",
          vec(g.discharge)),
      .extra_demands = std::format(
          R"(, {{"uid": 3, "name": "bess_chg", "bus": 3, "forced": true,
                "lmax": {}}})",
          vec(g.charge)),
  };
  const auto sf = solve_json(planning_json(ldf, home_system(fixed, price), 24));
  REQUIRE(sf->optimal);
  double peak = 0.0;
  double reverse = 0.0;
  for (std::size_t k = 0; k < 24; ++k) {
    peak = std::max(peak, sf->flow(2, k));
    reverse = std::max(reverse, -sf->flow(2, k));
  }
  CHECK(peak > 0.0);

  Home optimal {
      .load = t3_load(),
      .pv = t3_pv(),
      .battery = opt_battery,
      .import_limit = peak + 1e-6,
      .export_limit = reverse + 1e-6,
  };
  const auto so =
      solve_json(planning_json(ldf, home_system(optimal, price), 24));
  REQUIRE(so->optimal);
  CHECK(so->obj <= sf->obj + 1e-6);
  for (std::size_t k = 0; k < 24; ++k) {
    CHECK(so->flow(2, k) <= peak + 1e-5);
    CHECK(-so->flow(2, k) <= reverse + 1e-5);
  }
}

TEST_CASE("DER T4 — prosumer bundle behind an export limit")  // NOLINT
{
  const auto price = t3_price();
  constexpr double limit = 1.0;

  SUBCASE("curtailment = max(0, PV − load − charge − limit)")
  {
    Home h {
        .load = t3_load(),
        .pv = t3_pv(),
        .import_limit = 5.0,
        .export_limit = limit,
    };
    const auto s = solve_json(planning_json(ldf, home_system(h, price), 24));
    REQUIRE(s->optimal);
    for (std::size_t k = 0; k < 24; ++k) {
      const double expected_curt =
          std::max(0.0, t3_pv()[k] - t3_load()[k] - limit);
      CHECK(t3_pv()[k] - s->gen(2, k) == doctest::Approx(expected_curt));
      // export (flow p→g) ≤ limit, and the home is always fully served
      CHECK(s->flow(2, k) >= -limit - 1e-9);
      CHECK(s->load(1, k) == doctest::Approx(t3_load()[k]));
    }
  }

  SUBCASE("with a battery the charge absorbs part of the excess")
  {
    Home h {
        .load = t3_load(),
        .pv = t3_pv(),
        .battery = opt_battery,
        .import_limit = 5.0,
        .export_limit = limit,
    };
    const auto s = solve_json(planning_json(ldf, home_system(h, price), 24));
    REQUIRE(s->optimal);
    const auto& bat = s->elem<BatteryLP>(1);
    for (std::size_t k = 0; k < 24; ++k) {
      const double charge =
          s->at(bat.finp_cols_at(s->scenario(), s->stage()), k);
      const double curt = t3_pv()[k] - s->gen(2, k);
      CHECK(curt >= std::max(0.0, t3_pv()[k] - t3_load()[k] - charge - limit)
                - 1e-6);
      // one signed tie flow (lossless): export never exceeds the limit
      CHECK(s->flow(2, k) >= -limit - 1e-9);
    }
  }

  SUBCASE("export above the import limit is not capped by the polygon")
  {
    // asymmetric tie (import 0.5, export 3): the MVA polygon uses the
    // larger direction, the flow bounds keep each limit.
    Home h {
        .load = std::vector<double>(24, 0.1),
        .pv = std::vector<double>(24, 2.5),
        .import_limit = 0.5,
        .export_limit = 3.0,
    };
    const auto s = solve_json(planning_json(ldf, home_system(h, price), 24));
    REQUIRE(s->optimal);
    CHECK(s->flow(2, 10) == doctest::Approx(-2.4));
  }

  SUBCASE("limits off ⇒ same as without the prosumer bus")
  {
    Home tied {
        .load = t3_load(),
        .pv = t3_pv(),
        .battery = opt_battery,
        .import_limit = 1e4,
        .export_limit = 1e4,
    };
    Home flat = tied;
    flat.tie = false;
    const auto a = solve_json(planning_json(ldf, home_system(tied, price), 24));
    const auto b = solve_json(planning_json(ldf, home_system(flat, price), 24));
    REQUIRE(a->optimal);
    REQUIRE(b->optimal);
    CHECK(a->obj == doctest::Approx(b->obj));
    for (std::size_t k = 0; k < 24; ++k) {
      CHECK(a->vsq(3, k) == doctest::Approx(a->vsq(2, k)));
    }
    // Without the battery the dispatch is unique (the battery timing is
    // degenerate at equal prices): the voltages match block by block.
    tied.battery.clear();
    flat.battery.clear();
    const auto c = solve_json(planning_json(ldf, home_system(tied, price), 24));
    const auto d = solve_json(planning_json(ldf, home_system(flat, price), 24));
    REQUIRE(c->optimal);
    REQUIRE(d->optimal);
    CHECK(c->obj == doctest::Approx(d->obj));
    for (std::size_t k = 0; k < 24; ++k) {
      CHECK(c->vsq(2, k) == doctest::Approx(d->vsq(2, k)));
    }
  }
}

TEST_CASE("DER T2 — heat pumps: cold evening vs pre-heating")  // NOLINT
{
  // Heat demand 1.2 MWh_th/h over 17–22 h, COP 3: 0.4 MW electric on top
  // of the 0.7 MW evening base exceeds the 1 MW transformer.
  constexpr double cop = 3.0;
  const auto heat_on = [](int h) { return h >= 17 && h < 22; };

  SUBCASE("uncontrolled heat pumps buy the transformer module")
  {
    const auto hp = std::format(
        R"(, {{"uid": 2, "name": "hp", "bus": 2, "forced": true,
              "lmax": {}}})",
        profile(1, [&](int, int h) { return heat_on(h) ? 1.2 / cop : 0.0; }));
    const auto s = solve_json(planning_json("", t2_system(hp, 1), 24));
    REQUIRE(s->optimal);
    CHECK(s->capainst<LineLP>(1) == doctest::Approx(2.0));
  }

  SUBCASE("pre-heating virtual battery avoids it")
  {
    // charge = electric power (input_efficiency = COP), offtake = heat
    // demand, energy = comfort band x heat capacity (3 MWh_th).
    const auto tank = std::format(
        R"(,
    "battery_array": [
      {{"uid": 1, "name": "hp", "bus": 2, "emax": 3, "eini": 0,
        "input_efficiency": {}, "output_efficiency": 1,
        "pmax_charge": 0.5, "pmax_discharge": 0,
        "annual_standing_loss": 0, "offtake": {}}}
    ])",
        cop,
        profile(1, [&](int, int h) { return heat_on(h) ? 1.2 : 0.0; }));
    const auto s = solve_json(planning_json("", t2_system("", 1) + tank, 24));
    REQUIRE(s->optimal);
    CHECK(s->capainst<LineLP>(1) == doctest::Approx(1.0));
    // all 6 MWh_th of heat come from 2 MWh of electricity
    const auto& bat = s->elem<BatteryLP>(1);
    double charge = 0.0;
    for (std::size_t k = 0; k < 24; ++k) {
      charge += s->at(bat.finp_cols_at(s->scenario(), s->stage()), k);
    }
    CHECK(charge == doctest::Approx(6.0 / cop).epsilon(1e-6));
  }
}

namespace
{

/// 2-bus LinDistFlow feeder; demand 4 MW at pf 0.8 (Q = 0.75·P) behind a
/// line rated 10 MVA with a 2-block DLR schedule [5, 3] MW.
std::string dlr_system(const std::string& line_extra)
{
  return std::format(
      R"(
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10, "vmin_pu": 0.8,
        "vmax_pu": 1.2}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 10, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 4, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 0.01, "reactance": 0.01,
        "dlr": {{"limit_mode": "min",
                 "critical_spans": [{{"uid": 1, "rating": [[[5, 3]]]}}]}}{}}}
    ])",
      line_extra);
}

}  // namespace

TEST_CASE("DER — DLR ratings reach the LinDistFlow MVA polygon")  // NOLINT
{
  // Octagon at 45°: cos·P + sin·Q = 0.707·1.75·P ≤ R → P ≤ R / 1.237.
  const double k45 = std::numbers::sqrt2 / 2.0 * 1.75;

  SUBCASE("fixed line: per-block rating in the polygon")
  {
    const auto s = solve_json(
        planning_json(ldf, dlr_system(R"(, "tmax_ab": 10, "tmax_ba": 10)"), 2));
    REQUIRE(s->optimal);
    CHECK(s->load(1, 0) == doctest::Approx(4.0));  // 4.85 ≤ 5 in block 1
    CHECK(s->load(1, 1) == doctest::Approx(3.0 / k45).epsilon(1e-6));
  }

  SUBCASE("expandable line: the DLR rating still caps the MVA")
  {
    const auto s = solve_json(
        planning_json(ldf,
                      dlr_system(R"(, "capacity": 10, "expcap": 5, "expmod": 2,
                      "annual_capcost": 1)"),
                      2));
    REQUIRE(s->optimal);
    CHECK(s->load(1, 1) == doctest::Approx(3.0 / k45).epsilon(1e-6));
  }

  SUBCASE("ldf_rating_factor derates the installed capacity per block")
  {
    // No DLR: S ≤ factor_b · C with C = 4 (existing) — block 2 at 0.5
    // allows 2 MVA, unless the line is expanded (C = 4 + 2 modules).
    const std::string line = R"(
    "line_array": [
      {"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
       "resistance": 0.01, "reactance": 0.01, "capacity": 4,
       "ldf_rating_factor": [[1, 0.5]]}
    ])";
    auto sys = dlr_system("");
    sys = sys.substr(0, sys.find(R"("line_array")")) + line.substr(5);
    const auto s = solve_json(planning_json(ldf, sys, 2));
    REQUIRE(s->optimal);
    CHECK(s->load(1, 0) == doctest::Approx(4.0 * 1.0 / k45).epsilon(1e-6));
    CHECK(s->load(1, 1) == doctest::Approx(2.0 / k45).epsilon(1e-6));
  }
}
