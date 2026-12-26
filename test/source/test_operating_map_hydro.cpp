// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_operating_map_hydro.cpp
 * @brief     OperatingMap on hydro hosts (design stage 6):
 *            the production factor as a table of (volume, pf) points,
 *            fixed / iterative / taylor through HeadFactorLink, parity with
 *            ReservoirProductionFactor on the same curve, the head value of
 *            stored water, a 2-D hill chart and the pump factor
 * @date      Fri Dec 18 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The test system is the one of test_reservoir_production_factor_mode.cpp:
 * one reservoir (eini 0.1 hm³, emax 1000), a built-in turbine, hydro +
 * thermal (100 $/MWh) against a 100 MW demand, pf(V) = 1 + 10·V.  The
 * curve is given once as a ReservoirProductionFactor segment and once as
 * an OperatingMap with the two points (0, 1) and (1000, 10001).
 */

#include <cmath>
#include <concepts>
#include <exception>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/head_factor_link.hpp>
#include <gtopt/json/json_operating_map.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/pump_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{
namespace hydro_map_test
{

/// pf(V) = 1 + 10·V as one RPF segment.
auto curve_segments() -> std::vector<ProductionFactorSegment>
{
  return {
      {.volume = 0.0, .slope = 10.0, .constant = 1.0},
  };
}

/// The same curve as an OperatingMap on the turbine `tur1`.
OperatingMap curve_map(std::optional<std::string> formulation,
                       std::vector<std::vector<double>> points = {
                           {0.0, 1.0},
                           {1000.0, 10001.0},
                       })
{
  return OperatingMap {
      .uid = Uid {1},
      .name = "tur1_head",
      .host = Name {"tur1"},
      .host_class = Name {"turbine"},
      .axes =
          {
              {
                  .name = "volume",
                  .source = Name {"attribute"},
                  .unit = Name {"hm3"},
                  .ref = Name {"reservoir(\"rsv1\").vavg"},
              },
          },
      .values =
          {
              {
                  .name = "pf",
                  .unit = Name {"MW/(m3/s)"},
              },
          },
      .points = std::move(points),
      .flows =
          {
              {
                  .flow = "production_factor",
                  .value = "pf",
              },
          },
      .formulation = std::move(formulation),
  };
}

struct HydroCase
{
  Simulation simulation;
  System system;
};

/// One block, one stage.  @p turbine_pf is the turbine's own
/// production_factor (the build-time coefficient of the RPF path).
HydroCase make_case(double turbine_pf)
{
  HydroCase c;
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
      .name = "HydroMapCase",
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
                  .production_factor = turbine_pf,
                  .main_reservoir = Uid {1},
              },
          },
  };
  return c;
}

/// The RPF variant of the case.
HydroCase rpf_case(double turbine_pf)
{
  auto c = make_case(turbine_pf);
  c.system.reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "pf1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .segments = curve_segments(),
      },
  };
  return c;
}

/// The OperatingMap variant of the case.
HydroCase map_case(double turbine_pf, std::optional<std::string> formulation)
{
  auto c = make_case(turbine_pf);
  c.system.operating_map_array = {curve_map(std::move(formulation))};
  return c;
}

PlanningOptionsLP options(std::optional<std::string> pf_mode,
                          std::optional<std::string> map_mode = {})
{
  PlanningOptions po;
  po.model_options.scale_objective = 1.0;
  po.model_options.production_factor_mode = std::move(pf_mode);
  po.model_options.operating_map_mode = std::move(map_mode);
  return PlanningOptionsLP {po};
}

const auto suid = make_uid<Scenario>(0);
const auto tuid = make_uid<Stage>(1);

/// Coefficients of the conversion row of one solved + updated LP.
struct Plane
{
  double flow {0.0};
  double eini {0.0};
  double efin {0.0};
  double upp {0.0};
  double cap {0.0};
  bool has_cap {false};
  double q0 {0.0};
  double obj {0.0};
};

Plane read_plane(SystemLP& sys,
                 const SimulationLP& sim,
                 const HeadCoeffIndex& ci)
{
  auto& li = sys.linear_interface();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto eini_col =
      rsv.eini_col_at(sim.scenarios().front(), sim.stages().front());
  const auto efin_col =
      rsv.efin_col_at(sim.scenarios().front(), sim.stages().front());
  return Plane {
      .flow = li.get_coeff(ci.row, ci.col),
      .eini = li.get_coeff(ci.row, eini_col),
      .efin = li.get_coeff(ci.row, efin_col),
      .upp = li.get_row_upp()[ci.row],
      .cap =
          ci.cap_row ? li.get_coeff(ci.cap_row.value_or(ci.row), ci.col) : 0.0,
      .has_cap = ci.cap_row.has_value(),
      .q0 = ci.flow0,
      .obj = li.get_obj_value(),
  };
}

