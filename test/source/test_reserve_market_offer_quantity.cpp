// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_market_offer_quantity.cpp
 * @brief     ReserveMarket offer quantity: price-only offers (default
 *            `offer_quantity_source = "availability"`) and offers that
 *            carry their maximum (`"offer"`)
 * @date      2026-12-02
 *
 * Tier 1: the book accepts / rejects `mw` by quantity source and the
 * offer quantity used by the eligibility and RSI3 is Ō or min(mw, Ō).
 * Tier 2 (hand-computed): one bus, two 1-h blocks A (hour 0) and B
 * (hour 1) of day 0, bidder g1 (c1, R+ price 2, θ 4) and non-bidder g2;
 * R+ requirement 40 MW, demand 20 MW.  Under hard_priority the bidder's
 * award is exactly its deliverable quantity a = min(quantity, ub, gub):
 *
 *   availability, Ō = 30           -> A 30, B 30 (the offer has no MW)
 *   offer, Ō = 30, mw A 20 / B 50  -> A 20 (offer binds), B 30 (Ō binds)
 *   offer, no capacity row, urmax 35, mw A 20 / B 50
 *                                  -> A 20 (offer), B 35 (max provision)
 */

#include <algorithm>
#include <format>
#include <map>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// @p source: offer_quantity_source ("" = default); @p capacity: the
/// capacity_array body; @p mw_a / @p mw_b: the offers' mw ("" = none).
[[nodiscard]] std::string oq_case(std::string_view source,
                                  std::string_view capacity,
                                  std::string_view mw_a,
                                  std::string_view mw_b,
                                  double urmax = 100.0)
{
  const auto opt = source.empty()
      ? std::string {"{}"}
      : std::format(R"({{"offer_quantity_source": "{}"}})", source);
  const auto mw = [](std::string_view v)
  { return v.empty() ? std::string {} : std::format(R"(, "mw": {})", v); };
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
    "model_options": {{"demand_fail_cost": 1000, "scale_objective": 1,
                      "use_single_bus": true}},
    "reserve_market_options": {}}},
  "simulation": {{"block_array": [{{"uid": 1, "duration": 1}},
                                 {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "rm_oq",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                      "capacity": 20}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 100,
       "capacity": 100}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 20, "pmax": 100,
       "capacity": 100}}],
    "reserve_zone_array": [{{"uid": 1, "name": "z1", "urreq": 40,
                            "urcost": 1000}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp1", "generator": "g1", "reserve_zones": [1],
       "urmax": {}, "ur_provision_factor": 1}},
      {{"uid": 2, "name": "rp2", "generator": "g2", "reserve_zones": [1],
       "urmax": 100, "ur_provision_factor": 1}}],
    "reserve_market_array": [{{"uid": 1, "name": "mk",
      "block_array": [{{"name": "A", "start_hour": 0, "end_hour": 1}},
                      {{"name": "B", "start_hour": 1, "end_hour": 2}}],
      "service_array": [
        {{"name": "R+", "reserve_zone": "z1", "direction": "up"}}],
      "participant_array": [{{"name": "p1", "group": "G1"}}],
      "configuration_array": [
        {{"name": "c1", "participant": "p1", "generator": "g1",
         "technology": "ccgt"}}],
      "capacity_array": [{}],
      "theta_array": [
        {{"technology": "ccgt", "service": "R+", "theta": 4}}],
      "offer_array": [
        {{"configuration": "c1", "service": "R+", "block": "A",
         "price": 2.0{}}},
        {{"configuration": "c1", "service": "R+", "block": "B",
         "price": 2.0{}}}]}}]
  }}
}})",
      opt,
      urmax,
      capacity,
      mw(mw_a),
      mw(mw_b));
}

constexpr std::string_view cap30 =
    R"({"configuration": "c1", "service": "R+", "max_mw": 30})";

