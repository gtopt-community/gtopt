// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_generation_prev_initial.cpp
 * @brief     `generation_prev` at the horizon start reads
 *            `Generator.initial_generation`; `prev_stage_link = "phase"`
 *            chains it across internal phase boundaries
 * @date      2026-11-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `<attr>_prev` at the first chronological block used to resolve to the
 * constant 0 (cold start).  PLEXOS uses the unit's raw Initial Generation
 * there, so hard ramp user constraints went infeasible at h1 on CEN PCP
 * cases (PANGUEramp: `gen − gen_prev ≤ 60` with PANGUE_U1 starting on at
 * pmin 80).  Pins:
 *
 *  1. horizon start: `generation_prev` = `initial_generation` (a constant
 *     folded into the row); unset → 0 (legacy);
 *  2. the ramp row binds exactly at its RHS against the initial value;
 *  3. a later stage of the SAME phase chains to the previous stage's last
 *     block (same LP), never the initial value;
 *  4. the first stage of a LATER phase never sees the initial value: it
 *     has no previous-block value (another LP, no state), so a row with
 *     a `_prev` term is not emitted at its first block;
 *  5. native `Commitment` ramp rows: `initial_power` first, then
 *     `Generator.initial_generation` as fallback, at the horizon start
 *     only — no first-block ramp rows at a later phase.
 *
 * Second half (`prev_stage_link = "phase"`): at the first
 * block of an internal phase boundary `generation_prev` used to resolve to
 * the constant 0 while the unit was still running at the end of the
 * previous phase, so a hard ramp row `gen − gen_prev ≤ R` read `gen ≤ R`
 * there and a must-run unit (pmin > R) made the whole phase LP
 * infeasible (CPLEX IIS on the CEN PCP validation: `pangueramp_constraint`
 * with `generation_prev` forced to 0, relaxation ≈ initial_power − ramp).
 * The option chains the boundary through an incoming state column pinned
 * to the previous phase's terminal dispatch — pins:
 *
 *  6. must-run repro: feasible at an internal phase boundary under the
 *     default `"stage"` (no row there) and under `"phase"` with the exact issue
 *     numbers (pmin 88.3, ramp 43.3, initial_generation 88.3);
 *  7. propagation: the phase-2 start reads the phase-1 TERMINAL block's
 *     dispatch (objective pins the value; identical to a single-phase
 *     layout, and the horizon initial value is never re-applied);
 *  8. ramp-down rows bind at the boundary too (physically correct
 *     infeasibility when the unit cannot shed output fast enough);
 *  9. SDDP multi-phase: the forward pass pins the incoming column and the
 *     solve converges, with the producer state source linked.
 *
 * All values are read off the objective (scale_objective = 1):
 * gen at 10 $/MWh, unserved demand at 1000 $/MWh.
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace test_generation_prev_initial_ns
{
namespace
{

constexpr std::string_view kRampUp =
    "generator('g1').generation - generator('g1').generation_prev <= 60";

/// One-bus case: `demands[t]` MW in one-hour chronological stage t (one
/// block each), grouped into phases by `layout`, a ramp user constraint
/// `ramp_expr` (empty → none) and extra generator / system JSON.
[[nodiscard]] std::string ramp_case(const std::vector<double>& demands,
                                    const std::vector<int>& layout,
                                    std::string_view gen_extra,
                                    std::string_view ramp_expr,
                                    std::string_view system_extra = "",
                                    std::string_view model_extra = "")
{
  std::string blocks;
  std::string stages;
  std::string lmax;
  for (std::size_t t = 0; t < demands.size(); ++t) {
    blocks += std::format(R"({{"uid":{},"duration":1}},)", t + 1);
    stages += std::format(R"({{"uid":{},"first_block":{},"count_block":1,)"
                          R"("chronological":true}},)",
                          t + 1,
                          t);
    lmax += std::format("[{}],", demands[t]);
  }
  blocks.pop_back();
  stages.pop_back();
  lmax.pop_back();

  std::string phases;
  int first = 0;
  for (std::size_t p = 0; p < layout.size(); ++p) {
    phases += std::format(R"({{"uid":{},"first_stage":{},"count_stage":{}}},)",
                          p + 1,
                          first,
                          layout[p]);
    first += layout[p];
  }
  phases.pop_back();

  std::string ucs;
  if (!ramp_expr.empty()) {
    ucs = std::format(R"(,"user_constraint_array":[{{"uid":1,"name":"ramp",)"
                      R"("expression":"{}"}}])",
                      ramp_expr);
  }

  return std::format(
      R"({{"options":{{"method":"monolithic","annual_discount_rate":0.0,)"
      R"("constraint_mode":"strict",)"
      R"("model_options":{{"use_single_bus":true,"demand_fail_cost":1000,)"
      R"("scale_objective":1{}}}}},)"
      R"("simulation":{{"block_array":[{}],"stage_array":[{}],)"
      R"("scenario_array":[{{"uid":1,"probability_factor":1}}],)"
      R"("phase_array":[{}]}},)"
      R"("system":{{"name":"gen_prev_initial",)"
      R"("bus_array":[{{"uid":1,"name":"b1"}}],)"
      R"("demand_array":[{{"uid":1,"name":"d1","bus":"b1",)"
      R"("lmax":[{}]}}],)"
      R"("generator_array":[{{"uid":1,"name":"g1","bus":"b1","gcost":10,)"
      R"("capacity":1000{}}}]{}{}}}}})",
      model_extra,
      blocks,
      stages,
      phases,
      lmax,
      gen_extra,
      system_extra,
      ucs);
}

/// Total objective over every phase LP, or nullopt when the solve fails.
[[nodiscard]] std::optional<double> solve_total(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  MonolithicMethod solver;
  auto res = solver.solve(plp, {});
  if (!res.has_value()) {
    return std::nullopt;
  }
  double obj = 0.0;
  const auto num_phases = static_cast<Index>(plp.simulation().phases().size());
  for (Index p = 0; p < num_phases; ++p) {
    auto& li =
        plp.system(first_scene_index(), PhaseIndex {p}).linear_interface();
    if (!li.is_optimal()) {
      return std::nullopt;
    }
    obj += li.get_obj_value();
  }
  return obj;
}

}  // namespace
}  // namespace test_generation_prev_initial_ns