/// Build, solve, update_lp, re-solve; the plane of the conversion row.
template<typename Element>
Plane solve_twice(const HydroCase& c, const PlanningOptionsLP& opts)
{
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(c.system, sim);
  auto& li = sys.linear_interface();
  REQUIRE(li.resolve().has_value());
  CHECK(sys.update_lp() > 0);
  REQUIRE(li.resolve().has_value());
  const auto& e = sys.elements<Element>().front();
  if constexpr (std::same_as<Element, OperatingMapLP>) {
    const auto& ci = e.head_link().coeff_indices_at(suid, tuid).begin()->second;
    return read_plane(sys, sim, ci);
  } else {
    const auto& ci = e.coeff_indices_at(suid, tuid).begin()->second;
    return read_plane(sys, sim, ci);
  }
}

void check_same_plane(const Plane& a, const Plane& b)
{
  CHECK(a.flow == doctest::Approx(b.flow));
  CHECK(a.eini == doctest::Approx(b.eini));
  CHECK(a.efin == doctest::Approx(b.efin));
  CHECK(a.upp == doctest::Approx(b.upp));
  CHECK(a.has_cap == b.has_cap);
  CHECK(a.cap == doctest::Approx(b.cap));
  CHECK(a.q0 == doctest::Approx(b.q0));
  CHECK(a.obj == doctest::Approx(b.obj));
}

/// Pumped storage: upper `rsv1` (0..2000, eini 1000), lower `rsv_low`;
/// `pump1` lifts j_down → j_up (efficiency 0.8) with a factor
/// pf(V) = 1 + 0.001·V of the upper volume.
HydroCase pump_case(const std::string& formulation)
{
  auto c = make_case(1.0);
  auto& sys_in = c.system;
  sys_in.demand_array.push_back({
      .uid = Uid {2},
      .name = "pump_load",
      .bus = Uid {1},
      .capacity = 200.0,
  });
  sys_in.junction_array.back().drain = false;
  sys_in.waterway_array = {
      {
          .uid = Uid {10},
          .name = "ww_pump",
          .junction_a = Uid {2},
          .junction_b = Uid {1},
          .fmin = 0.0,
          .fmax = 50.0,
      },
  };
  sys_in.reservoir_array.push_back({
      .uid = Uid {2},
      .name = "rsv_low",
      .junction = Uid {2},
      .capacity = 1000.0,
      .emin = 0.0,
      .emax = 1000.0,
      .eini = 500.0,
  });
  sys_in.reservoir_array.front().emax = 2000.0;
  sys_in.reservoir_array.front().capacity = 2000.0;
  sys_in.reservoir_array.front().eini = 1000.0;
  sys_in.pump_array = {
      {
          .uid = Uid {1},
          .name = "pump1",
          .waterway = Uid {10},
          .demand = Uid {2},
          .pump_factor = 1.0,
          .efficiency = 0.8,
          .main_reservoir = Uid {1},
      },
  };
  sys_in.operating_map_array = {
      {
          .uid = Uid {1},
          .name = "pump_head",
          .host = Name {"pump1"},
          .host_class = Name {"pump"},
          .axes =
              {
                  {
                      .name = "volume",
                      .source = Name {"attribute"},
                      .unit = Name {"hm3"},
                  },
              },
          .values =
              {
                  {
                      .name = "pf",
                      .unit = Name {"MW/(m3/s)"},
                  },
              },
          .points =
              {
                  {0.0, 1.0},
                  {2000.0, 3.0},
              },
          .flows =
              {
                  {
                      .flow = "pump_factor",
                      .value = "pf",
                  },
              },
          .formulation = Name {formulation},
      },
  };

  return c;
}
}  // namespace hydro_map_test
}  // namespace

using namespace hydro_map_test;

