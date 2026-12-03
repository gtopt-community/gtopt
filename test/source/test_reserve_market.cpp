// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_market.cpp
 * @brief     ReserveMarket: offer book, caps / RSI3 filter, priority cut,
 *            clearing rules and the stage-2 pay-as-bid settlement
 * @date      2026-12-01
 *
 * Tier 1 (unit): book validation, block mapping, the RSI3 / θ / δ filter
 * and its audit, option validation, the strict JSON contract.
 * Tier 2 (tiny e2e, hand-computed): 3 buses, 3 generators, one zone with
 * an up (R+) and a down (R-, γ = 0.5) service, two bidders (g1, g3) and a
 * non-bidder (g2), solved under both clearing rules.
 *
 * Tiny case (one 1-h block, lines uncongested, demand 60 MW at b3):
 *   g1  b1  pmax 100  10 $/MWh  bidder c1 (group G1, ccgt):
 *           R+ Ō = 20 at 2.00, R- Ō = 10 at 4.00 $/MW/event (γ 0.5)
 *   g2  b2  pmax 100  20 $/MWh  non-bidder c2 (group G3, ocgt, θ = 50)
 *   g3  b3  pmax  50  25 $/MWh  Commitment pmin 10, bidder c3 (G2, ccgt):
 *           R+ Ō = 30 at 1.00
 *   zone z1: R+ requirement 40 MW, R- 10 MW.  θ ccgt R+ 4, R- 6.
 * Two groups only, so RSI3 = 0 < 1: both groups are pivotal, cap θ; every
 * offer is below its cap (kept).  T_max = max(4, 6·0.5) = 4.
 *
 * hard_priority (default, committed): A_R+ = 20 + 30·u3 > Req = 40 with
 * K = 20 < 40, so the z linearisation; g3 stays OFF (A uses u3), g1 is
 * saturated at its offer (20), g2 serves the other 20 at ε:
 *   energy 60·10 = 600;  reserve  r1+ 20·ε·2/4 + r2+ 20·ε + r1- 10·ε·2/4
 *   = 1 + 2 + 0.5;  objective 603.5.
 * cap_penalty: g2's reserve costs θ = 50 (phantom), so the model commits
 * g3 (p3 = 10, r3 = 30 at 1, r1 = 10 at 2):
 *   energy 50·10 + 10·25 = 750;  reserve 30 + 20 + R- 10·2 = 70;
 *   objective 820.  (Without g3: 600 + 40 + 20·50 + 20 = 1660.)
 * hard_priority + priority_rhs constant: A = 50 ≥ 40, the plain row
 * Σ r_bidders ≥ 40 forces g3 ON: energy 750, reserve r3 30·0.025 +
 * r1 10·0.05 + R- 0.5 = 1.75;  objective 751.75.
 *
 * Stage 2 (energy and UC fixed):
 *   hard:  W = 20 (only g1 online) → c1 R+ 20 MW, pays 40; R- 10 MW pays
 *          4·0.5·10 = 20.
 *   cap:   W = 40 → c3 30 MW (pays 30), c1 10 MW (pays 20); R- as above.
 */

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <parquet/arrow/writer.h>

#include "log_capture.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

// ── Tier 1 helpers ──────────────────────────────────────────────────────

[[nodiscard]] ReserveMarket small_book()
{
  return ReserveMarket {
      .uid = Uid {1},
      .name = "m",
      .service_array = {{.name = "S+", .reserve_zone = SingleId {Uid {1}}},
                        {.name = "S-",
                         .reserve_zone = SingleId {Uid {1}},
                         .direction = "dn",
                         .gamma = 0.5,
                         .min_mw = 5.0}},
      .participant_array = {{.name = "p1", .group = "A"},
                            {.name = "p2", .group = "B"},
                            {.name = "p3", .group = "C"},
                            {.name = "p4", .group = "D"},
                            {.name = "p5", .group = "E"}},
      .configuration_array =
          {
              {.name = "c1",
               .participant = "p1",
               .generator = SingleId {Uid {1}},
               .technology = "ccgt"},
              {.name = "c2",
               .participant = "p2",
               .generator = SingleId {Uid {2}},
               .technology = "ccgt"},
              {.name = "c3",
               .participant = "p3",
               .generator = SingleId {Uid {3}},
               .technology = "coal"},
              {.name = "c4",
               .participant = "p4",
               .generator = SingleId {Uid {4}},
               .technology = "coal"},
              {.name = "c5",
               .participant = "p5",
               .generator = SingleId {Uid {5}},
               .technology = "coal",
               .status = "testing"},
          },
      .capacity_array =
          {
              {.configuration = "c1", .service = "S+", .max_mw = 40},
              {.configuration = "c2", .service = "S+", .max_mw = 30},
              {.configuration = "c3", .service = "S+", .max_mw = 20},
              {.configuration = "c4",
               .service = "S+",
               .max_mw = 20,
               .limitation = 5.0},
              {.configuration = "c5", .service = "S+", .max_mw = 10},
              {.configuration = "c1",
               .service = "S-",
               .enabled = false,
               .max_mw = 10},
          },
      .theta_array = {{.technology = "ccgt", .service = "S+", .theta = 4.0},
                      {.technology = "coal", .service = "S+", .theta = 5.0},
                      {.technology = "ccgt", .service = "S-", .theta = 6.0}},
      .offer_array =
          {
              {.configuration = "c1",
               .service = "S+",
               .block = "ALL",
               .price = 4.5},
              {.configuration = "c2",
               .service = "S+",
               .block = "ALL",
               .price = 3.0},
              {.configuration = "c3",
               .service = "S+",
               .block = "ALL",
               .price = 5.5},
              {.configuration = "c4",
               .service = "S+",
               .block = "ALL",
               .price = 6.5},
              {.configuration = "c5",
               .service = "S+",
               .block = "ALL",
               .price = 1.0},
              {.configuration = "c1",
               .service = "S-",
               .block = "ALL",
               .price = 1.0},
          },
  };
}

[[nodiscard]] bool has_error(const std::vector<std::string>& errs,
                             std::string_view what)
{
  return std::ranges::any_of(
      errs, [&](const auto& e) { return e.find(what) != std::string::npos; });
}

// ── Tier 2: the tiny e2e case ───────────────────────────────────────────