using namespace test_generation_prev_initial_ns;

TEST_CASE(  // NOLINT
    "generation_prev - PANGUE pattern is feasible only with initial_generation")
{
  // pmin 80 forces gen ≥ 80 at h1; the ramp row allows gen ≤ 60 + prev.
  const std::vector<double> demand {100.0, 100.0, 100.0};

  SUBCASE("unset -> cold start 0 -> infeasible at h1")
  {
    CHECK_FALSE(solve_total(ramp_case(demand, {3}, R"(,"pmin":80)", kRampUp))
                    .has_value());
  }

  SUBCASE("initial_generation = 80 -> feasible, demand served")
  {
    const auto obj = solve_total(ramp_case(
        demand, {3}, R"(,"pmin":80,"initial_generation":80)", kRampUp));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0) == doctest::Approx(3000.0));
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - ramp row binds exactly at RHS against the initial value")
{
  // demand 100 at h1, ramp 60:
  //   initial 20 → gen = 80 (Δ = 60 at the RHS), 20 MW unserved;
  //   unset      → gen = 60, 40 MW unserved.
  const std::vector<double> demand {100.0};
  const auto with_init = solve_total(
      ramp_case(demand, {1}, R"(,"initial_generation":20)", kRampUp));
  const auto cold = solve_total(ramp_case(demand, {1}, "", kRampUp));
  REQUIRE(with_init.has_value());
  REQUIRE(cold.has_value());
  CHECK(with_init.value_or(-1.0)
        == doctest::Approx((10.0 * 80.0) + (1000.0 * 20.0)));
  CHECK(cold.value_or(-1.0)
        == doctest::Approx((10.0 * 60.0) + (1000.0 * 40.0)));

  SUBCASE("ramp-down form reads the same initial value")
  {
    // gen_prev − gen ≤ 60 with initial 161.7 → gen ≥ 101.7 although the
    // demand is 0: the surplus has nowhere to go → infeasible, while the
    // cold start (prev = 0) is trivially feasible.
    constexpr std::string_view ramp_down =
        "generator('g1').generation_prev - generator('g1').generation <= 60";
    CHECK_FALSE(
        solve_total(
            ramp_case({0.0}, {1}, R"(,"initial_generation":161.7)", ramp_down))
            .has_value());
    CHECK(solve_total(ramp_case({0.0}, {1}, "", ramp_down)).value_or(-1.0)
          == doctest::Approx(0.0));
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - later stage of the same phase chains to the previous "
    "stage, never the initial value")
{
  // One phase, four one-block stages, demand [100, 100, 200, 200],
  // initial 20, ramp 60:
  //   s1 ≤ 80 → 80 (20 unserved); s2 ≤ 140 → 100;
  //   s3 ≤ 160 → 160 (40 unserved); s4 ≤ 220 → 200.
  // (s3 reading the initial value would cap it at 80, a 0 at 60.)
  const auto obj = solve_total(ramp_case({100.0, 100.0, 200.0, 200.0},
                                         {4},
                                         R"(,"initial_generation":20)",
                                         kRampUp));
  REQUIRE(obj.has_value());
  CHECK(obj.value_or(-1.0)
        == doctest::Approx((10.0 * (80.0 + 100.0 + 160.0 + 200.0))
                           + (1000.0 * (20.0 + 40.0))));
}

TEST_CASE(  // NOLINT
    "generation_prev - first stage of a later phase never sees the initial "
    "value")
{
  // Two phases of two stages.  Phase 1: s1 ≤ 80 → 80, s2 ≤ 140 → 100.
  // Phase 2 is another LP: `_prev` at its first block has no prior column
  // and carries no cross-phase state link, so the ramp row is NOT emitted
  // there — neither the horizon initial value (s3 ≤ 80)
  // nor a cold-start 0 (s3 ≤ 60):
  //   s3 unconstrained → 200, s4 ≤ 260 → 200.
  const auto obj = solve_total(ramp_case({100.0, 100.0, 200.0, 200.0},
                                         {2, 2},
                                         R"(,"initial_generation":20)",
                                         kRampUp));
  REQUIRE(obj.has_value());
  CHECK(obj.value_or(-1.0)
        == doctest::Approx((10.0 * (80.0 + 100.0 + 200.0 + 200.0))
                           + (1000.0 * 20.0)));
}

TEST_CASE(  // NOLINT
    "generation_prev - a must-run floor above the ramp at a later-phase start "
    "stays feasible")
{
  // pmin 80 (must-run floor), ramp 60, initial 100, demand 100 / 100 in
  // two one-stage phases.  Before #1099 the phase-2 row read prev = 0:
  // gen ≤ 60 < pmin 80 → phase 2 infeasible.  Now the row is not emitted
  // at the phase-2 start: gen = 100 in both stages, 10 $/MWh × 200 MWh =
  // 2000 USD.
  const auto obj =
      solve_total(ramp_case({100.0, 100.0},
                            {1, 1},
                            R"(,"pmin":80,"initial_generation":100)",
                            kRampUp));
  REQUIRE(obj.has_value());
  CHECK(obj.value_or(-1.0) == doctest::Approx(2000.0));

  SUBCASE("one phase: the same-LP chain still binds the ramp")
  {
    // s2 chains to s1 (same LP): gen ≤ 100 + 60, still 100 → 2000 USD.
    CHECK(solve_total(ramp_case({100.0, 100.0},
                                {2},
                                R"(,"pmin":80,"initial_generation":100)",
                                kRampUp))
              .value_or(-1.0)
          == doctest::Approx(2000.0));
  }
}

namespace test_generation_prev_initial_ns
{
namespace
{
/// native Commitment case: a must-run unit (LP-relaxed
/// commitment, so SDDP runs it too; must-run pins u = 1 anyway) with
/// ramp_up = ramp_down = 60 and initial_power 200, demand
/// [200, 150, 100, 100] MW in four one-hour stages grouped as
/// `layout`, generator pmax [1000, 1000, 100, 100] MW.
[[nodiscard]] std::string must_run_case(const std::vector<int>& layout)
{
  return ramp_case({200.0, 150.0, 100.0, 100.0},
                   layout,
                   R"(,"pmax":[[1000],[1000],[100],[100]])",
                   "",
                   R"(,"commitment_array":[{"uid":1,"name":"c1","generator":1,)"
                   R"("must_run":true,"ramp_up":60,"ramp_down":60,)"
                   R"("initial_status":1,"initial_power":200,"relax":true}])");
}

// Hand-computed optimum when no ramp crosses into stage 3 at 10 $/MWh:
// s1: p ∈ [140, 260] → 200; s2: p ∈ [140, 260] → 150; s3: p ≤ 100 →
// 100; s4: p ∈ [40, 160] ∩ [0, 100] → 100.  10 × 550 = 5500 USD.
constexpr double kMustRunCost = 10.0 * (200.0 + 150.0 + 100.0 + 100.0);
}  // namespace
}  // namespace test_generation_prev_initial_ns

TEST_CASE(  // NOLINT
    "Commitment ramp - initial_power is not re-applied at a later-phase "
    "start")
{
  SUBCASE("unit: no first-block ramp rows at the phase-2 start")
  {
    PlanningLP plp(parse_planning_json(must_run_case({2, 2})));
    const auto& scenario = plp.simulation().scenarios().front();
    const auto& stages = plp.simulation().stages();
    REQUIRE(stages.size() == 4);
    const auto ramp_rows = [&](Index phase, std::size_t stage)
    {
      const auto& cmts = plp.system(first_scene_index(), PhaseIndex {phase})
                             .elements<CommitmentLP>();
      REQUIRE(cmts.size() == 1);
      const auto* rows =
          cmts.front().find_ramp_up_rows(scenario, stages[stage]);
      return rows != nullptr ? rows->size() : std::size_t {0};
    };
    CHECK(ramp_rows(0, 0) == 1);  // horizon start: initial_power applies
    CHECK(ramp_rows(0, 1) == 1);  // same phase: chained to s1
    CHECK(ramp_rows(1, 2) == 0);  // later-phase start: no previous value
    CHECK(ramp_rows(1, 3) == 1);  // interior of phase 2
  }

  SUBCASE("monolithic, two phases: feasible at the hand-computed cost")
  {
    // Before #1099: initial_power 200 re-applied at s3 forced
    // p ≥ 200 − 60 = 140 > pmax 100 → phase 2 infeasible.
    const auto obj = solve_total(must_run_case({2, 2}));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0) == doctest::Approx(kMustRunCost));
  }

  SUBCASE("monolithic, one phase: the same-LP chain gives the same cost")
  {
    // s3 chains to s2 = 150: p ≥ 90, p ≤ 100 → 100 (same optimum).
    CHECK(solve_total(must_run_case({4})).value_or(-1.0)
          == doctest::Approx(kMustRunCost));
  }

  SUBCASE("SDDP, two phases: feasible, bound at the same cost")
  {
    auto planning = parse_planning_json(must_run_case({2, 2}));
    planning.options.method = MethodType::sddp;
    PlanningLP plp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 5;
    opts.convergence_tol = 1e-6;
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    CHECK(results->back().upper_bound == doctest::Approx(kMustRunCost));
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - native Commitment ramp falls back to "
    "initial_generation")
{
  // Commitment ramp_up = 60, online at t = 0, demand 100 at h1:
  //   p[0] ≤ p_prev + 60.  Integer commitment: with `relax` the LP admits
  //   startup = shutdown = ½ on the online unit, whose start-up ramp term
  //   then lifts the cap (the rows startup ≤ status / shutdown ≤
  //   1 − status that closed that were removed on 2026-11-26).
  const std::vector<double> demand {100.0};
  const auto commitment = [](std::string_view extra)
  {
    return std::format(
        R"(,"commitment_array":[{{"uid":1,"name":"c1","generator":1,)"
        R"("ramp_up":60,"initial_status":1{}}}])",
        extra);
  };

  SUBCASE("neither set -> p_prev = 0 -> gen 60")
  {
    CHECK(solve_total(ramp_case(demand, {1}, "", "", commitment("")))
              .value_or(-1.0)
          == doctest::Approx((10.0 * 60.0) + (1000.0 * 40.0)));
  }
  SUBCASE("initial_generation only -> p_prev = 80 -> demand served")
  {
    CHECK(
        solve_total(
            ramp_case(
                demand, {1}, R"(,"initial_generation":80)", "", commitment("")))
            .value_or(-1.0)
        == doctest::Approx(1000.0));
  }
  SUBCASE("initial_power wins over initial_generation")
  {
    CHECK(solve_total(ramp_case(demand,
                                {1},
                                R"(,"initial_generation":80)",
                                "",
                                commitment(R"(,"initial_power":20)")))
              .value_or(-1.0)
          == doctest::Approx((10.0 * 80.0) + (1000.0 * 20.0)));
  }
}

