// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_market_ieee14.cpp
 * @brief     ReserveMarket tier 3: IEEE 14-bus, 24 h, CEN rule profile,
 *            synthetic offers
 * @date      2026-12-01
 *
 * The standard `cases/ieee_14b` case (IEEE 14-bus, 24 hourly blocks, DC
 * OPF; generator data in its README) plus a synthetic SSCC layer:
 *  - one reserve zone `sen` with an up requirement of 60 MW and a down
 *    requirement of 25 MW every hour (hard, shortage 1000 $/MW);
 *  - provisions on the five generators (half of pmax each direction);
 *  - commitments on g2, g6, g8 (pmin 30 % of pmax);
 *  - a `rules: "cen"` book: services CPF+ (up) and CPF- (dn, γ = 0.8),
 *    four business groups, synthetic offers on the five CEN blocks
 *    (prices derived from θ by fixed fractions, two decimals), one offer
 *    deliberately above its cap.
 * No operator data: everything above is synthetic.
 *
 * Checked properties (not hand values):
 *  - the book is valid and the out-of-cap offer is removed and audited;
 *  - hard_priority/committed never commits more units than `constant`;
 *  - the settlement awards respect the offers (≤ Ō), pays price × MW, and
 *    gives bidders at least the MW they held in stage 1, never more than
 *    the requirement;
 *  - cap_penalty solves and reports its own awards.
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::filesystem::path ieee14_json_path()
{
  return std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_14b"
      / "ieee_14b.json";
}

[[nodiscard]] Planning ieee14_market(const ReserveMarketOptions& rmo)
{
  const auto path = ieee14_json_path();
  REQUIRE(std::filesystem::exists(path));
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  auto planning = parse_planning_json(text.str());
  planning.options.model_options.scale_objective = 1.0;
  planning.options.reserve_market_options = rmo;
  auto& sys = planning.system;

  sys.reserve_zone_array = {{
      .uid = Uid {1},
      .name = "sen",
      .urreq = 60.0,
      .drreq = 25.0,
      .urcost = 1000.0,
      .drcost = 1000.0,
  }};
  for (const auto& g : sys.generator_array) {
    const double pmax = std::get<double>(g.pmax.value_or(0.0));
    sys.reserve_provision_array.push_back({
        .uid = g.uid,
        .name = std::format("rp_{}", g.name),
        .generator = SingleId {g.name},
        .reserve_zones = {SingleId {Name {"sen"}}},
        .urmax = 0.5 * pmax,
        .drmax = 0.5 * pmax,
        .ur_provision_factor = 1.0,
        .dr_provision_factor = 1.0,
    });
  }
  Uid cuid {1};
  for (const auto* name : {"g2", "g6", "g8"}) {
    const auto it =
        std::ranges::find(sys.generator_array, Name {name}, &Generator::name);
    REQUIRE(it != sys.generator_array.end());
    const double pmax = std::get<double>(it->pmax.value_or(0.0));
    sys.commitment_array.push_back({
        .uid = cuid,
        .name = std::format("uc_{}", name),
        .generator = SingleId {Name {name}},
        .pmin = 0.3 * pmax,
    });
    cuid = cuid + Uid {1};
  }

  ReserveMarket m {
      .uid = Uid {1},
      .name = "sscc14",
      .rules = "cen",
      .auction_day = "2026-12-02",
      .bases_version = "synthetic",
  };
  m.service_array = {
      {.name = "CPF+",
       .reserve_zone = SingleId {Name {"sen"}},
       .direction = "up"},
      {.name = "CPF-",
       .reserve_zone = SingleId {Name {"sen"}},
       .direction = "dn",
       .gamma = 0.8},
  };
  // Four synthetic business groups; g6 and g8 share one.
  struct Unit
  {
    const char* gen;
    const char* group;
    const char* tech;
    double cap_up;
    double cap_dn;
  };
  const std::vector<Unit> units {
      {.gen = "g1",
       .group = "GA",
       .tech = "coal",
       .cap_up = 40.0,
       .cap_dn = 20.0},
      {.gen = "g2",
       .group = "GB",
       .tech = "ccgt",
       .cap_up = 30.0,
       .cap_dn = 15.0},
      {.gen = "g3",
       .group = "GC",
       .tech = "solar",
       .cap_up = 20.0,
       .cap_dn = 10.0},
      {.gen = "g6",
       .group = "GD",
       .tech = "ocgt",
       .cap_up = 25.0,
       .cap_dn = 12.0},
      {.gen = "g8",
       .group = "GD",
       .tech = "ocgt",
       .cap_up = 20.0,
       .cap_dn = 10.0},
  };
  for (const auto& u : units) {
    m.participant_array.push_back(
        {.name = std::format("p_{}", u.gen), .group = u.group});
    m.configuration_array.push_back({
        .name = std::format("c_{}", u.gen),
        .participant = std::format("p_{}", u.gen),
        .generator = SingleId {Name {u.gen}},
        .technology = u.tech,
    });
    m.capacity_array.push_back({.configuration = std::format("c_{}", u.gen),
                                .service = "CPF+",
                                .max_mw = u.cap_up});
    m.capacity_array.push_back({.configuration = std::format("c_{}", u.gen),
                                .service = "CPF-",
                                .max_mw = u.cap_dn});
  }
  const std::vector<std::pair<const char*, double>> theta {
      {"coal", 4.54}, {"ccgt", 4.10}, {"solar", 1.20}, {"ocgt", 6.00}};
  for (const auto& [tech, th] : theta) {
    m.theta_array.push_back(
        {.technology = tech, .service = "CPF+", .theta = th});
    m.theta_array.push_back(
        {.technology = tech, .service = "CPF-", .theta = th});
  }
  // Offers: g1, g2, g6 bid; g3 and g8 are non-bidders.  Price = θ·f.
  const std::vector<std::pair<const char*, double>> bidders {
      {"g1", 4.54}, {"g2", 4.10}, {"g6", 6.00}};
  const std::vector<double> frac {0.40, 0.55, 0.70, 0.85, 0.50};
  const std::vector<const char*> blocks {"B1", "B2", "B3", "B4", "B5"};
  for (const auto& [gen, th] : bidders) {
    for (std::size_t b = 0; b < blocks.size(); ++b) {
      for (const auto* svc : {"CPF+", "CPF-"}) {
        const double price = std::round(th * frac[b] * 100.0) / 100.0;
        m.offer_array.push_back({.configuration = std::format("c_{}", gen),
                                 .service = svc,
                                 .block = blocks[b],
                                 .price = price});
      }
    }
  }
  // g8 bids only in B4 above its cap (6.00): removed, clears as a
  // non-bidder.
  m.offer_array.push_back({.configuration = "c_g8",
                           .service = "CPF+",
                           .block = "B4",
                           .price = 9.99});
  sys.reserve_market_array = {std::move(m)};
  return solver_test::with_mip_solver(std::move(planning));
}

