// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow.cpp
 * @brief     Unit tests of the LinDistFlow network model
 *            (`model_options.network_model = "lindistflow"`)
 *
 * Two-bus feeder: slack `s` (|V| = 1 p.u.) —line r, x at 10 kV→ bus `b`
 * with a 1 MW load.  LinDistFlow gives
 *   w_b = w_s/t² − 2(r·P + x·Q)/V²,
 * so every expected value below is a closed-form number.
 */

#include <cmath>
#include <format>
#include <map>
#include <numbers>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct Feeder
{
  std::string model {R"(, "network_model": "lindistflow")"};
  std::string bus_b {};  ///< extra fields of bus b
  std::string line {};  ///< extra fields of the line
  std::string demand {R"(, "power_factor": 0.8)"};
  std::string gens {};  ///< extra generator objects (leading comma)
  std::string lines {};  ///< extra line objects (leading comma)
  std::string arrays {};  ///< extra system arrays (leading comma)
  double lmax {1.0};
};

std::string feeder_json(const Feeder& f)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf2",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10{}}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": {}{}}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0{}}}{}
    ]{}
  }}
}})",
      f.model,
      f.bus_b,
      f.gens,
      f.lmax,
      f.demand,
      f.line,
      f.lines,
      f.arrays);
}

struct Result
{
  bool optimal {};
  double obj {};
  int ncols {};
  double w_s {};
  double w_b {};
  double qflow {};
  double pflow {};
  double pflow_l1 {};  ///< active flow of line uid 1 alone
  double served {};
  double qgen {-1.0};
  double vsqtap {-1.0};
  double steps {-1.0};  ///< capacitor steps in service
  bool has_vsq {};
  bool has_theta {};
  bool has_int {};  ///< the LP carries integer columns
};

Result solve(const Feeder& f)
{
  auto planning = gtopt::test_json::planning_from_json_strict(feeder_json(f));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  Result r;
  r.ncols = static_cast<int>(lp.get_numcols());
  r.has_int = lp.has_integer_cols();
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  r.optimal = lp.is_optimal();
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();

  const auto& buses = system_lp.elements<BusLP>();
  for (const auto& bus : buses) {
    const auto& w = bus.vsq_cols_at(scenario, stage);
    if (const auto it = w.find(buid); it != w.end()) {
      r.has_vsq = true;
      (bus.uid() == Uid {1} ? r.w_s : r.w_b) = sol[it->second];
    }
    r.has_theta =
        r.has_theta || bus.lookup_theta_col(scenario, stage, buid).has_value();
  }
  for (const auto& line : system_lp.elements<LineLP>()) {
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      r.qflow = sol[it->second];
    }
    const auto& y = line.vsqtap_cols_at(scenario, stage);
    if (const auto it = y.find(buid); it != y.end()) {
      r.vsqtap = sol[it->second];
    }
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto& fn = line.flown_cols_at(scenario, stage);
    double p = 0.0;
    if (const auto it = fp.find(buid); it != fp.end()) {
      p += sol[it->second];
    }
    if (const auto it = fn.find(buid); it != fn.end()) {
      p -= sol[it->second];
    }
    r.pflow += p;
    if (line.uid() == Uid {1}) {
      r.pflow_l1 = p;
    }
  }
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    if (gen.uid() == Uid {1}) {
      continue;
    }
    const auto& q = gen.qgen_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      r.qgen = sol[it->second];
    }
  }
  for (const auto& cap : system_lp.elements<CapacitorLP>()) {
    const auto& n = cap.steps_cols_at(scenario, stage);
    if (const auto it = n.find(buid); it != n.end()) {
      r.steps = sol[it->second];
    }
  }
  r.served = r.pflow;  // single load, lossless line
  return r;
}

}  // namespace

TEST_CASE("reactive_ratio of a signed power factor")  // NOLINT
{
  CHECK(reactive_ratio(1.0) == doctest::Approx(0.0));
  CHECK(reactive_ratio(0.0) == doctest::Approx(0.0));
  CHECK(reactive_ratio(1.5) == doctest::Approx(0.0));
  CHECK(reactive_ratio(0.8) == doctest::Approx(0.75));
  CHECK(reactive_ratio(-0.8) == doctest::Approx(-0.75));
  CHECK(reactive_ratio(0.6) == doctest::Approx(4.0 / 3.0));
}

TEST_CASE("network_model option")  // NOLINT
{
  PlanningOptions po;
  SUBCASE("default is dc, Kirchhoff unchanged")
  {
    const PlanningOptionsLP o(po);
    CHECK(o.network_model() == NetworkModel::dc);
    CHECK(o.use_kirchhoff());
    CHECK_FALSE(o.use_lindistflow());
    CHECK(o.mva_polygon_sides() == 8);
  }
  SUBCASE("lindistflow turns the DC angle rows off")
  {
    po.model_options.network_model = "lindistflow";
    po.model_options.mva_polygon_sides = 0;
    const PlanningOptionsLP o(po);
    CHECK(o.network_model() == NetworkModel::lindistflow);
    CHECK_FALSE(o.use_kirchhoff());
    CHECK(o.use_lindistflow());
    CHECK(o.mva_polygon_sides() == 0);
  }
  SUBCASE("single bus disables lindistflow; unknown name falls back")
  {
    po.model_options.network_model = "lindistflow";
    po.model_options.use_single_bus = true;
    CHECK_FALSE(PlanningOptionsLP(po).use_lindistflow());
    po.model_options.network_model = "acopf";
    po.model_options.use_single_bus = false;
    CHECK(PlanningOptionsLP(po).network_model() == NetworkModel::dc);
  }
  SUBCASE("merge and covers")
  {
    ModelOptions a;
    ModelOptions b;
    b.network_model = "lindistflow";
    b.mva_polygon_sides = 12;
    CHECK(b.has_any());
    CHECK_FALSE(a.covers(b));
    a.merge(b);
    CHECK(a.network_model.value_or("") == "lindistflow");
    CHECK(a.mva_polygon_sides.value_or(0) == 12);
  }
}

