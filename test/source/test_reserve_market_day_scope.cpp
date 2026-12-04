// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_market_day_scope.cpp
 * @brief     ReserveMarket per-day offer books (`day` time scope)
 * @date      2026-12-02
 *
 * Tier 1 (unit): indexing of scoped offers / capacities / pivotal flags,
 * duplicate rules per day, out-of-horizon days, the per-day cap filter
 * on the scoped offer set, `offer_time_scope = false`.
 * Tier 2 (small LP, hand-checkable): two 24 h days, one bus, five units,
 * a different offer book per day.
 *
 * Two-day case: day 0 and day 1 each need 20 MW of R+ (θ = 4, δ = 2, so
 * VMres = 6).  Capacities 30/25/20/15/10 MW for c1..c5 (groups G1..G5).
 *   day 0 book: c1..c5 offer (c1 at 5, the rest at 3): Q = 100,
 *     top three 75, RSI3 = 25/20 = 1.25, nobody pivotal, every offer
 *     <= VMres: all kept.
 *   day 1 book: only c1 (price 5) and c2 (price 3) offer: Q = 55 = top
 *     three, RSI3 = 0 → G1, G2 pivotal, capped at θ = 4: c1 removed,
 *     c2 kept.  On day 1 c3..c5 are non-bidders.
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_reserve_market.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool has_text(const std::vector<std::string>& msgs,
                            std::string_view what)
{
  return std::ranges::any_of(
      msgs, [&](const auto& e) { return e.find(what) != std::string::npos; });
}

/// A one-service book with three configurations (groups A, B, C).
[[nodiscard]] ReserveMarket scoped_book()
{
  return ReserveMarket {
      .uid = Uid {1},
      .name = "m",
      .service_array = {{.name = "S+", .reserve_zone = SingleId {Uid {1}}}},
      .participant_array = {{.name = "p1", .group = "A"},
                            {.name = "p2", .group = "B"},
                            {.name = "p3", .group = "C"}},
      .configuration_array =
          {
              {.name = "c1",
               .participant = "p1",
               .generator = SingleId {Uid {1}},
               .technology = "t"},
              {.name = "c2",
               .participant = "p2",
               .generator = SingleId {Uid {2}},
               .technology = "t"},
              {.name = "c3",
               .participant = "p3",
               .generator = SingleId {Uid {3}},
               .technology = "t"},
          },
      .capacity_array =
          {
              {.configuration = "c1", .service = "S+", .max_mw = 40},
              {.configuration = "c1", .service = "S+", .max_mw = 10, .day = 1},
              {.configuration = "c2", .service = "S+", .max_mw = 30},
              {.configuration = "c3", .service = "S+", .max_mw = 20, .day = 1},
          },
      .theta_array = {{.technology = "t", .service = "S+", .theta = 4.0}},
      .offer_array =
          {
              {.configuration = "c1",
               .service = "S+",
               .block = "ALL",
               .price = 2.0,
               .day = 0},
              {.configuration = "c1",
               .service = "S+",
               .block = "ALL",
               .price = 3.0,
               .day = 1},
              {.configuration = "c2",
               .service = "S+",
               .block = "ALL",
               .price = 1.0},
              {.configuration = "c3",
               .service = "S+",
               .block = "ALL",
               .price = 1.5,
               .day = 1},
          },
      .pivotal_array =
          {{.service = "S+", .block = "ALL", .group = "A"},
           {.service = "S+", .block = "ALL", .group = "C", .day = 1}},
  };
}

// ── Tier 2: two-day LP case ─────────────────────────────────────────────

/// Offer rows of the two-day case: `per_day` = different books per day.
[[nodiscard]] std::string_view two_day_offers(bool per_day)
{
  if (!per_day) {
    return R"(
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 5},
        {"configuration": "c2", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c3", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c4", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c5", "service": "R+", "block": "ALL", "price": 3})";
  }
  return R"(
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 5, "day": 0},
        {"configuration": "c2", "service": "R+", "block": "ALL", "price": 3, "day": 0},
        {"configuration": "c3", "service": "R+", "block": "ALL", "price": 3, "day": 0},
        {"configuration": "c4", "service": "R+", "block": "ALL", "price": 3, "day": 0},
        {"configuration": "c5", "service": "R+", "block": "ALL", "price": 3, "day": 0},
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 5, "day": 1},
        {"configuration": "c2", "service": "R+", "block": "ALL", "price": 3, "day": 1})";
}

