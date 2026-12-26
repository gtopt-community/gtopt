// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_expansion_stage_bounds.cpp
 * @brief     Installed-capacity bounds of expandable elements per stage
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regressions found by the industrial PV + BESS case:
 *   - #1152: an expansion schedule that offers nothing in a later
 *     stage (`expmod: [100, 0]`, no `capmax`) bounded that stage's
 *     `capainst` to 0, and the carry-forward row forced the first-stage
 *     build to 0 (Generator and Battery, both axes).
 *   - #1153: the start level of an expandable storage with a
 *     state variable was bounded by `capmax`, not by the built energy
 *     capacity (free initial energy with nothing built).
 *   - Unbuilt battery power axis: before its first expansion stage the
 *     synthetic discharge generator / charge demand kept the
 *     `power_capmax` rating (charge and discharge with nothing built).
 */

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system_lp.hpp>

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace expansion_stage_bounds_test
{
namespace
{

/// Replace every `key` in @p s by @p value.
[[nodiscard]] std::string subst(std::string s,
                                std::string_view key,
                                std::string_view value)
{
  for (auto pos = s.find(key); pos != std::string::npos;
       pos = s.find(key, pos + value.size()))
  {
    s.replace(pos, key.size(), value);
  }
  return s;
}

// clang-format off

/// Two 2 h stages (two 1 h blocks each), load 50 MW.  Candidate g1
/// (1 $/MWh, expcap 1 MW, 8760 $/MW-yr = 1 $/MW·h) with `expmod` EXPMOD
/// and capacity CAPACITY; peaker g2 at 100 $/MWh.  With a build allowed
/// in stage 1 the optimum builds 50 MW there and keeps it:
/// capacost 2 stages × 50 MW × 2 h = 200, energy 4 × 50 × 1 = 200 → 400.
constexpr std::string_view kGenCase = R"({
  "options": {"annual_discount_rate": 0.0, "output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "demand_fail_cost": 10000,
                                "scale_objective": 1}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                    {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2},
                    {"uid": 2, "first_block": 2, "count_block": 2}]PHASES,
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "expmod_schedule_generator",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "gcost": 1,
       "capacity": CAPACITY, "expcap": 1, "expmod": EXPMOD,
       "annual_capcost": 8760},
      {"uid": 2, "name": "g2", "bus": "b1", "gcost": 100,
       "capacity": 1000}]}
})";

/// Two 2 h stages (two 1 h blocks each), load 10 MW, one generator at
/// GCOST [$/MWh per (stage, block)].  Lossless battery with an
/// expandable energy axis (expcap 1 MWh, `expmod` EXPMOD, ENERGY_COST
/// $/MWh-yr) and power axis (power_expcap 1 MW, `power_expmod`
/// POWER_EXPMOD, 8760 $/MW-yr), state variable, EXTRA fields.
constexpr std::string_view kBatCase = R"({
  "options": {"annual_discount_rate": 0.0, "output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "demand_fail_cost": 10000,
                                "scale_objective": 1}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                    {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2},
                    {"uid": 2, "first_block": 2, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "expmod_schedule_battery",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                         "gcost": GCOST, "capacity": 1000}],
    "battery_array": [{"uid": 1, "name": "bat", "bus": "b1",
                       "input_efficiency": 1.0, "output_efficiency": 1.0,
                       "annual_standing_loss": 0.0, "emin": 0,
                       "pmax_charge": 1000, "pmax_discharge": 1000,
                       "capacity": 0, "expcap": 1, "expmod": EXPMOD,
                       "annual_capcost": ENERGY_COST,
                       "power_capacity": 0, "power_expcap": 1,
                       "power_expmod": POWER_EXPMOD,
                       "power_annual_capcost": 8760,
                       "use_state_variable": true,
                       "daily_cycle": false EXTRA}]}
})";

// clang-format on

struct GenCase
{
  std::string_view expmod {"[100, 0]"};
  std::string_view capacity {"0"};
  std::string_view phases {};
};

[[nodiscard]] std::string gen_case(const GenCase& c)
{
  auto s = subst(std::string {kGenCase}, "EXPMOD", c.expmod);
  s = subst(std::move(s), "CAPACITY", c.capacity);
  return subst(std::move(s), "PHASES", c.phases);
}

struct BatCase
{
  std::string_view expmod {"[100, 0]"};
  std::string_view power_expmod {"[100, 0]"};
  std::string_view gcost {"[[1, 100], [1, 100]]"};
  std::string_view energy_cost {"8760"};
  std::string_view extra {R"(, "eini": 0)"};
};