TEST_CASE("LinDistFlow two-bus feeder")  // NOLINT
{
  SUBCASE("dc default builds no LinDistFlow columns")
  {
    const auto r = solve(Feeder {.model = "", .demand = ""});
    CHECK(r.optimal);
    CHECK_FALSE(r.has_vsq);
    CHECK(r.qflow == doctest::Approx(0.0));
  }

  SUBCASE("voltage drop with a lagging load")
  {
    // Q = 0.75; w_b = 1 − 2(1·1 + 2·0.75)/100 = 0.95.
    const auto r = solve(Feeder {});
    REQUIRE(r.optimal);
    CHECK(r.has_vsq);
    CHECK_FALSE(r.has_theta);
    CHECK(r.w_s == doctest::Approx(1.0));
    CHECK(r.pflow == doctest::Approx(1.0));
    CHECK(r.qflow == doctest::Approx(0.75));
    CHECK(r.w_b == doctest::Approx(0.95));
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("leading load raises the voltage")
  {
    // Q = −0.75; w_b = 1 − 2(1 − 1.5)/100 = 1.01.
    const auto r = solve(Feeder {.demand = R"(, "power_factor": -0.8)"});
    REQUIRE(r.optimal);
    CHECK(r.qflow == doctest::Approx(-0.75));
    CHECK(r.w_b == doctest::Approx(1.01));
  }

  SUBCASE("unity load: resistive drop only")
  {
    const auto r = solve(Feeder {.demand = ""});
    REQUIRE(r.optimal);
    CHECK(r.qflow == doctest::Approx(0.0));
    CHECK(r.w_b == doctest::Approx(0.98));
  }

  SUBCASE("shunt capacitor supplies the load's reactive power")
  {
    // Q = 0.75(1 − w_b), w_b = 0.98 − 0.04·Q  →  w_b = 0.95/0.97.
    const auto r = solve(Feeder {.bus_b = R"(, "shunt_q": 0.75)"});
    REQUIRE(r.optimal);
    const double w = 0.95 / 0.97;
    CHECK(r.w_b == doctest::Approx(w));
    CHECK(r.qflow == doctest::Approx(0.75 * (1.0 - w)));
  }

  SUBCASE("vmin is met by local reactive support")
  {
    // vmin 0.98 → w_b ≥ 0.9604 → 2(1 + 2(0.75 − q))/100 ≤ 0.0396
    // → q ≥ 0.26 from the local var source.
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
        .gens = R"(, {"uid": 2, "name": "var", "bus": 2, "pmax": 0,
                     "qmin": 0, "qmax": 1})",
    });
    REQUIRE(r.optimal);
    CHECK(r.w_b >= 0.9604 - 1e-7);
    CHECK(r.qgen >= 0.26 - 1e-7);
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("vmin without support sheds load")
  {
    // w_b = 1 − 0.05·P ≥ 0.9604 → P ≤ 0.792.
    const auto r = solve(Feeder {.bus_b = R"(, "vmin_pu": 0.98)"});
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.792));
    CHECK(r.obj == doctest::Approx((0.792 * 50.0) + (0.208 * 1000.0)));
  }

  SUBCASE("fixed tap ratio")
  {
    // w_b = 1/0.95² − 0.05.
    const auto r = solve(Feeder {.line = R"(, "tap_ratio": 0.95)"});
    REQUIRE(r.optimal);
    CHECK(r.w_b == doctest::Approx((1.0 / (0.95 * 0.95)) - 0.05));
  }

  SUBCASE("optimised tap restores the voltage")
  {
    // vmin 1.0 → y = w_s/t² ≥ 1.05 → t ≤ 0.9759, inside [0.9, 1.1].
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 1.0)",
        .line = R"(, "tap_ratio_min": 0.9, "tap_ratio_max": 1.1)",
    });
    REQUIRE(r.optimal);
    CHECK(r.w_b >= 1.0 - 1e-7);
    CHECK(r.vsqtap >= 1.05 - 1e-7);
    CHECK(r.vsqtap <= (1.0 / 0.81) + 1e-7);
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("tap range too narrow sheds load")
  {
    // y ≤ 1/0.99² = 1.0203; w_b = y − 0.05·P ≥ 1 → P ≤ 0.4061.
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 1.0)",
        .line = R"(, "tap_ratio_min": 0.99, "tap_ratio_max": 1.01)",
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(((1.0 / (0.99 * 0.99)) - 1.0) / 0.05));
  }
}

