// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_production_factor_mode.cpp
 * @brief     `model_options.production_factor_mode`: fixed / iterative /
 *            taylor on a one-reservoir case, the curve helpers, the Taylor
 *            plane coefficients and the head value it gives stored water
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/hydro_factor_gap.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_sanity_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// pf(V) = 1 + 10·V [MW/(m³/s)], V in hm³.  A steep curve on a tiny
/// reservoir so the head term is visible in a one-block LP.
auto pfm_curve() -> std::vector<ProductionFactorSegment>
{
  return {
      {.volume = 0.0, .slope = 10.0, .constant = 1.0},
  };
}

/// One reservoir (eini 0.1 hm³, emax 1000), a built-in turbine with
/// production_factor 1.0 and the curve above, hydro + thermal (100 $/MWh)
/// against a 100 MW demand: the reservoir empties, thermal is marginal,
/// stored water has value.
struct PfmCase
{
  Simulation simulation;
  System system;
};

PfmCase make_pfm_case()
{
  PfmCase c;
  c.simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  c.system = {
      .name = "PfModeCase",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 100.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_gen",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 200.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 200.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_up",
              },
              {
                  .uid = Uid {2},
                  .name = "j_down",
                  .drain = true,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = 1000.0,
                  .emin = 0.0,
                  .emax = 1000.0,
                  .eini = 0.1,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur1",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .generator = Uid {1},
                  .production_factor = 1.0,
                  .main_reservoir = Uid {1},
              },
          },
      .reservoir_production_factor_array =
          {
              {
                  .uid = Uid {1},
                  .name = "pf1",
                  .turbine = Uid {1},
                  .reservoir = Uid {1},
                  .mean_production_factor = 1.5,
                  .segments = pfm_curve(),
              },
          },
  };
  return c;
}

PlanningOptionsLP pfm_options(std::optional<std::string> mode)
{
  PlanningOptions po;
  po.model_options.scale_objective = 1.0;
  po.model_options.production_factor_mode = std::move(mode);
  return PlanningOptionsLP {po};
}

const auto pfm_suid = make_uid<Scenario>(0);
const auto pfm_tuid = make_uid<Stage>(1);

}  // namespace

TEST_CASE("production_factor_slope and max_production_factor")  // NOLINT
{
  const std::vector<ProductionFactorSegment> segs = {
      {.volume = 0.0, .slope = 0.01, .constant = 1.0},
      {.volume = 100.0, .slope = 0.002, .constant = 2.0},
      {.volume = 300.0, .slope = 0.0, .constant = 2.4},
  };
  SUBCASE("active segment slope")
  {
    CHECK(production_factor_slope(segs, 50.0) == doctest::Approx(0.01));
    CHECK(production_factor_slope(segs, 200.0) == doctest::Approx(0.002));
    CHECK(production_factor_slope(segs, 400.0) == doctest::Approx(0.0));
  }
  SUBCASE("kink: the smaller slope (conservative super-gradient)")
  {
    CHECK(production_factor_slope(segs, 100.0) == doctest::Approx(0.002));
  }
  SUBCASE("clamped region and empty curve are flat")
  {
    const std::vector<ProductionFactorSegment> neg = {
        {.volume = 100.0, .slope = 0.01, .constant = 0.5},
    };
    CHECK(evaluate_production_factor(neg, 0.0) == doctest::Approx(0.0));
    CHECK(production_factor_slope(neg, 0.0) == doctest::Approx(0.0));
    CHECK(production_factor_slope(neg, 100.0) == doctest::Approx(0.01));
    CHECK(production_factor_slope({}, 10.0) == doctest::Approx(0.0));
  }
  SUBCASE("max over an interval: end point or kink")
  {
    CHECK(max_production_factor(segs, 0.0, 50.0) == doctest::Approx(1.5));
    CHECK(max_production_factor(segs, 0.0, 1000.0) == doctest::Approx(2.4));
    // concave with a decreasing tail: the max is the kink at 200
    const std::vector<ProductionFactorSegment> peak = {
        {.volume = 0.0, .slope = 0.01, .constant = 1.0},
        {.volume = 200.0, .slope = -0.01, .constant = 3.0},
    };
    CHECK(max_production_factor(peak, 0.0, 400.0) == doctest::Approx(3.0));
  }
}

