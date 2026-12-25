// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_operating_map_hydro_plp.cpp
 * @brief     OperatingMap on turbines with the production factor curves of
 *            the CEN PLP input (plpcenre.dat): the map built from a PLP
 *            curve reproduces PLP's FRendimientos and gives the same LP as
 *            the ReservoirProductionFactor that plp2gtopt writes from it,
 *            under iterative and taylor (the linearised production factor)
 * @date      Mon Dec 21 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Data: the five reservoir curves of the CEN PLP input file plpcenre.dat
 * (Coordinador Eléctrico Nacional, public PLP programming inputs,
 * https://www.coordinador.cl; the same file in the 2-year, 5-year and
 * 23-year bases and in the PET 2027 runs).  Each plant has one segment
 *   pf(V) = constant + slope · (V − volume)   [MW/(m³/s)], V in hm³,
 * already converted by plp2gtopt (volume × FEscala / 1e6).  The reservoir
 * ranges and initial volumes are those of the converted 2-year base.
 *
 * PLP evaluates a curve of several segments as the concave minimum
 * min_i {constant_i + slope_i · (V − volume_i)} (plp-frendim.f); the last
 * test checks that a map through the corners of that envelope matches it
 * and matches the multi-segment RPF.
 */

#include <algorithm>
#include <concepts>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/head_factor_link.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{
namespace hydro_map_plp_test
{

/// One plpcenre.dat entry (after plp2gtopt's unit conversion) and the
/// reservoir it acts on in the converted 2-year base.
struct PlpCurve
{
  std::string name;
  double mean_pf;  ///< Rendimiento Medio [MW/(m³/s)]
  std::vector<ProductionFactorSegment> segments;
  double emin;  ///< [hm³]
  double emax;  ///< [hm³]
  double eini;  ///< [hm³]
};

auto cen_curves() -> std::vector<PlpCurve>
{
  return {
      {
          .name = "COLBUN",
          .mean_pf = 1.530,
          .segments = {{.volume = 0.0, .slope = 0.0002294, .constant = 1.2558}},
          .emin = 381.6243,
          .emax = 1553.2459,
          .eini = 778.2402,
      },
      {
          .name = "ELTORO",
          .mean_pf = 4.800,
          .segments = {{.volume = 0.0, .slope = 0.00009, .constant = 4.5252}},
          .emin = 0.0,
          .emax = 5585.888,
          .eini = 1029.515,
      },
      {
          .name = "RAPEL",
          .mean_pf = 0.635,
          .segments = {{.volume = 0.0, .slope = 0.0001, .constant = 0.5734}},
          .emin = 0.0,
          .emax = 563.2124,
          .eini = 277.8594,
      },
      {
          .name = "CANUTILLAR",
          .mean_pf = 2.000,
          .segments = {{.volume = 0.0, .slope = 0.0002, .constant = 1.8616}},
          .emin = 0.0,
          .emax = 1065.3785,
          .eini = 645.7877,
      },
      {
          .name = "RALCO",
          .mean_pf = 1.600,
          .segments = {{.volume = 0.0,
                        .slope = 0.000385,
                        .constant = 1.294041}},
          .emin = 0.0,
          .emax = 1173.2862,
          .eini = 698.7688,
      },
  };
}

/// PLP's FRendimientos: the concave minimum of the segments.
double plp_pf(const std::vector<ProductionFactorSegment>& segs, double v)
{
  double pf =
      segs.front().constant + (segs.front().slope * (v - segs.front().volume));
  for (const auto& s : segs) {
    pf = std::min(pf, s.constant + (s.slope * (v - s.volume)));
  }
  return pf;
}

/// Corners of the PLP envelope on [0, emax]: its value at 0, at every
/// intersection of consecutive segments inside the range, and at emax.
auto plp_points(const std::vector<ProductionFactorSegment>& segs, double emax)
    -> std::vector<std::vector<double>>
{
  std::vector<double> v {0.0};
  for (std::size_t k = 0; k + 1 < segs.size(); ++k) {
    const auto& a = segs[k];
    const auto& b = segs[k + 1];
    if (a.slope == b.slope) {
      continue;
    }
    // a.constant + a.slope (V − a.volume) = b.constant + b.slope (V − b.volume)
    const double x =
        (b.constant - a.constant + (a.slope * a.volume) - (b.slope * b.volume))
        / (a.slope - b.slope);
    if (x > 0.0 && x < emax) {
      v.push_back(x);
    }
  }
  v.push_back(emax);
  std::ranges::sort(v);
  std::vector<std::vector<double>> pts;
  pts.reserve(v.size());
  for (const double x : v) {
    pts.push_back({x, plp_pf(segs, x)});
  }
  return pts;
}

OperatingMap plp_map(const PlpCurve& c, std::optional<std::string> formulation)
{
  return OperatingMap {
      .uid = Uid {1},
      .name = c.name + "_head",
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
      .points = plp_points(c.segments, c.emax),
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

struct PlpHydroCase
{
  Simulation simulation;
  System system;
};

/// One block of one hour: the plant (200 MW) and a 100 $/MWh thermal
/// against a 150 MW demand, on the plant's reservoir range.  Water is made
/// scarce: only 0.2 hm³ above emin (about 55 m³/s for the hour), so the
/// thermal runs and the stored water has a value.  The turbine's
/// build-time production_factor is PLP's mean value.
PlpHydroCase make_case(const PlpCurve& c)
{
  PlpHydroCase h;
  h.simulation = {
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
  h.system = {
      .name = "PlpHydroMap_" + c.name,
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
                  .capacity = 150.0,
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
                  .capacity = c.emax,
                  .emin = c.eini - 0.2,
                  .emax = c.emax,
                  .eini = c.eini,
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
                  .production_factor = c.mean_pf,
                  .main_reservoir = Uid {1},
              },
          },
  };
  return h;
}

/// What plp2gtopt writes for the curve.
PlpHydroCase rpf_case(const PlpCurve& c)
{
  auto h = make_case(c);
  h.system.reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = c.name + "_pfac",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = c.mean_pf,
          .segments = c.segments,
      },
  };
  return h;
}