/// Stage-1 bidder award [MW] of c1 per block uid.
[[nodiscard]] std::map<int, double> solve_awards(const std::string& json)
{
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  const auto v = validate_planning(planning);
  for (const auto& e : v.errors) {
    MESSAGE(e);
  }
  REQUIRE(v.ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto sol = sys.linear_interface().get_col_sol();
  const auto& market = sys.elements<ReserveMarketLP>().at(0);
  std::map<int, double> award;
  for (const auto& t : market.terms()) {
    if (t.bidder) {
      award[static_cast<int>(t.block.value())] += t.coef * sol[t.col];
    }
  }
  return award;
}

[[nodiscard]] ReserveMarket oq_book(OptReal mw_a, OptReal mw_b, bool cap)
{
  ReserveMarket m {
      .uid = Uid {1},
      .name = "mk",
      .block_array = {{.name = "A", .start_hour = 0.0, .end_hour = 1.0},
                      {.name = "B", .start_hour = 1.0, .end_hour = 2.0}},
      .service_array = {{.name = "R+", .reserve_zone = SingleId {Uid {1}}}},
      .participant_array = {{.name = "p1", .group = "G1"}},
      .configuration_array = {{.name = "c1",
                               .participant = "p1",
                               .generator = SingleId {Uid {1}},
                               .technology = "ccgt"}},
      .theta_array = {{.technology = "ccgt", .service = "R+", .theta = 4.0}},
      .offer_array =
          {
              {.configuration = "c1",
               .service = "R+",
               .block = "A",
               .price = 2.0,
               .mw = mw_a},
              {.configuration = "c1",
               .service = "R+",
               .block = "B",
               .price = 2.0,
               .mw = mw_b},
          },
  };
  if (cap) {
    m.capacity_array = {
        {.configuration = "c1", .service = "R+", .max_mw = 30.0},
    };
  }
  return m;
}

[[nodiscard]] bool oq_has_error(const ReserveMarketBookResult& r,
                                std::string_view what)
{
  return std::ranges::any_of(
      r.errors, [&](const std::string& e) { return e.contains(what); });
}

}  // namespace

TEST_CASE("ReserveMarket offer quantity: the book by source")  // NOLINT
{
  SUBCASE("availability (default): price only, mw is an error")
  {
    const auto ok = index_reserve_market_book(oq_book({}, {}, /*cap=*/true));
    REQUIRE(ok.ok());
    CHECK_FALSE(ok.book.offer_quantity);
    CHECK(ok.book.quantity_of(0).value_or(-1.0) == doctest::Approx(30.0));

    const auto bad = index_reserve_market_book(oq_book(20.0, {}, /*cap=*/true));
    CHECK(oq_has_error(bad, "carries mw"));
    CHECK(oq_has_error(bad, R"(offer_quantity_source = "offer")"));

    // A price-only offer needs a capacity row (its quantity).
    const auto nocap =
        index_reserve_market_book(oq_book({}, {}, /*cap=*/false));
    CHECK(oq_has_error(nocap, "no capacity row"));
  }
  SUBCASE("offer: mw required, quantity min(mw, Ō)")
  {
    const auto r = index_reserve_market_book(oq_book(20.0, 50.0, /*cap=*/true),
                                             /*time_scope=*/true,
                                             /*offer_quantity=*/true);
    REQUIRE(r.ok());
    CHECK(r.book.offer_quantity);
    CHECK(r.book.quantity_of(0).value_or(-1.0) == doctest::Approx(20.0));
    CHECK(r.book.quantity_of(1).value_or(-1.0) == doctest::Approx(30.0));

    // No capacity row: the offered maximum alone.
    const auto nocap =
        index_reserve_market_book(oq_book(20.0, 50.0, /*cap=*/false),
                                  /*time_scope=*/true,
                                  /*offer_quantity=*/true);
    REQUIRE(nocap.ok());
    CHECK(nocap.book.quantity_of(1).value_or(-1.0) == doctest::Approx(50.0));

    const auto missing =
        index_reserve_market_book(oq_book(20.0, {}, /*cap=*/true),
                                  /*time_scope=*/true,
                                  /*offer_quantity=*/true);
    CHECK(oq_has_error(missing, "needs mw"));
    const auto negative =
        index_reserve_market_book(oq_book(-1.0, 5.0, /*cap=*/true),
                                  /*time_scope=*/true,
                                  /*offer_quantity=*/true);
    CHECK(oq_has_error(negative, "must be finite and >= 0"));
  }
  SUBCASE("eligibility and the RSI3 quantity follow the source")
  {
    const auto r = index_reserve_market_book(oq_book(0.0, 50.0, /*cap=*/false),
                                             /*time_scope=*/true,
                                             /*offer_quantity=*/true);
    REQUIRE(r.ok());
    const auto clr = clear_reserve_market_offers(r.book,
                                                 ReserveMarketOptions {},
                                                 [](std::size_t, std::size_t)
                                                 { return 40.0; });
    REQUIRE(clr.audit.size() == 2);
    CHECK(clr.audit[0].decision == OfferDecision::discarded);
    CHECK(clr.audit[0].reason == "no_capacity");  // mw 0
    CHECK(clr.audit[1].decision != OfferDecision::discarded);
  }
}