[[nodiscard]] std::string tiny_case(const std::string& rm_options,
                                    const std::string& demand = "60")
{
  return R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"demand_fail_cost": 1000, "scale_objective": 1,
                      "use_kirchhoff": true},
    "reserve_market_options": )"
      + rm_options + R"(},
  "simulation": {"block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]},
  "system": {"name": "rm_tiny",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
                  {"uid": 3, "name": "b3"}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500},
      {"uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500},
      {"uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500}],
    "demand_array": [{"uid": 1, "name": "d3", "bus": "b3", "capacity": )"
      + demand + R"(}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 100,
       "capacity": 100},
      {"uid": 2, "name": "g2", "bus": "b2", "gcost": 20, "pmax": 100,
       "capacity": 100},
      {"uid": 3, "name": "g3", "bus": "b3", "gcost": 25, "pmax": 50,
       "capacity": 50}],
    "commitment_array": [{"uid": 1, "name": "uc_g3", "generator": "g3",
                          "pmin": 10}],
    "reserve_zone_array": [{"uid": 1, "name": "z1", "urreq": 40,
                            "drreq": 10, "urcost": 1000, "drcost": 1000}],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp1", "generator": "g1", "reserve_zones": [1],
       "urmax": 100, "drmax": 100, "ur_provision_factor": 1,
       "dr_provision_factor": 1},
      {"uid": 2, "name": "rp2", "generator": "g2", "reserve_zones": [1],
       "urmax": 100, "drmax": 100, "ur_provision_factor": 1,
       "dr_provision_factor": 1},
      {"uid": 3, "name": "rp3", "generator": "g3", "reserve_zones": [1],
       "urmax": 50, "ur_provision_factor": 1}],
    "reserve_market_array": [{"uid": 1, "name": "sscc",
      "service_array": [
        {"name": "R+", "reserve_zone": "z1", "direction": "up"},
        {"name": "R-", "reserve_zone": "z1", "direction": "dn",
         "gamma": 0.5}],
      "participant_array": [{"name": "p1", "group": "G1"},
                            {"name": "p2", "group": "G3"},
                            {"name": "p3", "group": "G2"}],
      "configuration_array": [
        {"name": "c1", "participant": "p1", "generator": "g1",
         "technology": "ccgt"},
        {"name": "c2", "participant": "p2", "generator": "g2",
         "technology": "ocgt"},
        {"name": "c3", "participant": "p3", "generator": "g3",
         "technology": "ccgt"}],
      "capacity_array": [
        {"configuration": "c1", "service": "R+", "max_mw": 20},
        {"configuration": "c1", "service": "R-", "max_mw": 10},
        {"configuration": "c3", "service": "R+", "max_mw": 30}],
      "theta_array": [
        {"technology": "ccgt", "service": "R+", "theta": 4},
        {"technology": "ccgt", "service": "R-", "theta": 6},
        {"technology": "ocgt", "service": "R+", "theta": 50},
        {"technology": "ocgt", "service": "R-", "theta": 50}],
      "offer_array": [
        {"configuration": "c1", "service": "R+", "block": "ALL",
         "price": 2.0},
        {"configuration": "c1", "service": "R-", "block": "ALL",
         "price": 4.0},
        {"configuration": "c3", "service": "R+", "block": "ALL",
         "price": 1.0}]}]
  }
})";
}

struct TinyResult
{
  double obj {0.0};
  double u3 {0.0};
  double p1 {0.0};
  double p3 {0.0};
  /// Stage-2 awards [MW] / payments [$] by "config/service".
  std::map<std::string, double> award {};
  std::map<std::string, double> payment {};
  bool settled {false};
  std::size_t binaries {0};
};

[[nodiscard]] TinyResult solve_tiny(const std::string& rm_options,
                                    const std::string& demand = "60")
{
  auto planning = solver_test::with_mip_solver(
      parse_planning_json(tiny_case(rm_options, demand)));
  REQUIRE(validate_planning(planning).ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  TinyResult r {.obj = li.get_obj_value()};
  const auto& gens = sys.elements<GeneratorLP>();
  r.p1 = sol[gens.at(0)
                 .lookup_generation_col(scenario, stage, buid)
                 .value_or(ColIndex {0})];
  r.p3 = sol[gens.at(2)
                 .lookup_generation_col(scenario, stage, buid)
                 .value_or(ColIndex {0})];
  const auto& cmt = sys.elements<CommitmentLP>().at(0);
  if (const auto u = cmt.lookup_status_col(scenario, stage, buid)) {
    r.u3 = sol[*u];
  }
  const auto& market = sys.elements<ReserveMarketLP>().at(0);
  r.binaries = market.binary_cols().size();
  const auto& st = market.settlement();
  r.settled = st.done;
  if (st.done) {
    const auto& book = market.book();
    for (std::size_t t = 0; t < market.terms().size(); ++t) {
      const auto& term = market.terms()[t];
      if (!term.bidder) {
        continue;
      }
      const auto key = std::format("{}/{}",
                                   book.configs[term.config].name,
                                   book.services[term.service].name);
      r.award[key] += st.award[t];
      r.payment[key] += term.model_price * st.award[t] * term.duration;
    }
  }
  return r;
}

}  // namespace

// ═════════════════════════════════════════════════════════════════════════
// Tier 1: book, caps, audit, options
// ═════════════════════════════════════════════════════════════════════════

TEST_CASE("ReserveMarket book indexes a valid generic book")  // NOLINT
{
  const auto res = index_reserve_market_book(small_book());
  REQUIRE(res.ok());
  CHECK(res.book.blocks.size() == 1);
  CHECK(res.book.blocks.front().name == "ALL");
  CHECK(res.book.services.size() == 2);
  CHECK(res.book.services[1].gamma == doctest::Approx(0.5));
  CHECK(res.book.capacity.at({3, 0}).available == doctest::Approx(15.0));
  // "−" offer priced per event: model price = price · γ.
  CHECK(res.book.offers.back().model_price == doctest::Approx(0.5));
  // min_mw 5 > available 10? no; the S- capacity of c1 is 10 >= 5.
  CHECK(res.warnings.empty());
}