TEST_CASE("ProductionFactorMode names, default and JSON")  // NOLINT
{
  CHECK(enum_from_name<ProductionFactorMode>("fixed")
        == ProductionFactorMode::fixed);
  CHECK(enum_from_name<ProductionFactorMode>("iterative")
        == ProductionFactorMode::iterative);
  CHECK(enum_from_name<ProductionFactorMode>("taylor")
        == ProductionFactorMode::taylor);
  CHECK(enum_from_name<ProductionFactorMode>("stage_start")
        == ProductionFactorMode::stage_start);
  CHECK_FALSE(enum_from_name<ProductionFactorMode>("tailor").has_value());

  CHECK(pfm_options({}).production_factor_mode()
        == ProductionFactorMode::iterative);
  CHECK(pfm_options("taylor").production_factor_mode()
        == ProductionFactorMode::taylor);
  CHECK(pfm_options("bogus").production_factor_mode()
        == ProductionFactorMode::iterative);

  const auto mo = daw::json::from_json<ModelOptions>(
      R"({"production_factor_mode": "taylor"})");
  CHECK(mo.production_factor_mode.value_or("") == "taylor");
  const auto back = daw::json::from_json<ModelOptions>(daw::json::to_json(mo));
  CHECK(back.production_factor_mode == mo.production_factor_mode);

  ModelOptions base;
  base.merge(mo);
  CHECK(base.production_factor_mode.value_or("") == "taylor");
}

TEST_CASE("production_factor_mode fixed vs iterative vs taylor")  // NOLINT
{
  const auto c = make_pfm_case();

  SUBCASE("fixed: update_lp leaves the turbine production_factor")
  {
    const auto opts = pfm_options("fixed");
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    auto& pf = sys.elements<ReservoirProductionFactorLP>().front();
    CHECK(pf.update_lp(sys, sim.scenarios().front(), sim.stages().front())
          == 0);
    for (const auto& [b, ci] : pf.coeff_indices_at(pfm_suid, pfm_tuid)) {
      CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(-1.0));
      CHECK_FALSE(ci.cap_row.has_value());
    }
  }

  SUBCASE("iterative: coefficient = -pf(V0), no volume term")
  {
    const auto opts = pfm_options({});
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    CHECK(sys.update_lp() > 0);
    const auto& rsv = sys.elements<ReservoirLP>().front();
    const auto efin_col =
        rsv.efin_col_at(sim.scenarios().front(), sim.stages().front());
    for (const auto& [b, ci] :
         sys.elements<ReservoirProductionFactorLP>().front().coeff_indices_at(
             pfm_suid, pfm_tuid))
    {
      // the reservoir empties: V0 = (0.1 + 0) / 2 = 0.05 → pf = 1.5
      CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(-1.5));
      CHECK(li.get_coeff(ci.row, efin_col) == doctest::Approx(0.0));
    }
  }

  SUBCASE("stage_start: coefficient = -pf(vini), whatever the end volume")
  {
    const auto opts = pfm_options("stage_start");
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    CHECK(sys.update_lp() > 0);
    for (const auto& [b, ci] :
         sys.elements<ReservoirProductionFactorLP>().front().coeff_indices_at(
             pfm_suid, pfm_tuid))
    {
      // vini = 0.1 → pf = 1 + 10·0.1 = 2 (iterative gives 1.5)
      CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(-2.0));
      CHECK_FALSE(ci.cap_row.has_value());
    }
  }

  SUBCASE("taylor: plane coefficients, tangent identity, guard row")
  {
    const auto opts = pfm_options("taylor");
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();

    auto& pf = sys.elements<ReservoirProductionFactorLP>().front();
    const auto& bmap0 = pf.coeff_indices_at(pfm_suid, pfm_tuid);
    REQUIRE(bmap0.size() == 1);
    const auto ci0 = bmap0.begin()->second;
    REQUIRE(ci0.cap_row.has_value());
    // `≤` conversion row; guard gen ≤ pf_cap·q with pf_cap = pf(emax)
    CHECK(li.get_row_low()[ci0.row] <= -1e20);
    CHECK(li.get_coeff(ci0.cap_row.value_or(ci0.row), ci0.col)
          == doctest::Approx(-(1.0 + (10.0 * 1000.0))));

    REQUIRE(li.resolve().has_value());
    const double q0 = li.get_col_sol()[ci0.col];
    REQUIRE(q0 > 1.0);
    CHECK(sys.update_lp() > 0);

    const auto& rsv = sys.elements<ReservoirLP>().front();
    const auto eini_col =
        rsv.eini_col_at(sim.scenarios().front(), sim.stages().front());
    const auto efin_col =
        rsv.efin_col_at(sim.scenarios().front(), sim.stages().front());
    const double v0 = 0.05;
    const double pf0 = evaluate_production_factor(pfm_curve(), v0);
    const double s0 = production_factor_slope(pfm_curve(), v0);
    const auto& ci = pf.coeff_indices_at(pfm_suid, pfm_tuid).begin()->second;
    CHECK(ci.flow0 == doctest::Approx(q0));
    CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(-pf0));
    CHECK(li.get_coeff(ci.row, eini_col) == doctest::Approx(-0.5 * s0 * q0));
    CHECK(li.get_coeff(ci.row, efin_col) == doctest::Approx(-0.5 * s0 * q0));
    CHECK(li.get_row_upp()[ci.row] == doctest::Approx(-s0 * q0 * v0));

    // Tangent identity: the plane's bound on gen at (V0, q0) is
    // pf(V0)·q0, and its V-derivative is pf'(V0)·q0.
    const auto plane = [&](double v, double q)
    {
      return -(li.get_coeff(ci.row, ci.col) * q)
          - (li.get_coeff(ci.row, eini_col) * v)
          - (li.get_coeff(ci.row, efin_col) * v) + li.get_row_upp()[ci.row];
    };
    CHECK(plane(v0, q0) == doctest::Approx(pf0 * q0));
    CHECK((plane(v0 + 0.01, q0) - plane(v0, q0)) / 0.01
          == doctest::Approx(s0 * q0));
    // exact for the bilinear pf(V)·q along both axes through (V0, q0)
    CHECK(plane(v0, 2.0 * q0) == doctest::Approx(pf0 * 2.0 * q0));
    CHECK(
        plane(0.08, q0)
        == doctest::Approx(evaluate_production_factor(pfm_curve(), 0.08) * q0));

    REQUIRE(li.resolve().has_value());
  }
}