TEST_CASE("LinDistFlow MVA polygon")  // NOLINT
{
  SUBCASE("inside the circle: no effect")
  {
    // S = |0.8 + j0.6| = 1.0, polygon circumscribes the circle.
    const auto r = solve(
        Feeder {.line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)", .lmax = 0.8});
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.8));
  }

  SUBCASE("octagon binds above the rating")
  {
    // P = 0.9, Q = 0.675: the 45° side cos·P + sin·Q ≤ 1 binds →
    // P(1 + 0.75)/√2 = 1 → P = √2/1.75.
    const auto r = solve(
        Feeder {.line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)", .lmax = 0.9});
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(std::numbers::sqrt2 / 1.75));
  }

  SUBCASE("sides = 0 keeps only the active-power limit")
  {
    const auto r = solve(Feeder {
        .model = R"(, "network_model": "lindistflow", "mva_polygon_sides": 0)",
        .line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)",
        .lmax = 0.9,
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.9));
  }

  SUBCASE("expansion sizes the MVA rating")
  {
    // capacity 0 + modules of 0.1 MVA: the octagon needs
    // S ≥ (0.8 + 0.6)/√2 = 0.98995 → 10 modules (continuous: 9.8995).
    const auto r = solve(Feeder {
        .line = R"(, "capacity": 0, "expcap": 0.1, "expmod": 20,
                   "annual_capcost": 8760)",
        .lmax = 0.8,
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.8));
    const double s = 1.4 / std::numbers::sqrt2;
    CHECK(r.obj == doctest::Approx((0.8 * 50.0) + s).epsilon(1e-6));
  }

  SUBCASE("inscribed polygon keeps S within the rating")
  {
    // pf 0.8 (Q = 0.75·P): the 45° side binds at radius cos(π/8) →
    // P = cos(π/8)·√2/1.75, and |S| = 1.25·P ≤ 1 (circumscribed: 0.8,
    // |S| = 1.0, and up to 1/cos(π/8) at a vertex).
    const double c8 = std::cos(std::numbers::pi / 8.0);
    const auto r = solve(Feeder {
        .model = R"(, "network_model": "lindistflow",
                    "mva_polygon_inscribed": true)",
        .line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)",
        .lmax = 0.9,
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(c8 * std::numbers::sqrt2 / 1.75));
    CHECK(std::hypot(r.pflow, r.qflow) <= 1.0 + 1e-9);
    // explicit false = the historical circumscribed polygon
    const auto off = solve(Feeder {
        .model = R"(, "network_model": "lindistflow",
                    "mva_polygon_inscribed": false)",
        .line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)",
        .lmax = 0.9,
    });
    REQUIRE(off.optimal);
    CHECK(off.served == doctest::Approx(std::numbers::sqrt2 / 1.75));
  }

  SUBCASE("inscribed polygon sizes the expansion by 1/cos(pi/n)")
  {
    const auto r = solve(Feeder {
        .model = R"(, "network_model": "lindistflow",
                    "mva_polygon_inscribed": true)",
        .line = R"(, "capacity": 0, "expcap": 0.1, "expmod": 20,
                   "annual_capcost": 8760)",
        .lmax = 0.8,
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.8));
    const double s =
        1.4 / std::numbers::sqrt2 / std::cos(std::numbers::pi / 8.0);
    CHECK(r.obj == doctest::Approx((0.8 * 50.0) + s).epsilon(1e-6));
  }

  SUBCASE("integer expansion modules")
  {
    const auto r = solve(Feeder {
        .line = R"(, "capacity": 0, "expcap": 0.1, "expmod": 20,
                   "annual_capcost": 8760, "integer_expmod": true)",
        .lmax = 0.8,
    });
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx((0.8 * 50.0) + 1.0).epsilon(1e-6));
  }
}

TEST_CASE("LinDistFlow candidate line (disjunctive big-M)")  // NOLINT
{
  // Parallel candidate l2 (same r, x as l): built, the drop halves:
  // w_b = 1 − 0.025 = 0.975 ≥ 0.98² → the 1 MW load is served.
  const auto candidate = [](double annual_capcost, bool integer = true)
  {
    return std::format(
        R"(, {{"uid": 2, "name": "l2", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": 1.0, "reactance": 2.0,
              "capacity": 0, "expcap": 5, "expmod": 1,
              "integer_expmod": {}, "annual_capcost": {}}})",
        integer,
        annual_capcost);
  };
  SUBCASE("built when cheaper than shedding")
  {
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
        .lines = candidate(8760.0 / 5.0),
    });
    REQUIRE(r.optimal);
    CHECK(r.w_b == doctest::Approx(0.975));
    CHECK(r.obj == doctest::Approx(50.0 + 1.0));
  }
  SUBCASE("unbuilt candidate does not tie the bus voltages")
  {
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
        .lines = candidate(1.0e9),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.792));
    CHECK(r.w_b == doctest::Approx(0.9604));
  }
  SUBCASE("LP relaxation: a fraction of the circuit, a fraction of the drop")
  {
    // Continuous module α = C/5.  The two drops sum to
    // 0.02·1 + 0.04·0.75 = 0.05; l carries at most w_a − w_b ≤ 0.0396,
    // so l2 must take z₂ ≥ 0.0104 and the hull row z₂ ≤ M·α with
    // M = max(1 − 0.9604, 1.1025 − 1) = 0.1025 prices α ≥ 0.10146
    // (the MVA polygon alone would accept α ≈ 0.05).
    const auto r = solve(Feeder {
        .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
        .lines = candidate(8760.0 / 5.0, false),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
    CHECK(r.w_b == doctest::Approx(0.9604));
    CHECK(r.obj == doctest::Approx(50.0 + (0.0104 / 0.1025)));
  }
}

TEST_CASE("LinDistFlow replacement alternative (reconductoring)")  // NOLINT
{
  // Line l (r = 1, x = 2 Ω, rated 5 MVA) drops 0.05 p.u.² at the full
  // load: w_b = 0.95 < 0.98².  An alternative that `replaces` l swaps
  // the section's impedance instead of adding a parallel circuit.
  const auto alt = [](int uid, double r, double x, double annual_capcost)
  {
    return std::format(
        R"(, {{"uid": {0}, "name": "alt{0}", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": {1}, "reactance": {2},
              "capacity": 0, "expcap": 5, "expmod": 1,
              "integer_expmod": true,
              "annual_capcost": {3}, "replaces": "l"}})",
        uid,
        r,
        x,
        annual_capcost);
  };
  const std::string rated = R"(, "tmax_ab": 5, "tmax_ba": 5)";
  const std::string vband = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)";

  SUBCASE("built: the new impedance replaces the old one")
  {
    // r = 0.4, x = 0.8: drop 2(0.4 + 0.8·0.75)/100 = 0.02 → w_b = 0.98.
    // A parallel circuit would give the l ∥ alt drop 0.0143 instead.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = rated,
        .lines = alt(2, 0.4, 0.8, 8760.0 / 5.0),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
    CHECK(r.pflow_l1 == doctest::Approx(0.0));
    CHECK(r.w_b == doctest::Approx(0.98));
    CHECK(r.obj == doctest::Approx(50.0 + 1.0));
  }

  SUBCASE("too expensive: the old line stays in service")
  {
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = rated,
        .lines = alt(2, 0.4, 0.8, 1.0e9),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.792));
    CHECK(r.pflow_l1 == doctest::Approx(0.792));
    CHECK(r.w_b == doctest::Approx(0.9604));
  }

  SUBCASE("two alternatives: at most one is built")
  {
    // Each alternative alone drops 0.04·s → s ≤ 0.99; both in parallel
    // would serve the full load, but Σα ≤ 1 forbids building both.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = rated,
        .lines =
            alt(2, 0.8, 1.6, 8760.0 / 5.0) + alt(3, 0.8, 1.6, 8760.0 / 5.0),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.99));
    CHECK(r.pflow_l1 == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx((50.0 * 0.99) + 1.0 + (1000.0 * 0.01)));
  }

  SUBCASE("an unrated line cannot be replaced")
  {
    CHECK_THROWS(solve(Feeder {
        .bus_b = vband,
        .lines = alt(2, 0.4, 0.8, 8760.0 / 5.0),
    }));
  }

  SUBCASE("dc model ignores replaces")
  {
    const auto r = solve(Feeder {
        .model = "",
        .line = rated,
        .lines = alt(2, 0.4, 0.8, 1.0e9),
    });
    REQUIRE(r.optimal);
    // no voltage rows; `replaces` changes nothing in the DC LP: the
    // same candidate without it gives the same optimum
    CHECK_FALSE(r.has_vsq);
    auto parallel = alt(2, 0.4, 0.8, 1.0e9);
    parallel.erase(parallel.find(R"(, "replaces": "l")"),
                   std::string_view {R"(, "replaces": "l")"}.size());
    const auto plain = solve(Feeder {
        .model = "",
        .line = rated,
        .lines = parallel,
    });
    REQUIRE(plain.optimal);
    CHECK(r.obj == doctest::Approx(plain.obj));
  }
}