TEST_CASE("ReserveMarket book rejects invalid content")  // NOLINT
{
  SUBCASE("unknown service, block and configuration in offers")
  {
    auto m = small_book();
    m.offer_array.push_back(
        {.configuration = "c1", .service = "X", .block = "ALL", .price = 1});
    m.offer_array.push_back(
        {.configuration = "c1", .service = "S+", .block = "B9", .price = 1});
    m.offer_array.push_back(
        {.configuration = "cx", .service = "S+", .block = "ALL", .price = 1});
    const auto res = index_reserve_market_book(m);
    CHECK(has_error(res.errors, "unknown service 'X'"));
    CHECK(has_error(res.errors, "unknown block 'B9'"));
    CHECK(has_error(res.errors, "unknown configuration 'cx'"));
  }
  SUBCASE("duplicate offer and negative price")
  {
    auto m = small_book();
    m.offer_array.push_back(m.offer_array.front());
    m.offer_array.push_back(
        {.configuration = "c2", .service = "S-", .block = "ALL", .price = -1});
    const auto res = index_reserve_market_book(m);
    CHECK(has_error(res.errors, "duplicate offer (c1, S+, ALL)"));
    CHECK(has_error(res.errors, "must be finite and >= 0"));
  }
  SUBCASE("available != max_mw - limitation")
  {
    auto m = small_book();
    m.capacity_array[0].available = 39.0;
    CHECK(has_error(index_reserve_market_book(m).errors,
                    "available 39 != max_mw - limitation = 40"));
  }
  SUBCASE("participant without group, technology without theta")
  {
    auto m = small_book();
    m.participant_array[0].group.clear();
    m.configuration_array[1].technology = "wind";
    const auto res = index_reserve_market_book(m);
    CHECK(has_error(res.errors, "participant 'p1' has no group"));
    CHECK(has_error(res.errors, "technology 'wind' has no theta"));
  }
  SUBCASE("a unit declares one technology")
  {
    auto m = small_book();
    m.configuration_array.push_back({.name = "c1b",
                                     .participant = "p1",
                                     .generator = SingleId {Uid {1}},
                                     .technology = "coal"});
    CHECK(has_error(index_reserve_market_book(m).errors,
                    "declared with technologies"));
  }
  SUBCASE("rules cen: blocks, gamma and two decimals")
  {
    auto m = small_book();
    m.rules = "cen";
    for (auto& o : m.offer_array) {
      o.block = "B1";
    }
    m.service_array[1].gamma.reset();
    m.offer_array[0].price = 4.555;
    const auto res = index_reserve_market_book(m);
    CHECK(has_error(res.errors, "a '-' service needs gamma"));
    CHECK(has_error(res.errors, "more than two decimals"));
    CHECK(res.book.blocks.size() == 5);
    CHECK(res.book.blocks[2].name == "B3");

    auto m2 = small_book();
    m2.rules = "cen";
    m2.block_array = {{.name = "X", .start_hour = 0, .end_hour = 24}};
    CHECK(has_error(index_reserve_market_book(m2).errors,
                    "rules 'cen' fixes the five blocks"));
  }
  SUBCASE("unknown rules profile")
  {
    auto m = small_book();
    m.rules = "pjm";
    CHECK(has_error(index_reserve_market_book(m).errors,
                    "rules = 'pjm' must be"));
  }
  SUBCASE("min_mw above the available capacity warns")
  {
    auto m = small_book();
    m.service_array[1].min_mw = 50.0;
    const auto res = index_reserve_market_book(m);
    CHECK(res.ok());
    CHECK(has_error(res.warnings, "below the service minimum"));
  }
}

TEST_CASE("ReserveMarket hour → offer block")  // NOLINT
{
  const auto cen = cen_reserve_market_blocks();
  CHECK(reserve_market_hour_block(cen, 0.0) == 0);
  CHECK(reserve_market_hour_block(cen, 5.999) == 0);
  CHECK(reserve_market_hour_block(cen, 6.0) == 1);
  CHECK(reserve_market_hour_block(cen, 16.5) == 2);
  CHECK(reserve_market_hour_block(cen, 20.0) == 3);
  CHECK(reserve_market_hour_block(cen, 23.0) == 4);
  CHECK(reserve_market_hour_block(cen, 24.0) == 0);  // next day
  CHECK(reserve_market_hour_block(cen, 30.0) == 1);
  const std::vector<ReserveMarketBlock> gap {
      {.name = "a", .start_hour = 0, .end_hour = 6}};
  CHECK_FALSE(reserve_market_hour_block(gap, 7.0).has_value());
}

