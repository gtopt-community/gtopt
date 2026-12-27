// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_demand_profile_unserved.cpp
 * @brief     A profiled demand pays VOLL only on the load it asks for
 * @date      2026-12-23
 *
 * The load asked for is `min(profile × capacity, lmax)`.  The unserved
 * load used to be `lmax − load` with `lmax` defaulting to the capacity,
 * so 100 MW at profile 0.6, fully served, reported 40 MW unserved and
 * paid the failure cost on them.
 *
 * Base case: 1 block of 10 h, demand of 100 MW capacity at profile 0.6
 * (60 MW), generator at 20 $/MWh, failure cost 1000 $/MWh.
 */

#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/capacity_profile_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/demand_profile_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

struct DpuCase
{
  std::string_view demand {R"("capacity": 100)"};
  double gen_capacity {200.0};
  double profile {0.6};
  bool unified {false};  ///< CapacityProfile instead of DemandProfile
  bool rhs_shift {false};  ///< `demand_fail_rhs_shift` (Option C)
  std::string_view extra {};  ///< more system arrays, with leading comma
};

[[nodiscard]] Planning dpu_planning(const DpuCase& c)
{
  const auto profile = c.unified
      ? std::format(
            R"("capacity_profile_array": [{{"uid": 1, "name": "p1",
               "owner_kind": "demand", "owner": "d1", "profile": {}}}])",
            c.profile)
      : std::format(
            R"("demand_profile_array": [{{"uid": 1, "name": "p1",
               "demand": "d1", "profile": {}}}])",
            c.profile);
  Planning planning;
  planning.merge(parse_planning_json(std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
              "model_options": {{"use_single_bus": true,
                                "demand_fail_cost": 1000,
                                "demand_fail_rhs_shift": {},
                                "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "dpu",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", {}}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 20,
       "capacity": {}}},
      {{"uid": 2, "name": "bk", "bus": "b1", "gcost": 5000,
       "capacity": 1000}}],
    {}{}}}
}})",
      c.rhs_shift,
      c.demand,
      c.gen_capacity,
      profile,
      c.extra)));
  return planning;
}

struct DpuResult
{
  double objective {0.0};  ///< [$]
  double load {0.0};  ///< [MW]
  double fail {0.0};  ///< [MW]
  double requested {0.0};  ///< [MW]
};

[[nodiscard]] DpuResult dpu_result(SystemLP& sys)
{
  auto& li = sys.linear_interface();
  REQUIRE(li.resolve().has_value());
  REQUIRE(li.is_optimal());
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& block = stage.blocks().front();
  const auto& dem = sys.element<DemandLP>(DemandLPSId {Uid {1}});
  const auto sol = li.get_col_sol();
  // `lp_reduction`: no column when the demand asks for nothing.
  const auto& load_cols = dem.lookup_load_cols(scenario, stage);
  const auto load_it = load_cols.find(block.uid());
  return {
      .objective = li.get_obj_value(),
      .load = load_it != load_cols.end() ? sol[load_it->second] : 0.0,
      .fail = dem.fail_sol_at(scenario, stage, block, sol),
      .requested =
          dem.requested_load_at(scenario, stage, block.uid()).value_or(-1.0),
  };
}

[[nodiscard]] DpuResult dpu_solve(const DpuCase& c)
{
  PlanningLP plp(dpu_planning(c));
  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  return dpu_result(sys);
}

/// Solve @p c, then again with the profile rewritten to @p new_profile as
/// an SDDP aperture does.
[[nodiscard]] DpuResult dpu_aperture(const DpuCase& c, double new_profile)
{
  PlanningLP plp(dpu_planning(c));
  auto& sys = plp.systems().front().front();
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto update = [&](const auto& prof)
  {
    REQUIRE(prof.update_aperture(
        sys.linear_interface(),
        scenario,
        [new_profile](StageUid /*st*/, BlockUid /*bl*/)
        { return std::optional<double> {new_profile}; },
        stage));
  };
  for (const auto& prof : sys.elements<DemandProfileLP>()) {
    update(prof);
  }
  for (const auto& prof : sys.elements<CapacityProfileLP>()) {
    update(prof);
  }
  return dpu_result(sys);
}

/// Expandable demand: 10 modules of 10 MW at @p annual_capcost $/MW-year.
[[nodiscard]] std::string dpu_expandable(double annual_capcost)
{
  return std::format(
      R"("capacity": 0, "expcap": 10, "expmod": 10, "capmax": 100,
         "annual_capcost": {})",
      annual_capcost);
}

}  // namespace

TEST_CASE("Profiled demand - served load pays no failure cost")  // NOLINT
{
  // 60 MW × 10 h × 20 $/MWh = 12,000 $ (it was 412,000 $ with 40 MW of
  // reported failure).
  for (const bool unified : {false, true}) {
    for (const bool rhs_shift : {false, true}) {
      CAPTURE(unified);
      CAPTURE(rhs_shift);
      const auto r =
          dpu_solve(DpuCase {.unified = unified, .rhs_shift = rhs_shift});
      CHECK(r.load == doctest::Approx(60.0));
      CHECK(r.fail == doctest::Approx(0.0));
      CHECK(r.requested == doctest::Approx(60.0));
      CHECK(r.objective == doctest::Approx(12000.0));
    }
  }
}