TEST_CASE("OperatingMap hydro: host class, references, formulations")  // NOLINT
{
  SUBCASE("parse_reservoir_axis_ref")
  {
    const auto by_name = parse_reservoir_axis_ref("reservoir(\"LAJA\").vavg");
    REQUIRE(by_name.has_value());
    CHECK(std::get<Name>(by_name.value_or(SingleId {Uid {0}})) == "LAJA");
    const auto quoted = parse_reservoir_axis_ref("reservoir('R1').vavg");
    REQUIRE(quoted.has_value());
    CHECK(std::get<Name>(quoted.value_or(SingleId {Uid {0}})) == "R1");
    const auto by_uid = parse_reservoir_axis_ref("reservoir(3).vavg");
    REQUIRE(by_uid.has_value());
    CHECK(std::get<Uid>(by_uid.value_or(SingleId {Name {}})) == 3);
    CHECK_FALSE(parse_reservoir_axis_ref("reservoir(\"\").vavg"));
    CHECK_FALSE(parse_reservoir_axis_ref("reservoir(R1).vavg"));
    CHECK_FALSE(parse_reservoir_axis_ref("reservoir(\"R1\").efin"));
    CHECK_FALSE(parse_reservoir_axis_ref("junction(\"R1\").vavg"));
  }

  SUBCASE("host class names and availability")
  {
    OperatingMap m;
    CHECK(map_host_class(m) == MapHostClass::carrier_process);
    m.host_class = "turbine";
    CHECK(map_host_class(m) == MapHostClass::turbine);
    m.host_class = "pump";
    CHECK(map_host_class(m) == MapHostClass::pump);
    m.host_class = "boiler";
    CHECK_THROWS(std::ignore = map_host_class(m));

    using enum MapFormulation;
    CHECK(map_formulation_available(indexed));
    CHECK_FALSE(map_formulation_available(taylor));
    CHECK(map_formulation_available(taylor, MapHostClass::turbine));
    CHECK(map_formulation_available(iterative, MapHostClass::turbine));
    CHECK(map_formulation_available(fixed, MapHostClass::turbine));
    CHECK_FALSE(map_formulation_available(indexed, MapHostClass::turbine));
    CHECK(map_formulation_available(iterative, MapHostClass::pump));
    CHECK_FALSE(map_formulation_available(taylor, MapHostClass::pump));
  }

  SUBCASE("a hydro map never hosts a CarrierProcess")
  {
    auto m = curve_map({});
    m.host = Uid {1};
    CHECK_FALSE(map_hosts_process(m, Uid {1}, "tur1"));
    m.host_class.reset();
    CHECK(map_hosts_process(m, Uid {1}, "x"));
  }

  SUBCASE("default formulation of an attribute axis is iterative")
  {
    CHECK(map_formulation(curve_map({})) == MapFormulation::iterative);
    CHECK(map_formulation(curve_map("taylor")) == MapFormulation::taylor);
  }

  SUBCASE("JSON: the axis ref round-trips")
  {
    const auto m = daw::json::from_json<OperatingMap>(R"j({
      "uid": 7, "name": "h", "host": "tur1", "host_class": "turbine",
      "axes": [{"name": "v", "source": "attribute", "unit": "hm3",
                "ref": "reservoir(\"rsv1\").vavg"}],
      "values": [{"name": "pf", "unit": "MW/(m3/s)"}],
      "points": [[0, 1], [10, 2]],
      "flows": [{"flow": "production_factor", "value": "pf"}],
      "formulation": "taylor"
  })j");
    CHECK(m.axes.front().ref.value_or("") == "reservoir(\"rsv1\").vavg");
    const auto back = daw::json::from_json<OperatingMap>(daw::json::to_json(m));
    CHECK(back.axes.front().ref == m.axes.front().ref);
    CHECK(back.host_class.value_or("") == "turbine");
  }
}

