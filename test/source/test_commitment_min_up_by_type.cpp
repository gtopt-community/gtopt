// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_min_up_by_type.cpp
 * @brief     Minimum up time by start type (`Commitment.hot_min_up_time`,
 *            `warm_min_up_time`, `cold_min_up_time`)
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A start is hot / warm / cold by the hours offline before it
 * (`hot_start_time`, `cold_start_time`) and each type has its own minimum
 * hours in service.  Common unit: `g1` 10 $/MWh, no-load 200 $/h, 100 MW;
 * backup `g2` 20 $/MWh.  One hour of g1 ON at load L saves 10·L − 200 $
 * (+800 at 100 MW, −200 at 0 MW), so
 *
 *   objective = Σ_b 20·L_b·h_b − Σ_{b ON} h_b·(10·L_b − 200) + start costs
 *
 * and every objective below is counted by hand from the hours ON.  The
 * last test compares the MIP with the enumeration of every ON / OFF
 * pattern, on fixed pseudo-random cases.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace min_up_by_type_test
{
namespace
{

struct TypeCase
{
  std::vector<double> load {};  ///< MW per block
  std::vector<double> dur {};  ///< block hours; empty = 1 h each
  std::vector<std::size_t> stages {};  ///< blocks per stage; empty = one
  std::string uc {};  ///< commitment fields (leading comma)
  std::string model_extra {};  ///< model_options members (leading comma)
  bool members {false};  ///< configuration of g1 and a dearer variant
};

/// `hot_start_time`, `cold_start_time` and the three minimum up times.
[[nodiscard]] std::string type_fields(double hot_time,
                                      double cold_time,
                                      const std::array<double, 3>& min_up)
{
  return std::format(
      R"(, "hot_start_time": {}, "cold_start_time": {},
         "hot_min_up_time": {}, "warm_min_up_time": {},
         "cold_min_up_time": {})",
      hot_time,
      cold_time,
      min_up[0],
      min_up[1],
      min_up[2]);
}

[[nodiscard]] double block_hours(const TypeCase& c, std::size_t b)
{
  return c.dur.empty() ? 1.0 : c.dur[b];
}

[[nodiscard]] std::string type_json(const TypeCase& c)
{
  auto sizes = c.stages;
  if (sizes.empty()) {
    sizes.push_back(c.load.size());
  }
  std::string blocks;
  std::string stages;
  std::string lmax;
  std::size_t b = 0;
  for (std::size_t s = 0; s < sizes.size(); ++s) {
    const auto* const sep = s == 0 ? "" : ", ";
    stages += std::format(
        R"({}{{"uid": {}, "first_block": {}, "count_block": {},
            "chronological": true}})",
        sep,
        s + 1,
        b,
        sizes[s]);
    lmax += std::format("{}[", sep);
    for (std::size_t k = 0; k < sizes[s]; ++k, ++b) {
      blocks += std::format(R"({}{{"uid": {}, "duration": {:.17g}}})",
                            b == 0 ? "" : ", ",
                            b + 1,
                            block_hours(c, b));
      lmax += std::format("{}{}", k == 0 ? "" : ", ", c.load[b]);
    }
    lmax += ']';
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 100000,
                                  "scale_objective": 1{}}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "min_up_by_type",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [{}]}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10,
        "capacity": 100}},{}
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 20,
        "capacity": 1000}}],
    "commitment_array": [{{"uid": 1, "name": "uc", {},
                           "noload_cost": 200{}}}]}}
}})",
      c.model_extra,
      blocks,
      stages,
      lmax,
      c.members ? R"(
      {"uid": 3, "name": "g1_dear", "bus": "b1", "gcost": 15,
        "capacity": 100},)"
                : "",
      c.members ? R"("members": [{"generator": "g1"},
                                 {"generator": "g1_dear"}])"
                : R"("generator": "g1")",
      c.uc);
}

struct TypeResult
{
  double obj {};
  std::vector<int> u {};
  /// (block, type 0 / 1 / 2) of every start, in time order.
  std::vector<std::pair<std::size_t, std::size_t>> starts {};
  std::size_t rows {};
  std::size_t cols {};
  bool has_types {false};
};