PlpHydroCase map_case(const PlpCurve& c, std::optional<std::string> formulation)
{
  auto h = make_case(c);
  h.system.operating_map_array = {plp_map(c, std::move(formulation))};
  return h;
}

PlanningOptionsLP plp_map_options(std::optional<std::string> pf_mode)
{
  PlanningOptions po;
  po.model_options.scale_objective = 1.0;
  po.model_options.production_factor_mode = std::move(pf_mode);
  return PlanningOptionsLP {po};
}

const auto plp_suid = make_uid<Scenario>(0);
const auto plp_tuid = make_uid<Stage>(1);

/// Coefficients of the conversion row of one solved + updated LP.
struct PlpPlane
{
  double flow {0.0};
  double eini {0.0};
  double efin {0.0};
  double upp {0.0};
  double cap {0.0};
  bool has_cap {false};
  double q0 {0.0};
  double obj {0.0};
  double efin_sol {0.0};
};

PlpPlane read_plp_plane(SystemLP& sys,
                        const SimulationLP& sim,
                        const HeadCoeffIndex& ci)
{
  auto& li = sys.linear_interface();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto eini_col =
      rsv.eini_col_at(sim.scenarios().front(), sim.stages().front());
  const auto efin_col =
      rsv.efin_col_at(sim.scenarios().front(), sim.stages().front());
  return PlpPlane {
      .flow = li.get_coeff(ci.row, ci.col),
      .eini = li.get_coeff(ci.row, eini_col),
      .efin = li.get_coeff(ci.row, efin_col),
      .upp = li.get_row_upp()[ci.row],
      .cap =
          ci.cap_row ? li.get_coeff(ci.cap_row.value_or(ci.row), ci.col) : 0.0,
      .has_cap = ci.cap_row.has_value(),
      .q0 = ci.flow0,
      .obj = li.get_obj_value(),
      .efin_sol = li.get_col_sol()[efin_col],
  };
}

template<typename Element>
const HeadCoeffIndex& plp_coeff_index(const SystemLP& sys)
{
  const auto& e = sys.elements<Element>().front();
  if constexpr (std::same_as<Element, OperatingMapLP>) {
    return e.head_link().coeff_indices_at(plp_suid, plp_tuid).begin()->second;
  } else {
    return e.coeff_indices_at(plp_suid, plp_tuid).begin()->second;
  }
}