TEST_CASE("OperatingMap hydro: the map curve and its slopes")  // NOLINT
{
  // A concave 3-point table: slopes 0.004 on [0, 500] and 0.002 on
  // [500, 1000].
  auto c = map_case(1.0, "iterative");
  c.system.operating_map_array.front().points = {
      {0.0, 1.0},
      {500.0, 3.0},
      {1000.0, 4.0},
  };
  const auto opts = options({});
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(c.system, sim);
  const auto& map = sys.elements<OperatingMapLP>().front();
  REQUIRE(map.host_class() == MapHostClass::turbine);
  const auto curve = map.hydro_curve();
  CHECK(curve.value(250.0, 0.0) == doctest::Approx(2.0));
  CHECK(curve.volume_slope(250.0, 0.0) == doctest::Approx(0.004));
  CHECK(curve.volume_slope(750.0, 0.0) == doctest::Approx(0.002));
  // on the kink: the smaller slope (as production_factor_slope)
  CHECK(curve.volume_slope(500.0, 0.0) == doctest::Approx(0.002));
  // the ends: the inner piece
  CHECK(curve.volume_slope(0.0, 0.0) == doctest::Approx(0.004));
  CHECK(curve.volume_slope(1000.0, 0.0) == doctest::Approx(0.002));
  // clamped outside the table: flat
  CHECK(curve.value(2000.0, 0.0) == doctest::Approx(4.0));
  CHECK(curve.volume_slope(2000.0, 0.0) == doctest::Approx(0.0));
  CHECK(curve.flow_slope(250.0, 10.0) == doctest::Approx(0.0));
  CHECK_FALSE(curve.depends_on_flow());
  CHECK(curve.has_volume_slope());
  CHECK(curve.max_value(0.0, 400.0) == doctest::Approx(2.6));
  CHECK(curve.max_value(0.0, 1000.0) == doctest::Approx(4.0));
  CHECK(curve.max_breakpoint() == doctest::Approx(1000.0));

  // The build-time coefficient is pf(eini) = pf(0.1) (no reference).
  const auto& ci = map.head_link().coeff_indices_at(suid, tuid).begin()->second;
  CHECK(sys.linear_interface().get_coeff(ci.row, ci.col)
        == doctest::Approx(-(1.0 + (0.004 * 0.1))));
}

TEST_CASE("OperatingMap hydro: fixed is the value at the reference")  // NOLINT
{
  auto c = map_case(1.0, "fixed");
  c.system.operating_map_array.front().axes.front().reference = 500.0;
  const auto opts = options({});
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(c.system, sim);
  auto& li = sys.linear_interface();
  REQUIRE(li.resolve().has_value());
  auto& map = sys.elements<OperatingMapLP>().front();
  CHECK(map.update_lp(sys, sim.scenarios().front(), sim.stages().front()) == 0);
  const auto& ci = map.head_link().coeff_indices_at(suid, tuid).begin()->second;
  CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(-5001.0));
  CHECK_FALSE(ci.cap_row.has_value());
}

TEST_CASE(
    "OperatingMap hydro: iterative and taylor equal "
    "ReservoirProductionFactor")
{
  // The turbine production_factor 2.0 = pf(eini = 0.1): the build-time
  // LPs of the two paths are the same, and so is every update.
  SUBCASE("iterative")
  {
    const auto rpf =
        solve_twice<ReservoirProductionFactorLP>(rpf_case(2.0), options({}));
    const auto map =
        solve_twice<OperatingMapLP>(map_case(2.0, "iterative"), options({}));
    check_same_plane(map, rpf);
    // the reservoir empties: V0 = 0.05, pf = 1.5
    CHECK(map.flow == doctest::Approx(-1.5));
    CHECK(map.efin == doctest::Approx(0.0));
  }
  SUBCASE("taylor")
  {
    const auto rpf = solve_twice<ReservoirProductionFactorLP>(
        rpf_case(2.0), options("taylor"));
    const auto map =
        solve_twice<OperatingMapLP>(map_case(2.0, "taylor"), options({}));
    check_same_plane(map, rpf);
    CHECK(map.has_cap);
    CHECK(map.cap == doctest::Approx(-10001.0));
    CHECK(map.eini == doctest::Approx(-0.5 * 10.0 * map.q0));
  }
  SUBCASE("operating_map_mode = taylor overrides an iterative map")
  {
    const auto rpf = solve_twice<ReservoirProductionFactorLP>(
        rpf_case(2.0), options("taylor"));
    const auto map = solve_twice<OperatingMapLP>(map_case(2.0, "iterative"),
                                                 options({}, "taylor"));
    check_same_plane(map, rpf);
  }
}

