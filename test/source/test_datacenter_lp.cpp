// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Tests for the DataCenter element (datacenter.hpp, datacenter_lp.cpp):
// one bus, 24 one-hour blocks, analytic answers.
//   * curtailment exactly when LMP > tokens_per_mwh × token price;
//   * the token-market cap (tranche quantity) binding;
//   * firm share, curtailment budget and facility envelope;
//   * vintage retirement of a GPU cohort (Demand.lifetime);
//   * datacenter_priority: below_public never curtails public demand
//     while the data center is served, economic does;
//   * spatial shift between two sites, in both build orders;
//   * validation: the unbounded-site error and the realism warnings.

#include <cmath>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/datacenter_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::size_t kHours = 24;

/// One stage of 24 one-hour blocks.
[[nodiscard]] Simulation day_sim()
{
  Simulation sim;
  for (std::size_t h = 0; h < kHours; ++h) {
    sim.block_array.push_back({
        .uid = Uid {static_cast<int>(h + 1)},
        .duration = 1.0,
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = kHours,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {1},
      },
  };
  return sim;
}

/// Public load 50 MW in hours 1-12 and 150 MW in hours 13-24; a 100 MW
/// unit at 10 $/MWh and an unlimited one at 100 $/MWh, so the LMP is
/// 10 $/MWh in the first half (while the data center adds ≤ 50 MW) and
/// 100 $/MWh in the second half.
[[nodiscard]] System day_system(std::vector<DataCenter> dcs)
{
  std::vector<double> pub(kHours, 50.0);
  std::fill(pub.begin() + kHours / 2, pub.end(), 150.0);
  System sys {
      .name = "datacenter_day",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "pub",
                  .bus = Uid {1},
                  .lmax = std::vector<std::vector<double>> {pub},
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "cheap",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "peaker",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 1000.0,
              },
          },
  };
  sys.datacenter_array = std::move(dcs);
  return sys;
}

/// A site with one fixed 20 MW cohort and one token tranche.
[[nodiscard]] DataCenter simple_dc(double eta,
                                   double price,
                                   OptTRealFieldSched quantity = {})
{
  return DataCenter {
      .uid = Uid {1},
      .name = "dc",
      .bus = Uid {1},
      .cohort_array =
          {
              {
                  .uid = Uid {1},
                  .name = "h100",
                  .tokens_per_mwh = eta,
                  .capacity = 20.0,
              },
          },
      .token_tranches =
          {
              {
                  .price = price,
                  .quantity = std::move(quantity),
              },
          },
  };
}

[[nodiscard]] System expanded(System sys)
{
  sys.expand_datacenters();
  return sys;
}

struct DcRun
{
  PlanningOptions popts;
  Simulation sim;
  PlanningOptionsLP options;
  SimulationLP simulation;
  System system;
  SystemLP system_lp;
  std::vector<double> sol;
  std::vector<double> dual;
  double obj {0.0};

  DcRun(PlanningOptions ppopts, System psystem, Simulation psim = day_sim())
      : popts(std::move(ppopts))
      , sim(std::move(psim))
      , options(popts)
      , simulation(sim, options)
      , system(expanded(std::move(psystem)))
      , system_lp(system, simulation)
  {
    auto&& li = system_lp.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    const auto cs = li.get_col_sol();
    sol.assign(cs.begin(), cs.end());
    const auto rd = li.get_row_dual();
    dual.assign(rd.begin(), rd.end());
    obj = li.get_obj_value();
  }

  [[nodiscard]] const DemandLP& demand(std::string_view name) const
  {
    for (const auto& d : system_lp.elements<DemandLP>()) {
      if (d.demand().name == name) {
        return d;
      }
    }
    FAIL("no demand " << name);
    return system_lp.elements<DemandLP>().front();
  }

  [[nodiscard]] const DataCenterLP& dc(std::string_view name) const
  {
    for (const auto& d : system_lp.elements<DataCenterLP>()) {
      if (d.datacenter().name == name) {
        return d;
      }
    }
    FAIL("no datacenter " << name);
    return system_lp.elements<DataCenterLP>().front();
  }