TEST_CASE("LinDistFlow replacement hull form")  // NOLINT
{
  // Same feeder as the reconductoring test: l (r = 1, x = 2 Ω) drops
  // 0.05·s, the alternative (r = 0.4, x = 0.8) 0.02·s; vmin 0.98 needs a
  // drop ≤ 0.0396.
  const auto alt = [](int uid, double cost, bool integer)
  {
    return std::format(
        R"(, {{"uid": {0}, "name": "alt{0}", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": 0.4, "reactance": 0.8,
              "capacity": 0, "expcap": 5, "expmod": 1{1},
              "annual_capcost": {2}, "replaces": "l"}})",
        uid,
        integer ? R"(, "integer_expmod": true)" : "",
        cost);
  };
  const std::string rated = R"(, "tmax_ab": 5, "tmax_ba": 5)";
  const std::string vband = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)";
  const std::string big_m = R"(, "network_model": "lindistflow")";
  const std::string hull =
      R"(, "network_model": "lindistflow", "ldf_disjunction": "hull")";
  const auto run = [&](const std::string& model, const std::string& lines)
  {
    return solve(Feeder {
        .model = model,
        .bus_b = vband,
        .line = rated,
        .lines = lines,
    });
  };

  SUBCASE("binary: the same MIP optimum as big_m")
  {
    for (const auto& lines :
         {
             alt(2, 8760.0 / 5.0, true),
             alt(2, 1.0e9, true),
             alt(2, 8760.0 / 5.0, true) + alt(3, 8760.0 / 5.0, true),
         })
    {
      const auto a = run(big_m, lines);
      const auto b = run(hull, lines);
      REQUIRE(a.optimal);
      REQUIRE(b.optimal);
      CHECK(b.obj == doctest::Approx(a.obj));
      CHECK(b.w_b == doctest::Approx(a.w_b));
      CHECK(b.served == doctest::Approx(a.served));
    }
  }

  SUBCASE("LP: the hull bound is tighter than big_m")
  {
    // big_m relaxes the old drop row by M·α and lets a sliver of α carry
    // flow on the alternative with its drop row relaxed by M·(1 − α);
    // the hull keeps one exact drop over the split flows.
    const auto lines = alt(2, 8760.0 / 5.0, false);
    const auto a = run(big_m, lines);
    const auto b = run(hull, lines);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    const auto mip = run(big_m, alt(2, 8760.0 / 5.0, true));
    REQUIRE(mip.optimal);
    CHECK(a.served == doctest::Approx(1.0));
    CHECK(b.served == doctest::Approx(1.0));
    CHECK(b.obj > a.obj + 0.02);  // α ≥ 0.069 against α ≥ 0.036
    CHECK(b.obj <= mip.obj + 1e-9);
    // the hull keeps the physical drop: w_b ≥ vmin² with the split flows
    CHECK(b.w_b >= (0.98 * 0.98) - 1e-9);
  }

  SUBCASE("taps that differ fall back to big_m")
  {
    const auto lines = std::string {R"(, {"uid": 2, "name": "alt2",
        "bus_a": 1, "bus_b": 2, "voltage": 10, "resistance": 0.4,
        "reactance": 0.8, "tap_ratio": 1.02, "capacity": 0, "expcap": 5,
        "expmod": 1, "integer_expmod": true, "annual_capcost": 1752,
        "replaces": "l"})"};
    const auto a = run(big_m, lines);
    const auto b = run(hull, lines);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    CHECK(b.obj == doctest::Approx(a.obj));
    CHECK(b.ncols == a.ncols);
  }

  SUBCASE("default big_m: the LP is unchanged by the option machinery")
  {
    const auto lines = alt(2, 8760.0 / 5.0, false);
    const auto a = run(big_m, lines);
    const auto c =
        run(R"(, "network_model": "lindistflow", "ldf_disjunction": "big_m")",
            lines);
    REQUIRE(a.optimal);
    REQUIRE(c.optimal);
    CHECK(c.obj == doctest::Approx(a.obj));
    CHECK(c.ncols == a.ncols);
  }
}