TEST_CASE(
    "production_factor_mode taylor: head value of stored water")  // NOLINT
{
  // Objective sensitivity to the initial volume (one more δ of eini).
  // iterative: the extra water is worth pf(V0) per m³/s only.
  // taylor: also the head term ½·pf'(V0)·q0 per hm³ (eini carries half
  // of V = (eini + efin)/2), so the cost falls by more:
  //   Δobj_taylor / Δobj_iterative = 1 + ½·pf'·q0·fcr / pf(V0)
  // with fcr = 0.0036 hm³ per (m³/s · h).
  const auto c = make_pfm_case();
  const double delta = 0.01;

  const auto sensitivity = [&](const char* mode, double& q0_out)
  {
    const auto opts = pfm_options(mode);
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    REQUIRE(sys.update_lp() > 0);
    REQUIRE(li.resolve().has_value());
    const auto& ci = sys.elements<ReservoirProductionFactorLP>()
                         .front()
                         .coeff_indices_at(pfm_suid, pfm_tuid)
                         .begin()
                         ->second;
    q0_out = ci.flow0;
    const double obj0 = li.get_obj_value();
    const auto eini_col = sys.elements<ReservoirLP>().front().eini_col_at(
        sim.scenarios().front(), sim.stages().front());
    li.set_col_low(eini_col, 0.1 + delta);
    li.set_col_upp(eini_col, 0.1 + delta);
    REQUIRE(li.resolve().has_value());
    return li.get_obj_value() - obj0;
  };

  double q0_iter = 0.0;
  double q0_tay = 0.0;
  const double d_iter = sensitivity("iterative", q0_iter);
  const double d_tay = sensitivity("taylor", q0_tay);
  REQUIRE(d_iter < 0.0);
  CHECK(d_tay < d_iter);  // positive marginal head value
  const double pf0 = evaluate_production_factor(pfm_curve(), 0.05);
  CHECK(d_tay / d_iter
        == doctest::Approx(1.0 + (0.5 * 10.0 * q0_tay * 0.0036 / pf0))
               .epsilon(1e-4));
}