[[nodiscard]] std::string bat_case(const BatCase& c)
{
  auto s = subst(std::string {kBatCase}, "POWER_EXPMOD", c.power_expmod);
  s = subst(std::move(s), "EXPMOD", c.expmod);
  s = subst(std::move(s), "GCOST", c.gcost);
  s = subst(std::move(s), "ENERGY_COST", c.energy_cost);
  return subst(std::move(s), "EXTRA", c.extra);
}

[[nodiscard]] Planning parse(const std::string& json)
{
  Planning p;
  p.merge(parse_planning_json(json));
  return p;
}

/// (lowb, uppb, sol) of the capainst column of @p elem in @p stage.
struct CapCol
{
  double lowb {};
  double uppb {};
  double sol {};
};

template<typename ElementLP>
[[nodiscard]] CapCol cap_col(const ElementLP& elem,
                             const StageLP& stage,
                             const LinearInterface& li)
{
  const auto col = elem.capacity_col_at(stage);
  const auto c = test_support::require_value(col);
  return {
      .lowb = li.get_col_low()[c],
      .uppb = li.get_col_upp()[c],
      .sol = li.get_col_sol()[c],
  };
}

[[nodiscard]] const GeneratorLP& generator_named(const SystemLP& sys,
                                                 std::string_view name)
{
  const auto& gens = sys.elements<GeneratorLP>();
  const auto it = std::ranges::find_if(
      gens, [&](const auto& g) { return g.generator().name == name; });
  REQUIRE(it != gens.end());
  return *it;
}

[[nodiscard]] const DemandLP& demand_named(const SystemLP& sys,
                                           std::string_view name)
{
  const auto& dems = sys.elements<DemandLP>();
  const auto it = std::ranges::find_if(
      dems, [&](const auto& d) { return d.demand().name == name; });
  REQUIRE(it != dems.end());
  return *it;
}

}  // namespace
}  // namespace expansion_stage_bounds_test

// ── #1152: zero expmod in a later stage ──────────────────────

TEST_CASE(  // NOLINT
    "Expansion bounds - generator expmod [100, 0] keeps the stage-1 build")
{
  using namespace expansion_stage_bounds_test;
  PlanningLP plp(parse(gen_case({})));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  // Pre-fix: stage-2 capainst ≤ 0 forced the stage-1 build to 0 and the
  // peaker served everything (4 × 50 × 100 = 20000).
  CHECK(li.get_obj_value() == doctest::Approx(400.0));

  const auto& g1 = generator_named(sys, "g1");
  const auto& stages = sys.phase().stages();
  const auto s1 = cap_col(g1, stages[0], li);
  const auto s2 = cap_col(g1, stages[1], li);
  CHECK(s1.uppb == doctest::Approx(100.0));
  CHECK(s2.uppb == doctest::Approx(100.0));  // was 0
  CHECK(s1.sol == doctest::Approx(50.0));
  CHECK(s2.sol == doctest::Approx(50.0));
}

TEST_CASE(  // NOLINT
    "Expansion bounds - generator expmod [100, 0] across SDDP phases")
{
  using namespace expansion_stage_bounds_test;
  PlanningLP plp(parse(gen_case({
      .phases = R"(,
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1}])",
  })));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  INFO("LB=", last.lower_bound, " UB=", last.upper_bound);
  CHECK(last.upper_bound == doctest::Approx(400.0).epsilon(1e-6));
  CHECK(last.lower_bound == doctest::Approx(400.0).epsilon(1e-6));
}