[[nodiscard]] std::string two_day_case(const std::string& offers,
                                       const std::string& rm_extra = "")
{
  return R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"demand_fail_cost": 1000, "scale_objective": 1,
                      "use_single_bus": true},
    "reserve_market_options": {"settlement": false, "delta_array": [
      {"service": "R+", "block": "ALL", "delta": 2}])"
      + rm_extra + R"(}},
  "simulation": {"block_array": [{"uid": 1, "duration": 24},
                                 {"uid": 2, "duration": 24}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]},
  "system": {"name": "rm_day_scope",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "capacity": 50}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "g2", "bus": "b1", "gcost": 11, "pmax": 100, "capacity": 100},
      {"uid": 3, "name": "g3", "bus": "b1", "gcost": 12, "pmax": 100, "capacity": 100},
      {"uid": 4, "name": "g4", "bus": "b1", "gcost": 13, "pmax": 100, "capacity": 100},
      {"uid": 5, "name": "g5", "bus": "b1", "gcost": 14, "pmax": 100, "capacity": 100}],
    "reserve_zone_array": [{"uid": 1, "name": "z1", "urreq": 20,
                            "urcost": 1000}],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp1", "generator": "g1", "reserve_zones": [1], "urmax": 100, "ur_provision_factor": 1},
      {"uid": 2, "name": "rp2", "generator": "g2", "reserve_zones": [1], "urmax": 100, "ur_provision_factor": 1},
      {"uid": 3, "name": "rp3", "generator": "g3", "reserve_zones": [1], "urmax": 100, "ur_provision_factor": 1},
      {"uid": 4, "name": "rp4", "generator": "g4", "reserve_zones": [1], "urmax": 100, "ur_provision_factor": 1},
      {"uid": 5, "name": "rp5", "generator": "g5", "reserve_zones": [1], "urmax": 100, "ur_provision_factor": 1}],
    "reserve_market_array": [{"uid": 1, "name": "days",
      "service_array": [{"name": "R+", "reserve_zone": "z1", "direction": "up"}],
      "participant_array": [
        {"name": "p1", "group": "G1"}, {"name": "p2", "group": "G2"},
        {"name": "p3", "group": "G3"}, {"name": "p4", "group": "G4"},
        {"name": "p5", "group": "G5"}],
      "configuration_array": [
        {"name": "c1", "participant": "p1", "generator": "g1", "technology": "t"},
        {"name": "c2", "participant": "p2", "generator": "g2", "technology": "t"},
        {"name": "c3", "participant": "p3", "generator": "g3", "technology": "t"},
        {"name": "c4", "participant": "p4", "generator": "g4", "technology": "t"},
        {"name": "c5", "participant": "p5", "generator": "g5", "technology": "t"}],
      "capacity_array": [
        {"configuration": "c1", "service": "R+", "max_mw": 30},
        {"configuration": "c2", "service": "R+", "max_mw": 25},
        {"configuration": "c3", "service": "R+", "max_mw": 20},
        {"configuration": "c4", "service": "R+", "max_mw": 15},
        {"configuration": "c5", "service": "R+", "max_mw": 10}],
      "theta_array": [{"technology": "t", "service": "R+", "theta": 4}],
      "offer_array": [)"
      + offers + R"(]}]
  }
})";
}

/// Snapshot of one solved LP (structure, bounds, costs, objective).
struct LpSnapshot
{
  std::size_t cols {0};
  std::size_t rows {0};
  std::vector<double> col_low {};
  std::vector<double> col_upp {};
  std::vector<double> cost {};
  std::vector<double> row_low {};
  std::vector<double> row_upp {};
  double obj {0.0};
  /// (config, block uid) of every bidder term.
  std::set<std::pair<std::size_t, int>> bidders {};
  std::map<int, ReserveMarketClearing> clearings {};
};