/// Build, solve, update_lp, re-solve; the plane of the conversion row.
template<typename Element>
PlpPlane plp_solve_twice(const PlpHydroCase& c, const PlanningOptionsLP& opts)
{
  SimulationLP sim(c.simulation, opts);
  SystemLP sys(c.system, sim);
  auto& li = sys.linear_interface();
  REQUIRE(li.resolve().has_value());
  CHECK(sys.update_lp() > 0);
  REQUIRE(li.resolve().has_value());
  return read_plp_plane(sys, sim, plp_coeff_index<Element>(sys));
}

void check_same_plp_plane(const PlpPlane& a, const PlpPlane& b)
{
  CHECK(a.flow == doctest::Approx(b.flow));
  CHECK(a.eini == doctest::Approx(b.eini));
  CHECK(a.efin == doctest::Approx(b.efin));
  CHECK(a.upp == doctest::Approx(b.upp));
  CHECK(a.has_cap == b.has_cap);
  CHECK(a.q0 == doctest::Approx(b.q0));
  CHECK(a.obj == doctest::Approx(b.obj));
  CHECK(a.efin_sol == doctest::Approx(b.efin_sol));
}

}  // namespace hydro_map_plp_test
}  // namespace

using namespace hydro_map_plp_test;

TEST_CASE("OperatingMap hydro PLP: the map reproduces plpcenre.dat")  // NOLINT
{
  for (const auto& c : cen_curves()) {
    CAPTURE(c.name);
    const auto h = map_case(c, "iterative");
    const auto opts = plp_map_options({});
    SimulationLP sim(h.simulation, opts);
    SystemLP sys(h.system, sim);
    const auto& map = sys.elements<OperatingMapLP>().front();
    const auto curve = map.hydro_curve();
    const double slope = c.segments.front().slope;
    for (const double v :
         {0.0, c.emin, c.eini, 0.5 * (c.emin + c.emax), c.emax})
    {
      CAPTURE(v);
      CHECK(curve.value(v, 0.0) == doctest::Approx(plp_pf(c.segments, v)));
      CHECK(curve.volume_slope(v, 0.0) == doctest::Approx(slope));
    }
    CHECK_FALSE(curve.depends_on_flow());
    CHECK(curve.max_value(0.0, c.emax)
          == doctest::Approx(plp_pf(c.segments, c.emax)));
    // The build-time coefficient is pf(eini), the value PLP uses for the
    // first stage, not the mean production factor.
    const auto& ci = plp_coeff_index<OperatingMapLP>(sys);
    CHECK(sys.linear_interface().get_coeff(ci.row, ci.col)
          == doctest::Approx(-plp_pf(c.segments, c.eini)));
  }
}

TEST_CASE(
    "OperatingMap hydro PLP: iterative and taylor equal the RPF of "
    "plp2gtopt")  // NOLINT
{
  for (const auto& c : cen_curves()) {
    CAPTURE(c.name);
    SUBCASE("iterative")
    {
      const auto rpf = plp_solve_twice<ReservoirProductionFactorLP>(
          rpf_case(c), plp_map_options({}));
      const auto map = plp_solve_twice<OperatingMapLP>(map_case(c, "iterative"),
                                                       plp_map_options({}));
      check_same_plp_plane(map, rpf);
      CHECK_FALSE(map.has_cap);
    }
    SUBCASE("taylor (linearised production factor)")
    {
      const auto rpf = plp_solve_twice<ReservoirProductionFactorLP>(
          rpf_case(c), plp_map_options("taylor"));
      const auto map = plp_solve_twice<OperatingMapLP>(map_case(c, "taylor"),
                                                       plp_map_options({}));
      check_same_plp_plane(map, rpf);
      // The plane: −pf(V0)·q, ½·pf'·q0 on each of eini / efin, and the
      // head cap −max(pf on the range, build-time rate)·q.  The build rate
      // of the first stage is pf(eini) on both paths, so the caps agree.
      const double slope = c.segments.front().slope;
      const double pf_top = plp_pf(c.segments, c.emax);
      CHECK(map.has_cap);
      CHECK(map.cap
            == doctest::Approx(-std::max(pf_top, plp_pf(c.segments, c.eini))));
      CHECK(rpf.cap == doctest::Approx(map.cap));
      CHECK(map.eini == doctest::Approx(-0.5 * slope * map.q0));
      CHECK(map.efin == doctest::Approx(-0.5 * slope * map.q0));
      CHECK(map.q0 > 0.0);
    }
  }
}