[[nodiscard]] TypeResult solve(const TypeCase& c)
{
  PlanningLP plp(
      solver_test::with_mip_solver(parse_planning_json(type_json(c))));
  const auto solved = plp.resolve();
  REQUIRE(solved.has_value());
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  // The configuration follows its members' status elements.
  const auto& uc = sys.elements<CommitmentLP>().back();
  TypeResult r {
      .obj = li.get_obj_value(),
      .rows = static_cast<std::size_t>(li.get_numrows()),
      .cols = static_cast<std::size_t>(li.get_numcols()),
  };
  std::size_t b = 0;
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& block : stage.blocks()) {
      const auto ucol = uc.lookup_status_col(scenario, stage, block.uid());
      REQUIRE(ucol.has_value());
      r.u.push_back(sol[value_of(ucol.value_or(ColIndex {}))] > 0.5 ? 1 : 0);
      if (const auto cols =
              uc.lookup_start_type_cols(scenario, stage, block.uid()))
      {
        r.has_types = true;
        for (std::size_t k = 0; k < cols->size(); ++k) {
          if (sol[value_of(cols->at(k))] > 0.5) {
            r.starts.emplace_back(b, k);
          }
        }
      }
      ++b;
    }
  }
  return r;
}

[[nodiscard]] int hours_on(const TypeResult& r)
{
  return static_cast<int>(std::ranges::count(r.u, 1));
}

[[nodiscard]] bool no_mip_solver()
{
  if (solver_test::first_mip_solver().empty()) {
    MESSAGE("Skipping — no MIP solver available");
    return true;
  }
  return false;
}

/// Offline unit with `initial_hours` = @p hours.
[[nodiscard]] std::string off_for(double hours)
{
  return std::format(R"(, "initial_status": 0, "initial_hours": {})", hours);
}

using Starts = std::vector<std::pair<std::size_t, std::size_t>>;

// ── Enumeration of the definition ──

struct Rules
{
  double hot_time {};
  double cold_time {};
  std::array<double, 3> min_up {};
  double min_down {};
  bool cyclic {};
  bool initial_on {};
  double initial_hours {};
  std::size_t initial_type {};
  std::array<double, 3> cost {};  ///< start cost by type
};

/// The starts of pattern @p u with their types; nullopt when a minimum
/// up / down time is not served.
[[nodiscard]] std::optional<Starts> classify(const TypeCase& c,
                                             const Rules& r,
                                             const std::vector<int>& u)
{
  const auto n = u.size();
  const auto prev = [&](std::size_t p) -> int
  {
    if (p > 0) {
      return u[p - 1];
    }
    return r.cyclic ? u[n - 1] : static_cast<int>(r.initial_on);
  };
  // Status kept for `hours` from the start of period p.
  const auto kept = [&](std::size_t p, double hours)
  {
    double t = 0.0;
    for (std::size_t s = 0; s < (r.cyclic ? n : n - p) && t < hours; ++s) {
      const auto q = (p + s) % n;
      if (u[q] != u[p]) {
        return false;
      }
      t += block_hours(c, q);
    }
    return true;
  };
  Starts starts;
  double clock = 0.0;
  const double carry = r.cyclic
      ? 0.0
      : (r.initial_on ? r.min_up.at(r.initial_type) : r.min_down)
          - r.initial_hours;
  for (std::size_t p = 0; p < n; ++p) {
    if (clock < carry && u[p] != static_cast<int>(r.initial_on)) {
      return std::nullopt;
    }
    if (u[p] == 0 && prev(p) == 1 && !kept(p, r.min_down)) {
      return std::nullopt;
    }
    if (u[p] == 1 && prev(p) == 0) {
      double offline = 0.0;
      bool stop_found = false;
      for (std::size_t s = 1; s <= (r.cyclic ? n - 1 : p) && !stop_found; ++s) {
        const auto q = (p + n - s) % n;
        offline += block_hours(c, q);
        stop_found = prev(q) == 1;
      }
      if (!stop_found) {
        offline = clock + r.initial_hours;
      }
      std::size_t type = 2;
      if (offline < r.hot_time) {
        type = 0;
      } else if (offline < r.cold_time) {
        type = 1;
      }
      if (!kept(p, r.min_up.at(type))) {
        return std::nullopt;
      }
      starts.emplace_back(p, type);
    }
    clock += block_hours(c, p);
  }
  return starts;
}