TEST_CASE("ReserveMarket caps: RSI3, pivotal groups, delta, audit")  // NOLINT
{
  const auto res = index_reserve_market_book(small_book());
  REQUIRE(res.ok());
  const auto& book = res.book;

  SUBCASE("RSI3 < 1: the three largest groups are pivotal, capped at θ")
  {
    // Eligible S+ offers: c1 40 (A), c2 30 (B), c3 20 (C), c4 15 (D);
    // c5 is in testing (discarded).  Q = 105, top3 = 90, Req = 20:
    // RSI3 = 15 / 20 = 0.75 < 1 → A, B, C pivotal (cap θ).
    ReserveMarketOptions opts;
    const auto cl = clear_reserve_market_offers(
        book, opts, [](std::size_t, std::size_t) { return 20.0; });
    REQUIRE(cl.audit.size() == 6);
    CHECK(cl.audit[0].rsi3.value_or(-1) == doctest::Approx(0.75));
    CHECK(cl.audit[0].pivotal);
    CHECK(cl.audit[0].decision == OfferDecision::removed);  // 4.5 > θ 4
    CHECK(cl.audit[0].reason == "pivotal_gt_theta");
    CHECK(cl.audit[1].decision == OfferDecision::kept);  // 3.0 <= 4
    CHECK(cl.audit[2].decision == OfferDecision::removed);  // 5.5 > 5
    CHECK_FALSE(cl.audit[3].pivotal);  // D is not pivotal
    CHECK(cl.audit[3].cap == doctest::Approx(5.0));  // VMres, δ = 0
    CHECK(cl.audit[3].decision == OfferDecision::removed);  // 6.5 > 5
    CHECK(cl.audit[3].reason == "nonpivotal_gt_vmres");
    CHECK(cl.audit[4].decision == OfferDecision::discarded);
    CHECK(cl.audit[4].reason == "status_testing");
    CHECK(cl.audit[5].decision == OfferDecision::discarded);
    CHECK(cl.audit[5].reason == "not_enabled");
    CHECK_FALSE(cl.kept(0));
    CHECK(cl.kept(1));
  }

  SUBCASE("δ raises only the non-pivotal cap")
  {
    ReserveMarketOptions opts;
    opts.delta_array = {
        {.service = "S+", .block = "ALL", .delta = 2.0},
        {.market = "other", .service = "S+", .block = "ALL", .delta = 9.0},
    };
    const auto cl = clear_reserve_market_offers(
        book, opts, [](std::size_t, std::size_t) { return 20.0; });
    CHECK(cl.audit[3].delta == doctest::Approx(2.0));
    CHECK(cl.audit[3].cap == doctest::Approx(7.0));
    CHECK(cl.audit[3].decision == OfferDecision::kept);  // 6.5 <= 7
    CHECK(cl.audit[2].cap == doctest::Approx(5.0));  // pivotal: θ only
    CHECK(cl.audit[2].decision == OfferDecision::removed);
  }

  SUBCASE("missing δ is 0; market-specific δ wins")
  {
    const std::vector<ReserveMarketDelta> rows {
        {.service = "S+", .block = "ALL", .delta = 1.0},
        {.market = "m", .service = "S+", .block = "ALL", .delta = 3.0},
    };
    CHECK(reserve_market_delta(rows, "m", "S+", "ALL") == doctest::Approx(3.0));
    CHECK(reserve_market_delta(rows, "x", "S+", "ALL") == doctest::Approx(1.0));
    CHECK(reserve_market_delta(rows, "m", "S-", "ALL") == 0.0);
  }

  SUBCASE("RSI3 >= 1: nobody pivotal, cap VMres = θ(1+m)")
  {
    ReserveMarketOptions opts;
    opts.cap_margin = 0.25;
    const auto cl = clear_reserve_market_offers(
        book, opts, [](std::size_t, std::size_t) { return 10.0; });
    // RSI3 = 15 / 10 = 1.5.
    CHECK_FALSE(cl.audit[0].pivotal);
    CHECK(cl.audit[0].cap == doctest::Approx(5.0));  // 4 · 1.25
    CHECK(cl.audit[0].decision == OfferDecision::kept);  // 4.5 <= 5
    CHECK(cl.audit[3].cap == doctest::Approx(6.25));
    CHECK(cl.audit[3].decision == OfferDecision::removed);
  }

  SUBCASE("book pivotal flags replace the computed RSI3")
  {
    auto m = small_book();
    m.pivotal_array = {{.service = "S+", .block = "ALL", .group = "D"}};
    const auto r2 = index_reserve_market_book(m);
    REQUIRE(r2.ok());
    const auto cl = clear_reserve_market_offers(
        r2.book, {}, [](std::size_t, std::size_t) { return 20.0; });
    CHECK_FALSE(cl.audit[0].rsi3.has_value());
    CHECK_FALSE(cl.audit[0].pivotal);
    CHECK(cl.audit[0].reason == "nonpivotal_gt_vmres");  // 4.5 > VMres 4
    CHECK(cl.audit[3].pivotal);  // D flagged by the book
    CHECK(cl.audit[3].reason == "pivotal_gt_theta");
  }

  SUBCASE("public summary counts")
  {
    const auto cl = clear_reserve_market_offers(
        book, {}, [](std::size_t, std::size_t) { return 20.0; });
    REQUIRE_FALSE(cl.caps.empty());
    const auto& c = cl.caps.front();
    CHECK(c.offered_mw == doctest::Approx(105.0));
    CHECK(c.kept == 1);
    CHECK(c.removed == 3);
    CHECK(c.discarded == 1);
    CHECK(c.pivotal_groups.size() == 3);
  }
}

TEST_CASE(
    "ReserveMarket JSON: engine members are not part of the book")  // NOLINT
{
  // priority_rhs / delta belong to options.reserve_market_options; a book
  // carrying them fails the strict parse.
  const auto with = [](std::string_view member)
  {
    auto json = tiny_case("{}");
    const auto pos = json.find(R"("name": "sscc",)");
    json.insert(pos, std::string {member});
    return json;
  };
  CHECK_THROWS(std::ignore = parse_planning_json(
                   with(R"("priority_rhs": "constant", )")));
  CHECK_THROWS(std::ignore =
                   parse_planning_json(with(R"("delta_array": [], )")));
  CHECK_NOTHROW(std::ignore = parse_planning_json(tiny_case("{}")));
}

TEST_CASE("ReserveMarket options are validated")  // NOLINT
{
  SUBCASE("bad names and values")
  {
    auto p = parse_planning_json(tiny_case(
        R"({"clearing_rule": "pay_as_clear", "priority_rhs": "x",
            "bid_cost": "y", "epsilon": -1,
            "delta_array": [{"service": "R+", "block": "ALL", "delta": -2}]})"));
    const auto v = validate_planning(p);
    CHECK(has_error(v.errors, "clearing_rule = 'pay_as_clear'"));
    CHECK(has_error(v.errors, "priority_rhs = 'x'"));
    CHECK(has_error(v.errors, "bid_cost = 'y'"));
    CHECK(has_error(v.errors, "epsilon = -1"));
    CHECK(has_error(v.errors, "delta -2"));
  }
  SUBCASE("priority_rhs under cap_penalty warns")
  {
    auto p = parse_planning_json(tiny_case(
        R"({"clearing_rule": "cap_penalty", "priority_rhs": "constant"})"));
    const auto v = validate_planning(p);
    CHECK(v.ok());
    CHECK(has_error(v.warnings, "priority_rhs does not apply"));
  }
  SUBCASE("references into the system")
  {
    auto p = parse_planning_json(tiny_case("{}"));
    p.system.reserve_market_array[0].service_array[0].reserve_zone =
        SingleId {Name {"nozone"}};
    p.system.reserve_market_array[0].configuration_array[0].generator =
        SingleId {Name {"nogen"}};
    const auto v = validate_planning(p);
    CHECK(has_error(v.errors, "non-existent ReserveZone"));
    CHECK(has_error(v.errors, "non-existent Generator"));
  }
}