  /// Served load [MW] of demand @p name per block of stage @p s.
  [[nodiscard]] std::vector<double> load(std::string_view name,
                                         std::size_t s = 0) const
  {
    const auto& scenario = system_lp.scene().scenarios()[0];
    const auto& stage = system_lp.phase().stages()[s];
    const auto& cols = demand(name).lookup_load_cols(scenario, stage);
    std::vector<double> out;
    for (const auto& block : stage.blocks()) {
      const auto it = cols.find(block.uid());
      out.push_back(it == cols.end() ? 0.0 : sol[it->second]);
    }
    return out;
  }

  [[nodiscard]] double col(std::optional<ColIndex> c) const
  {
    REQUIRE(c.has_value());
    return sol[c.value_or(ColIndex {0})];
  }

  [[nodiscard]] double token(std::string_view name, std::size_t j) const
  {
    const auto& scenario = system_lp.scene().scenarios()[0];
    const auto& stage = system_lp.phase().stages()[0];
    return col(dc(name).token_col_at(scenario, stage, j));
  }
};

[[nodiscard]] PlanningOptions dc_options(std::string_view priority = "economic")
{
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.datacenter_priority = Name {priority};
  return popts;
}

[[nodiscard]] double sum(const std::vector<double>& v)
{
  return std::accumulate(v.begin(), v.end(), 0.0);
}

[[nodiscard]] bool has_message(const std::vector<std::string>& msgs,
                               std::string_view a,
                               std::string_view b = {})
{
  return std::ranges::any_of(msgs,
                             [&](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

}  // namespace

TEST_CASE("DataCenter - curtails exactly when LMP > eta x price")  // NOLINT
{
  SUBCASE("token value 50 $/MWh: runs at LMP 10, curtails at LMP 100")
  {
    const DcRun r(dc_options(), day_system({simple_dc(1.0, 50.0)}));
    const auto p = r.load("dc_h100");
    REQUIRE(p.size() == kHours);
    for (std::size_t h = 0; h < kHours; ++h) {
      CHECK(p[h] == doctest::Approx(h < kHours / 2 ? 20.0 : 0.0));
    }
    // 240 MWh × 1 Gtok/MWh over 24 h = 10 Gtok/h.
    CHECK(r.token("dc", 0) == doctest::Approx(10.0));
    // Generation 12×(70×10) + 12×(100×10 + 50×100), minus the token
    // revenue 50 $/Gtok × 240 Gtok.
    CHECK(r.obj == doctest::Approx(8400.0 + 72000.0 - 12000.0));
    // The token balance dual is the marginal tranche price × T.
    const auto& scenario = r.system_lp.scene().scenarios()[0];
    const auto& stage = r.system_lp.phase().stages()[0];
    const auto row = r.dc("dc").token_balance_row_at(scenario, stage);
    REQUIRE(row.has_value());
    CHECK(std::abs(r.dual[row.value_or(RowIndex {0})])
          == doctest::Approx(50.0 * 24.0));
  }

  SUBCASE("token value 150 $/MWh: runs in every block")
  {
    const DcRun r(dc_options(), day_system({simple_dc(3.0, 50.0)}));
    const auto p = r.load("dc_h100");
    for (const double v : p) {
      CHECK(v == doctest::Approx(20.0));
    }
    CHECK(r.token("dc", 0) == doctest::Approx(60.0));
    CHECK(r.obj == doctest::Approx(8400.0 + 96000.0 - 72000.0));
  }

  SUBCASE("token value 5 $/MWh, below every LMP: never runs")
  {
    const DcRun r(dc_options(), day_system({simple_dc(1.0, 5.0)}));
    CHECK(sum(r.load("dc_h100")) == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(6000.0 + 72000.0));
  }
}

TEST_CASE("DataCenter - token market cap binds")  // NOLINT
{
  // Tranche 1: 50 $/Gtok up to 5 Gtok/h (120 Gtok/day); tranche 2:
  // 5 $/Gtok, worth less than the cheapest energy (10 $/MWh at η = 1).
  auto dc = simple_dc(1.0, 50.0, 5.0);
  dc.token_tranches.push_back({.price = 5.0, .quantity = 1000.0});
  const DcRun r(dc_options(), day_system({std::move(dc)}));
  const auto p = r.load("dc_h100");
  CHECK(sum(p) == doctest::Approx(120.0));
  for (std::size_t h = kHours / 2; h < kHours; ++h) {
    CHECK(p[h] == doctest::Approx(0.0));
  }
  CHECK(r.token("dc", 0) == doctest::Approx(5.0));
  CHECK(r.token("dc", 1) == doctest::Approx(0.0));
  CHECK(r.obj
        == doctest::Approx(6000.0 + 1200.0 + 72000.0 - (50.0 * 5.0 * 24.0)));
}

TEST_CASE("DataCenter - firm share, budget and facility")  // NOLINT
{
  SUBCASE("firm share 0.75 keeps 15 MW in the expensive hours")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.firm_share = 0.75;
    const DcRun r(dc_options(), day_system({std::move(dc)}));
    const auto p = r.load("dc_h100");
    for (std::size_t h = kHours / 2; h < kHours; ++h) {
      CHECK(p[h] == doctest::Approx(15.0));
    }
    CHECK(sum(p) == doctest::Approx(240.0 + 180.0));
  }

  SUBCASE("curtailment budget 10 % of the stage energy")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.curtail_budget = 0.1;
    dc.flex_window = Name {"stage"};
    const DcRun r(dc_options(), day_system({std::move(dc)}));
    // At least 90 % of 20 MW × 24 h = 432 MWh, no more (each extra MWh
    // in the expensive half loses 100 − 50 $).
    CHECK(sum(r.load("dc_h100")) == doctest::Approx(432.0));
  }

  SUBCASE("daily window: one day = the whole stage here")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.curtail_budget = 0.1;
    const DcRun r(dc_options(), day_system({std::move(dc)}));
    CHECK(sum(r.load("dc_h100")) == doctest::Approx(432.0));
  }

  SUBCASE("facility envelope 15 MW caps the 20 MW cohort")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.capacity = 15.0;
    const DcRun r(dc_options(), day_system({std::move(dc)}));
    const auto p = r.load("dc_h100");
    for (std::size_t h = 0; h < kHours / 2; ++h) {
      CHECK(p[h] == doctest::Approx(15.0));
    }
    CHECK(sum(p) == doctest::Approx(180.0));
  }
}