TEST_CASE("OperatingMap hydro: taylor gives stored water its head value")
{
  // As the RPF test: one more δ of eini lowers the cost by more under
  // taylor (the head term ½·pf'·q0 per hm³), by the ratio
  //   1 + ½·pf'·q0·fcr / pf(V0),  fcr = 0.0036 hm³ per (m³/s · h).
  const double delta = 0.01;
  const auto sensitivity = [&](const char* formulation, double& q0_out)
  {
    const auto c = map_case(1.0, formulation);
    const auto opts = options({});
    SimulationLP sim(c.simulation, opts);
    SystemLP sys(c.system, sim);
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    REQUIRE(sys.update_lp() > 0);
    REQUIRE(li.resolve().has_value());
    const auto& ci = sys.elements<OperatingMapLP>()
                         .front()
                         .head_link()
                         .coeff_indices_at(suid, tuid)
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
  const double pf0 = 1.0 + (10.0 * 0.05);
  CHECK(d_tay / d_iter
        == doctest::Approx(1.0 + (0.5 * 10.0 * q0_tay * 0.0036 / pf0))
               .epsilon(1e-4));
}

TEST_CASE(  // NOLINT
    "OperatingMap hydro: a reservoir without emax has an open volume range")
{
  // Its efin bound is the infinity of the solver (1e20, 1e30, inf).
  const auto open_reservoir = [](HydroCase c)
  {
    auto& rsv = c.system.reservoir_array.front();
    rsv.capacity.reset();
    rsv.emax.reset();
    return c;
  };
  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    PlanningOptions po;
    po.model_options.scale_objective = 1.0;
    po.model_options.production_factor_mode = "taylor";
    po.lp_matrix_options.solver_name = solver;
    const PlanningOptionsLP opts {po};

    // `extrapolate: error` has no upper volume to compare with
    {
      const auto c = open_reservoir(map_case(1.0, "iterative"));
      SimulationLP sim(c.simulation, opts);
      CHECK_NOTHROW(SystemLP(c.system, sim));
    }
    // taylor guard row `gen <= eff * pf_cap * q`: pf_cap is the curve at its
    // last break-point (1 + 10 * 500), not at 1e20 hm3
    {
      auto c = open_reservoir(rpf_case(1.0));
      c.system.reservoir_production_factor_array.front().segments = {
          {.volume = 0.0, .slope = 10.0, .constant = 1.0},
          {.volume = 500.0, .slope = 5.0, .constant = 5001.0},
      };
      SimulationLP sim(c.simulation, opts);
      SystemLP sys(c.system, sim);
      const auto& ci = sys.elements<ReservoirProductionFactorLP>()
                           .front()
                           .coeff_indices_at(suid, tuid)
                           .begin()
                           ->second;
      REQUIRE(ci.cap_row.has_value());
      CHECK(std::abs(sys.linear_interface().get_coeff(
                ci.cap_row.value_or(ci.row), ci.col))
            == doctest::Approx(5001.0));
    }
  }
}

TEST_CASE("OperatingMap hydro: 2-D hill chart over volume and flow")  // NOLINT
{
  // pf(V, q) = 1 + 10·V − 0.002·q on a 2 × 2 grid (bilinear = exact).
  auto c = map_case(1.0, "taylor");
  auto& m = c.system.operating_map_array.front();
  m.axes.push_back({
      .name = "flow",
      .source = Name {"load"},
      .unit = Name {"m3/s"},
  });
  m.points = {
      {0.0, 0.0, 1.0},
      {0.0, 500.0, 0.0},
      {1000.0, 0.0, 10001.0},
      {1000.0, 500.0, 10000.0},
  };
  const auto opts = options({});
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(c.system, sim);
  auto& li = sys.linear_interface();
  const auto& map = sys.elements<OperatingMapLP>().front();
  const auto curve = map.hydro_curve();
  CHECK(curve.depends_on_flow());
  CHECK(curve.value(500.0, 250.0) == doctest::Approx(5000.5));
  CHECK(curve.volume_slope(500.0, 250.0) == doctest::Approx(10.0));
  CHECK(curve.flow_slope(500.0, 250.0) == doctest::Approx(-0.002));
  CHECK(curve.max_value(0.0, 1000.0) == doctest::Approx(10001.0));

  REQUIRE(li.resolve().has_value());
  REQUIRE(sys.update_lp() > 0);
  const auto& ci = map.head_link().coeff_indices_at(suid, tuid).begin()->second;
  const double q0 = ci.flow0;
  REQUIRE(q0 > 1.0);
  const double v0 = 0.05;
  const double pf0 = curve.value(v0, q0);
  // coef(q) = −(pf0 + q0·∂pf/∂q), upp = −pf'·q0·V0 − q0²·∂pf/∂q
  CHECK(li.get_coeff(ci.row, ci.col)
        == doctest::Approx(-(pf0 + (q0 * -0.002))));
  CHECK(li.get_row_upp()[ci.row]
        == doctest::Approx((-10.0 * q0 * v0) - (q0 * q0 * -0.002)));
  REQUIRE(li.resolve().has_value());
}