[[nodiscard]] LpSnapshot solve_two_day(const std::string& json)
{
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  const auto vr = validate_planning(planning);
  REQUIRE(vr.ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  LpSnapshot s {
      .cols = static_cast<std::size_t>(li.get_numcols()),
      .rows = static_cast<std::size_t>(li.get_numrows()),
      .obj = li.get_obj_value(),
  };
  const auto copy = [](const auto& span)
  { return std::vector<double>(span.begin(), span.end()); };
  s.col_low = copy(li.get_col_low_raw());
  s.col_upp = copy(li.get_col_upp_raw());
  s.cost = copy(li.get_col_cost_raw());
  s.row_low = copy(li.get_row_low_raw());
  s.row_upp = copy(li.get_row_upp_raw());
  const auto& m = sys.elements<ReserveMarketLP>().front();
  for (const auto& t : m.terms()) {
    if (t.bidder) {
      s.bidders.emplace(t.config, static_cast<int>(t.block));  // uid_t
    }
  }
  s.clearings = m.clearings();
  return s;
}

void check_same_lp(const LpSnapshot& a, const LpSnapshot& b)
{
  CHECK(a.cols == b.cols);
  CHECK(a.rows == b.rows);
  CHECK(a.col_low == b.col_low);
  CHECK(a.col_upp == b.col_upp);
  CHECK(a.cost == b.cost);
  CHECK(a.row_low == b.row_low);
  CHECK(a.row_upp == b.row_upp);
  CHECK(a.obj == doctest::Approx(b.obj));
  CHECK(a.bidders == b.bidders);
}

}  // namespace

// ═════════════════════════════════════════════════════════════════════════
// Tier 1: book indexing and the per-day cap filter
// ═════════════════════════════════════════════════════════════════════════

TEST_CASE("ReserveMarket day scope: book indexing")  // NOLINT
{
  const auto res = index_reserve_market_book(scoped_book());
  REQUIRE(res.ok());
  const auto& book = res.book;
  CHECK(book.scope_days == std::set<int> {0, 1});
  REQUIRE(book.offers.size() == 4);
  CHECK(book.offers[0].day.value_or(-1) == 0);
  CHECK(book.offers[1].day.value_or(-1) == 1);
  CHECK_FALSE(book.offers[2].day.has_value());
  CHECK(book.offers[2].in_day(0));
  CHECK(book.offers[2].in_day(7));
  CHECK_FALSE(book.offers[0].in_day(1));

  SUBCASE("a day-scoped capacity replaces the unscoped row on its day")
  {
    const auto* c0 = book.capacity_of(0, 0, 0);
    const auto* c1 = book.capacity_of(0, 0, 1);
    REQUIRE(c0 != nullptr);
    REQUIRE(c1 != nullptr);
    CHECK(c0->available == doctest::Approx(40.0));
    CHECK(c1->available == doctest::Approx(10.0));
    CHECK(book.capacity_of(2, 0, 0) == nullptr);  // c3: day 1 only
    CHECK(book.capacity_of(2, 0, 1) != nullptr);
  }

  SUBCASE("pivotal flags of a day = its own plus the unscoped ones")
  {
    const auto p0 = book.pivotal_of(0, 0, 0);
    const auto p1 = book.pivotal_of(0, 0, 1);
    CHECK(p0.value_or(std::vector<Name> {}) == std::vector<Name> {"A"});
    CHECK(p1.value_or(std::vector<Name> {}) == std::vector<Name> {"A", "C"});
  }
}