[[nodiscard]] double best_objective(const TypeCase& c, const Rules& r)
{
  const auto n = c.load.size();
  double base = 0.0;
  for (std::size_t b = 0; b < n; ++b) {
    base += 20.0 * c.load[b] * block_hours(c, b);
  }
  double best = std::numeric_limits<double>::infinity();
  std::vector<int> u(n);
  for (std::uint32_t mask = 0; mask < (1U << n); ++mask) {
    double obj = base;
    for (std::size_t b = 0; b < n; ++b) {
      u[b] = static_cast<int>((mask >> b) & 1U);
      obj -= u[b] * block_hours(c, b) * ((10.0 * c.load[b]) - 200.0);
    }
    if (const auto starts = classify(c, r, u)) {
      for (const auto& [b, type] : *starts) {
        obj += r.cost.at(type);
      }
      best = std::min(best, obj);
    }
  }
  return best;
}

}  // namespace
}  // namespace min_up_by_type_test

using namespace min_up_by_type_test;

TEST_CASE("Minimum up time by start type: every type keeps its own hours")
// NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  // Load in the first hour only: +800, then −200 per extra hour ON.
  TypeCase c {.load = {100, 0, 0, 0, 0, 0}};
  const auto fields = type_fields(2, 5, {2, 3, 4});

  SUBCASE("hot: 1 h offline, 2 h in service")
  {
    c.uc = off_for(1) + fields;
    const auto r = solve(c);
    CHECK(hours_on(r) == 2);
    CHECK(r.obj == doctest::Approx(1400.0));
    CHECK(r.starts == Starts {{0, 0}});
  }
  SUBCASE("warm: 3 h offline, 3 h in service")
  {
    c.uc = off_for(3) + fields;
    const auto r = solve(c);
    CHECK(hours_on(r) == 3);
    CHECK(r.obj == doctest::Approx(1600.0));
    CHECK(r.starts == Starts {{0, 1}});
  }
  SUBCASE("cold: 5 h offline (the threshold itself), 4 h in service")
  {
    c.uc = off_for(5) + fields;
    const auto r = solve(c);
    CHECK(hours_on(r) == 4);
    CHECK(r.obj == doctest::Approx(1800.0));
    CHECK(r.starts == Starts {{0, 2}});
  }
  SUBCASE("offline time not given: cold")
  {
    c.uc = R"(, "initial_status": 0)" + fields;
    const auto r = solve(c);
    CHECK(r.obj == doctest::Approx(1800.0));
    CHECK(r.starts == Starts {{0, 2}});
  }
  SUBCASE("an unset type uses min_up_time")
  {
    c.uc = off_for(3) + R"(, "min_up_time": 2, "hot_start_time": 2,
             "cold_start_time": 5, "cold_min_up_time": 4)";
    CHECK(solve(c).obj == doctest::Approx(1400.0));
    c.uc = off_for(9) + R"(, "min_up_time": 2, "hot_start_time": 2,
             "cold_start_time": 5, "cold_min_up_time": 4)";
    CHECK(solve(c).obj == doctest::Approx(1800.0));
  }
  SUBCASE("a time too long for the gain: the unit stays off")
  {
    c.uc = off_for(9) + type_fields(2, 5, {2, 3, 6});
    const auto r = solve(c);
    CHECK(hours_on(r) == 0);
    CHECK(r.obj == doctest::Approx(2000.0));
  }
}