// ═════════════════════════════════════════════════════════════════════════
// Tier 2: tiny e2e (hand-computed)
// ═════════════════════════════════════════════════════════════════════════

TEST_CASE("ReserveMarket tiny case: hard_priority (default)")  // NOLINT
{
  const auto r = solve_tiny(R"({"settlement": true})");
  CHECK(r.obj == doctest::Approx(603.5));
  CHECK(r.u3 == doctest::Approx(0.0));  // committed: not needed at 60 MW
  CHECK(r.p1 == doctest::Approx(60.0));
  CHECK(r.binaries == 1);  // one z (R+); R- is a plain row (K >= Req)
  REQUIRE(r.settled);
  CHECK(r.award.at("c1/R+") == doctest::Approx(20.0));
  CHECK(r.payment.at("c1/R+") == doctest::Approx(40.0));
  CHECK(r.award.at("c1/R-") == doctest::Approx(10.0));
  CHECK(r.payment.at("c1/R-") == doctest::Approx(20.0));
  // g3 stays off: its offer is not awarded.
  CHECK((r.award.contains("c3/R+") ? r.award.at("c3/R+") : 0.0)
        == doctest::Approx(0.0));
}

TEST_CASE("ReserveMarket tiny case: cap_penalty (CEN today)")  // NOLINT
{
  const auto r =
      solve_tiny(R"({"clearing_rule": "cap_penalty", "settlement": true})");
  CHECK(r.obj == doctest::Approx(820.0));
  CHECK(r.u3 == doctest::Approx(1.0));  // the phantom θ commits g3
  CHECK(r.p1 == doctest::Approx(50.0));
  CHECK(r.p3 == doctest::Approx(10.0));
  CHECK(r.binaries == 0);  // no priority cut, no z
  REQUIRE(r.settled);
  CHECK(r.award.at("c3/R+") == doctest::Approx(30.0));
  CHECK(r.payment.at("c3/R+") == doctest::Approx(30.0));
  CHECK(r.award.at("c1/R+") == doctest::Approx(10.0));
  CHECK(r.payment.at("c1/R+") == doctest::Approx(20.0));
  CHECK(r.payment.at("c1/R-") == doctest::Approx(20.0));
}

TEST_CASE(
    "ReserveMarket: cap_penalty distorts dispatch, hard does not")  // NOLINT
{
  // Same book: the energy cost (objective minus reserve terms) is lower
  // under hard_priority (600) than under cap_penalty (750), and in both
  // modes every bidder that is online is used before any non-bidder.
  const auto hard = solve_tiny("{}");
  const auto cap = solve_tiny(R"({"clearing_rule": "cap_penalty"})");
  const double hard_energy = (10.0 * hard.p1) + (25.0 * hard.p3);
  const double cap_energy = (10.0 * cap.p1) + (25.0 * cap.p3);
  CHECK(hard_energy == doctest::Approx(600.0));
  CHECK(cap_energy == doctest::Approx(750.0));
  CHECK(hard_energy < cap_energy);
}

TEST_CASE(
    "ReserveMarket priority_rhs: committed does not force commitment")  // NOLINT
{
  SUBCASE("constant forces the bidder on")
  {
    const auto r = solve_tiny(R"({"priority_rhs": "constant"})");
    CHECK(r.u3 == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(751.75));
    CHECK(r.binaries == 0);  // A constant (50) >= Req: plain row
  }
  SUBCASE("committed keeps the uneconomic bidder off")
  {
    // g3 (25 $/MWh, pmin 10) is never needed for energy at these loads
    // and g1 has headroom for its own offer: committed leaves it off.
    for (const std::string demand : {"20", "60"}) {
      CAPTURE(demand);
      const auto r = solve_tiny("{}", demand);
      CHECK(r.u3 == doctest::Approx(0.0));
    }
  }
  SUBCASE("committed never commits more than constant")
  {
    // At high load the cut makes g1 hold its 20 MW offer; committing
    // g3 lets its offer take over part of the bidder share, which can
    // pay (real redispatch, 25 vs 20 $/MWh).  committed may then commit
    // g3, but never more than constant does, at no higher cost.
    for (const std::string demand : {"100", "150"}) {
      CAPTURE(demand);
      const auto com = solve_tiny("{}", demand);
      const auto cst = solve_tiny(R"({"priority_rhs": "constant"})", demand);
      CHECK(com.u3 <= cst.u3 + 1e-9);
      CHECK(com.obj <= cst.obj + 1e-6);
    }
  }
}

TEST_CASE("ReserveMarket: no element means no change")  // NOLINT
{
  // The tiny case without its market: the reserve is served at cost 0 by
  // the cheapest headroom, objective = energy only.
  auto json = tiny_case("{}");
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  planning.system.reserve_market_array.clear();
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(600.0));
  CHECK(plp.systems().front().front().elements<ReserveMarketLP>().empty());
}