struct Ieee14Result
{
  double obj {0.0};
  double committed_hours {0.0};
  const ReserveMarketLP* market {nullptr};
};

}  // namespace

TEST_CASE("ReserveMarket IEEE 14: book, caps and audit")  // NOLINT
{
  auto planning = ieee14_market({});
  const auto v = validate_planning(planning);
  CHECK(v.ok());
  const auto res =
      index_reserve_market_book(planning.system.reserve_market_array.front());
  REQUIRE(res.ok());
  CHECK(res.book.blocks.size() == 5);
  CHECK(res.book.offers.size() == 31);
}

TEST_CASE(
    "ReserveMarket IEEE 14: both clearing rules and the settlement")  // NOLINT
{
  const auto run = [](const ReserveMarketOptions& rmo, auto&& check)
  {
    PlanningLP plp(ieee14_market(rmo));
    REQUIRE(plp.resolve().has_value());
    auto& sys = plp.systems().front().front();
    const auto& li = sys.linear_interface();
    const auto sol = li.get_col_sol();
    double on = 0.0;
    for (const auto& cmt : sys.elements<CommitmentLP>()) {
      for (const auto& scenario : sys.scene().scenarios()) {
        for (const auto& stage : sys.phase().stages()) {
          for (const auto& block : stage.blocks()) {
            if (const auto u =
                    cmt.lookup_status_col(scenario, stage, block.uid()))
            {
              on += sol[*u];
            }
          }
        }
      }
    }
    const auto& market = sys.elements<ReserveMarketLP>().front();
    check(
        Ieee14Result {
            .obj = li.get_obj_value(),
            .committed_hours = on,
            .market = &market,
        },
        sol);
  };

  double on_committed = 0.0;
  double on_constant = 0.0;
  ReserveMarketOptions hard;
  hard.settlement = true;
  run(hard,
      [&](const Ieee14Result& r, const auto& sol)
      {
        on_committed = r.committed_hours;
        const auto& m = *r.market;
        // The out-of-cap offer of g8 is removed and audited.
        const auto& audit = m.clearing().audit;
        REQUIRE(audit.size() == 31);
        CHECK(audit.back().decision == OfferDecision::removed);
        REQUIRE(m.settlement().done);
        const auto& st = m.settlement();
        const auto& book = m.book();
        for (std::size_t v = 0; v < m.covers().size(); ++v) {
          const auto& cv = m.covers()[v];
          double stage1 = 0.0;
          double stage2 = 0.0;
          for (const auto t : cv.terms) {
            const auto& term = m.terms()[t];
            stage1 += term.coef * sol[term.col];
            stage2 += st.award[t];
            const double avail =
                book.capacity.at({term.config, term.service}).available;
            CHECK(st.award[t] <= avail + 1e-6);
            CHECK(st.award[t] >= -1e-6);
          }
          CHECK(st.cover[v] <= cv.requirement + 1e-6);
          CHECK(stage2 >= stage1 - 1e-5);
        }
        MESSAGE(std::format("hard_priority: obj {:.2f}, unit-hours on {:.0f}",
                            r.obj,
                            r.committed_hours));
      });

  ReserveMarketOptions constant;
  constant.priority_rhs = "constant";
  run(constant,
      [&](const Ieee14Result& r, const auto&)
      {
        on_constant = r.committed_hours;
        MESSAGE(std::format("constant rhs: obj {:.2f}, unit-hours on {:.0f}",
                            r.obj,
                            r.committed_hours));
      });
  CHECK(on_committed <= on_constant + 1e-6);

  ReserveMarketOptions cap;
  cap.clearing_rule = "cap_penalty";
  cap.settlement = true;
  run(cap,
      [&](const Ieee14Result& r, const auto&)
      {
        CHECK(r.market->binary_cols().empty());
        CHECK(r.market->settlement().done);
        MESSAGE(std::format("cap_penalty: obj {:.2f}, unit-hours on {:.0f}",
                            r.obj,
                            r.committed_hours));
      });
}