TEST_CASE("Minimum up time by start type: the solver cannot choose the type")
// NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  SUBCASE("colder start with a shorter time, initial outage")
  {
    // Hot start; declaring it cold (1 h) would give 1200.
    TypeCase c {.load = {100, 0, 0, 0, 0, 0}};
    c.uc = off_for(1) + type_fields(2, 5, {4, 3, 1});
    const auto r = solve(c);
    CHECK(r.obj == doctest::Approx(1800.0));
    CHECK(r.starts == Starts {{0, 0}});
  }
  SUBCASE("colder start with a shorter time, stop inside the horizon")
  {
    // Staying on over the gap costs 200; stopping makes the restart hot
    // (4 h).  With a false cold start (1 h) the objective would be 2400.
    TypeCase c {.load = {100, 0, 100, 0, 0, 0, 0}};
    c.uc = R"(, "initial_status": 1, "initial_hours": 100)"
        + type_fields(2, 5, {4, 3, 1});
    const auto r = solve(c);
    CHECK(r.obj == doctest::Approx(2600.0));
    CHECK(r.u == std::vector<int> {1, 1, 1, 0, 0, 0, 0});
    CHECK(r.starts.empty());
  }
  SUBCASE("cheaper colder start: the cost does not choose the type either")
  {
    // Hot start: 2 h and 90 $.  The free cold start needs 1 h less.
    TypeCase c {.load = {100, 0, 0, 0}};
    c.uc = off_for(1) + type_fields(2, 5, {2, 1, 1})
        + R"(, "hot_start_cost": 90, "warm_start_cost": 10,
             "cold_start_cost": 0)";
    const auto r = solve(c);
    CHECK(r.obj == doctest::Approx(1490.0));
    CHECK(r.starts == Starts {{0, 0}});
  }
  SUBCASE("a hot start needs a recent stop")
  {
    // Cold: 4 h.  A false hot start (1 h) would give 1200.
    TypeCase c {.load = {100, 0, 0, 0, 0, 0}};
    c.uc = off_for(50) + type_fields(2, 5, {1, 2, 4});
    CHECK(solve(c).obj == doctest::Approx(1800.0));
  }
  SUBCASE("transition_integrality does not loosen the type")
  {
    for (const auto* const mode : {"continuous", "selective", "binary"}) {
      CAPTURE(mode);
      TypeCase c {.load = {100, 0, 100, 0, 0, 0, 0}};
      c.uc = R"(, "initial_status": 1, "initial_hours": 100)"
          + type_fields(2, 5, {4, 3, 1})
          + std::format(R"(, "transition_integrality": "{}")", mode);
      CHECK(solve(c).obj == doctest::Approx(2600.0));
    }
  }
}

TEST_CASE("Minimum up time by start type: unit online at the start")  // NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  // No load: every hour ON costs 200 $.  1 h already served.
  TypeCase c {.load = {0, 0, 0, 0, 0}};
  const auto fields = R"(, "initial_status": 1, "initial_hours": 1)"
      + type_fields(2, 5, {2, 3, 4});
  for (const auto& [type, hours] :
       {std::pair {"hot", 1}, std::pair {"warm", 2}, std::pair {"cold", 3}})
  {
    CAPTURE(type);
    c.uc = fields + std::format(R"(, "initial_start_type": "{}")", type);
    const auto r = solve(c);
    CHECK(hours_on(r) == hours);
    CHECK(r.obj == doctest::Approx(200.0 * hours));
  }
  // Unknown type: the longest time.
  c.uc = fields;
  CHECK(hours_on(solve(c)) == 3);
  c.uc = R"(, "initial_status": 1, "initial_hours": 1)"
      + type_fields(2, 5, {4, 3, 2});
  CHECK(hours_on(solve(c)) == 3);
  // Already served.
  c.uc = R"(, "initial_status": 1, "initial_hours": 10)"
      + type_fields(2, 5, {2, 3, 4});
  CHECK(hours_on(solve(c)) == 0);
}

TEST_CASE("Minimum up time by start type: cyclic stage")  // NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  // 8 h cycle: 4 h ON then 4 h OFF, a warm start (2 ≤ 4 < 8).  A cold
  // start (8 h offline) cannot happen, so its 100 h do not matter.
  for (const std::size_t peak : {0U, 3U, 7U}) {
    CAPTURE(peak);
    TypeCase c {.load = std::vector<double>(8, 0.0)};
    c.load[peak] = 100.0;
    // 1 $ per start: with free starts several plans cost the same.
    c.uc = R"(, "cycle": "stage", "hot_start_cost": 1, "warm_start_cost": 1,
              "cold_start_cost": 1)"
        + type_fields(2, 8, {1, 4, 100});
    const auto r = solve(c);
    CHECK(hours_on(r) == 4);
    CHECK(r.obj == doctest::Approx(1801.0));
    REQUIRE(r.starts.size() == 1);
    CHECK(r.starts.front().second == 1);
  }
}

TEST_CASE("Minimum up time by start type: configuration commitment")  // NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  TypeCase c {.load = {100, 0, 0, 0, 0, 0}, .members = true};
  c.uc = off_for(1) + type_fields(2, 5, {2, 3, 4});
  CHECK(solve(c).obj == doctest::Approx(1400.0));
  c.uc = off_for(7) + type_fields(2, 5, {2, 3, 4});
  CHECK(solve(c).obj == doctest::Approx(1800.0));
}

