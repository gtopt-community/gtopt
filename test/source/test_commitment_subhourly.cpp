// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_subhourly.cpp
 * @brief     Ramp rows, fixed status and state carry-over at 1/5/15-min
 *            blocks (sub-hourly re-dispatch, internal analysis)
 * @date      2026-11-30
 *
 * `Commitment.ramp_up` / `ramp_down` are rates [MW/h]; the LP row of a
 * block of length Δt [h] allows RU·Δt.  The same hour split into 1-, 5-,
 * 15- or 60-min blocks must therefore give the same physical ramp
 * (MW per minute), and the cheap unit's energy follows the closed form
 * Σ_k RU·(k·Δt)·Δt = RU·(n+1)/(2n) for n blocks of 1/n h.
 * `startup_ramp = shutdown_ramp = 0`: the relaxed unit cannot borrow
 * ramp room from a fractional start/stop pair (v = w > 0, u = 1).
 */

#include <format>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] std::string blocks_json(int n)
{
  std::string out;
  const double dt = 1.0 / n;
  for (int k = 0; k < n; ++k) {
    out += std::format(
        R"({}{{"uid": {}, "duration": {}}})", k == 0 ? "" : ",", k + 1, dt);
  }
  return out;
}

/// One hour in @p n blocks: demand 120 MW, a cheap unit (10 $/MWh)
/// ramping from @p p0 at @p ru MW/h, an expensive one (100 $/MWh).
/// @p fixed adds `fixed_status = 1` (u pinned, no shutdown).
[[nodiscard]] double hour_obj(
    int n, double ru, double rd, double p0, double cheap_cost, bool fixed)
{
  const auto json = std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1000,
      "scale_objective": 1.0}}}},
  "simulation": {{"block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": {},
                     "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "subhourly_ramp",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 120,
                      "capacity": 120}}],
    "generator_array": [
      {{"uid": 1, "name": "g_ramp", "bus": 1, "gcost": {},
        "capacity": 200}},
      {{"uid": 2, "name": "g_other", "bus": 1, "gcost": {},
        "capacity": 200}}],
    "commitment_array": [{{"uid": 1, "name": "uc_ramp",
      "generator": "g_ramp", "pmin": 0, "relax": true,
      "ramp_up": {}, "ramp_down": {}, "startup_ramp": 0,
      "shutdown_ramp": 0, "initial_status": 1,
      "initial_hours": 100, "initial_power": {}{}}}]
  }}
}})",
      blocks_json(n),
      n,
      cheap_cost,
      cheap_cost < 50.0 ? 100.0 : 10.0,
      ru,
      rd,
      p0,
      fixed ? R"(, "fixed_status": 1)" : "");
  PlanningLP plp(parse_planning_json(json));
  REQUIRE(plp.resolve().has_value());
  return plp.systems().front().front().linear_interface().get_obj_value();
}

}  // namespace

TEST_CASE("Commitment ramp: MW/h rate scales with 1/5/15/60-min blocks")
// NOLINT
{
  // RU = 60 MW/h = 1 MW/min from P0 = 0: the cheap unit's energy over
  // the hour is 30·(n+1)/n MWh; the rest (120 − E) comes at 100 $/MWh.
  for (const int n : {1, 4, 12, 60}) {
    CAPTURE(n);
    const double e_cheap = 30.0 * (n + 1.0) / n;
    const double expected = (10.0 * e_cheap) + (100.0 * (120.0 - e_cheap));
    CHECK(hour_obj(n, 60.0, 60.0, 0.0, 10.0, false)
          == doctest::Approx(expected));
  }
}

TEST_CASE(
    "Commitment ramp: non-binding ramp gives the same energy at any "
    "resolution")  // NOLINT
{
  // RU large: the cheap unit serves all 120 MWh whatever the block size.
  for (const int n : {1, 4, 12, 60}) {
    CAPTURE(n);
    CHECK(hour_obj(n, 1.0e4, 1.0e4, 120.0, 10.0, false)
          == doctest::Approx(1200.0));
  }
}

TEST_CASE(
    "Commitment fixed_status + initial_power: ramp-down from the "
    "carried state at 5-min blocks")  // NOLINT
{
  // Expensive unit (50 $/MWh) pinned online, P0 = 100 MW, RD = 60 MW/h
  // = 5 MW per 5-min block: p_k = 100 − 5k, k = 1..12 → 67.5 MWh at
  // 50 $/MWh, the remaining 52.5 MWh at 10 $/MWh.
  CHECK(hour_obj(12, 60.0, 60.0, 100.0, 50.0, true)
        == doctest::Approx((50.0 * 67.5) + (10.0 * 52.5)));
  // At 1-min blocks the same 1 MW/min ramp: p_k = 100 − k, k = 1..60
  // → Σ(100 − k)/60 = 100 − 30.5 = 69.5 MWh.
  CHECK(hour_obj(60, 60.0, 60.0, 100.0, 50.0, true)
        == doctest::Approx((50.0 * 69.5) + (10.0 * 50.5)));
}