TEST_CASE("LinDistFlow reactive series losses")  // NOLINT
{
  // Q = 0.75 MVAr through l (r = 1 Ω, 10 kV, rated 5 MVA): r·Q²/V² =
  // 0.005625 MW exactly; 16 secant segments of h = 5/16 give
  // 0.01·(PWL of Q² at 0.75) = 0.01·0.5859375.
  const std::string rated = R"(, "tmax_ab": 5, "tmax_ba": 5)";
  const auto run = [&](std::string_view extra)
  {
    return solve(Feeder {
        .model = std::format(R"(, "network_model": "lindistflow"{})", extra),
        .line = rated,
    });
  };
  const auto off = run("");
  REQUIRE(off.optimal);

  SUBCASE("secant segments on |Q|, half the loss at each end")
  {
    const auto r = run(R"(, "ldf_q_loss_segments": 16)");
    REQUIRE(r.optimal);
    CHECK(r.obj - off.obj == doctest::Approx(50.0 * 0.01 * 0.5859375));
    // the line also carries the half of the loss drawn at bus b
    CHECK(r.pflow == doctest::Approx(1.0 + (0.01 * 0.5859375 / 2.0)));
    // the loss is above the exact value (secant), and within one segment
    CHECK(r.obj - off.obj >= (50.0 * 0.005625) - 1e-9);
  }

  SUBCASE("the guard: the same optimum, a direction binary per block")
  {
    const auto r = run(R"(, "ldf_q_loss_segments": 16)");
    const auto g =
        run(R"(, "ldf_q_loss_segments": 16, "ldf_q_loss_guard": true)");
    REQUIRE(r.optimal);
    REQUIRE(g.optimal);
    CHECK(g.obj == doctest::Approx(r.obj));
    CHECK(g.ncols == r.ncols + 1);
  }

  SUBCASE("lossless mode: no active loss to inflate at a negative price")
  {
    const auto solve_neg = [&](std::string_view extra)
    {
      return solve(Feeder {
          .model = std::format(
              R"(, "network_model": "lindistflow",
                  "ldf_q_loss_segments": 16{})",
              extra),
          .line = rated,
          .gens = R"(, {"uid": 2, "name": "neg", "bus": 1, "gcost": -10,
                        "pmax": 100})",
      });
    };
    const auto lossy = solve_neg("");
    const auto clean = solve_neg(R"(, "lossless": true)");
    REQUIRE(lossy.optimal);
    REQUIRE(clean.optimal);
    CHECK(lossy.obj < -10.0 - 1e-3);
    CHECK(clean.obj == doctest::Approx(-10.0));
    CHECK(clean.ncols < lossy.ncols);
  }

  SUBCASE("an unrated line gets no reactive losses")
  {
    const auto r = solve(Feeder {
        .model =
            R"(, "network_model": "lindistflow", "ldf_q_loss_segments": 16)",
    });
    REQUIRE(r.optimal);
    CHECK(r.ncols == solve(Feeder {}).ncols);
  }
}

TEST_CASE("LinDistFlow per-circuit big-M")  // NOLINT
{
  const auto alt = [](int uid, double r, double x, bool integer)
  {
    return std::format(
        R"(, {{"uid": {0}, "name": "alt{0}", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": {1}, "reactance": {2},
              "capacity": 0, "expcap": 5, "expmod": 1{3},
              "annual_capcost": 1752, "replaces": "l"}})",
        uid,
        r,
        x,
        integer ? R"(, "integer_expmod": true)" : "");
  };
  const std::string rated = R"(, "tmax_ab": 5, "tmax_ba": 5)";
  // a wide band: the bounds M is (1.1² − 0.9²) = 0.4, the circuit M
  // of l is hypot(0.02, 0.04)·5/cos(π/8) = 0.242
  const std::string vband = R"(, "vmin_pu": 0.9, "vmax_pu": 1.1)";
  const auto run = [&](std::string_view extra, const std::string& lines)
  {
    return solve(Feeder {
        .model = std::format(R"(, "network_model": "lindistflow"{})", extra),
        .bus_b = vband,
        .line = rated,
        .lines = lines,
    });
  };
  const std::string circuit = R"(, "ldf_big_m": "circuit")";

  SUBCASE("binary: the same optimum")
  {
    for (const auto& lines :
         {
             alt(2, 0.4, 0.8, true),
             alt(2, 0.4, 0.8, true) + alt(3, 0.2, 0.4, true),
         })
    {
      const auto a = run("", lines);
      const auto b = run(circuit, lines);
      REQUIRE(a.optimal);
      REQUIRE(b.optimal);
      CHECK(b.obj == doctest::Approx(a.obj));
      CHECK(b.w_b == doctest::Approx(a.w_b));
    }
  }

  SUBCASE("LP: the bound is never weaker")
  {
    const auto lines = alt(2, 0.4, 0.8, false) + alt(3, 0.2, 0.4, false);
    const auto a = run("", lines);
    const auto b = run(circuit, lines);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    CHECK(b.obj >= a.obj - 1e-9);
    CHECK(b.ncols == a.ncols);
  }
}

TEST_CASE("LinDistFlow capacitor bank")  // NOLINT
{
  // Bus b draws 1 MW + 0.75 MVAr; the drop is 0.02·P + 0.04·(0.75 − Qc)
  // with Qc = q_step·n·vmin² the bank's injection.
  const auto bank = [](std::string_view fields)
  {
    return std::format(
        R"(, "capacitor_array": [{{"uid": 1, "name": "c", "bus": 2{}}}])",
        fields);
  };
  const std::string vband = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)";

  SUBCASE("fixed bank: the whole bank in service")
  {
    // No vmin: Qc = 0.5 → w_b = 1 − 0.02 − 0.04·0.25 = 0.97.
    const auto r = solve(Feeder {.arrays = bank(R"(, "capacity": 0.5)")});
    REQUIRE(r.optimal);
    CHECK(r.steps == doctest::Approx(1.0));
    CHECK(r.qflow == doctest::Approx(0.25));
    CHECK(r.w_b == doctest::Approx(0.97));
  }

  SUBCASE("switched steps: enough steps to hold vmin")
  {
    // 0.02 + 0.04·(0.75 − 0.25·0.9604·n) ≤ 0.0396 → n ≥ 1.083 → 2 steps.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .arrays = bank(R"(, "capacity": 1.0, "q_step": 0.25,
                          "switched": true)"),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
    CHECK(r.steps >= 2.0 - 1e-6);
    CHECK(std::abs(r.steps - std::round(r.steps)) < 1e-6);
  }

  SUBCASE("one step only: the rest is shed")
  {
    // 0.05·s − 0.04·0.25·0.9604 ≤ 0.0396 → s = 0.049204/0.05.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .arrays = bank(R"(, "capacity": 0.25, "q_step": 0.25,
                          "switched": true)"),
    });
    REQUIRE(r.optimal);
    CHECK(r.steps == doctest::Approx(1.0));
    CHECK(r.served == doctest::Approx(0.049204 / 0.05));
  }

  SUBCASE("investment: the cheapest bank that holds vmin")
  {
    // 0.9604·K ≥ 0.26 → K ≥ 0.2707 → two 0.25 MVAr modules at
    // 8760 $/MVAr-yr (1 $/MVAr in the 1 h block).
    const auto r = solve(Feeder {
        .bus_b = vband,
        .arrays = bank(R"(, "capacity": 0, "expcap": 0.25, "expmod": 4,
                          "integer_expmod": true, "annual_capcost": 8760)"),
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(50.0 + 0.5));
  }

  SUBCASE("dc model: no reactive balance, no steps")
  {
    const auto r =
        solve(Feeder {.model = "", .arrays = bank(R"(, "capacity": 0.5)")});
    REQUIRE(r.optimal);
    CHECK(r.steps == doctest::Approx(-1.0));
    CHECK(r.served == doctest::Approx(1.0));
  }
}