TEST_CASE("Minimum up time by start type: status cells longer than a block")
// NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  TypeCase c {.load = {100, 0, 0, 0, 0, 0, 0, 0}};
  // 2 h cells: 3 h in service take two cells, 2 h take one.
  c.uc =
      off_for(1) + type_fields(2, 5, {3, 2, 2}) + R"(, "commitment_period": 2)";
  auto r = solve(c);
  CHECK(hours_on(r) == 4);
  CHECK(r.obj == doctest::Approx(1800.0));
  c.uc =
      off_for(9) + type_fields(2, 5, {3, 2, 2}) + R"(, "commitment_period": 2)";
  r = solve(c);
  CHECK(hours_on(r) == 2);
  CHECK(r.obj == doctest::Approx(1400.0));

  // "auto" follows the shortest of the times.
  Commitment uc {.min_down_time = 8.0};
  uc.commitment_period = Name {"auto"};
  uc.min_up_time = 20.0;
  CHECK(uc.commitment_period_hours(1.0) == doctest::Approx(4.0));
  uc.min_down_time = {};
  CHECK(uc.commitment_period_hours(1.0) == doctest::Approx(10.0));
  uc.hot_min_up_time = 6.0;
  CHECK(uc.commitment_period_hours(1.0) == doctest::Approx(3.0));
}

TEST_CASE("Minimum up time by start type: linked stages equal one stage")
// NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  // Start in the last hour of stage 1: its window runs into stage 2; the
  // restart in stage 2 looks back over the boundary for the stop.
  for (const auto& times : {std::array {2.0, 3.0, 4.0},
                            std::array {4.0, 3.0, 2.0},
                            std::array {3.0, 1.0, 2.0}})
  {
    for (const double hours : {1.0, 3.0, 9.0}) {
      CAPTURE(times[0]);
      CAPTURE(hours);
      TypeCase c {.load = {0, 0, 100, 0, 0, 0, 100, 0, 0, 0}};
      c.uc = off_for(hours) + type_fields(3, 5, times);
      const auto one = solve(c);
      c.stages = {3, 2, 5};
      const auto three = solve(c);
      CHECK(three.obj == doctest::Approx(one.obj));
    }
  }
}

TEST_CASE("Minimum up time by start type: equal times and unset fields")
// NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  TypeCase c {.load = {0, 100, 0, 0, 100, 30, 0, 100}};
  // Three equal times = min_up_time.
  c.uc = off_for(1) + R"(, "min_up_time": 3, "min_down_time": 2)";
  const auto single = solve(c);
  CHECK_FALSE(single.has_types);
  c.uc = off_for(1) + R"(, "min_down_time": 2)" + type_fields(2, 5, {3, 3, 3});
  const auto typed = solve(c);
  CHECK(typed.has_types);
  CHECK(typed.obj == doctest::Approx(single.obj));

  // Unset fields: no new column; min_up_time adds its own rows only (one
  // per block, but for the last one whose window is the block itself).
  c.uc = off_for(1) + R"(, "min_down_time": 2)";
  const auto none = solve(c);
  CHECK(single.cols == none.cols);
  CHECK(single.rows == none.rows + c.load.size() - 1);
  // `initial_start_type` alone changes nothing.
  c.uc += R"(, "initial_start_type": "hot")";
  const auto ignored = solve(c);
  CHECK(ignored.cols == none.cols);
  CHECK(ignored.rows == none.rows);
  // Tier costs alone: 3 columns and 3 rows per block, no guard rows.
  c.uc = off_for(1) + R"(, "min_down_time": 2, "hot_start_time": 2,
      "cold_start_time": 5, "hot_start_cost": 1, "warm_start_cost": 2,
      "cold_start_cost": 3)";
  const auto tiers = solve(c);
  CHECK(tiers.cols == none.cols + (3 * c.load.size()));
  CHECK(tiers.rows == none.rows + (3 * c.load.size()));
}