TEST_CASE(  // NOLINT
    "Expansion bounds - parity: unchanged bounds without a lower-offer stage")
{
  using namespace expansion_stage_bounds_test;
  // The default ceiling C_t + max_{τ≤t} M·m̄_τ equals the previous
  // C_t + M·m̄_t whenever the offer never decreases (scalar expmod, or a
  // non-decreasing schedule): those LPs are identical to master.
  struct Row
  {
    std::string_view expmod;
    std::string_view capacity;
    double uppb1;
    double uppb2;
    double lowb1;
    double lowb2;
  };
  for (const auto& r :
       {
           Row {
               .expmod = "100",
               .capacity = "0",
               .uppb1 = 100.0,
               .uppb2 = 100.0,
               .lowb1 = 0.0,
               .lowb2 = 0.0,
           },
           Row {
               .expmod = "[50, 100]",
               .capacity = "[20, 30]",
               .uppb1 = 70.0,
               .uppb2 = 130.0,
               .lowb1 = 20.0,
               .lowb2 = 30.0,
           },
           Row {
               .expmod = "100",
               .capacity = "[20, 30]",
               .uppb1 = 120.0,
               .uppb2 = 130.0,
               .lowb1 = 20.0,
               .lowb2 = 30.0,
           },
       })
  {
    CAPTURE(r.expmod);
    CAPTURE(r.capacity);
    PlanningLP plp(parse(gen_case({
        .expmod = r.expmod,
        .capacity = r.capacity,
    })));
    REQUIRE(plp.resolve().has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& g1 = generator_named(sys, "g1");
    const auto& stages = sys.phase().stages();
    const auto c1 = cap_col(g1, stages[0], li);
    const auto c2 = cap_col(g1, stages[1], li);
    CHECK(c1.uppb == doctest::Approx(r.uppb1));
    CHECK(c2.uppb == doctest::Approx(r.uppb2));
    CHECK(c1.lowb == doctest::Approx(r.lowb1));
    CHECK(c2.lowb == doctest::Approx(r.lowb2));
  }

  SUBCASE("decreasing offer: the earlier, larger offer stays the ceiling")
  {
    PlanningLP plp(parse(gen_case({
        .expmod = "[100, 50]",
        .capacity = "[20, 30]",
    })));
    REQUIRE(plp.resolve().has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& g1 = generator_named(sys, "g1");
    const auto c2 = cap_col(g1, sys.phase().stages()[1], li);
    CHECK(c2.uppb == doctest::Approx(130.0));  // was 80
  }
}

TEST_CASE(  // NOLINT
    "Expansion bounds - battery expmod [100, 0] keeps the stage-1 build")
{
  using namespace expansion_stage_bounds_test;
  // Lossless battery, block 1 at 1 $/MWh, block 2 at 100 $/MWh: build
  // 10 MWh / 10 MW in stage 1, charge in block 1, discharge in block 2.
  // Capacost 2 stages × (10 + 10) × 2 h = 80, energy 2 × 20 × 1 = 40.
  // Pre-fix: both stage-2 capainst ≤ 0 → no build, 2 × 1010 = 2020.
  PlanningLP plp(parse(bat_case({})));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  // Tolerance covers small default battery tie-break costs.
  CHECK(li.get_obj_value() == doctest::Approx(120.0).epsilon(0.05));

  const auto& stages = sys.phase().stages();
  const auto& bat = sys.elements<BatteryLP>().front();
  const auto& conv = sys.elements<ConverterLP>().front();
  const auto e2 = cap_col(bat, stages[1], li);
  const auto p2 = cap_col(conv, stages[1], li);
  CHECK(e2.uppb == doctest::Approx(100.0));  // was 0
  CHECK(p2.uppb == doctest::Approx(100.0));  // was 0
  CHECK(cap_col(bat, stages[0], li).sol == doctest::Approx(10.0));
  CHECK(cap_col(conv, stages[0], li).sol == doctest::Approx(10.0));
  CHECK(e2.sol == doctest::Approx(10.0));
  CHECK(p2.sol == doctest::Approx(10.0));
}

// ── #1153: start level ≤ built energy capacity ───────────────

TEST_CASE(  // NOLINT
    "Expansion bounds - expandable battery start level <= built energy")
{
  using namespace expansion_stage_bounds_test;
  // eini unset + state variable: the global first-stage start level is
  // free.  Block 1 costs 100 $/MWh, block 2 1 $/MWh, so free stored
  // energy at the start is worth 99 $/MWh.  capmax 100 on both axes.
  const auto solve = [](std::string_view energy_cost)
  {
    return parse(bat_case({
        .gcost = "[[100, 1], [100, 1]]",
        .energy_cost = energy_cost,
        .extra = R"(, "capmax": 100, "power_capmax": 100)",
    }));
  };

  SUBCASE("nothing built: the start level is 0")
  {
    // Energy capacity at 8760e3 $/MWh-yr (1000 $/MWh·h) never pays.
    // Pre-fix: eini ≈ 10 (≤ capmax), discharged in block 1 for free
    // (obj ≈ 2020 − 990 + power cost).
    PlanningLP plp(solve("8760000"));
    const auto res = plp.resolve();
    REQUIRE(res.has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& bat = sys.elements<BatteryLP>().front();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage1 = sys.phase().stages().front();

    CHECK(cap_col(bat, stage1, li).sol == doctest::Approx(0.0));
    const auto eini = bat.eini_col_at(scenario, stage1);
    CHECK(li.get_col_sol()[eini] == doctest::Approx(0.0));
    CHECK(bat.find_eini_capacity_row(scenario, stage1).has_value());
    CHECK(li.get_obj_value() == doctest::Approx(2020.0));
  }

  SUBCASE("built X: the start level is at most X")
  {
    // Cheap energy capacity: X = 10 MWh (one block of load).  The free
    // start level is valuable, so it sits at its bound: eini = X.
    // Pre-fix eini reached X + 10 (block 1 discharges 10 and its level
    // must still fit in X).
    PlanningLP plp(solve("8760"));
    const auto res = plp.resolve();
    REQUIRE(res.has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& bat = sys.elements<BatteryLP>().front();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage1 = sys.phase().stages().front();

    const auto x = cap_col(bat, stage1, li).sol;
    CHECK(x == doctest::Approx(10.0));
    CHECK(x < 100.0);  // capmax is not what binds
    const auto eini = li.get_col_sol()[bat.eini_col_at(scenario, stage1)];
    CHECK(eini <= x + 1e-6);
    CHECK(eini == doctest::Approx(x));
  }

  SUBCASE("same-phase later stage reuses the bounded end level: no row")
  {
    PlanningLP plp(solve("8760"));
    auto& sys = plp.systems().front().front();
    const auto& bat = sys.elements<BatteryLP>().front();
    const auto& scenario = sys.scene().scenarios().front();
    CHECK_FALSE(bat.find_eini_capacity_row(scenario, sys.phase().stages()[1])
                    .has_value());
  }
}

TEST_CASE(  // NOLINT
    "Expansion bounds - fixed battery has no eini_capacity row")
{
  using namespace expansion_stage_bounds_test;
  // Parity: a storage without an energy capacity column keeps its LP.
  auto json = bat_case({});
  json = subst(std::move(json),
               R"("capacity": 0, "expcap": 1, "expmod": [100, 0],)",
               R"("capacity": 50,)");
  PlanningLP plp(parse(json));
  auto& sys = plp.systems().front().front();
  const auto& bat = sys.elements<BatteryLP>().front();
  const auto& scenario = sys.scene().scenarios().front();
  CHECK_FALSE(bat.capacity_col_at(sys.phase().stages().front()).has_value());
  CHECK_FALSE(bat.find_eini_capacity_row(scenario, sys.phase().stages().front())
                  .has_value());
}

// ── Unbuilt battery power axis before its first expansion stage ───────

TEST_CASE(  // NOLINT
    "Expansion bounds - unbuilt battery power axis has zero rating")
{
  using namespace expansion_stage_bounds_test;

  SUBCASE("power_capacity unset: charge and discharge closed in stage 1")
  {
    // Reproducer: negative-price generator (−10 $/MWh) and a lossy
    // battery buildable only in stage 2.  Pre-fix the synthetic
    // discharge generator / charge demand kept the power_capmax rating
    // (10 MW) in stage 1 and burnt surplus through simultaneous
    // charge / discharge with nothing built.
    // clang-format off
    constexpr std::string_view kRepro = R"({
      "options": {"output_format": "csv",
                  "model_options": {"use_single_bus": true,
                                    "scale_objective": 1,
                                    "demand_fail_cost": 1000}},
      "simulation": {
        "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                        {"uid": 2, "first_block": 1, "count_block": 1}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}]},
      "system": {
        "name": "repro_bat",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [{"uid": 1, "name": "g_neg", "bus": "b1",
                             "gcost": -10, "pmax": 100}],
        "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}],
        "battery_array": [{"uid": 1, "name": "bat", "bus": "b1",
                           "input_efficiency": 0.9, "output_efficiency": 0.9,
                           "annual_standing_loss": 0.0, "emin": 0,
                           "daily_cycle": true,
                           "capacity": 0.0, "expcap": 4.0,
                           "expmod": [0.0, 10.0], "capmax": 40.0,
                           "annual_capcost": 0.0,
                           "power_capacity": 0.0, "power_expcap": 1.0,
                           "power_expmod": [0.0, 10.0], "power_capmax": 10.0,
                           "power_annual_capcost": 1000.0,
                           "energy_power_ratio": 4.0}]}
    })";
    // clang-format on
    PlanningLP plp(parse(std::string {kRepro}));
    const auto res = plp.resolve();
    REQUIRE(res.has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage1 = sys.phase().stages().front();
    const auto& conv = sys.elements<ConverterLP>().front();
    CHECK_FALSE(conv.capacity_col_at(stage1).has_value());

    const auto& gen = generator_named(sys, "bat_gen");
    const auto& dem = demand_named(sys, "bat_dem");
    for (const auto& [buid, col] : gen.lookup_generation_cols(scenario, stage1))
    {
      CHECK(li.get_col_upp()[col] == doctest::Approx(0.0));  // was 10
      CHECK(li.get_col_sol()[col] == doctest::Approx(0.0));
    }
    for (const auto& [buid, col] : dem.lookup_load_cols(scenario, stage1)) {
      CHECK(li.get_col_upp()[col] == doctest::Approx(0.0));
      CHECK(li.get_col_sol()[col] == doctest::Approx(0.0));
    }
  }

  SUBCASE("existing power_capacity: stage-1 rating is that capacity")
  {
    // Existing 5 MW / 100 MWh, power expansion only in stage 2.  Block 2
    // of stage 1 costs 100 $/MWh: the battery discharges what the
    // existing 5 MW allow, not the power_capmax-derived rating.
    auto json = bat_case({
        .expmod = "[0, 10]",
        .power_expmod = "[0, 10]",
        .gcost = "[[1, 100], [1, 100]]",
        .extra = R"(, "power_capmax": 15)",
    });
    json = subst(std::move(json),
                 R"("capacity": 0, "expcap": 1,)",
                 R"("capacity": 100, "expcap": 1,)");
    json = subst(
        std::move(json), R"("power_capacity": 0,)", R"("power_capacity": 5,)");
    PlanningLP plp(parse(json));
    const auto res = plp.resolve();
    REQUIRE(res.has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage1 = sys.phase().stages().front();
    const auto& gen = generator_named(sys, "bat_gen");
    const auto& dem = demand_named(sys, "bat_dem");
    const auto& gcols = gen.lookup_generation_cols(scenario, stage1);
    const auto& dcols = dem.lookup_load_cols(scenario, stage1);
    for (const auto& [buid, gcol] : gcols) {
      const auto dit = dcols.find(buid);
      REQUIRE(dit != dcols.end());
      CHECK(li.get_col_sol()[gcol] + li.get_col_sol()[dit->second]
            <= 5.0 + 1e-6);
    }
    // It does use the existing 5 MW (block 2 at 100 $/MWh).
    const auto last = gcols.find(stage1.blocks().back().uid());
    REQUIRE(last != gcols.end());
    CHECK(li.get_col_sol()[last->second] == doctest::Approx(5.0));
  }
}

TEST_CASE(  // NOLINT
    "Expansion bounds - unbuilt battery with a must-run commitment "
    "(#1214)")
{
  using namespace expansion_stage_bounds_test;
  // The battery of the reproducer above (power axis buildable only in
  // stage 2) with a must-run Commitment (pmin 1 MW) on its discharge
  // generator.  Stage 1 closes the unbuilt converter's columns, but the
  // commitment's status stayed pinned on (u = 1, p ≥ 1 · u): infeasible.
  // The unbuilt converter now turns the gating status off as well.
  // clang-format off
  constexpr std::string_view kMustRun = R"({
    "options": {"output_format": "csv",
                "model_options": {"use_single_bus": true,
                                  "scale_objective": 1,
                                  "demand_fail_cost": 1000}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1,
                       "chronological": true},
                      {"uid": 2, "first_block": 1, "count_block": 1,
                       "chronological": true}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "repro_bat_uc",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                           "gcost": 10, "pmax": 100}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}],
      "battery_array": [{"uid": 1, "name": "bat", "bus": "b1",
                         "input_efficiency": 0.9, "output_efficiency": 0.9,
                         "annual_standing_loss": 0.0, "emin": 0,
                         "daily_cycle": true,
                         "capacity": 0.0, "expcap": 4.0,
                         "expmod": [0.0, 10.0], "capmax": 40.0,
                         "annual_capcost": 0.0,
                         "power_capacity": 0.0, "power_expcap": 1.0,
                         "power_expmod": [0.0, 10.0], "power_capmax": 10.0,
                         "power_annual_capcost": 0.0,
                         "energy_power_ratio": 4.0}],
      "commitment_array": [{"uid": 1, "name": "bat_uc",
                            "generator": "bat_gen", "pmin": 1,
                            "must_run": true}]}
  })";
  // clang-format on
  PlanningLP plp(parse(std::string {kMustRun}));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  CHECK(*res == 1);
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage1 = sys.phase().stages().front();
  const auto& uc = sys.elements<CommitmentLP>().front();
  for (const auto& block : stage1.blocks()) {
    const auto ucol = uc.lookup_status_col(scenario, stage1, block.uid());
    REQUIRE(ucol.has_value());
    if (ucol) {
      CHECK(li.get_col_upp()[*ucol] == doctest::Approx(0.0));
      CHECK(li.get_col_sol()[*ucol] == doctest::Approx(0.0));
    }
  }
}