TEST_CASE("Profiled demand - shortfall measured from the profile")  // NOLINT
{
  // 40 MW available: 20 MW unserved.  40·10·20 + 20·10·1000 = 208,000 $.
  for (const bool unified : {false, true}) {
    CAPTURE(unified);
    const auto r =
        dpu_solve(DpuCase {.gen_capacity = 40.0, .unified = unified});
    CHECK(r.load == doctest::Approx(40.0));
    CHECK(r.fail == doctest::Approx(20.0));
    CHECK(r.objective == doctest::Approx(208000.0));
  }
}

TEST_CASE("Profiled demand - lmax below the profile load")  // NOLINT
{
  // min(60, 50) = 50 MW asked for, 40 MW available, 10 MW unserved:
  // 40·10·20 + 10·10·1000 = 108,000 $.
  const DpuCase c {
      .demand = R"("capacity": 100, "lmax": 50)",
      .gen_capacity = 40.0,
  };
  const auto r = dpu_solve(c);
  CHECK(r.requested == doctest::Approx(50.0));
  CHECK(r.load == doctest::Approx(40.0));
  CHECK(r.fail == doctest::Approx(10.0));
  CHECK(r.objective == doctest::Approx(108000.0));

  // An `lmax` of 0 (not yet energized) asks for nothing.
  const auto z = dpu_solve(DpuCase {.demand = R"("capacity": 100, "lmax": 0)"});
  CHECK(z.load == doctest::Approx(0.0));
  CHECK(z.fail == doctest::Approx(0.0));
  CHECK(z.objective == doctest::Approx(0.0));
}

TEST_CASE("Profiled demand - expandable capacity")  // NOLINT
{
  SUBCASE("cheap capacity is built for the whole profile")
  {
    // 100 MW at 1 $/MW·h serve 0.6 × 100 = 60 MW:
    // 60·10·20 + 100·10·1 = 13,000 $.
    const auto demand = dpu_expandable(8760.0);
    const auto r = dpu_solve(DpuCase {.demand = demand});
    CHECK(r.load == doctest::Approx(60.0));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.objective == doctest::Approx(13000.0));
  }
  SUBCASE("capacity dearer than the load it serves is not built")
  {
    // 1 MW of capacity saves 0.6 × (1000 − 20) = 588 $/h and costs
    // 1000 $/h: nothing built, 60 MW unserved, 600,000 $.
    const auto demand = dpu_expandable(8.76e6);
    const auto r = dpu_solve(DpuCase {.demand = demand});
    CHECK(r.load == doctest::Approx(0.0));
    CHECK(r.fail == doctest::Approx(60.0));
    CHECK(r.objective == doctest::Approx(600000.0));
  }
}

TEST_CASE("Profiled demand - an aperture moves the load asked for")  // NOLINT
{
  // Profile 0.6 → 0.3: 30 MW × 10 h × 20 $/MWh = 6,000 $, no failure.
  // The baseline used to stay in the objective constant of the clone.
  for (const bool unified : {false, true}) {
    CAPTURE(unified);
    for (const std::string_view demand :
         {R"("capacity": 100)", R"("capacity": 100, "lmax": 50)"})
    {
      CAPTURE(demand);
      const auto r =
          dpu_aperture(DpuCase {.demand = demand, .unified = unified}, 0.3);
      CHECK(r.load == doctest::Approx(30.0));
      CHECK(r.fail == doctest::Approx(0.0));
      CHECK(r.objective == doctest::Approx(6000.0));
    }
    // Expandable: 100 MW built for 30 MW, 6,000 + 1,000 $.
    const auto demand = dpu_expandable(8760.0);
    const auto r =
        dpu_aperture(DpuCase {.demand = demand, .unified = unified}, 0.3);
    CHECK(r.load == doctest::Approx(30.0));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.objective == doctest::Approx(7000.0));
  }
}

TEST_CASE("Profiled demand - demand.fail in a user constraint")  // NOLINT
{
  // 40 MW at 20 $/MWh; the 5000 $/MWh unit is dearer than the failure
  // cost, so 20 MW fail.  `fail <= 5` moves 15 MW to it:
  // 10·(40·20 + 15·5000 + 5·1000) = 808,000 $.
  const auto r = dpu_solve(DpuCase {
      .gen_capacity = 40.0,
      .extra = R"(, "user_constraint_array": [{"uid": 1, "name": "uc",
                  "expression": "demand('d1').fail <= 5"}])",
  });
  CHECK(r.load == doctest::Approx(55.0));
  CHECK(r.fail == doctest::Approx(5.0));
  CHECK(r.objective == doctest::Approx(808000.0));
}