TEST_CASE("LinDistFlow discrete taps")  // NOLINT
{
  // Band 1.0 ≤ |V_b| ≤ 1.08 (w_b ∈ [1, 1.1664]); w_b = 1/t² − 0.05·P.
  const std::string vband = R"(, "vmin_pu": 1.0, "vmax_pu": 1.08)";
  SUBCASE("continuous tap serves the load")
  {
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = R"(, "tap_ratio_min": 0.9, "tap_ratio_max": 1.1)",
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
  }
  SUBCASE("five positions: t = 0.95 is the one that fits")
  {
    // t = 0.95 → w_b = 1.1080 − 0.05 = 1.058; t = 1 → 0.95 < 1;
    // t = 0.9 → 1.1846 > 1.1664.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = R"(, "tap_ratio_min": 0.9, "tap_ratio_max": 1.1,
                    "tap_steps": 4)",
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(1.0));
    CHECK(r.vsqtap == doctest::Approx(1.0 / (0.95 * 0.95)));
  }
  SUBCASE("three positions: no tap fits, the load is shed")
  {
    // {0.9, 1.0, 1.1}: t = 1 forces P = 0; t = 0.9 needs P ≥ 1.36.
    const auto r = solve(Feeder {
        .bus_b = vband,
        .line = R"(, "tap_ratio_min": 0.9, "tap_ratio_max": 1.1,
                    "tap_steps": 2)",
    });
    REQUIRE(r.optimal);
    CHECK(r.served == doctest::Approx(0.0));
    CHECK(r.vsqtap == doctest::Approx(1.0));
  }
}

TEST_CASE("LinDistFlow integers relax under continuous_phases")  // NOLINT
{
  const std::string relaxed =
      R"(, "network_model": "lindistflow", "continuous_phases": "all")";

  SUBCASE("switched capacitor steps become continuous")
  {
    // 0.02 + 0.04·(0.75 − 0.25·0.9604·n) ≤ 0.0396 → n ≥ 1.083: the
    // integer bank needs 2 steps; the relaxed count is any n >= 1.083
    // (steps are free, so the LP may sit anywhere above).
    const std::string bank =
        R"(, "capacitor_array": [{"uid": 1, "name": "c", "bus": 2,
             "capacity": 1.0, "q_step": 0.25, "switched": true}])";
    const std::string vband = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)";
    const auto mip = solve(Feeder {.bus_b = vband, .arrays = bank});
    const auto lp =
        solve(Feeder {.model = relaxed, .bus_b = vband, .arrays = bank});
    REQUIRE(mip.optimal);
    REQUIRE(lp.optimal);
    CHECK(mip.has_int);
    CHECK_FALSE(lp.has_int);
    CHECK(lp.served == doctest::Approx(1.0));
    CHECK(lp.steps >= ((0.75 - (0.0196 / 0.04)) / (0.25 * 0.9604)) - 1e-6);
  }

  SUBCASE("discrete tap selectors become continuous")
  {
    // {0.9, 1.0, 1.1}: no position serves the load (see "LinDistFlow
    // discrete taps"); the relaxation mixes 1/t² of 0.9 and 1.0 and
    // serves it, a lower bound of the integer problem.
    const std::string vband = R"(, "vmin_pu": 1.0, "vmax_pu": 1.08)";
    const std::string taps = R"(, "tap_ratio_min": 0.9, "tap_ratio_max": 1.1,
                    "tap_steps": 2)";
    const auto mip = solve(Feeder {.bus_b = vband, .line = taps});
    const auto lp =
        solve(Feeder {.model = relaxed, .bus_b = vband, .line = taps});
    REQUIRE(mip.optimal);
    REQUIRE(lp.optimal);
    CHECK(mip.has_int);
    CHECK_FALSE(lp.has_int);
    CHECK(mip.served == doctest::Approx(0.0));
    CHECK(lp.served == doctest::Approx(1.0));
    CHECK(lp.obj <= mip.obj + 1e-9);
  }

  SUBCASE("switch status becomes continuous")
  {
    const std::string vband = R"(, "vmin_pu": 0.9, "vmax_pu": 1.1)";
    const std::string sw = R"(, "switchable": true, "tmax_ab": 5,
                    "tmax_ba": 5)";
    const auto mip = solve(Feeder {.bus_b = vband, .line = sw});
    const auto lp =
        solve(Feeder {.model = relaxed, .bus_b = vband, .line = sw});
    REQUIRE(mip.optimal);
    REQUIRE(lp.optimal);
    CHECK(mip.has_int);
    CHECK_FALSE(lp.has_int);
    CHECK(lp.obj == doctest::Approx(mip.obj));
  }
}