TEST_CASE("ReserveMarket day scope: duplicates and invalid days")  // NOLINT
{
  SUBCASE("same configuration, service, block on the same day")
  {
    auto m = scoped_book();
    m.offer_array.push_back({.configuration = "c1",
                             .service = "S+",
                             .block = "ALL",
                             .price = 1.0,
                             .day = 1});
    const auto res = index_reserve_market_book(m);
    CHECK(has_text(res.errors, "duplicate offer (c1, S+, ALL, day 1)"));
  }
  SUBCASE("an unscoped offer clashes with a scoped one")
  {
    auto m = scoped_book();
    m.offer_array.push_back(
        {.configuration = "c1", .service = "S+", .block = "ALL", .price = 1});
    CHECK(has_text(index_reserve_market_book(m).errors,
                   "duplicate offer (c1, S+, ALL)"));
    auto m2 = scoped_book();
    m2.offer_array.push_back({.configuration = "c2",
                              .service = "S+",
                              .block = "ALL",
                              .price = 1.0,
                              .day = 3});
    CHECK(has_text(index_reserve_market_book(m2).errors,
                   "duplicate offer (c2, S+, ALL, day 3)"));
  }
  SUBCASE("duplicate day-scoped capacity")
  {
    auto m = scoped_book();
    m.capacity_array.push_back(
        {.configuration = "c3", .service = "S+", .max_mw = 5, .day = 1});
    CHECK(has_text(index_reserve_market_book(m).errors,
                   "duplicate capacity (c3, S+, day 1)"));
  }
  SUBCASE("negative day")
  {
    auto m = scoped_book();
    m.offer_array[0].day = -1;
    CHECK(has_text(index_reserve_market_book(m).errors, "day -1 must be >= 0"));
  }
  SUBCASE("a scoped offer needs a capacity row of its day")
  {
    auto m = scoped_book();
    m.offer_array[3].day = 0;  // c3 has capacity on day 1 only
    CHECK(has_text(index_reserve_market_book(m).errors,
                   "offer (c3, S+, ALL, day 0): no capacity row"));
  }
  SUBCASE("days outside the horizon")
  {
    const auto res = index_reserve_market_book(scoped_book());
    REQUIRE(res.ok());
    CHECK(check_reserve_market_scope(res.book, {0, 1}).empty());
    const auto errs = check_reserve_market_scope(res.book, {0});
    REQUIRE(errs.size() == 1);
    CHECK(has_text(errs, "day 1 is outside the horizon (days 0..0)"));
  }
}

TEST_CASE("ReserveMarket day scope: offer_time_scope = false")  // NOLINT
{
  // Every `day` is ignored: the two c1 offers become duplicates, as the
  // book would be without scope.
  const auto off =
      index_reserve_market_book(scoped_book(), /*time_scope=*/false);
  CHECK(has_text(off.errors, "duplicate offer (c1, S+, ALL)"));
  CHECK(has_text(off.errors, "duplicate capacity (c1, S+)"));
  CHECK(off.book.scope_days.empty());

  // A book whose scoped rows are unique per key indexes as the
  // unscoped book, with a warning.
  auto m = scoped_book();
  m.offer_array.erase(m.offer_array.begin() + 1);
  m.capacity_array.erase(m.capacity_array.begin() + 1);
  const auto res = index_reserve_market_book(m, /*time_scope=*/false);
  REQUIRE(res.ok());
  CHECK(has_text(res.warnings, "offer_time_scope is false"));
  for (const auto& o : res.book.offers) {
    CHECK_FALSE(o.day.has_value());
  }
  CHECK(res.book.day_capacity.empty());
  CHECK(res.book.day_pivotal.empty());
}

TEST_CASE("ReserveMarket day scope: per-day caps use the scoped set")  // NOLINT
{
  auto m = scoped_book();
  m.pivotal_array.clear();
  const auto res = index_reserve_market_book(m);
  REQUIRE(res.ok());
  const ReserveMarketOptions opts {};
  const auto req = [](std::size_t, std::size_t) { return 20.0; };

  // Day 0: c1 (40 MW, offer 0) and c2 (30 MW, unscoped offer 2).
  const auto d0 = clear_reserve_market_offers(res.book, opts, req, 0);
  REQUIRE(d0.caps.size() == 1);
  CHECK(d0.caps.front().offered_mw == doctest::Approx(70.0));
  CHECK(d0.caps.front().kept == 2);
  CHECK(d0.kept(0));
  CHECK_FALSE(d0.kept(1));  // day-1 offer
  CHECK_FALSE(d0.audit[1].in_scope);
  CHECK(d0.kept(2));
  CHECK_FALSE(d0.audit[3].in_scope);

  // Day 1: c1 (10 MW, its day-1 capacity), c2 (30), c3 (20).
  const auto d1 = clear_reserve_market_offers(res.book, opts, req, 1);
  REQUIRE(d1.caps.size() == 1);
  CHECK(d1.caps.front().offered_mw == doctest::Approx(60.0));
  CHECK(d1.caps.front().kept == 3);
  CHECK_FALSE(d1.audit[0].in_scope);
  CHECK(d1.kept(1));
  CHECK(d1.kept(2));
  CHECK(d1.kept(3));
  // Three groups only: RSI3 = 0, all three pivotal.
  CHECK(d1.caps.front().rsi3.value_or(-1.0) == doctest::Approx(0.0));
  CHECK(d1.caps.front().pivotal_groups.size() == 3);
}