TEST_CASE("ReserveMarket offer quantity: awards per hour")  // NOLINT
{
  SUBCASE("availability (default): award bounded by Ō")
  {
    const auto a = solve_awards(oq_case("", cap30, "", ""));
    CHECK(a.at(1) == doctest::Approx(30.0));
    CHECK(a.at(2) == doctest::Approx(30.0));
  }
  SUBCASE("offer: the offer binds in A, the availability in B")
  {
    const auto a = solve_awards(oq_case("offer", cap30, "20", "50"));
    CHECK(a.at(1) == doctest::Approx(20.0));  // mw 20 < Ō 30
    CHECK(a.at(2) == doctest::Approx(30.0));  // Ō 30 < mw 50
  }
  SUBCASE("offer without a capacity row: max provision binds in B")
  {
    const auto a = solve_awards(oq_case("offer", "", "20", "50", 35.0));
    CHECK(a.at(1) == doctest::Approx(20.0));  // mw 20 < urmax 35
    CHECK(a.at(2) == doctest::Approx(35.0));  // urmax 35 < mw 50
  }
  SUBCASE("the offer mw under the default is a validation error")
  {
    auto planning = parse_planning_json(oq_case("", cap30, "20", "50"));
    CHECK_FALSE(validate_planning(planning).ok());
  }
  SUBCASE("an unknown quantity source is a validation error")
  {
    auto planning = parse_planning_json(oq_case("bid", cap30, "", ""));
    const auto v = validate_planning(planning);
    CHECK_FALSE(v.ok());
    bool named = false;
    for (const auto& e : v.errors) {
      named = named || e.contains("offer_quantity_source");
    }
    CHECK(named);
  }
}

TEST_CASE(  // NOLINT
    "ReserveMarket public summary: offered MW only when not confidential")
{
  const auto r = index_reserve_market_book(oq_book(20.0, 50.0, /*cap=*/true),
                                           /*time_scope=*/true,
                                           /*offer_quantity=*/true);
  REQUIRE(r.ok());
  std::map<int, ReserveMarketClearing> clearings;
  clearings.emplace(0,
                    clear_reserve_market_offers(
                        r.book,
                        ReserveMarketOptions {},
                        [](std::size_t, std::size_t) { return 40.0; },
                        0));
  const auto first_line = [](CsvRows& rows)
  {
    const auto text = rows.csv().value_or(std::string {});
    return text.substr(0, text.find('\n'));
  };

  auto full = reserve_market_public_summary_rows(
      r.book, clearings, /*with_offered_mw=*/true);
  const auto full_csv = read_csv_strings(full.csv().value_or(std::string {}))
                            .value_or(CsvStrings {});
  REQUIRE(full_csv.rows.size() == 2);  // service R+, blocks A and B
  CHECK(full_csv.column("offered_mw").has_value());
  // min(mw, Ō): A 20, B 30
  CHECK(std::stod(full_csv.at(0, "offered_mw")) == doctest::Approx(20.0));
  CHECK(std::stod(full_csv.at(1, "offered_mw")) == doctest::Approx(30.0));

  auto pub = reserve_market_public_summary_rows(
      r.book, clearings, /*with_offered_mw=*/false);
  CHECK_FALSE(first_line(pub).contains("offered_mw"));
  const auto pub_csv = read_csv_strings(pub.csv().value_or(std::string {}))
                           .value_or(CsvStrings {});
  REQUIRE(pub_csv.rows.size() == 2);
  CHECK(pub_csv.header.size() + 1 == full_csv.header.size());
  for (std::size_t i = 0; i < pub_csv.rows.size(); ++i) {
    for (const auto& col : pub_csv.header) {
      CHECK(pub_csv.at(i, col) == full_csv.at(i, col));
    }
  }

  auto q = reserve_market_offered_mw_rows(r.book, clearings);
  const auto q_csv = read_csv_strings(q.csv().value_or(std::string {}))
                         .value_or(CsvStrings {});
  REQUIRE(q_csv.rows.size() == 2);
  CHECK(q_csv.header
        == std::vector<std::string> {"day", "service", "block", "offered_mw"});
  for (std::size_t i = 0; i < q_csv.rows.size(); ++i) {
    CHECK(q_csv.at(i, "offered_mw") == full_csv.at(i, "offered_mw"));
    CHECK(q_csv.at(i, "block") == full_csv.at(i, "block"));
  }
}