namespace
{

/// Three-bus mesh: source s(1), b(2), c(3); 1 MW + 0.75 MVAr at c,
/// vmin_pu(c) = 0.97 (w_c ≥ 0.9409).  Each line drops 0.05 at the full
/// load: the direct 1–3 path holds vmin, the 1–2–3 path (0.1) does not.
/// `lines` is the whole line_array body.
struct MeshResult
{
  bool optimal {};
  double obj {};
  std::map<Uid, double> status {};  ///< switch column per line uid
};

MeshResult solve_mesh(std::string_view model, std::string_view lines)
{
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "network_model": "lindistflow"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "mesh3",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}},
      {{"uid": 3, "name": "c", "voltage": 10, "vmin_pu": 0.97}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 3, "lmax": 1, "power_factor": 0.8}}
    ],
    "line_array": [{}]
  }}
}})",
      model,
      lines);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  MeshResult r;
  const auto res = lp.resolve();
  r.optimal = res.has_value() && lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (const auto x = line.ldf_switch_col(scenario, stage)) {
      r.status[line.uid()] = sol[*x];
    }
  }
  return r;
}

std::string mesh_line(int uid, int a, int b, std::string_view extra = "")
{
  return std::format(
      R"({{"uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
          "voltage": 10, "resistance": 1.0, "reactance": 2.0,
          "tmax_ab": 5, "tmax_ba": 5{3}}})",
      uid,
      a,
      b,
      extra);
}

}  // namespace

TEST_CASE("LinDistFlow reconfiguration and radiality")  // NOLINT
{
  const std::string sw = R"(, "switchable": true)";
  const std::string radial = R"(, "ldf_radiality": true)";

  SUBCASE("radiality keeps exactly one of the two tie lines")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3, sw) + ","
        + mesh_line(3, 2, 3, sw);
    const auto r = solve_mesh(radial, lines);
    REQUIRE(r.optimal);
    REQUIRE(r.status.size() == 2);
    CHECK(r.status.at(Uid {2}) + r.status.at(Uid {3}) == doctest::Approx(1.0));
    // Only the direct path 1–3 holds vmin: it is the one kept closed.
    CHECK(r.status.at(Uid {2}) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("the only path to c stays closed")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3, sw);
    const auto r = solve_mesh(radial, lines);
    REQUIRE(r.optimal);
    CHECK(r.status.at(Uid {2}) == doctest::Approx(1.0));
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("a fixed mesh is not radial")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3) + ","
        + mesh_line(3, 2, 3);
    CHECK_FALSE(solve_mesh(radial, lines).optimal);
    CHECK(solve_mesh("", lines).optimal);
  }

  SUBCASE("parallel circuits of one bus pair are one edge")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 2, 3) + ","
        + mesh_line(3, 2, 3);
    CHECK(solve_mesh(radial, lines).optimal);
  }

  SUBCASE("hull form: switchable lines keep their big-M rows")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3, sw) + ","
        + mesh_line(3, 2, 3, sw);
    const auto a = solve_mesh(radial, lines);
    const auto b = solve_mesh(
        std::string {radial} + R"(, "ldf_disjunction": "hull")", lines);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    CHECK(b.obj == doctest::Approx(a.obj));
    CHECK(b.status.at(Uid {2}) == doctest::Approx(a.status.at(Uid {2})));
  }

  SUBCASE("every radiality form and the per-edge flow bounds agree")
  {
    const auto ties = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3, sw) + ","
        + mesh_line(3, 2, 3, sw);
    const auto mesh = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3) + ","
        + mesh_line(3, 2, 3);
    const auto base = solve_mesh(radial, ties);
    REQUIRE(base.optimal);
    for (const std::string form :
         {
             R"(, "ldf_radiality_form": "scf", "ldf_big_m": "circuit")",
             R"(, "ldf_radiality_form": "st_scf")",
             R"(, "ldf_radiality_form": "st_scf", "ldf_big_m": "circuit")",
             R"(, "ldf_radiality_form": "mcf_st")",
         })
    {
      CAPTURE(form);
      const auto r = solve_mesh(std::string {radial} + form, ties);
      REQUIRE(r.optimal);
      CHECK(r.obj == doctest::Approx(base.obj));
      CHECK(r.status.at(Uid {2}) == doctest::Approx(1.0));
      CHECK(r.status.at(Uid {3}) == doctest::Approx(0.0));
      CHECK_FALSE(solve_mesh(std::string {radial} + form, mesh).optimal);
    }
  }

  SUBCASE("without radiality both ties may close")
  {
    const auto lines = mesh_line(1, 1, 2) + "," + mesh_line(2, 1, 3, sw) + ","
        + mesh_line(3, 2, 3, sw);
    const auto r = solve_mesh("", lines);
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(50.0));
  }
}

TEST_CASE("LinDistFlow vmin margin")  // NOLINT
{
  // vmin 0.98 + margin 0.01: w_b ≥ 0.99² → 0.05·P ≤ 1 − 0.9801.
  const auto r = solve(Feeder {
      .model = R"(, "network_model": "lindistflow", "ldf_vmin_margin": 0.01)",
      .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
  });
  REQUIRE(r.optimal);
  CHECK(r.served == doctest::Approx((1.0 - 0.9801) / 0.05));
  CHECK(r.w_b == doctest::Approx(0.9801));
  const auto base = solve(Feeder {
      .bus_b = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)",
  });
  REQUIRE(base.optimal);
  CHECK(base.served == doctest::Approx(0.792));
}