TEST_CASE("ReserveMarket book and delta tables are loaded")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rmkt_tables");
  const auto tdir = dir / "ReserveMarket";
  std::filesystem::create_directories(tdir);
  // Book tables carry text columns: Parquet (gtopt's CSV reader takes
  // numeric columns only).
  using Rows = std::vector<std::vector<std::string>>;
  const auto put = [&](const char* name,
                       const std::vector<std::string>& cols,
                       const std::vector<std::string>& numeric,
                       const Rows& rows)
  {
    arrow::FieldVector fields;
    arrow::ArrayVector arrays;
    for (std::size_t c = 0; c < cols.size(); ++c) {
      std::shared_ptr<arrow::Array> arr;
      if (std::ranges::contains(numeric, cols[c])) {
        arrow::DoubleBuilder b;
        for (const auto& row : rows) {
          REQUIRE(b.Append(std::stod(row[c])).ok());
        }
        REQUIRE(b.Finish(&arr).ok());
        fields.push_back(arrow::field(cols[c], arrow::float64()));
      } else {
        arrow::StringBuilder b;
        for (const auto& row : rows) {
          REQUIRE(b.Append(row[c]).ok());
        }
        REQUIRE(b.Finish(&arr).ok());
        fields.push_back(arrow::field(cols[c], arrow::utf8()));
      }
      arrays.push_back(arr);
    }
    const auto table = arrow::Table::Make(arrow::schema(fields), arrays);
    auto out = arrow::io::FileOutputStream::Open(
        (tdir / std::format("{}.parquet", name)).string());
    REQUIRE(out.ok());
    REQUIRE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), *out, 1024)
                .ok());
    REQUIRE((*out)->Close().ok());
  };
  put("participants", {"name", "group"}, {}, {{"p1", "G1"}, {"p2", "G2"}});
  put("configurations",
      {"name", "participant", "generator", "technology"},
      {},
      {{"c1", "p1", "g1", "ccgt"}, {"c2", "p2", "g2", "ocgt"}});
  put("capacities",
      {"configuration", "service", "max_mw", "limitation"},
      {"max_mw", "limitation"},
      {{"c1", "R+", "20", "0"}, {"c2", "R+", "15", "5"}});
  put("thetas",
      {"technology", "service", "theta"},
      {"theta"},
      {{"ccgt", "R+", "4"}, {"ocgt", "R+", "6"}});
  put("offers",
      {"configuration", "service", "block", "price"},
      {"price"},
      {{"c1", "R+", "ALL", "2.5"}, {"c2", "R+", "ALL", "7"}});
  put("deltas",
      {"service", "block", "delta"},
      {"delta"},
      {{"R+", "ALL", "1.5"}});

  Planning planning;
  planning.options.input_directory = dir.string();
  planning.options.input_format = DataFormat::parquet;
  planning.options.reserve_market_options.delta_table = "deltas";
  ReserveMarket m {
      .uid = Uid {1},
      .name = "tab",
      .participant_table = "participants",
      .configuration_table = "configurations",
      .capacity_table = "capacities",
      .theta_table = "thetas",
      .offer_table = "offers",
  };
  m.service_array = {
      {.name = "R+", .reserve_zone = SingleId {Name {"z1"}}, .direction = "up"},
  };
  planning.system.reserve_market_array = {std::move(m)};

  const auto loaded = load_reserve_market_tables(planning);
  if (!loaded) {
    MESSAGE(loaded.error());
  }
  REQUIRE(loaded.has_value());
  const auto& lm = planning.system.reserve_market_array.front();
  CHECK(lm.participant_array.size() == 2);
  CHECK(lm.configuration_array.size() == 2);
  CHECK(lm.capacity_array.size() == 2);
  CHECK(lm.theta_array.size() == 2);
  CHECK(lm.offer_array.size() == 2);
  CHECK_FALSE(lm.offer_table.has_value());
  const auto& rmo = planning.options.reserve_market_options;
  REQUIRE(rmo.delta_array.size() == 1);
  CHECK(rmo.delta_array.front().delta == doctest::Approx(1.5));
  CHECK_FALSE(rmo.delta_table.has_value());

  const auto res = index_reserve_market_book(lm);
  REQUIRE(res.ok());
  CHECK(res.book.capacity.at({1, 0}).available == doctest::Approx(10.0));
  CHECK(res.book.offers.front().price == doctest::Approx(2.5));

  SUBCASE("a missing table is an error")
  {
    planning.system.reserve_market_array.front().pivotal_table = "nope";
    CHECK_FALSE(load_reserve_market_tables(planning).has_value());
  }

  SUBCASE("an out-of-int-range offer day is an error")
  {
    // 1e10 used to reach static_cast<int> (undefined behaviour).
    for (const auto* bad : {"1e10", "-1e10", "0.5"}) {
      CAPTURE(bad);
      put("offers_bad_day",
          {"configuration", "service", "block", "price", "day"},
          {"price", "day"},
          {{"c1", "R+", "ALL", "2.5", bad}});
      auto& rm = planning.system.reserve_market_array.front();
      rm.offer_array.clear();
      rm.offer_table = "offers_bad_day";
      const auto r = load_reserve_market_tables(planning);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("'day'"));
    }
  }
}