TEST_CASE("OperatingMap hydro: pump factor over the upper volume")  // NOLINT
{
  // Upper reservoir (j_up), lower (j_down); a pump lifts down → up with
  // efficiency 0.8; its factor rises with the upper volume:
  //   pf(V) = 1 + 0.001·V on [0, 2000].
  auto c = pump_case("iterative");
  auto& sys_in = c.system;
  const auto opts = options({});
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(sys_in, sim);
  auto& li = sys.linear_interface();
  const auto& map = sys.elements<OperatingMapLP>().front();
  REQUIRE(map.host_class() == MapHostClass::pump);
  REQUIRE(map.head_link().has_coeff_indices(suid, tuid));
  const auto& ci = map.head_link().coeff_indices_at(suid, tuid).begin()->second;
  // build: +pf(eini = 1000)/eff = 2 / 0.8 (main_reservoir, no ref)
  CHECK(li.get_coeff(ci.row, ci.col) == doctest::Approx(2.0 / 0.8));

  REQUIRE(li.resolve().has_value());
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto eini = li.get_col_sol()[rsv.eini_col_at(sim.scenarios().front(),
                                                     sim.stages().front())];
  const auto efin = li.get_col_sol()[rsv.efin_col_at(sim.scenarios().front(),
                                                     sim.stages().front())];
  REQUIRE(sys.update_lp() > 0);
  const double v0 = 0.5 * (eini + efin);
  CHECK(li.get_coeff(ci.row, ci.col)
        == doctest::Approx((1.0 + (0.001 * v0)) / 0.8));
  REQUIRE(li.resolve().has_value());
}

TEST_CASE("OperatingMap hydro: input errors")  // NOLINT
{
  const auto opts = options({});

  SUBCASE("a pump has no taylor")
  {
    auto c = pump_case("taylor");
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS_WITH_AS(SystemLP(c.system, sim),
                         doctest::Contains("not available yet on a pump"),
                         std::exception);
  }

  SUBCASE("the binding names the host factor")
  {
    auto c = map_case(1.0, "iterative");
    c.system.operating_map_array.front().flows.front().flow = "outputs[0]";
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS_WITH_AS(SystemLP(c.system, sim),
                         doctest::Contains("`production_factor`"),
                         std::exception);
  }

  SUBCASE("a schedule axis is not a hydro axis")
  {
    auto c = map_case(1.0, "iterative");
    c.system.operating_map_array.front().axes.front().source = "schedule";
    c.system.operating_map_array.front().axes.front().value = 1.0;
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS(SystemLP(c.system, sim));
  }

  SUBCASE("the table must cover the reservoir volumes")
  {
    auto c = map_case(1.0, "iterative");
    c.system.operating_map_array.front().points = {
        {0.0, 1.0},
        {500.0, 5001.0},
    };
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS_WITH_AS(SystemLP(c.system, sim),
                         doctest::Contains("covering the reservoir"),
                         std::exception);
    // extrapolate: clamp accepts it
    c.system.operating_map_array.front().extrapolate = "clamp";
    SimulationLP sim2(c.simulation, opts);
    CHECK_NOTHROW(SystemLP(c.system, sim2));
  }

  SUBCASE("fixed needs a reference")
  {
    auto c = map_case(1.0, "fixed");
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS_WITH_AS(SystemLP(c.system, sim),
                         doctest::Contains("needs a `reference`"),
                         std::exception);
  }

  SUBCASE("one curve per turbine: no map next to an RPF")
  {
    auto c = rpf_case(1.0);
    c.system.operating_map_array = {curve_map("iterative")};
    CHECK_THROWS_WITH_AS(c.system.expand_operating_maps(),
                         doctest::Contains("one curve per turbine"),
                         std::exception);
  }

  SUBCASE("a 2-D hydro table must be a complete grid")
  {
    auto c = map_case(1.0, "iterative");
    auto& m = c.system.operating_map_array.front();
    m.axes.push_back({
        .name = "flow",
        .source = Name {"load"},
        .unit = Name {"m3/s"},
    });
    m.points = {
        {0.0, 0.0, 1.0},
        {1000.0, 0.0, 10001.0},
        {1000.0, 500.0, 10000.0},
    };
    SimulationLP sim(c.simulation, opts);
    CHECK_THROWS(SystemLP(c.system, sim));
  }
}