TEST_CASE("Minimum up time by start type: equals the enumeration")  // NOLINT
{
  if (no_mip_solver()) {
    return;
  }
  // Fixed pseudo-random cases (a linear congruential sequence): times in
  // any order, costs in any order or absent, blocks of 1 / 2 h, cyclic or
  // not, online or offline at the start, one or two stages.
  std::uint32_t state = 20261226U;
  const auto pick = [&state](std::uint32_t n)
  {
    state = (state * 1664525U) + 1013904223U;
    return static_cast<double>((state >> 16U) % n);
  };
  constexpr std::array<std::string_view, 3> names {"hot", "warm", "cold"};
  for (int instance = 0; instance < 60; ++instance) {
    CAPTURE(instance);
    TypeCase c;
    Rules r;
    const auto n = 6 + static_cast<std::size_t>(pick(3));
    for (std::size_t b = 0; b < n; ++b) {
      c.load.push_back(10.0 * pick(11));
      c.dur.push_back(instance % 3 == 0 ? 1.0 + pick(2) : 1.0);
    }
    r.hot_time = 1.0 + pick(3);
    r.cold_time = r.hot_time + pick(4);
    for (std::size_t k = 0; k < 3; ++k) {
      r.min_up.at(k) = pick(6);
      r.cost.at(k) = instance % 2 == 0 ? 0.0 : 70.0 * pick(6);
    }
    r.min_down = pick(4);
    r.cyclic = instance % 4 == 1;
    r.initial_on = pick(2) > 0.0;
    r.initial_hours = pick(6);
    r.initial_type = static_cast<std::size_t>(pick(3));
    if (!r.cyclic && instance % 4 == 2) {
      c.stages = {n / 2, n - (n / 2)};
    }
    c.uc = std::format(R"(, "min_down_time": {})", r.min_down)
        + type_fields(r.hot_time, r.cold_time, r.min_up);
    if (instance % 2 != 0) {
      c.uc += std::format(
          R"(, "hot_start_cost": {}, "warm_start_cost": {},
             "cold_start_cost": {})",
          r.cost[0],
          r.cost[1],
          r.cost[2]);
    }
    if (r.cyclic) {
      c.uc += R"(, "cycle": "stage")";
    } else {
      c.uc += std::format(
          R"(, "initial_status": {}, "initial_hours": {},
             "initial_start_type": "{}")",
          r.initial_on ? 1 : 0,
          r.initial_hours,
          names.at(r.initial_type));
    }
    CAPTURE(c.uc);
    const auto got = solve(c);
    CHECK(got.obj == doctest::Approx(best_objective(c, r)));
    const auto truth = classify(c, r, got.u);
    CHECK((truth && *truth == got.starts));
  }
}

TEST_CASE("Minimum up time by start type: derived times")  // NOLINT
{
  Commitment uc;
  CHECK_FALSE(uc.has_min_up_by_type());
  CHECK_FALSE(uc.longest_min_up_time().has_value());
  uc.min_up_time = 5.0;
  CHECK(uc.longest_min_up_time().value_or(-1.0) == doctest::Approx(5.0));
  CHECK(uc.shortest_min_up_time().value_or(-1.0) == doctest::Approx(5.0));
  CHECK(uc.initial_min_up_time().value_or(-1.0) == doctest::Approx(5.0));

  uc.cold_min_up_time = 36.0;
  uc.hot_min_up_time = 3.0;
  CHECK(uc.has_min_up_by_type());
  CHECK_FALSE(uc.uses_min_up_by_type());  // no thresholds
  uc.hot_start_time = 8.0;
  uc.cold_start_time = 48.0;
  CHECK(uc.uses_min_up_by_type());
  CHECK(uc.longest_min_up_time().value_or(-1.0) == doctest::Approx(36.0));
  CHECK(uc.shortest_min_up_time().value_or(-1.0) == doctest::Approx(3.0));
  uc.initial_start_type = "warm";
  CHECK(uc.initial_min_up_time().value_or(-1.0) == doctest::Approx(5.0));
  uc.initial_start_type = "hot";
  CHECK(uc.initial_min_up_time().value_or(-1.0) == doctest::Approx(3.0));
  uc.initial_start_type = {};
  CHECK(uc.initial_min_up_time().value_or(-1.0) == doctest::Approx(36.0));

  // Carry-over window of a unit online for 10 h.
  uc.initial_status = 1.0;
  uc.initial_hours = 10.0;
  CHECK(uc.initial_carry_hours() == doctest::Approx(26.0));

  // A typical day has no cold start (48 h offline): 36 h is not "long".
  uc.cycle = "stage";
  CHECK(uc.long_constraints(24.0).empty());
  const auto week = uc.long_constraints(168.0);
  CHECK(week.empty());
  uc.warm_min_up_time = 30.0;
  const auto day = uc.long_constraints(24.0);
  REQUIRE(day.size() == 1);
  CHECK(day.front().first == "min_up_time");
  CHECK(day.front().second == doctest::Approx(30.0));
}