TEST_CASE("DataCenter - priority against public demand")  // NOLINT
{
  // One 1-h block: a 100 MW unit at 10 $/MWh, public load 100 MW
  // (fail cost 1000 $/MWh) and a 50 MW cohort worth 10 × 500 =
  // 5000 $/MWh of tokens.
  Simulation sim;
  sim.block_array = {{.uid = Uid {1}, .duration = 1.0}};
  sim.stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}};
  sim.scenario_array = {{.uid = Uid {1}}};
  const auto make_system = [](OptReal firm)
  {
    System sys {
        .name = "priority",
        .bus_array = {{.uid = Uid {1}, .name = "b1"}},
        .demand_array =
            {
                {
                    .uid = Uid {1},
                    .name = "pub",
                    .bus = Uid {1},
                    .lmax = 100.0,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g",
                    .bus = Uid {1},
                    .gcost = 10.0,
                    .capacity = 100.0,
                },
            },
    };
    auto dc = simple_dc(10.0, 500.0, 1.0e4);
    dc.cohort_array.front().capacity = 50.0;
    dc.firm_share = firm;
    sys.datacenter_array = {std::move(dc)};
    return sys;
  };

  SUBCASE("economic: the data center outbids public load")
  {
    const DcRun r(dc_options("economic"), make_system({}), sim);
    CHECK(r.load("dc_h100")[0] == doctest::Approx(50.0));
    CHECK(r.load("pub")[0] == doctest::Approx(50.0));
  }

  SUBCASE("below_public (default): public load is served first")
  {
    const DcRun r(dc_options("below_public"), make_system({}), sim);
    CHECK(r.load("dc_h100")[0] == doctest::Approx(0.0));
    CHECK(r.load("pub")[0] == doctest::Approx(100.0));
  }

  SUBCASE("below_public: the firm share yields too")
  {
    const DcRun r(dc_options("below_public"), make_system(1.0), sim);
    CHECK(r.load("dc_h100")[0] == doctest::Approx(0.0));
    CHECK(r.load("pub")[0] == doctest::Approx(100.0));
    const auto& scenario = r.system_lp.scene().scenarios()[0];
    const auto& stage = r.system_lp.phase().stages()[0];
    const auto& slacks = r.dc("dc").firm_slack_cols(0);
    const auto& cell = slacks.at({scenario.uid(), stage.uid()});
    CHECK(r.sol[cell.at(stage.blocks()[0].uid())] == doctest::Approx(50.0));
    // Two terms (tokens, firm share) share α·c_fail = 900 $/MWh:
    // 100 MW × 10 $/MWh + 50 MW × 450 $/MWh of firm-share slack.
    CHECK(r.obj == doctest::Approx(1000.0 + 22500.0));
  }

  SUBCASE("economic: the firm share is hard")
  {
    const DcRun r(dc_options("economic"), make_system(1.0), sim);
    CHECK(r.load("dc_h100")[0] == doctest::Approx(50.0));
    CHECK(r.load("pub")[0] == doctest::Approx(50.0));
  }
}