TEST_CASE("HydroFactorGap: sums, equality rows and report")  // NOLINT
{
  HydroFactorGap gap;
  CHECK(gap.relative() == doctest::Approx(0.0));
  gap.add(110.0, 100.0, 2.0, /*equality=*/true);  // 20 MWh without water
  gap.add(90.0, 100.0, 1.0, /*equality=*/true);  // 10 MWh short of the curve
  gap.add(
      50.0, 80.0, 1.0, /*equality=*/false);  // `≤` row: wasted water, no error
  CHECK(gap.over == doctest::Approx(20.0));
  CHECK(gap.under == doctest::Approx(10.0));
  CHECK(gap.energy == doctest::Approx(360.0));
  CHECK(gap.relative() == doctest::Approx(30.0 / 360.0));

  CHECK(summarize_hydro_factor_gaps({}, 0.01, 5).message.empty());

  const HydroFactorGapMap gaps {
      {
          {Uid {1}, Uid {1}, "ReservoirProductionFactor", "small"},
          {.over = 1.0, .under = 0.0, .energy = 100.0},
      },
      {
          {Uid {1}, Uid {1}, "ReservoirProductionFactor", "big"},
          {.over = 4.0, .under = 0.0, .energy = 100.0},
      },
      {
          {Uid {1}, Uid {2}, "ReservoirProductionFactor", "big"},
          {.over = 0.0, .under = 5.0, .energy = 100.0},
      },
  };
  const auto low = summarize_hydro_factor_gaps(gaps, 0.5, 5);
  CHECK_FALSE(low.exceeds);
  CHECK(low.message.contains("3.33 %"));
  CHECK_FALSE(low.message.contains("'big'"));

  const auto high = summarize_hydro_factor_gaps(gaps, 0.01, 1);
  CHECK(high.exceeds);
  CHECK(high.total.over == doctest::Approx(5.0));
  CHECK(high.total.under == doctest::Approx(5.0));
  CHECK(high.message.contains("'big' +4.0/-5.0 MWh"));
  CHECK_FALSE(high.message.contains("'small'"));

  HydroFactorGap dry;
  dry.add(0.0, 5.0, 1.0, /*equality=*/true);  // mismatch without any generation
  CHECK(dry.relative() > 1e30);
}

TEST_CASE("sanity_options.hydro_factor_tolerance JSON and merge")  // NOLINT
{
  CHECK(SanityOptions {}.effective_hydro_factor_tolerance()
        == doctest::Approx(0.01));
  const auto so = daw::json::from_json<SanityOptions>(
      R"({"hydro_factor_tolerance": 0.05})");
  CHECK(so.hydro_factor_tolerance.value_or(-1.0) == doctest::Approx(0.05));
  const auto back = daw::json::from_json<SanityOptions>(daw::json::to_json(so));
  CHECK(back.hydro_factor_tolerance.value_or(-1.0) == doctest::Approx(0.05));
  SanityOptions base;
  base.merge(so);
  CHECK(base.effective_hydro_factor_tolerance() == doctest::Approx(0.05));
}

TEST_CASE("hydro factor gap recorded when the cell is written")  // NOLINT
{
  const auto c = make_pfm_case();
  const auto dir = gtopt::test::unique_test_dir("hydro_factor_gap");

  // Gap of one written cell after `updates` update_lp + solve rounds.
  const auto gaps_of = [&](std::optional<std::string> mode, int updates)
  {
    PlanningOptions po;
    po.output_directory = dir.string();
    po.model_options.scale_objective = 1.0;
    po.model_options.production_factor_mode = std::move(mode);
    const PlanningOptionsLP opts {po};
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    for (int i = 0; i < updates; ++i) {
      std::ignore = sys.update_lp();
      REQUIRE(li.resolve().has_value());
    }
    sys.write_out();
    return sim.hydro_factor_gaps();
  };

  // 0.1 hm³ in one hour: q = 27.78 m³/s, the reservoir empties and
  // pf(0.05) = 1.5 while the LP is built with pf(eini = 0.1) = 2.0.
  const double q = 0.1 / 0.0036;

  SUBCASE("never updated: the factor at eini overstates an emptied reservoir")
  {
    const auto gaps = gaps_of({}, 0);
    REQUIRE(gaps.size() == 1);
    const auto& [key, gap] = *gaps.begin();
    CHECK(std::get<2>(key) == "ReservoirProductionFactor");
    CHECK(std::get<3>(key) == "pf1");
    CHECK(gap.over == doctest::Approx(0.5 * q));
    CHECK(gap.under == doctest::Approx(0.0));
    CHECK(gap.energy == doctest::Approx(2.0 * q));
  }
  SUBCASE("settled volumes: no gap")
  {
    const auto gaps = gaps_of({}, 1);
    REQUIRE(gaps.size() == 1);
    CHECK(gaps.begin()->second.energy == doctest::Approx(1.5 * q));
    CHECK(gaps.begin()->second.relative() == doctest::Approx(0.0));
  }
  SUBCASE("fixed: a modelling choice, not checked")
  {
    CHECK(gaps_of("fixed", 0).empty());
  }
}