TEST_CASE("LinDistFlow vmax margin")  // NOLINT
{
  // A leading load (Q = −0.75·P) lifts its bus: w_b = 1 + 0.01·P.
  // vmax 1.003 → P ≤ (1.003² − 1)/0.01; margin 0.002 → vmax 1.001.
  const std::string bus_b = R"(, "vmin_pu": 0.95, "vmax_pu": 1.003)";
  const std::string leading = R"(, "power_factor": -0.8)";
  const auto base = solve(Feeder {.bus_b = bus_b, .demand = leading});
  REQUIRE(base.optimal);
  CHECK(base.served == doctest::Approx(((1.003 * 1.003) - 1.0) / 0.01));
  const auto r = solve(Feeder {
      .model = R"(, "network_model": "lindistflow", "ldf_vmax_margin": 0.002)",
      .bus_b = bus_b,
      .demand = leading,
  });
  REQUIRE(r.optimal);
  CHECK(r.served == doctest::Approx(((1.001 * 1.001) - 1.0) / 0.01));
  CHECK(r.w_b == doctest::Approx(1.001 * 1.001));
  // the margin leaves vmin alone and vice versa
  const auto both = solve(Feeder {
      .model = R"(, "network_model": "lindistflow",
                  "ldf_vmax_margin": 0.002, "ldf_vmin_margin": 0.01)",
      .bus_b = bus_b,
      .demand = leading,
  });
  REQUIRE(both.optimal);
  CHECK(both.served == doctest::Approx(r.served));
}

TEST_CASE("LinDistFlow switchable line guard rails")  // NOLINT
{
  // an unrated switchable line has no polygon to open: rejected
  CHECK_THROWS(solve(Feeder {.line = R"(, "switchable": true)"}));
}

namespace
{

/// Three-bus feeder s → b (load) → c (shunt capacitor only): line b-c
/// is a structural dead end (no active injection beyond it), line s-b
/// is one-way s → b.
std::string dead_end_feeder_json(std::string_view mode)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "network_model": "lindistflow",
      "line_direction_mode": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf3",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}},
      {{"uid": 3, "name": "c", "voltage": 10, "shunt_q": 0.5}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 1.0, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "sb", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}},
      {{"uid": 2, "name": "bc", "bus_a": 2, "bus_b": 3, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}
    ]
  }}
}})",
      mode);
}

struct DeadEndResult
{
  bool optimal {};
  double obj {};
  bool bc_has_qflow {};
  double sb_flow_lowb {};  ///< lower bound of the s→b flow column
};

DeadEndResult solve_dead_end(std::string_view mode)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(dead_end_feeder_json(mode));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  DeadEndResult r;
  r.optimal = lp.is_optimal();
  r.obj = r.optimal ? lp.get_obj_value_raw() : 0.0;
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (line.uid() == Uid {2}) {
      r.bc_has_qflow = line.qflow_cols_at(scenario, stage).contains(buid);
    } else {
      // A one-way s → b line keeps only the forward direction: its
      // flow column (signed under the loss-free mode) gets lowb >= 0.
      const auto& fp = line.flowp_cols_at(scenario, stage);
      const auto it = fp.find(buid);
      REQUIRE(it != fp.end());
      r.sb_flow_lowb = lp.get_col_low()[it->second];
    }
  }
  return r;
}

}  // namespace

TEST_CASE(
    "LinDistFlow line_direction_mode structural keeps dead ends")  // NOLINT
{
  // A dead-end line carries no active flow but still feeds the shunt's
  // reactive power and couples w_c: dropping it would leave
  // `B_c w_c = 0` with w_c >= vmin² (infeasible).
  const auto off = solve_dead_end("off");
  REQUIRE(off.optimal);
  CHECK(off.sb_flow_lowb < 0.0);  // bidirectional without the option

  const auto st = solve_dead_end("structural");
  REQUIRE(st.optimal);
  CHECK(st.obj == doctest::Approx(off.obj));
  CHECK(st.bc_has_qflow);  // dead end kept under LinDistFlow
  CHECK(st.sb_flow_lowb >= 0.0);  // one-way s → b still applied
}

namespace
{

/// Three-bus feeder s → b (load) → c (shunt capacitor + an expensive
/// inject-only generator), every line rated: line b-c is one-way
/// c → b (`ba`) under `line_direction_mode = structural`, so it has
/// only reverse flow columns; the MVA polygon must still let the shunt's
/// reactive power through it.
std::string one_way_ba_feeder_json(std::string_view mode)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "network_model": "lindistflow",
      "line_direction_mode": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf3ba",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}},
      {{"uid": 3, "name": "c", "voltage": 10, "shunt_q": 0.5}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "pv", "bus": 3, "gcost": 100, "pmax": 0.5}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 1.0, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "sb", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0, "tmax_ab": 5, "tmax_ba": 5}},
      {{"uid": 2, "name": "bc", "bus_a": 2, "bus_b": 3, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0, "tmax_ab": 5, "tmax_ba": 5}}
    ]
  }}
}})",
      mode);
}

struct OneWayBaResult
{
  bool optimal {};
  double obj {};
  double bc_flow_uppb {};  ///< upper bound of the b→c flow column
  double bc_qflow {};
};

OneWayBaResult solve_one_way_ba(std::string_view mode)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(one_way_ba_feeder_json(mode));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  OneWayBaResult r;
  r.optimal = lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = lp.get_obj_value_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto sol = lp.get_col_sol();
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (line.uid() != Uid {2}) {
      continue;
    }
    // Loss-free mode: one SIGNED flow column; one-way c → b is [-T, 0].
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto fit = fp.find(buid);
    REQUIRE(fit != fp.end());
    r.bc_flow_uppb = lp.get_col_upp()[fit->second];
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      r.bc_qflow = sol[it->second];
    }
  }
  return r;
}

}  // namespace

TEST_CASE("LinDistFlow one-way BA line keeps its MVA rating")  // NOLINT
{
  // Regression: the MVA polygon summed only the forward flow columns'
  // ratings, so a one-way B→A line (reverse columns only) got a zero
  // rating that forced P = Q = 0 and made the shunt's Q infeasible.
  const auto off = solve_one_way_ba("off");
  REQUIRE(off.optimal);

  const auto st = solve_one_way_ba("structural");
  REQUIRE(st.optimal);
  CHECK(st.bc_flow_uppb <= 0.0);  // one-way c → b applied
  CHECK(st.obj == doctest::Approx(off.obj));
  CHECK(std::abs(st.bc_qflow) > 1e-3);  // the shunt's Q flows through b-c
}