TEST_CASE(
    "OperatingMap hydro PLP: taylor gives stored water its head value")  // NOLINT
{
  // Drawing the reservoir δ lower saves less thermal cost under taylor than
  // under iterative: the lost head lowers the factor of every turbined m³.
  // With q0 the operating flow, T the block hours and fcr = 0.0036 hm³ per
  // (m³/s · h), the saving ratio is 1 − ½·pf'·q0·fcr·T / pf(V0).
  //
  // The case is scaled so the head term is measurable: one 24 h block,
  // 20 hm³ of usable water (about 230 m³/s) and a demand 25 % above what
  // that water serves, so the
  // ratio differs from 1 by about 1e-3 (one hour and 0.2 hm³ give about
  // 1e-5, below the LP tolerance).  The perturbation moves the efin floor
  // of the same LP after update_lp, so the linearisation point stays.
  constexpr double hours = 24.0;
  constexpr double water = 20.0;  // hm³ above the floor
  constexpr double delta = 1.0;  // hm³
  constexpr double fcr = 0.0036;  // hm³ per (m³/s · h)
  for (const auto& c : cen_curves()) {
    CAPTURE(c.name);
    const auto sensitivity =
        [&](const char* formulation, double& q0_out, double& pf0_out)
    {
      auto h = map_case(c, formulation);
      h.simulation.block_array.front().duration = hours;
      // Demand 25 % above what the usable water can serve, so the floor
      // binds for every curve (ELTORO's factor of about 4.6 MW/(m³/s)
      // serves 1000 MW with 18.7 hm³, less than the 20 hm³ available).
      h.system.demand_array.front().capacity =
          1.25 * water * plp_pf(c.segments, c.eini) / (fcr * hours);
      for (auto& g : h.system.generator_array) {
        g.capacity = 3000.0;
      }
      h.system.reservoir_array.front().emin = c.eini - water;
      const auto opts = plp_map_options({});
      SimulationLP sim(h.simulation, opts);
      SystemLP sys(h.system, sim);
      auto& li = sys.linear_interface();
      REQUIRE(li.resolve().has_value());
      REQUIRE(sys.update_lp() > 0);
      REQUIRE(li.resolve().has_value());
      const auto& ci = plp_coeff_index<OperatingMapLP>(sys);
      q0_out = ci.flow0;
      pf0_out = -li.get_coeff(ci.row, ci.col);
      const double obj0 = li.get_obj_value();
      const auto efin_col = sys.elements<ReservoirLP>().front().efin_col_at(
          sim.scenarios().front(), sim.stages().front());
      const double efin0 = li.get_col_sol()[efin_col];
      // Water is scarce: the plant empties the reservoir to its floor.
      CHECK(efin0 == doctest::Approx(c.eini - water));
      li.set_col_low(efin_col, c.eini - water - delta);
      REQUIRE(li.resolve().has_value());
      CHECK(li.get_col_sol()[efin_col]
            == doctest::Approx(c.eini - water - delta));
      return li.get_obj_value() - obj0;
    };
    double q0_iter = 0.0;
    double pf_iter = 0.0;
    double q0_tay = 0.0;
    double pf_tay = 0.0;
    const double d_iter = sensitivity("iterative", q0_iter, pf_iter);
    const double d_tay = sensitivity("taylor", q0_tay, pf_tay);
    // More water saves thermal energy, less of it under taylor.
    REQUIRE(d_iter < 0.0);
    CHECK(d_tay > d_iter);
    const double slope = c.segments.front().slope;
    CHECK(
        d_tay / d_iter
        == doctest::Approx(1.0 - (0.5 * slope * q0_tay * fcr * hours / pf_tay))
               .epsilon(1e-5));
  }
}