TEST_CASE("DataCenter - GPU cohort retires after its lifetime")  // NOLINT
{
  // Three one-year stages, free energy, a token market of at most
  // 1 Gtok/h at 1 $/Gtok (8760 $/yr for 1 MW at η = 1).  Annuity
  // 1000 $/MW-yr in years 1-2 and 5000 in year 3.
  constexpr std::string_view planning_json = R"({
    "options": {"model_options": {"scale_objective": 1, "use_single_bus": true,
                                  "datacenter_priority": "economic"}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 8760}, {"uid": 2, "duration": 8760},
                      {"uid": 3, "duration": 8760}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1},
                      {"uid": 3, "first_block": 2, "count_block": 1}],
      "scenario_array": [{"uid": 1}],
      "annual_discount_rate": 0
    }
  })";
  constexpr std::string_view system_json = R"({
    "name": "dc_vintages",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [{"uid": 1, "name": "g", "bus": "b1",
                         "capacity": 100, "gcost": 0}],
    "datacenter_array": [{
      "uid": 1, "name": "dc", "bus": "b1",
      "cohort_array": [{"uid": 1, "name": "gpu", "tokens_per_mwh": 1,
                        "capacity": 0, "expcap": 1, "expmod": 10,
                        "capmax": 10, "annual_capcost": [1000, 1000, 5000]}],
      "token_tranches": [{"price": 1, "quantity": 1}]
    }]
  })";
  const auto make = [&](OptReal life)
  {
    auto planning = gtopt::test_json::planning_from_json_strict(planning_json);
    planning.system = gtopt::test_json::system_from_json_strict(system_json);
    planning.system.datacenter_array.front().cohort_array.front().lifetime =
        life;
    return planning;
  };
  const auto capainst = [](const DcRun& r, std::size_t s)
  {
    const auto& stage = r.system_lp.phase().stages()[s];
    return r.col(r.demand("dc_gpu").capacity_col_at(stage));
  };

  SUBCASE("lifetime 2: the year-1 vintage retires, a new one replaces it")
  {
    // Cheapest: a year-1 vintage (years 1-2) and a year-2 vintage
    // (years 2-3) at 1000 $/MW-yr each, 4000 $ of annuities, rather
    // than a year-3 rebuild at 5000 $/MW-yr.
    auto planning = make(2.0);
    const DcRun r(
        planning.options, std::move(planning.system), planning.simulation);
    CHECK(capainst(r, 0) == doctest::Approx(1.0));
    CHECK(capainst(r, 1) == doctest::Approx(2.0));
    CHECK(capainst(r, 2) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(4000.0 - (3.0 * 8760.0)));
  }

  SUBCASE("lifetime 1: a new vintage every year")
  {
    auto planning = make(1.0);
    const DcRun r(
        planning.options, std::move(planning.system), planning.simulation);
    CHECK(capainst(r, 2) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(7000.0 - (3.0 * 8760.0)));
  }

  SUBCASE("no lifetime: the year-1 vintage serves all three years")
  {
    auto planning = make({});
    const DcRun r(
        planning.options, std::move(planning.system), planning.simulation);
    CHECK(capainst(r, 2) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(3000.0 - (3.0 * 8760.0)));
  }
}