TEST_CASE("Minimum up time by start type: JSON round trip")  // NOLINT
{
  constexpr std::string_view text = R"({"uid": 1, "name": "u3",
    "generator": "g1", "hot_start_time": 8, "cold_start_time": 48,
    "hot_min_up_time": 20, "warm_min_up_time": 36, "cold_min_up_time": 36,
    "initial_start_type": "cold", "max_starts": 3})";
  const auto uc = daw::json::from_json<Commitment>(text);
  CHECK(uc.hot_min_up_time.value_or(-1.0) == doctest::Approx(20.0));
  CHECK(uc.warm_min_up_time.value_or(-1.0) == doctest::Approx(36.0));
  CHECK(uc.cold_min_up_time.value_or(-1.0) == doctest::Approx(36.0));
  CHECK(uc.initial_start_type.value_or("") == "cold");
  CHECK(uc.max_starts.value_or(-1) == 3);
  const auto again = daw::json::from_json<Commitment>(daw::json::to_json(uc));
  CHECK(again.hot_min_up_time.value_or(-1.0) == doctest::Approx(20.0));
  CHECK(again.initial_start_type.value_or("") == "cold");
  CHECK(again.max_starts.value_or(-1) == 3);
}

TEST_CASE("Minimum up time by start type: validation")  // NOLINT
{
  const auto check = [](std::string uc)
  {
    TypeCase c {.load = {100, 0, 0, 0}};
    c.uc = std::move(uc);
    auto planning = parse_planning_json(type_json(c));
    return validate_planning(planning);
  };
  const auto has = [](const auto& list, std::string_view text)
  {
    return std::ranges::any_of(
        list, [&](const std::string& m) { return m.contains(text); });
  };

  const auto good = check(off_for(1) + type_fields(2, 5, {2, 3, 4}));
  CHECK_FALSE(has(good.errors, "min_up_time"));
  CHECK_FALSE(has(good.warnings, "min_up_time"));

  CHECK(has(check(R"(, "cold_min_up_time": 4)").errors,
            "need hot_start_time and cold_start_time"));
  CHECK(has(check(R"(, "cold_min_up_time": 4, "hot_start_time": 2)").errors,
            "need hot_start_time and cold_start_time"));
  CHECK(has(check(type_fields(5, 2, {2, 3, 4})).errors,
            "must be >= hot_start_time"));
  CHECK(has(check(type_fields(2, 5, {2, -3, 4})).errors,
            "warm_min_up_time = -3 must be a finite number"));
  CHECK(has(
      check(type_fields(2, 5, {2, 3, 4}) + R"(, "initial_start_type": "tepid")")
          .errors,
      "'tepid' must be 'hot', 'warm' or 'cold'"));
  CHECK(has(check(R"(, "initial_start_type": "hot")").warnings,
            "initial_start_type is used only with"));
  CHECK(has(check(type_fields(2, 5, {2, 3, 4})
                  + R"(, "transition_integrality": "continuous")")
                .warnings,
            "startup / shutdown stay binary"));
  // Online with an unknown start type and the time not served yet.
  const auto unknown = check(R"(, "initial_status": 1, "initial_hours": 3)"
                             + type_fields(2, 5, {2, 3, 4}));
  CHECK(has(unknown.warnings, "the longest minimum up time (4 h) is kept"));
  const auto served = check(R"(, "initial_status": 1, "initial_hours": 4)"
                            + type_fields(2, 5, {2, 3, 4}));
  CHECK_FALSE(has(served.warnings, "the longest minimum up time"));
  // A warm start longer than the typical day needs long_transition.
  CHECK(
      has(check(R"(, "cycle": "stage")" + type_fields(1, 3, {1, 9, 1})).errors,
          "min_up_time = 9 h"));
}