TEST_CASE(
    "OperatingMap hydro PLP: a two-segment curve is PLP's concave "
    "minimum")  // NOLINT
{
  // The two-segment entry of the repository's PLP test case
  // scripts/cases/plp_min_cenre/plpcenre.dat ('TurbineGen').
  const PlpCurve c {
      .name = "TurbineGen",
      .mean_pf = 2.1,
      .segments =
          {
              {.volume = 0.0, .slope = 0.0003, .constant = 1.8},
              {.volume = 500.0, .slope = 0.0001, .constant = 2.1},
          },
      .emin = 0.0,
      .emax = 1000.0,
      .eini = 300.0,
  };
  // Segment 1 reaches 1.95 at 500 hm³, below segment 2's 2.1: PLP's
  // minimum is segment 1 up to their intersection at 1250 hm³, beyond the
  // range, so on [0, 1000] the curve is segment 1 alone.
  const auto pts = plp_points(c.segments, c.emax);
  REQUIRE(pts.size() == 2);
  CHECK(pts.back()[1] == doctest::Approx(1.8 + (0.0003 * 1000.0)));

  const auto h = map_case(c, "iterative");
  const auto opts = plp_map_options({});
  SimulationLP sim(h.simulation, opts);
  SystemLP sys(h.system, sim);
  const auto curve = sys.elements<OperatingMapLP>().front().hydro_curve();
  for (const double v : {0.0, 250.0, 500.0, 750.0, 1000.0}) {
    CAPTURE(v);
    CHECK(curve.value(v, 0.0) == doctest::Approx(plp_pf(c.segments, v)));
  }

  SUBCASE("taylor equals the two-segment RPF")
  {
    const auto rpf = plp_solve_twice<ReservoirProductionFactorLP>(
        rpf_case(c), plp_map_options("taylor"));
    const auto map = plp_solve_twice<OperatingMapLP>(map_case(c, "taylor"),
                                                     plp_map_options({}));
    check_same_plp_plane(map, rpf);
  }
  SUBCASE("iterative equals the two-segment RPF")
  {
    const auto rpf = plp_solve_twice<ReservoirProductionFactorLP>(
        rpf_case(c), plp_map_options({}));
    const auto map = plp_solve_twice<OperatingMapLP>(map_case(c, "iterative"),
                                                     plp_map_options({}));
    check_same_plp_plane(map, rpf);
  }
}

TEST_CASE(
    "OperatingMap hydro PLP: a concave two-segment curve with a kink in "
    "range")  // NOLINT
{
  // Same form as PLP's multi-segment entries, with the kink inside the
  // range: pf = 1.2 + 0.0004·V up to 600 hm³, then 1.44 + 0.0001·(V − 600).
  const PlpCurve c {
      .name = "KINK",
      .mean_pf = 1.4,
      .segments =
          {
              {.volume = 0.0, .slope = 0.0004, .constant = 1.2},
              {.volume = 600.0, .slope = 0.0001, .constant = 1.44},
          },
      .emin = 0.0,
      .emax = 1000.0,
      .eini = 300.0,
  };
  const auto pts = plp_points(c.segments, c.emax);
  REQUIRE(pts.size() == 3);
  CHECK(pts[1][0] == doctest::Approx(600.0));
  CHECK(pts[1][1] == doctest::Approx(1.44));

  const auto h = map_case(c, "iterative");
  const auto opts = plp_map_options({});
  SimulationLP sim(h.simulation, opts);
  SystemLP sys(h.system, sim);
  const auto curve = sys.elements<OperatingMapLP>().front().hydro_curve();
  for (const double v : {0.0, 300.0, 600.0, 800.0, 1000.0}) {
    CAPTURE(v);
    CHECK(curve.value(v, 0.0) == doctest::Approx(plp_pf(c.segments, v)));
  }
  CHECK(curve.volume_slope(300.0, 0.0) == doctest::Approx(0.0004));
  CHECK(curve.volume_slope(800.0, 0.0) == doctest::Approx(0.0001));

  const auto rpf = plp_solve_twice<ReservoirProductionFactorLP>(
      rpf_case(c), plp_map_options("taylor"));
  const auto map = plp_solve_twice<OperatingMapLP>(map_case(c, "taylor"),
                                                   plp_map_options({}));
  check_same_plp_plane(map, rpf);
}