TEST_CASE(
    "ReserveMarket audit CSVs quote names with commas and quotes")  // NOLINT
{
  // The audit / summary files are written by Arrow: a configuration,
  // participant or group name with a comma or a quote is quoted, so the
  // file reads back field-exact (it used to shift every later column).
  const auto dir = gtopt::test::unique_test_dir("rmkt_audit_csv");
  auto json = tiny_case("{}");
  const auto replace_all = [&json](std::string_view from, std::string_view to)
  {
    for (auto pos = json.find(from); pos != std::string::npos;
         pos = json.find(from, pos + to.size()))
    {
      json.replace(pos, from.size(), to);
    }
  };
  replace_all(R"("c1")", R"("c,1 \"q\"")");
  replace_all(R"("p1")", R"("p \"1\"")");
  replace_all(R"("G1")", R"("G,1")");
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  planning.options.output_directory = dir.string();
  REQUIRE(validate_planning(planning).ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  plp.write_out();

  const auto audit =
      read_csv_strings_file(dir / "ReserveMarket" / "sscc_offer_audit.csv");
  REQUIRE(audit.has_value());
  REQUIRE(audit->header.size() == 16);
  bool found = false;
  for (std::size_t r = 0; r < audit->rows.size(); ++r) {
    REQUIRE(audit->rows[r].size() == 16);
    if (audit->at(r, "configuration") == "c,1 \"q\"") {
      found = true;
      CHECK(audit->at(r, "participant") == "p \"1\"");
      CHECK(audit->at(r, "group") == "G,1");
      CHECK_FALSE(audit->at(r, "decision").empty());
    }
  }
  CHECK(found);

  const auto summary =
      read_csv_strings_file(dir / "ReserveMarket" / "sscc_public_summary.csv");
  REQUIRE(summary.has_value());
  CHECK(summary->header.size() == 9);
  CHECK_FALSE(summary->rows.empty());
}

TEST_CASE("ReserveMarket settlement runs by default")  // NOLINT
{
  const auto on = solve_tiny("{}");
  CHECK(on.settled);
  CHECK(on.award.at("c1/R+") == doctest::Approx(20.0));
  const auto off = solve_tiny(R"({"settlement": false})");
  CHECK_FALSE(off.settled);
  CHECK(off.obj == doctest::Approx(on.obj));
}

TEST_CASE(
    "ReserveMarket cap_penalty: missing θ falls back to the max")  // NOLINT
{
  // g2 (non-bidder, technology ocgt) loses its θ rows: cap_penalty must
  // price its reserve at the largest θ of each service (ccgt: R+ 4,
  // R- 6), exactly as if ocgt had those caps, and warn naming the unit.
  const auto solve = [](bool drop)
  {
    auto planning =
        parse_planning_json(tiny_case(R"({"clearing_rule": "cap_penalty"})"));
    auto& thetas = planning.system.reserve_market_array.front().theta_array;
    for (auto& t : thetas) {
      if (t.technology == "ocgt") {
        t.theta = t.service == "R+" ? 4.0 : 6.0;
      }
    }
    if (drop) {
      std::erase_if(thetas,
                    [](const auto& t) { return t.technology == "ocgt"; });
    }
    planning = solver_test::with_mip_solver(std::move(planning));
    REQUIRE(validate_planning(planning).ok());
    PlanningLP plp(std::move(planning));
    REQUIRE(plp.resolve().has_value());
    return plp.systems().front().front().linear_interface().get_obj_value();
  };
  const double explicit_max = solve(false);
  const gtopt::test::LogCapture logs;
  const double fallback = solve(true);
  CHECK(fallback == doctest::Approx(explicit_max));
  CHECK(
      logs.contains("unit 'rp2' (technology 'ocgt') has no cap θ for "
                    "service 'R+'"));
  CHECK(logs.contains("imputing the service's largest θ = 4"));
}

TEST_CASE("ReserveMarket RSI3 and caps are computed per auction day")  // NOLINT
{
  // Two operating days (one 24 h block each).  Five groups offer
  // 30/25/20/15/10 MW of R+: Q = 100, top three = 75.  Day 0 needs
  // 20 MW (RSI3 = 1.25, nobody pivotal); day 1 needs 90 MW (RSI3 = 0.28,
  // G1..G3 pivotal).  c1 offers 5 with θ = 4 and δ = 2 (VMres 6): kept on
  // day 0, removed on day 1 where it is pivotal and capped at θ.
  const std::string json = R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"demand_fail_cost": 1000, "scale_objective": 1,
                      "use_single_bus": true},
    "reserve_market_options": {"delta_array": [
      {"service": "R+", "block": "ALL", "delta": 2}]}},
  "simulation": {"block_array": [{"uid": 1, "duration": 24},
                                 {"uid": 2, "duration": 24}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]},
  "system": {"name": "rm_days",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "capacity": 50}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "g2", "bus": "b1", "gcost": 11, "pmax": 100, "capacity": 100},
      {"uid": 3, "name": "g3", "bus": "b1", "gcost": 12, "pmax": 100, "capacity": 100},
      {"uid": 4, "name": "g4", "bus": "b1", "gcost": 13, "pmax": 100, "capacity": 100},
      {"uid": 5, "name": "g5", "bus": "b1", "gcost": 14, "pmax": 100, "capacity": 100}],
    "reserve_zone_array": [{"uid": 1, "name": "z1", "urreq": [[20, 90]],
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
      "offer_array": [
        {"configuration": "c1", "service": "R+", "block": "ALL", "price": 5},
        {"configuration": "c2", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c3", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c4", "service": "R+", "block": "ALL", "price": 3},
        {"configuration": "c5", "service": "R+", "block": "ALL", "price": 3}]}]
  }
})";
  auto planning = solver_test::with_mip_solver(parse_planning_json(json));
  REQUIRE(validate_planning(planning).ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& m =
      plp.systems().front().front().elements<ReserveMarketLP>().front();
  const auto& days = m.clearings();
  REQUIRE(days.size() == 2);
  REQUIRE(days.contains(0));
  REQUIRE(days.contains(1));

  const auto& d0 = days.at(0);
  const auto& d1 = days.at(1);
  REQUIRE(d0.caps.size() == 1);
  REQUIRE(d1.caps.size() == 1);
  CHECK(d0.caps.front().requirement == doctest::Approx(20.0));
  CHECK(d1.caps.front().requirement == doctest::Approx(90.0));
  CHECK(d0.caps.front().rsi3.value_or(-1.0) == doctest::Approx(1.25));
  CHECK(d1.caps.front().rsi3.value_or(-1.0) == doctest::Approx(25.0 / 90.0));
  CHECK(d0.caps.front().pivotal_groups.empty());
  CHECK(d1.caps.front().pivotal_groups.size() == 3);

  // Offer 0 is c1 (price 5, θ 4, VMres 6).
  CHECK(d0.audit.at(0).decision == OfferDecision::kept);
  CHECK(d1.audit.at(0).decision == OfferDecision::removed);
  CHECK(d1.audit.at(0).reason == "pivotal_gt_theta");
  CHECK(d0.kept(1));
  CHECK(d1.kept(1));

  // Day 1: c1 is a non-bidder, so no award term of c1 on day 1.
  const auto& st = m.settlement();
  REQUIRE(st.done);
  double c1_day1 = 0.0;
  for (const auto& term : m.terms()) {
    if (term.bidder && term.config == 0 && term.block == make_uid<Block>(2)) {
      c1_day1 += 1.0;
    }
  }
  CHECK(c1_day1 == doctest::Approx(0.0));
}

