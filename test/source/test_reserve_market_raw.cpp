// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <algorithm>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/reserve_market_raw.hpp>

using namespace gtopt;

namespace
{

constexpr double sentinel = 987654.321;

/// Two configurations (market ids "CFG-1", "CFG-2"), two services
/// (market codes "UP", "DN"), blocks night 0-8 / day 8-24.
[[nodiscard]] ReserveMarket mapping()
{
  ReserveMarket m;
  m.name = "mk";
  m.block_array = {
      {.name = "night", .start_hour = 0.0, .end_hour = 8.0},
      {.name = "day", .start_hour = 8.0, .end_hour = 24.0},
  };
  m.service_array = {
      {.name = "R+", .direction = "up", .market_id = "UP"},
      {.name = "R-", .direction = "dn", .market_id = "DN"},
  };
  m.participant_array = {
      {.name = "p1", .group = "G1"},
      {.name = "p2", .group = "G2"},
  };
  m.configuration_array = {
      {.name = "c1",
       .participant = "p1",
       .technology = "coal",
       .market_id = "CFG-1"},
      {.name = "c2",
       .participant = "p2",
       .technology = "ccgt",
       .market_id = "CFG-2"},
  };
  m.theta_array = {
      {.technology = "coal", .service = "R+", .theta = 4.0},
      {.technology = "ccgt", .service = "R+", .theta = 5.0},
  };
  // The computed availability Ō (plaintext, the operator's side): the
  // quantity of a price-only offer.
  m.capacity_array = {
      {.configuration = "c1", .service = "R+", .max_mw = 30.0},
      {.configuration = "c1", .service = "R-", .max_mw = 30.0},
      {.configuration = "c2", .service = "R+", .max_mw = 40.0},
  };
  return m;
}

/// A price-only row (default `offer_quantity_source = "availability"`).
[[nodiscard]] RawOfferRow row(std::string cfg,
                              std::string svc,
                              double hour,
                              double price)
{
  return {.config_id = std::move(cfg),
          .service = std::move(svc),
          .hour = hour,
          .price = price};
}

/// A row with the offered maximum (`offer_quantity_source = "offer"`).
[[nodiscard]] RawOfferRow qrow(
    std::string cfg, std::string svc, double hour, double mw, double price)
{
  auto r = row(std::move(cfg), std::move(svc), hour, price);
  r.mw = mw;
  return r;
}

[[nodiscard]] RawOfferOptions offer_mode()
{
  RawOfferOptions o;
  o.offer_quantity = true;
  return o;
}

[[nodiscard]] const ReserveMarketOffer* find_offer(const RawOfferExpansion& ex,
                                                   std::string_view c,
                                                   std::string_view b)
{
  for (const auto& o : ex.offers) {
    if (o.configuration == c && o.block == b) {
      return &o;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "raw offers: join on market ids and expand hours to blocks")  // NOLINT
{
  const auto m = mapping();
  std::vector<RawOfferRow> rows;
  rows.reserve(25);
  for (int h = 0; h < 24; ++h) {
    rows.push_back(row("CFG-1", "UP", h, h < 8 ? 2.5 : 3.5));
  }
  rows.push_back(
      {.config_id = "CFG-2", .service = "UP", .block = "day", .price = 6.0});
  const auto ex = expand_raw_offers(m, rows, {});
  REQUIRE(ex.has_value());
  CHECK(ex->rows == 25);
  CHECK(ex->used == 25);
  REQUIRE(ex->offers.size() == 3);
  const auto* night = find_offer(*ex, "c1", "night");
  const auto* day = find_offer(*ex, "c1", "day");
  const auto* c2 = find_offer(*ex, "c2", "day");
  REQUIRE(night != nullptr);
  REQUIRE(day != nullptr);
  REQUIRE(c2 != nullptr);
  CHECK(night->service == "R+");
  CHECK(night->price == doctest::Approx(2.5));
  CHECK(day->price == doctest::Approx(3.5));
  CHECK(c2->price == doctest::Approx(6.0));
  // Price only: no quantity on the offers.
  for (const auto& o : ex->offers) {
    CHECK_FALSE(o.mw.has_value());
  }
  CHECK(ex->above_theta == 1);  // c2 at 6 > θ 5
  CHECK(ex->rejects.empty());

  // apply: offers appended, the capacity rows (Ō) left as they are,
  // rejects recorded for the audit
  auto mm = m;
  apply_raw_offers(mm, *ex);
  CHECK(mm.offer_array.size() == 3);
  CHECK(mm.capacity_array == m.capacity_array);
  const auto* rej = raw_offer_rejects("mk");
  REQUIRE(rej != nullptr);
  CHECK(rej->empty());
  clear_raw_offer_rejects();
  CHECK(raw_offer_rejects("mk") == nullptr);
}

TEST_CASE(
    "raw offers: names work when market_id is unset, CEN blocks")  // NOLINT
{
  auto m = mapping();
  m.block_array.clear();
  m.rules = "cen";
  m.configuration_array[0].market_id.reset();
  m.service_array[0].market_id.reset();
  // hour-ending numbering 1..24: hour 1 is clock hour 0 (B1 00-06)
  const std::vector<RawOfferRow> rows {
      row("c1", "R+", 1, 1.0),
      row("c1", "R+", 6, 1.0),
      row("c1", "R+", 7, 2.0),  // clock 6: B2
      row("c1", "R+", 24, 3.0),  // clock 23: B5
  };
  RawOfferOptions o;
  o.hour_base = 1.0;
  const auto ex = expand_raw_offers(m, rows, o);
  REQUIRE(ex.has_value());
  REQUIRE(ex->offers.size() == 3);
  CHECK(find_offer(*ex, "c1", "B1") != nullptr);
  CHECK(find_offer(*ex, "c1", "B2") != nullptr);
  CHECK(find_offer(*ex, "c1", "B5") != nullptr);
  // hour 0 is outside 1..24
  const std::vector<RawOfferRow> bad {row("c1", "R+", 0, 1.0)};
  CHECK_FALSE(expand_raw_offers(m, bad, o).has_value());
}

TEST_CASE(
    "raw offers: invalid rows name ids and counts, never values")  // NOLINT
{
  const auto m = mapping();
  const std::vector<RawOfferRow> rows {
      row("CFG-1", "UP", 1, sentinel),
      row("CFG-1", "UP", 1, sentinel),  // duplicate
      row("CFG-9", "UP", 2, sentinel),  // unmapped configuration
      row("CFG-1", "XX", 2, sentinel),  // unmapped service
      row("CFG-1", "DN", 30, sentinel),  // unmapped time
      row("CFG-2", "UP", 9, sentinel),
      row("CFG-2", "UP", 10, sentinel + 1.0),  // price varies
      {.config_id = "CFG-1",
       .service = "DN",
       .hour = 3,
       .price = sentinel,
       .owner = "p2"},  // owner mismatch
      row("CFG-2", "DN", 4, sentinel),  // no capacity row (Ō) for c2 R-
  };
  SUBCASE("error in the clear: ids and counts")
  {
    const auto ex = expand_raw_offers(m, rows, {});
    REQUIRE_FALSE(ex.has_value());
    const auto& e = ex.error();
    CHECK(e.contains("8 invalid raw offer row(s)"));
    CHECK(e.contains("duplicate: 1 row(s)"));
    CHECK(e.contains("unmapped_configuration: 1 row(s) (config ids: CFG-9)"));
    CHECK(e.contains("unmapped_service: 1 row(s)"));
    CHECK(e.contains("unmapped_time: 1 row(s)"));
    CHECK(e.contains("price_varies_in_block: 2 row(s) (config ids: CFG-2)"));
    CHECK(e.contains("owner_mismatch: 1 row(s)"));
    CHECK(e.contains("no_capacity: 1 row(s) (config ids: CFG-2)"));
    CHECK_FALSE(e.contains("987654"));
  }
  SUBCASE("confidential: counts only")
  {
    RawOfferOptions o;
    o.confidential = true;
    const auto ex = expand_raw_offers(m, rows, o);
    REQUIRE_FALSE(ex.has_value());
    CHECK_FALSE(ex.error().contains("CFG-"));
    CHECK_FALSE(ex.error().contains("987654"));
    CHECK(ex.error().contains("raw_invalid_rows"));
  }
  SUBCASE("discard: rows go to the rejects, the rest is used")
  {
    RawOfferOptions o;
    o.discard_invalid = true;
    o.confidential = true;
    const auto ex = expand_raw_offers(m, rows, o);
    REQUIRE(ex.has_value());
    CHECK(ex->invalid == 8);
    CHECK(ex->used == 1);
    REQUIRE(ex->offers.size() == 1);
    CHECK(ex->rejects.size() == 8);
    const auto csv = raw_offer_rejects_csv(ex->rejects);
    const auto header = csv.substr(0, csv.find('\n'));
    CHECK(header.contains("config_id"));
    CHECK(header.contains("reason"));
    CHECK(csv.contains("CFG-9"));
    CHECK(csv.contains("unmapped_configuration"));
    CHECK_FALSE(csv.contains("987654"));
    CHECK_FALSE(ex->summary().contains("987654"));
    CHECK_FALSE(ex->summary().contains("CFG-"));
  }
}

TEST_CASE("raw offers: bands and zero prices")  // NOLINT
{
  const auto m = mapping();
  std::vector<RawOfferRow> rows {
      row("CFG-1", "UP", 1, 2.0),
      row("CFG-2", "UP", 1, 0.0),  // zero price
  };
  auto band2 = row("CFG-1", "UP", 1, 9.0);
  band2.band = 2;
  rows.push_back(band2);

  SUBCASE("defaults: band 2 dropped, zero price kept")
  {
    const auto ex = expand_raw_offers(m, rows, {});
    REQUIRE(ex.has_value());
    CHECK(ex->dropped_empty == 0);
    CHECK(ex->dropped_band == 1);
    CHECK(ex->dropped_zero_price == 0);
    CHECK(ex->offers.size() == 2);
    CHECK(ex->rejects.size() == 1);  // listed, not invalid
    CHECK(ex->invalid == 0);
  }
  SUBCASE("raw_bands error, raw_zero_price drop")
  {
    ReserveMarketOptions rmo;
    rmo.raw_bands = "error";
    rmo.raw_zero_price = "drop";
    const auto o = RawOfferOptions::from(rmo, /*confidential=*/false);
    CHECK(o.bands_error);
    CHECK(o.drop_zero_price);
    CHECK_FALSE(o.discard_invalid);
    CHECK_FALSE(o.offer_quantity);
    const auto ex = expand_raw_offers(m, rows, o);
    REQUIRE_FALSE(ex.has_value());
    CHECK(ex.error().contains("band_gt_1: 1 row(s)"));
  }
  SUBCASE("option defaults follow confidential mode")
  {
    const ReserveMarketOptions rmo;
    CHECK_FALSE(RawOfferOptions::from(rmo, false).discard_invalid);
    CHECK(RawOfferOptions::from(rmo, true).discard_invalid);
    ReserveMarketOptions strict;
    strict.raw_invalid_rows = "error";
    strict.raw_hour_base = 1;
    CHECK_FALSE(RawOfferOptions::from(strict, true).discard_invalid);
    CHECK(RawOfferOptions::from(strict, true).hour_base == 1.0);
  }
}

TEST_CASE("raw offers: offer_quantity_source selects the schema")  // NOLINT
{
  CHECK(raw_offer_schema(false) == kRawPriceSchema);
  CHECK(raw_offer_schema(true) == kRawOfferSchema);
  CHECK(kRawPriceSchema != kRawOfferSchema);
  ReserveMarketOptions rmo;
  CHECK_FALSE(rmo.use_offer_quantity());
  CHECK_FALSE(RawOfferOptions::from(rmo, false).offer_quantity);
  rmo.offer_quantity_source = "availability";
  CHECK_FALSE(rmo.use_offer_quantity());
  rmo.offer_quantity_source = "offer";
  CHECK(rmo.use_offer_quantity());
  CHECK(RawOfferOptions::from(rmo, false).offer_quantity);
  ReserveMarketOptions merged;
  merged.merge(rmo);
  CHECK(merged.use_offer_quantity());
}

TEST_CASE("raw offers: offer mode carries the offered maximum")  // NOLINT
{
  auto m = mapping();
  m.capacity_array.clear();  // offer mode needs no capacity row

  SUBCASE("mw per block: hourly maxima differ between blocks of a day")
  {
    std::vector<RawOfferRow> rows;
    rows.reserve(24);
    for (int h = 0; h < 24; ++h) {
      rows.push_back(qrow("CFG-1", "UP", h, h < 8 ? 10.0 : 12.0, 2.0));
    }
    const auto ex = expand_raw_offers(m, rows, offer_mode());
    REQUIRE(ex.has_value());
    REQUIRE(ex->offers.size() == 2);
    const auto* night = find_offer(*ex, "c1", "night");
    const auto* day = find_offer(*ex, "c1", "day");
    REQUIRE(night != nullptr);
    REQUIRE(day != nullptr);
    CHECK(night->mw.value_or(-1.0) == doctest::Approx(10.0));
    CHECK(day->mw.value_or(-1.0) == doctest::Approx(12.0));
  }
  SUBCASE("mw varying inside one block is invalid; mw 0 is empty")
  {
    const std::vector<RawOfferRow> rows {
        qrow("CFG-1", "UP", 1, 10.0, 2.0),
        qrow("CFG-1", "UP", 2, 11.0, 2.0),  // same block "night"
        qrow("CFG-2", "UP", 9, 0.0, 2.0),  // empty
    };
    auto o = offer_mode();
    o.discard_invalid = true;
    const auto ex = expand_raw_offers(m, rows, o);
    REQUIRE(ex.has_value());
    CHECK(ex->offers.empty());
    CHECK(ex->invalid == 2);
    CHECK(ex->dropped_empty == 1);
    CHECK(std::ranges::count(ex->rejects,
                             std::string {"mw_varies_in_block"},
                             &RawOfferReject::reason)
          == 2);
  }
  SUBCASE("a row of the other kind is invalid")
  {
    auto o = offer_mode();
    o.discard_invalid = true;
    const std::vector<RawOfferRow> no_mw {row("CFG-1", "UP", 1, 2.0)};
    const auto a = expand_raw_offers(m, no_mw, o);
    REQUIRE(a.has_value());
    REQUIRE(a->rejects.size() == 1);
    CHECK(a->rejects.front().reason == "missing_mw");

    RawOfferOptions price_only;
    price_only.discard_invalid = true;
    const auto mm = mapping();
    const std::vector<RawOfferRow> with_mw {qrow("CFG-1", "UP", 1, 5.0, 2.0)};
    const auto b = expand_raw_offers(mm, with_mw, price_only);
    REQUIRE(b.has_value());
    REQUIRE(b->rejects.size() == 1);
    CHECK(b->rejects.front().reason == "unexpected_mw");
  }
}

TEST_CASE("raw offers: book-level checks")  // NOLINT
{
  auto m = mapping();
  const std::vector<RawOfferRow> one {row("CFG-1", "UP", 1, 2.0)};

  SUBCASE("exclusive with a gtopt-form offer book")
  {
    m.offer_array = {
        {.configuration = "c1", .service = "R+", .block = "day", .price = 1.0},
    };
    CHECK_FALSE(expand_raw_offers(m, one, {}).has_value());
  }
  SUBCASE("capacity rows are the operator's and stay as they are")
  {
    m.capacity_array = {
        {.configuration = "c1",
         .service = "R+",
         .enabled = false,
         .max_mw = 7.0,
         .limitation = 1.0},
    };
    const auto ex = expand_raw_offers(m, one, {});
    REQUIRE(ex.has_value());
    CHECK(ex->ineligible == 1);  // not enabled: the clearing discards it
    const auto before = m.capacity_array;
    apply_raw_offers(m, *ex);
    CHECK(m.capacity_array == before);
    CHECK(m.offer_array.size() == 1);
    clear_raw_offer_rejects();
  }
  SUBCASE("per-day rows: one offer per day; day-scoped capacity")
  {
    m.capacity_array = {
        {.configuration = "c1", .service = "R+", .max_mw = 9.0, .day = 1},
    };
    auto a = row("CFG-1", "UP", 1, 2.0);
    a.day = 0;  // no capacity row on day 0
    auto b = row("CFG-1", "UP", 1, 3.0);  // same hour, next day
    b.day = 1;
    auto c = row("CFG-1", "UP", 2, 3.0);  // same block, day 1
    c.day = 1;
    const std::vector<RawOfferRow> rows3 {a, b, c};
    RawOfferOptions o;
    o.discard_invalid = true;
    const auto ex = expand_raw_offers(m, rows3, o);
    REQUIRE(ex.has_value());
    REQUIRE(ex->offers.size() == 1);
    CHECK(ex->offers.front().day.value_or(-1) == 1);
    CHECK(ex->offers.front().price == doctest::Approx(3.0));
    REQUIRE(ex->rejects.size() == 1);
    CHECK(ex->rejects.front().reason == "no_capacity");
    // An unscoped row finds the day-scoped capacity (as the book does).
    const auto ex1 = expand_raw_offers(m, one, {});
    REQUIRE(ex1.has_value());
    CHECK(ex1->offers.size() == 1);
  }
  SUBCASE("per-day rows: duplicate only within a day, negative day")
  {
    auto a = row("CFG-1", "UP", 1, 2.0);
    a.day = 0;
    auto dup = a;
    const std::vector<RawOfferRow> dups {a, dup};
    CHECK_FALSE(expand_raw_offers(m, dups, {}).has_value());
    auto neg = a;
    neg.day = -1;
    RawOfferOptions o;
    o.discard_invalid = true;
    const std::vector<RawOfferRow> negs {neg};
    const auto ex = expand_raw_offers(m, negs, o);
    REQUIRE(ex.has_value());
    REQUIRE(ex->rejects.size() == 1);
    CHECK(ex->rejects.front().reason == "bad_day");
  }
  SUBCASE("an unscoped row is every day")
  {
    const auto ex = expand_raw_offers(m, one, {});
    REQUIRE(ex.has_value());
    REQUIRE_FALSE(ex->offers.empty());
    CHECK_FALSE(ex->offers.front().day.has_value());
  }
  SUBCASE("ambiguous mapping")
  {
    m.configuration_array[1].market_id = "CFG-1";
    CHECK_FALSE(expand_raw_offers(m, one, {}).has_value());
  }
}