TEST_CASE("DataCenter - spatial shift to another site")  // NOLINT
{
  // Site A sells tokens (50 $/Gtok) but has no GPUs; site B has a 20 MW
  // cohort and no market.  A shift A → B at 5 $/Gtok lets B serve A's
  // market at a net 45 $/MWh: B runs in the cheap half only.
  const auto make_sites = [](bool b_first)
  {
    DataCenter a {
        .uid = Uid {1},
        .name = "a",
        .bus = Uid {1},
        .cohort_array =
            {
                {
                    .uid = Uid {1},
                    .name = "gpu",
                    .tokens_per_mwh = 1.0,
                    .capacity = 0.0,
                },
            },
        .token_tranches = {{.price = 50.0, .quantity = 1000.0}},
        .shift_array = {{.datacenter = Name {"b"}, .cost = 5.0}},
    };
    DataCenter b {
        .uid = Uid {2},
        .name = "b",
        .bus = Uid {1},
        .cohort_array =
            {
                {
                    .uid = Uid {1},
                    .name = "gpu",
                    .tokens_per_mwh = 1.0,
                    .capacity = 20.0,
                },
            },
    };
    return b_first ? std::vector<DataCenter> {std::move(b), std::move(a)}
                   : std::vector<DataCenter> {std::move(a), std::move(b)};
  };
  for (const bool b_first : {false, true}) {
    CAPTURE(b_first);
    const DcRun r(dc_options(), day_system(make_sites(b_first)));
    CHECK(sum(r.load("b_gpu")) == doctest::Approx(240.0));
    CHECK(r.token("a", 0) == doctest::Approx(10.0));
    const auto& scenario = r.system_lp.scene().scenarios()[0];
    const auto& stage = r.system_lp.phase().stages()[0];
    CHECK(r.col(r.dc("a").shift_col_at(scenario, stage, 0))
          == doctest::Approx(10.0));
    CHECK(r.obj == doctest::Approx(8400.0 + 72000.0 - ((50.0 - 5.0) * 240.0)));
  }
}

TEST_CASE("DataCenter - expansion into cohort demands")  // NOLINT
{
  auto sys = day_system({simple_dc(1.0, 50.0)});
  sys.datacenter_array.front().cohort_array.front().lifetime = 5.0;
  sys.expand_datacenters();
  REQUIRE(sys.demand_array.size() == 2);
  const auto& d = sys.demand_array.back();
  CHECK(d.name == "dc_h100");
  CHECK(d.type.value_or("") == "datacenter");
  CHECK(d.sink_price.has_value());
  CHECK(d.lifetime.value_or(0.0) == doctest::Approx(5.0));
  sys.expand_datacenters();  // idempotent
  CHECK(sys.demand_array.size() == 2);
}

TEST_CASE("DataCenter - JSON round trip")  // NOLINT
{
  const auto sys = gtopt::test_json::system_from_json_strict(R"({
    "name": "j",
    "datacenter_array": [{
      "uid": 1, "name": "dc", "bus": "b1", "capmax": 300, "lifetime": 20,
      "cohort_array": [{"uid": 1, "name": "b200", "tokens_per_mwh": 10,
                        "expcap": 1, "expmod": 300, "economic_life": 5,
                        "overnight_capcost": 2.29e7, "lifetime": 5}],
      "token_tranches": [{"price": 400, "quantity": 1500}, {"price": 150}],
      "firm_share": 0.75, "curtail_budget": 0.01, "flex_window": "day",
      "shift_array": [{"datacenter": "dc2", "cost": 3, "quantity": 10}]
    }]
  })");
  REQUIRE(sys.datacenter_array.size() == 1);
  const auto& dc = sys.datacenter_array.front();
  CHECK(dc.name == "dc");
  REQUIRE(dc.cohort_array.size() == 1);
  CHECK(dc.cohort_array.front().tokens_per_mwh.value_or(0.0)
        == doctest::Approx(10.0));
  CHECK(dc.cohort_array.front().lifetime.value_or(0.0) == doctest::Approx(5.0));
  CHECK(dc.token_tranches.size() == 2);
  CHECK_FALSE(dc.token_tranches[1].quantity.has_value());
  CHECK(dc.firm_share.value_or(0.0) == doctest::Approx(0.75));
  CHECK(dc.flex_window.value_or("") == "day");
  REQUIRE(dc.shift_array.size() == 1);
  CHECK(std::get<Name>(dc.shift_array.front().datacenter) == "dc2");
}