TEST_CASE(
    "ReserveMarket settlement: a cheaper BESS displaces a thermal bidder up to "
    "its SoC")  // NOLINT
{
  // One hour, 100 MW load.  g_th (30 $/MWh) offers 40 MW of R+ at 5;
  // the BESS (50 MW, 30 MWh at start, at least 20 MWh at the end, 1 h
  // sustain) offers 40 MW at 1.  Stage 1 sees the provision cost urcost
  // = 10 of the battery reserve and gives all 30 MW to g_th; the battery
  // discharges 10 MW and keeps 20 MWh.  Stage 2 keeps energy and SoC
  // and reallocates by offer price: the battery takes 20 MW (its SoC
  // bound e − 1 h·r ≥ 0, below its 40 MW offer), g_th the other 10 MW.
  const auto run = [](std::string_view rp_extra)
  {
    const auto json = std::format(R"({{
  "options": {{"annual_discount_rate": 0.0,
    "model_options": {{"demand_fail_cost": 1000, "scale_objective": 1,
                       "use_single_bus": true}}}},
  "simulation": {{"block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "rm_bess",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "capacity": 100}}],
    "generator_array": [{{"uid": 1, "name": "g_th", "bus": 1, "gcost": 30,
                          "capacity": 200}}],
    "battery_array": [{{"uid": 1, "name": "bess", "bus": 1,
      "input_efficiency": 1.0, "output_efficiency": 1.0,
      "annual_standing_loss": 0.0, "emin": 0, "emax": 100, "capacity": 100,
      "eini": 30, "efin": 20, "pmax_charge": 50, "pmax_discharge": 50,
      "reserve_sustain_hours": 1.0, "use_state_variable": true,
      "daily_cycle": false}}],
    "reserve_zone_array": [{{"uid": 1, "name": "z1", "urreq": 30,
                             "urcost": 1000}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp_bess", "generator": "bess_gen",
        "reserve_zones": [1], "urmax": 1000, "ur_provision_factor": 1,
        "urcost": 10{}}},
      {{"uid": 2, "name": "rp_th", "generator": "g_th", "reserve_zones": [1],
        "urmax": 1000, "ur_provision_factor": 1}}],
    "reserve_market_array": [{{"uid": 1, "name": "m",
      "service_array": [{{"name": "R+", "reserve_zone": "z1",
                          "direction": "up"}}],
      "participant_array": [{{"name": "pb", "group": "G1"}},
                            {{"name": "pt", "group": "G2"}}],
      "configuration_array": [
        {{"name": "c_bess", "participant": "pb", "generator": "bess_gen",
          "technology": "bess"}},
        {{"name": "c_th", "participant": "pt", "generator": "g_th",
          "technology": "ccgt"}}],
      "capacity_array": [
        {{"configuration": "c_bess", "service": "R+", "max_mw": 40}},
        {{"configuration": "c_th", "service": "R+", "max_mw": 40}}],
      "theta_array": [{{"technology": "bess", "service": "R+", "theta": 5}},
                      {{"technology": "ccgt", "service": "R+", "theta": 6}}],
      "offer_array": [
        {{"configuration": "c_bess", "service": "R+", "block": "ALL",
          "price": 1}},
        {{"configuration": "c_th", "service": "R+", "block": "ALL",
          "price": 5}}]}}]
  }}
}})",
                                  rp_extra);
    auto planning = solver_test::with_mip_solver(parse_planning_json(json));
    REQUIRE(validate_planning(planning).ok());
    PlanningLP plp(std::move(planning));
    REQUIRE(plp.resolve().has_value());
    const auto& sys = plp.systems().front().front();
    const auto sol = sys.linear_interface().get_col_sol();
    const auto& m = sys.elements<ReserveMarketLP>().front();
    REQUIRE(m.settlement().done);
    std::map<std::string, std::pair<double, double>> award;  // stage 1, 2
    for (std::size_t t = 0; t < m.terms().size(); ++t) {
      const auto& term = m.terms()[t];
      if (!term.bidder) {
        continue;
      }
      auto& a = award[m.book().configs[term.config].name];
      a.first += term.coef * sol[term.col];
      a.second += m.settlement().award[t];
    }
    return award;
  };

  for (const std::string_view extra : {"", R"(, "urmax_response": 50)"}) {
    CAPTURE(extra);
    const auto award = run(extra);
    CHECK(award.at("c_bess").first == doctest::Approx(0.0));
    CHECK(award.at("c_th").first == doctest::Approx(30.0));
    CHECK(award.at("c_bess").second == doctest::Approx(20.0));
    CHECK(award.at("c_th").second == doctest::Approx(10.0));
  }
}

TEST_CASE(
    "ReserveMarket overlapping zones share one reserve variable")  // NOLINT
{
  // g1's provision is in the system zone z1 and in a local zone z2
  // (up 15 MW, only g1 inside).  c1 bids R+ (z1) and L+ (z2), 20 MW
  // each.  One reserve column per direction: the same r counts in both
  // zones, it is bounded once by the offer (20 MW, never 20 + 20), and
  // the settlement pays each zone from that one variable.
  auto planning = parse_planning_json(tiny_case("{}"));
  auto& sys = planning.system;
  sys.reserve_zone_array.push_back({
      .uid = Uid {2},
      .name = "z2",
      .urreq = 15.0,
      .urcost = 1000.0,
  });
  sys.reserve_provision_array.front().reserve_zones.emplace_back(Uid {2});
  auto& m = sys.reserve_market_array.front();
  m.service_array.push_back({
      .name = "L+",
      .reserve_zone = SingleId {Name {"z2"}},
      .direction = "up",
  });
  m.capacity_array.push_back(
      {.configuration = "c1", .service = "L+", .max_mw = 20});
  m.theta_array.push_back({.technology = "ccgt", .service = "L+", .theta = 4});
  m.offer_array.push_back(
      {.configuration = "c1", .service = "L+", .block = "ALL", .price = 3.0});
  planning = solver_test::with_mip_solver(std::move(planning));
  REQUIRE(validate_planning(planning).ok());
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& sys_lp = plp.systems().front().front();
  const auto sol = sys_lp.linear_interface().get_col_sol();
  const auto& market = sys_lp.elements<ReserveMarketLP>().front();
  const auto& st = market.settlement();
  REQUIRE(st.done);

  std::optional<ColIndex> col_r;
  std::optional<ColIndex> col_l;
  double award_r = 0.0;
  double award_l = 0.0;
  for (std::size_t t = 0; t < market.terms().size(); ++t) {
    const auto& term = market.terms()[t];
    if (!term.bidder || market.book().configs[term.config].name != "c1") {
      continue;
    }
    const auto& svc = market.book().services[term.service].name;
    if (svc == "R+") {
      col_r = term.col;
      award_r = st.award[t];
    } else if (svc == "L+") {
      col_l = term.col;
      award_l = st.award[t];
    }
  }
  REQUIRE(col_r.has_value());
  REQUIRE(col_l.has_value());
  const auto cr = col_r.value_or(ColIndex {});
  const auto cl = col_l.value_or(ColIndex {});
  CHECK(cr == cl);  // one variable for both zones
  CHECK(sol[cr] <= 20.0 + 1e-6);  // bounded once by the offer
  CHECK(sol[cr] >= 15.0 - 1e-6);  // covers the local zone
  CHECK(award_r == doctest::Approx(award_l));  // paid per zone, same MW
  CHECK(award_r <= 20.0 + 1e-6);
}