TEST_CASE("generation_prev - initial_generation JSON round-trip")  // NOLINT
{
  const auto planning = parse_planning_json(
      ramp_case({100.0}, {1}, R"(,"initial_generation":42.5)", kRampUp));
  REQUIRE(planning.system.generator_array.size() == 1);
  CHECK(
      planning.system.generator_array.front().initial_generation.value_or(-1.0)
      == doctest::Approx(42.5));
}

TEST_CASE(  // NOLINT
    "generation_prev - prev_stage_link = none restores the legacy stage-start "
    "0")
{
  // Same 4-stage, one-phase case as the same-phase link test, with the
  // stage link switched off: the horizon start still reads the initial
  // value (s1 ≤ 80), but every later stage start reads 0 again:
  //   s1 → 80 (20 unserved), s2 ≤ 60 → 60 (40), s3 ≤ 60 → 60 (140),
  //   s4 ≤ 60 → 60 (140).
  const std::vector<double> demand {100.0, 100.0, 200.0, 200.0};
  const auto legacy = solve_total(ramp_case(demand,
                                            {4},
                                            R"(,"initial_generation":20)",
                                            kRampUp,
                                            "",
                                            R"(,"prev_stage_link":"none")"));
  REQUIRE(legacy.has_value());
  CHECK(legacy.value_or(-1.0)
        == doctest::Approx((10.0 * (80.0 + 60.0 + 60.0 + 60.0))
                           + (1000.0 * (20.0 + 40.0 + 140.0 + 140.0))));

  SUBCASE("explicit stage equals the default")
  {
    const auto linked = solve_total(ramp_case(demand,
                                              {4},
                                              R"(,"initial_generation":20)",
                                              kRampUp,
                                              "",
                                              R"(,"prev_stage_link":"stage")"));
    CHECK(linked.value_or(-1.0)
          == doctest::Approx((10.0 * (80.0 + 100.0 + 160.0 + 200.0))
                             + (1000.0 * (20.0 + 40.0))));
  }

  SUBCASE("an unknown value is a validation error")
  {
    auto planning = parse_planning_json(
        ramp_case(demand, {4}, "", kRampUp, "", R"(,"prev_stage_link":"x")"));
    const auto result = validate_planning(planning);
    const auto hit = std::ranges::any_of(
        result.errors,
        [](const std::string& e) { return e.contains("prev_stage_link"); });
    CHECK(hit);
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - a later-phase start is counted for the WARN summary")
{
  const std::vector<double> demand {100.0, 100.0, 200.0, 200.0};
  const auto counts = [&](const std::vector<int>& layout)
  {
    PlanningLP plp(parse_planning_json(
        ramp_case(demand, layout, R"(,"initial_generation":20)", kRampUp)));
    return plp.simulation().prev_at_phase_start_counts();
  };

  SUBCASE("two phases: the phase-2 start of 'ramp' is recorded")
  {
    const auto c = counts({2, 2});
    REQUIRE(c.contains("ramp"));
    const auto& terms = c.at("ramp");
    REQUIRE(terms.size() == 1);
    CHECK(terms.begin()->first == "generator(g1).generation_prev");
    CHECK(terms.begin()->second >= 1);
  }
  SUBCASE("one phase: nothing is recorded")
  {
    CHECK(counts({4}).empty());
  }
}

// ─── prev_stage_link = "phase": cross-phase chaining ──────

TEST_CASE(  // NOLINT
    "generation_prev - must_run unit is LP-infeasible at an internal phase "
    "boundary unless _prev chains across phases")
{
  // The issue repro: a must-run unit whose pmin exceeds the ramp limit.
  // At an internal phase boundary the ramp row `gen - gen_prev <= 60`
  // used to read `gen <= 60` (generation_prev resolved to the constant 0)
  // while must-run forced gen >= 80 -> LP-infeasible.  Under
  // `prev_stage_link = "phase"` the row chains to the previous phase's
  // terminal dispatch (100 with demand 100 everywhere).
  const std::vector<double> demand {100.0, 100.0, 100.0, 100.0};

  SUBCASE("default (stage): feasible, no ramp coupling at the boundary")
  {
    // the phase-2 start has no previous value, so the
    // ramp row is not emitted there (it used to read prev = 0 and make
    // the LP infeasible): 100 MW every hour at 10 $/MWh = 4000 USD.
    // initial_generation 80 covers the horizon start (s1: gen <= 60 + 80),
    // which keeps its row.
    const auto obj = solve_total(ramp_case(
        demand, {2, 2}, R"(,"pmin":80,"initial_generation":80)", kRampUp));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0) == doctest::Approx(4000.0));
  }

  SUBCASE("phase: feasible, demand fully served")
  {
    // initial_generation 80 covers the horizon start (s1: gen ≤ 60 + 80);
    // the phase-2 start chains to the phase-1 terminal dispatch instead of
    // re-reading it.
    const auto obj =
        solve_total(ramp_case(demand,
                              {2, 2},
                              R"(,"pmin":80,"initial_generation":80)",
                              kRampUp,
                              "",
                              R"(,"prev_stage_link":"phase")"));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0) == doctest::Approx(4000.0));
  }

  SUBCASE("issue numbers: pmin 88.3, ramp 43.3, initial_generation 88.3")
  {
    // CEN PCP shape: the unit starts hot (initial_generation 88.3 > the
    // ramp limit 43.3).  Phase 1 is feasible (horizon start reads the
    // initial value; the phase-1 interior chains within the phase).  The
    // LP used to break at the phase-2 first block, where the old build
    // forces generation_prev = 0 -> gen <= 43.3 < pmin 88.3.
    constexpr std::string_view ramp43 =
        "generator('g1').generation - generator('g1').generation_prev <= 43.3";
    const auto* const gen = R"(,"pmin":88.3,"initial_generation":88.3)";

    // Default (stage): no row at the phase-2 start, feasible (4000 USD).
    const auto free_boundary =
        solve_total(ramp_case(demand, {2, 2}, gen, ramp43));
    REQUIRE(free_boundary.has_value());
    CHECK(free_boundary.value_or(-1.0) == doctest::Approx(4000.0));
    const auto obj = solve_total(ramp_case(
        demand, {2, 2}, gen, ramp43, "", R"(,"prev_stage_link":"phase")"));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0) == doctest::Approx(4000.0));
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - phase option propagates the previous phase's "
    "terminal dispatch into the first block of the next phase")
{
  // Demands [100, 100, 200, 200], ramp 60, no initial value:
  //   s1 <= 60        -> 60  (40 unserved)
  //   s2 <= 120       -> 100  <- phase-1 terminal dispatch
  //   s3 <= 60 + 100  -> 160 (40 unserved)   [prev = 100, not 0/60]
  //   s4 <= 160 + 60  -> 200
  const std::vector<double> demand {100.0, 100.0, 200.0, 200.0};

  const auto phased = solve_total(ramp_case(
      demand, {2, 2}, "", kRampUp, "", R"(,"prev_stage_link":"phase")"));
  REQUIRE(phased.has_value());
  CHECK(phased.value_or(-1.0)
        == doctest::Approx((10.0 * (60.0 + 100.0 + 160.0 + 200.0))
                           + (1000.0 * (40.0 + 40.0))));

  SUBCASE("chained phases behave like one continuous phase")
  {
    // Same demands in a single phase: identical dispatch chain, so the
    // objective must match exactly.  This is the physical meaning of the
    // fix: an internal phase boundary must not behave like a cold start.
    const auto flat = solve_total(ramp_case(
        demand, {4}, "", kRampUp, "", R"(,"prev_stage_link":"phase")"));
    REQUIRE(flat.has_value());
    CHECK(flat.value_or(-1.0) == doctest::Approx(phased.value_or(-1.0)));
  }

  SUBCASE("stage: no ramp coupling at the internal boundary")
  {
    // the phase-2 start has no previous value, so the
    // ramp row is not emitted there (no forced 0): s3 = 200, then
    // s4 <= 200 + 60 -> 200.  Only s1 is short (40 unserved).
    const auto free_boundary = solve_total(ramp_case(
        demand, {2, 2}, "", kRampUp, "", R"(,"prev_stage_link":"stage")"));
    REQUIRE(free_boundary.has_value());
    CHECK(free_boundary.value_or(-1.0)
          == doctest::Approx((10.0 * (60.0 + 100.0 + 200.0 + 200.0))
                             + (1000.0 * 40.0)));
  }

  SUBCASE("the horizon initial value is never re-applied at a later phase")
  {
    // initial_generation 80 lifts s1 only; the phase-2 start must chain to
    // the phase-1 TERMINAL dispatch (100), not to 80: s3 <= 60 + 100 = 160
    // (40 unserved), not <= 140 (60 unserved).
    const auto obj = solve_total(ramp_case(demand,
                                           {2, 2},
                                           R"(,"initial_generation":80)",
                                           kRampUp,
                                           "",
                                           R"(,"prev_stage_link":"phase")"));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0)
          == doctest::Approx((10.0 * (100.0 + 100.0 + 160.0 + 200.0))
                             + (1000.0 * (0.0 + 40.0))));
  }

  SUBCASE("the horizon start still reads initial_generation under phase")
  {
    // Single phase, demand 100, initial 20: gen = 80 (20 unserved) — the
    // phase option must not change the horizon-start rule.
    const auto obj = solve_total(ramp_case({100.0},
                                           {1},
                                           R"(,"initial_generation":20)",
                                           kRampUp,
                                           "",
                                           R"(,"prev_stage_link":"phase")"));
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(-1.0)
          == doctest::Approx((10.0 * 80.0) + (1000.0 * 20.0)));
  }

  SUBCASE("no boundary-0 WARN is recorded when the chain resolved")
  {
    // White box: the later-phase-start counter only fires when a `_prev`
    // term actually read the boundary constant.  With chaining resolved
    // the count stays empty (legacy modes still record it — pinned by the
    // WARN-summary test above).
    PlanningLP plp(parse_planning_json(ramp_case(
        demand, {2, 2}, "", kRampUp, "", R"(,"prev_stage_link":"phase")")));
    CHECK(plp.simulation().prev_at_phase_start_counts().empty());
  }
}