TEST_CASE("DataCenter - keys survive the input canonicaliser")  // NOLINT
{
  // The standalone reader rewrites alias keys (naming_dialects.json)
  // before daw::json parses: no DataCenter key may be an alias of
  // another class (``tmax`` would become ``tmax_ab``).
  const auto planning = parse_planning_json(R"({
    "system": {
      "name": "c",
      "datacenter_array": [{
        "uid": 1, "name": "dc", "bus": "b1",
        "cohort_array": [{"uid": 1, "name": "gpu", "tokens_per_mwh": 2,
                          "capacity": 10}],
        "token_tranches": [{"price": 30, "quantity": 100}],
        "shift_array": [{"datacenter": "dc2", "cost": 3, "quantity": 10}]
      }]
    }
  })");
  REQUIRE(planning.system.datacenter_array.size() == 1);
  const auto& dc = planning.system.datacenter_array.front();
  REQUIRE(dc.token_tranches.size() == 1);
  CHECK(dc.token_tranches.front().quantity.has_value());
  REQUIRE(dc.shift_array.size() == 1);
  CHECK(dc.shift_array.front().quantity.has_value());
}

TEST_CASE("DataCenter - validation")  // NOLINT
{
  const auto make = [](DataCenter dc)
  {
    Planning planning;
    planning.options = dc_options();
    planning.simulation = day_sim();
    planning.system = day_system({std::move(dc)});
    return planning;
  };
  const auto expandable_dc = []
  {
    auto dc = simple_dc(1.0, 50.0);
    auto& c = dc.cohort_array.front();
    c.capacity = OptTRealFieldSched {};
    c.expcap = 1.0;
    c.expmod = 1000.0;
    return dc;
  };

  SUBCASE("no token cap and no capmax: unbounded error")
  {
    auto planning = make(expandable_dc());
    const auto r = validate_planning(planning);
    CHECK(has_message(r.errors, "DataCenter 'dc'", "unbounded"));
  }

  SUBCASE("a token cap bounds it")
  {
    auto dc = expandable_dc();
    dc.token_tranches.front().quantity = 100.0;
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK_FALSE(has_message(r.errors, "unbounded"));
  }

  SUBCASE("a cohort capmax bounds it")
  {
    auto dc = expandable_dc();
    dc.cohort_array.front().capmax = 100.0;
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK_FALSE(has_message(r.errors, "unbounded"));
  }

  SUBCASE("a facility capmax bounds it")
  {
    auto dc = expandable_dc();
    dc.capmax = 100.0;
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK_FALSE(has_message(r.errors, "unbounded"));
  }

  SUBCASE("realism warnings on flex share and curtailment budget")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.firm_share = 0.3;
    dc.curtail_budget = 0.2;
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK(has_message(r.warnings, "flexible share"));
    CHECK(has_message(r.warnings, "curtail_budget"));
    CHECK_FALSE(has_message(r.errors, "DataCenter"));
  }

  SUBCASE("plausible values raise no warning")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.firm_share = 0.75;
    dc.curtail_budget = 0.01;
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK_FALSE(has_message(r.warnings, "flexible share"));
    CHECK_FALSE(has_message(r.warnings, "curtail_budget"));
  }

  SUBCASE("range errors, missing yield, bad references")
  {
    auto dc = simple_dc(1.0, 50.0);
    dc.firm_share = 1.5;
    dc.flex_window = Name {"week"};
    dc.cohort_array.front().tokens_per_mwh = OptReal {};
    dc.shift_array = {{.datacenter = Name {"nowhere"}}};
    auto planning = make(std::move(dc));
    const auto r = validate_planning(planning);
    CHECK(has_message(r.errors, "firm_share"));
    CHECK(has_message(r.errors, "flex_window"));
    CHECK(has_message(r.errors, "tokens_per_mwh"));
    CHECK(has_message(r.errors, "shift target"));
  }

  SUBCASE("economic priority above the public fail cost warns")
  {
    auto planning = make(simple_dc(10.0, 500.0, 100.0));
    const auto r = validate_planning(planning);
    CHECK(has_message(r.warnings, "datacenter_priority = economic"));
  }

  SUBCASE("unknown priority name is an error")
  {
    auto planning = make(simple_dc(1.0, 50.0));
    planning.options.model_options.datacenter_priority = Name {"vip"};
    const auto r = validate_planning(planning);
    CHECK(has_message(r.errors, "datacenter_priority"));
  }
}