// ═════════════════════════════════════════════════════════════════════════
// Tier 2: two-day LP, different books per day
// ═════════════════════════════════════════════════════════════════════════

TEST_CASE("ReserveMarket day scope: different books per day")  // NOLINT
{
  const auto s = solve_two_day(
      two_day_case(std::string {two_day_offers(/*per_day=*/true)}));
  REQUIRE(s.clearings.size() == 2);
  const auto& d0 = s.clearings.at(0);
  const auto& d1 = s.clearings.at(1);
  REQUIRE(d0.caps.size() == 1);
  REQUIRE(d1.caps.size() == 1);
  CHECK(d0.caps.front().offered_mw == doctest::Approx(100.0));
  CHECK(d0.caps.front().rsi3.value_or(-1.0) == doctest::Approx(1.25));
  CHECK(d0.caps.front().pivotal_groups.empty());
  CHECK(d0.caps.front().kept == 5);
  CHECK(d1.caps.front().offered_mw == doctest::Approx(55.0));
  CHECK(d1.caps.front().rsi3.value_or(-1.0) == doctest::Approx(0.0));
  CHECK(d1.caps.front().pivotal_groups == std::vector<Name> {"G1", "G2"});
  CHECK(d1.caps.front().kept == 1);
  CHECK(d1.caps.front().removed == 1);
  CHECK(d1.audit.at(5).decision == OfferDecision::removed);  // c1 day 1
  CHECK(d1.audit.at(5).reason == "pivotal_gt_theta");
  CHECK(d1.kept(6));  // c2 day 1

  // Bidder terms only in each offer's own day: day 0 (block 1) c1..c5,
  // day 1 (block 2) only c2.
  const std::set<std::pair<std::size_t, int>> expected {
      {0, 1},
      {1, 1},
      {2, 1},
      {3, 1},
      {4, 1},
      {1, 2},
  };
  CHECK(s.bidders == expected);
}

TEST_CASE("ReserveMarket day scope: unscoped book unchanged")  // NOLINT
{
  // The unscoped book is today's: every offer on both days; option ON
  // or OFF gives the same LP.
  const auto on = solve_two_day(
      two_day_case(std::string {two_day_offers(/*per_day=*/false)}));
  const auto off = solve_two_day(
      two_day_case(std::string {two_day_offers(/*per_day=*/false)},
                   R"(, "offer_time_scope": false)"));
  check_same_lp(on, off);
  CHECK(on.bidders.size() == 10);
}

TEST_CASE("ReserveMarket day scope: a mix of scoped and unscoped")  // NOLINT
{
  // c2..c5 unscoped (both days), c1 only on day 1 at 3 (kept: G1 is not
  // pivotal with every group bidding, RSI3 = 1.25).
  const std::string offers = R"(
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 3, "day": 1},
        {"configuration": "c2", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c3", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c4", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c5", "service": "R+", "block": "ALL", "price": 3})";
  const auto s = solve_two_day(two_day_case(offers));
  const std::set<std::pair<std::size_t, int>> expected {
      {1, 1},
      {2, 1},
      {3, 1},
      {4, 1},
      {0, 2},
      {1, 2},
      {2, 2},
      {3, 2},
      {4, 2},
  };
  CHECK(s.bidders == expected);
  // Day 0 without c1: Q = 70, top three (25, 20, 15) = 60, RSI3 = 0.5.
  CHECK(s.clearings.at(0).caps.front().offered_mw == doctest::Approx(70.0));
  CHECK(s.clearings.at(0).caps.front().rsi3.value_or(-1.0)
        == doctest::Approx(0.5));
  CHECK(s.clearings.at(1).caps.front().rsi3.value_or(-1.0)
        == doctest::Approx(1.25));
}

TEST_CASE("ReserveMarket day scope: option OFF reproduces today")  // NOLINT
{
  // A scoped book with one offer per key, run with the option OFF, is
  // the same LP as the unscoped (today's) book.
  std::string scoped {two_day_offers(/*per_day=*/false)};
  for (std::size_t pos = 0;
       (pos = scoped.find(R"("price": )", pos)) != std::string::npos;)
  {
    pos = scoped.find('}', pos);
    scoped.insert(pos, R"(, "day": 1)");
    pos += 10;
  }
  const auto today = solve_two_day(
      two_day_case(std::string {two_day_offers(/*per_day=*/false)}));
  const auto off =
      solve_two_day(two_day_case(scoped, R"(, "offer_time_scope": false)"));
  check_same_lp(today, off);

  // With the option ON the same rows bid on day 1 only.
  const auto on = solve_two_day(two_day_case(scoped));
  for (const auto& [cfg, blk] : on.bidders) {
    CHECK(blk == 2);
  }
  CHECK(on.bidders.size() == 5);
}