TEST_CASE(  // NOLINT
    "generation_prev - ramp-down rows bind at the phase boundary under "
    "phase chaining")
{
  // Demands [100, 100, 0, 0]; the unit runs at 100 through phase 1.  The
  // ramp-down row `gen_prev - gen <= 60` at the phase-2 start reads
  // gen >= prev - 60.  Under the default (stage) the row is not emitted
  // at the phase-2 start (gen = 0 solves phase 2); chained, the unit must
  // still produce 40 with nowhere to go -> the LP is infeasible.  Both
  // directions pin the chain.
  constexpr std::string_view ramp_down =
      "generator('g1').generation_prev - generator('g1').generation <= 60";
  const std::vector<double> demand {100.0, 100.0, 0.0, 0.0};

  const auto free_boundary =
      solve_total(ramp_case(demand, {2, 2}, "", ramp_down));
  REQUIRE(free_boundary.has_value());
  CHECK(free_boundary.value_or(-1.0)
        == doctest::Approx(10.0 * (100.0 + 100.0)));

  CHECK_FALSE(solve_total(ramp_case(demand,
                                    {2, 2},
                                    "",
                                    ramp_down,
                                    "",
                                    R"(,"prev_stage_link":"phase")"))
                  .has_value());
}

TEST_CASE(  // NOLINT
    "generation_prev - SDDP multi-phase forward pass pins the incoming "
    "column to the previous phase's terminal dispatch")
{
  // Same must-run repro as the monolithic case: the forward pass solves
  // phase 1 (terminal dispatch 100), pins phase 2's incoming
  // `generation_in` column to it, and the phase-2 ramp row is feasible.
  // (The default "stage" leaves the boundary free instead.)
  const std::vector<double> demand {100.0, 100.0, 100.0, 100.0};

  auto planning =
      parse_planning_json(ramp_case(demand,
                                    {2, 2},
                                    R"(,"pmin":80,"initial_generation":80)",
                                    kRampUp,
                                    "",
                                    R"(,"prev_stage_link":"phase")"));
  planning.options.method = MethodType::sddp;
  PlanningLP plp(std::move(planning));

  SUBCASE("producer state source registered and linked to phase 2")
  {
    const auto& sim = plp.simulation();
    const auto scene = first_scene_index();
    const auto& sv_map = sim.state_variables(scene, PhaseIndex {0});
    bool found = false;
    for (const auto& [key, svar] : sv_map) {
      if (key.class_name == "generator" && key.uid == Uid {1}
          && key.col_name == "generation")
      {
        found = true;
        const auto deps = svar.dependent_variables();
        REQUIRE_FALSE(deps.empty());
        CHECK(deps.front().phase_index() == PhaseIndex {1});
        CHECK(deps.front().scene_index() == scene);
      }
    }
    CHECK(found);
  }

  SUBCASE("SDDP solve converges with the chained boundary")
  {
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 5;
    sddp_opts.convergence_tol = 1e-6;
    sddp_opts.enable_api = false;

    SDDPMethod sddp(plp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    CHECK(std::isfinite(results->back().upper_bound));
    CHECK(std::isfinite(results->back().lower_bound));

    // Both phase cells solved to optimality (the forward pass pinned the
    // incoming column, so the phase-2 LP was feasible).
    for (Index p = 0; p < 2; ++p) {
      CHECK(plp.system(first_scene_index(), PhaseIndex {p})
                .linear_interface()
                .is_optimal());
    }
  }
}