TEST_CASE("ReserveMarket day scope: a day outside the horizon")  // NOLINT
{
  const std::string offers = R"(
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 3, "day": 2})";
  auto planning = parse_planning_json(two_day_case(offers));
  const auto vr = validate_planning(planning);
  CHECK_FALSE(vr.ok());
  CHECK(has_text(vr.errors, "day 2 is outside the horizon (days 0..1)"));

  // Ignored when the option is OFF.
  auto planning_off = parse_planning_json(
      two_day_case(offers, R"(, "offer_time_scope": false)"));
  CHECK(validate_planning(planning_off).ok());
}

TEST_CASE("ReserveMarket day scope: JSON round trip")  // NOLINT
{
  auto planning = parse_planning_json(
      two_day_case(std::string {two_day_offers(/*per_day=*/true)}));
  const auto& m = planning.system.reserve_market_array.front();
  REQUIRE(m.offer_array.size() == 7);
  CHECK(m.offer_array.back().day.value_or(-1) == 1);
  CHECK(planning.options.reserve_market_options.use_offer_time_scope());
  const auto json = daw::json::to_json(m);
  CHECK(json.find(R"("day":1)") != std::string::npos);
  const auto back = daw::json::from_json<ReserveMarket>(json);
  CHECK(back.offer_array == m.offer_array);
}

#ifdef GTOPT_TEST_CASES_DIR
TEST_CASE("ReserveMarket day scope: rm_4b_days case")  // NOLINT
{
  // cases/rm_4b_days/README.md: day 0 = the rm_4b_hard book, day 1 =
  // bess (R+ capped at 10 MW by its day-1 capacity row, R-, RS+) and
  // coal R- only.
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR} / "rm_4b_days"
      / "rm_4b_days.json";
  std::ifstream in(path);
  REQUIRE(in.good());
  const std::string json {std::istreambuf_iterator<char> {in}, {}};
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  REQUIRE(validate_planning(planning).ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& sys = plp.systems().front().front();
  const auto& m = sys.elements<ReserveMarketLP>().front();
  const auto& book = m.book();
  REQUIRE(m.clearings().size() == 2);

  const auto count = [](const ReserveMarketClearing& c, auto pred)
  { return std::ranges::count_if(c.audit, pred); };
  const auto& d0 = m.clearings().at(0);
  const auto& d1 = m.clearings().at(1);
  CHECK(count(d0, [](const auto& r) { return r.in_scope; }) == 18);
  CHECK(count(d1, [](const auto& r) { return r.in_scope; }) == 12);
  CHECK(count(d0,
              [](const auto& r)
              { return r.in_scope && r.decision == OfferDecision::removed; })
        == 1);
  CHECK(count(d1,
              [](const auto& r)
              { return r.in_scope && r.decision != OfferDecision::kept; })
        == 0);

  const auto rplus = book.service_index("R+").value_or(99);
  const auto c_bess = book.config_index("c_bess").value_or(99);
  const auto c_coal = book.config_index("c_coal").value_or(99);
  for (const auto& c : d1.caps) {
    if (c.service == rplus) {
      CHECK(c.offered_mw == doctest::Approx(10.0));
    }
  }

  // Day 1 (blocks 25-48): bidders are bess and coal R- only; the bess
  // R+ award stays within its 10 MW day-1 capacity.
  const auto rminus = book.service_index("R-").value_or(99);
  const auto& st = m.settlement();
  REQUIRE(st.done);
  for (std::size_t t = 0; t < m.terms().size(); ++t) {
    const auto& term = m.terms()[t];
    if (!term.bidder || static_cast<int>(term.block) <= 24) {
      continue;
    }
    CAPTURE(t);
    const bool ok = term.config == c_bess
        || (term.config == c_coal && term.service == rminus);
    CHECK(ok);
    if (term.config == c_bess && term.service == rplus) {
      CHECK(st.award[t] <= 10.0 + 1e-6);
    }
  }
}
#endif
