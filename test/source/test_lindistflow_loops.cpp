// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_loops.cpp
 * @brief     LinDistFlow on meshed networks: loop (KVL) rows
 *            (`model_options.ldf_loop_rows`) and radiality per zone
 *            (`Bus.ldf_radial`)
 *
 * Lossless LinDistFlow around a loop of two paths A and B with series
 * impedances Z_A, Z_B (no load between their ends) has
 *   Z_A·conj(S_A) = Z_B·conj(S_B)   (equal drops of w and θ),
 * so the split of the load S_L is the current divider
 *   S_A = S_L·conj(Z_B) / conj(Z_A + Z_B).
 */

#include <complex>
#include <format>
#include <map>
#include <numbers>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace ldf_loops_test
{
namespace
{

struct Case
{
  std::string options {};  ///< extra model_options (leading comma)
  std::string buses {};
  std::string lines {};
  int load_bus {3};
  double lmax {1.0};
};

struct LineFlow
{
  double p {};
  double q {};
  double status {-1.0};  ///< switch status (−1: not switchable)
  double built {-1.0};  ///< installed capacity (−1: no capacity column)
};

struct Result
{
  bool optimal {};
  double obj {};
  int nrows {};
  std::map<Uid, LineFlow> lines {};
};

std::string case_json(const Case& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldfloop",
    "bus_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": {}, "lmax": {},
        "power_factor": 0.8}}
    ],
    "line_array": [{}]
  }}
}})",
      c.options,
      c.buses,
      c.load_bus,
      c.lmax,
      c.lines);
}

Result solve(const Case& c)
{
  auto planning =
      daw::json::from_json<Planning>(case_json(c), StrictParsePolicy);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  Result r;
  r.nrows = static_cast<int>(lp.get_numrows());
  const auto res = lp.resolve();
  r.optimal = res.has_value() && lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& line : system_lp.elements<LineLP>()) {
    LineFlow f;
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto& fn = line.flown_cols_at(scenario, stage);
    if (const auto it = fp.find(buid); it != fp.end()) {
      f.p += sol[it->second];
    }
    if (const auto it = fn.find(buid); it != fn.end()) {
      f.p -= sol[it->second];
    }
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      f.q = sol[it->second];
    }
    if (const auto x = line.ldf_switch_col(scenario, stage)) {
      f.status = sol[*x];
    }
    if (const auto cap = line.capacity_col_at(stage)) {
      f.built = sol[*cap];
    }
    r.lines[line.uid()] = f;
  }
  return r;
}

std::string bus(int uid, std::string_view extra = "")
{
  return std::format(
      R"({{"uid": {0}, "name": "b{0}", "voltage": 10{1}}})", uid, extra);
}

std::string source_bus()
{
  return std::string {
      R"({"uid": 1, "name": "b1", "voltage": 10, "reference_theta": 0})"};
}

std::string line(
    int uid, int a, int b, double r, double x, std::string_view extra = "")
{
  return std::format(
      R"({{"uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
          "voltage": 10, "resistance": {3}, "reactance": {4}{5}}})",
      uid,
      a,
      b,
      r,
      x,
      extra);
}

/// Current divider: share of S_L on path A.
std::complex<double> path_a(std::complex<double> s_load,
                            std::complex<double> z_a,
                            std::complex<double> z_b)
{
  return s_load * std::conj(z_b) / std::conj(z_a + z_b);
}

/// The loop-row options of both forms (angle first, the default).
std::vector<std::string> mesh_forms()
{
  return {
      R"(, "ldf_loop_rows": "auto")",
      R"(, "ldf_loop_rows": "auto", "ldf_mesh_form": "cycle")",
  };
}

}  // namespace
}  // namespace ldf_loops_test

using namespace ldf_loops_test;

TEST_CASE("LinDistFlow loop rows split a ring by impedance")  // NOLINT
{
  // Ring 1–2–3–4–1, load 1 MW / 0.75 MVAr at bus 3.
  // Path A = l1 (1→2) + l2 (2→3), path B = l4 (1→4) + l3 (4→3).
  const std::string buses =
      source_bus() + "," + bus(2) + "," + bus(3) + "," + bus(4);
  const std::string lines = line(1, 1, 2, 1.0, 2.0) + ","
      + line(2, 2, 3, 1.0, 1.0) + "," + line(3, 4, 3, 2.0, 1.0) + ","
      + line(4, 1, 4, 0.5, 3.0);
  const std::complex<double> s_load {1.0, 0.75};
  const auto s_a = path_a(s_load, {2.0, 3.0}, {2.5, 4.0});

  SUBCASE("auto: the current-divider split")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const auto r = solve({
          .options = on,
          .buses = buses,
          .lines = lines,
      });
      REQUIRE(r.optimal);
      CHECK(r.obj == doctest::Approx(50.0));
      CHECK(r.lines.at(Uid {1}).p == doctest::Approx(s_a.real()));
      CHECK(r.lines.at(Uid {1}).q == doctest::Approx(s_a.imag()));
      CHECK(r.lines.at(Uid {2}).p == doctest::Approx(s_a.real()));
      CHECK(r.lines.at(Uid {4}).p == doctest::Approx(1.0 - s_a.real()));
      CHECK(r.lines.at(Uid {4}).q == doctest::Approx(0.75 - s_a.imag()));
      CHECK(r.lines.at(Uid {3}).p == doctest::Approx(1.0 - s_a.real()));
    }
  }

  SUBCASE("off: today's LP; angle adds a row per line, cycle one")
  {
    const auto off = solve({.buses = buses, .lines = lines});
    REQUIRE(off.optimal);
    CHECK(off.obj == doctest::Approx(50.0));
    const auto forms = mesh_forms();
    const auto angle = solve({
        .options = forms[0],
        .buses = buses,
        .lines = lines,
    });
    const auto cycle = solve({
        .options = forms[1],
        .buses = buses,
        .lines = lines,
    });
    CHECK(angle.nrows == off.nrows + 4);
    CHECK(cycle.nrows == off.nrows + 1);
    const auto explicit_off = solve({
        .options = R"(, "ldf_loop_rows": "off")",
        .buses = buses,
        .lines = lines,
    });
    CHECK(explicit_off.nrows == off.nrows);
  }

  SUBCASE("a radial feeder gets no loop row")
  {
    for (const auto& opts : mesh_forms()) {
      CAPTURE(opts);
      const std::string radial = line(1, 1, 2, 1.0, 2.0) + ","
          + line(2, 2, 3, 1.0, 1.0) + "," + line(4, 1, 4, 0.5, 3.0);
      const auto on = solve({
          .options = opts,
          .buses = buses,
          .lines = radial,
      });
      const auto off = solve({.buses = buses, .lines = radial});
      REQUIRE(on.optimal);
      CHECK(on.nrows == off.nrows);
      CHECK(on.lines.at(Uid {1}).p == doctest::Approx(1.0));
    }
  }

  SUBCASE("parallel circuits share by impedance")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const std::string par =
          line(1, 1, 3, 1.0, 2.0) + "," + line(2, 1, 3, 2.0, 1.0);
      const auto r = solve({
          .options = on,
          .buses = source_bus() + "," + bus(3),
          .lines = par,
      });
      REQUIRE(r.optimal);
      const auto s1 = path_a(s_load, {1.0, 2.0}, {2.0, 1.0});
      CHECK(r.lines.at(Uid {1}).p == doctest::Approx(s1.real()));
      CHECK(r.lines.at(Uid {1}).q == doctest::Approx(s1.imag()));
    }
  }
}

TEST_CASE("LinDistFlow loop rows are base-consistent")  // NOLINT
{
  // The ring of the impedance test with buses 2 and 3 at 20 kV: the
  // sections 1→2 and 2→3 (referred to 20 kV, bus_b side) carry 4× the
  // ohms, 4→3 stays at 10 kV (bus_b = 3 is at 20 kV: its ohms ×4 too).
  // Every drop is the same in p.u., so the split must not change; a
  // loop row that mixed the kV bases would move it.
  const auto at = [](int uid, int a, int b, double kv, double r, double x)
  {
    return std::format(
        R"({{"uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
            "voltage": {3}, "resistance": {4}, "reactance": {5}}})",
        uid,
        a,
        b,
        kv,
        r,
        x);
  };
  const std::string buses = source_bus() + ","
      + R"({"uid": 2, "name": "b2", "voltage": 20},)"
      + R"({"uid": 3, "name": "b3", "voltage": 20},)" + bus(4);
  const std::string lines = at(1, 1, 2, 20.0, 4.0, 8.0) + ","
      + at(2, 2, 3, 20.0, 4.0, 4.0) + "," + at(3, 4, 3, 20.0, 8.0, 4.0) + ","
      + at(4, 1, 4, 10.0, 0.5, 3.0);
  const auto s_a = path_a({1.0, 0.75}, {2.0, 3.0}, {2.5, 4.0});
  for (const auto& on : mesh_forms()) {
    CAPTURE(on);
    const auto r = solve({
        .options = on,
        .buses = buses,
        .lines = lines,
    });
    REQUIRE(r.optimal);
    CHECK(r.lines.at(Uid {1}).p == doctest::Approx(s_a.real()));
    CHECK(r.lines.at(Uid {1}).q == doctest::Approx(s_a.imag()));
    CHECK(r.lines.at(Uid {4}).p == doctest::Approx(1.0 - s_a.real()));
  }
}

TEST_CASE("LinDistFlow loop rows with a candidate tie line")  // NOLINT
{
  // Radial 1–2–3 (load at 3); a candidate tie 1–3 closes the loop.
  const std::string buses = source_bus() + "," + bus(2) + ","
      + bus(3, R"(, "vmin_pu": 0.97, "vmax_pu": 1.05)");
  const std::string radial =
      line(1, 1, 2, 2.0, 3.0) + "," + line(2, 2, 3, 2.0, 3.0);
  const auto tie = [](double annual_capcost)
  {
    return std::format(
        R"(, {{"uid": 3, "name": "tie", "bus_a": 1, "bus_b": 3,
              "voltage": 10, "resistance": 1.0, "reactance": 2.0,
              "capacity": 0, "expcap": 10, "expmod": 1,
              "integer_expmod": true, "annual_capcost": {}}})",
        annual_capcost);
  };

  SUBCASE("built: the loop row splits the load")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      // Without the tie w_3 = 1 − 2(4·1 + 6·0.75)/100 = 0.83 < 0.97²: the
      // tie is the only way to serve the load.
      const auto r = solve({
          .options = on,
          .buses = buses,
          .lines = radial + tie(8760.0),
      });
      REQUIRE(r.optimal);
      CHECK(r.lines.at(Uid {3}).built == doctest::Approx(10.0));
      const auto s_tie = path_a({1.0, 0.75}, {1.0, 2.0}, {4.0, 6.0});
      CHECK(r.lines.at(Uid {3}).p == doctest::Approx(s_tie.real()));
      CHECK(r.lines.at(Uid {3}).q == doctest::Approx(s_tie.imag()));
      CHECK(r.lines.at(Uid {1}).p == doctest::Approx(1.0 - s_tie.real()));
    }
  }

  SUBCASE("unbuilt: the loop row is slack")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const std::string loose = source_bus() + "," + bus(2) + "," + bus(3);
      const auto r = solve({
          .options = on,
          .buses = loose,
          .lines = radial + tie(8760.0),
      });
      REQUIRE(r.optimal);
      CHECK(r.lines.at(Uid {3}).built == doctest::Approx(0.0));
      CHECK(r.lines.at(Uid {1}).p == doctest::Approx(1.0));
      CHECK(r.obj == doctest::Approx(50.0));
    }
  }
}

TEST_CASE("LinDistFlow radiality per zone")  // NOLINT
{
  // Meshed ring 1–2–3–4 plus a radial feeder 5–6 fed either from bus 3
  // (l5) or from bus 4 (tie l7); l5 and l7 are switchable.
  const std::string sw = R"(, "switchable": true, "tmax_ab": 5, "tmax_ba": 5)";
  const auto ring_buses = [](std::string_view mark)
  {
    return std::format(R"({{"uid": 1, "name": "b1", "voltage": 10,
              "reference_theta": 0{0}}},)",
                       mark)
        + bus(2, mark) + "," + bus(3, mark) + "," + bus(4, mark);
  };
  const std::string feeder = "," + bus(5) + "," + bus(6);
  const std::string lines = line(1, 1, 2, 1.0, 2.0) + ","
      + line(2, 2, 3, 1.0, 1.0) + "," + line(3, 4, 3, 2.0, 1.0) + ","
      + line(4, 1, 4, 0.5, 3.0) + "," + line(5, 3, 5, 1.0, 1.0, sw) + ","
      + line(6, 5, 6, 1.0, 1.0) + "," + line(7, 4, 6, 1.0, 1.0, sw);
  const std::string radiality = R"(, "ldf_radiality": true)";
  const std::string meshed = R"(, "ldf_radial": false)";

  SUBCASE("unmarked: the fixed ring is not radial")
  {
    CHECK_FALSE(solve({
                          .options = radiality,
                          .buses = ring_buses("") + feeder,
                          .lines = lines,
                          .load_bus = 6,
                      })
                    .optimal);
  }

  SUBCASE("marked meshed: the ring stays, the feeder is radial")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const auto r = solve({
          .options = radiality + on,
          .buses = ring_buses(meshed) + feeder,
          .lines = lines,
          .load_bus = 6,
      });
      REQUIRE(r.optimal);
      CHECK(r.obj == doctest::Approx(50.0));
      CHECK(r.lines.at(Uid {5}).status + r.lines.at(Uid {7}).status
            == doctest::Approx(1.0));
    }
  }

  SUBCASE("without radiality both feeds may close, the loop rows split")
  {
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const auto r = solve({
          .options = on,
          .buses = ring_buses(meshed) + feeder,
          .lines = lines,
          .load_bus = 6,
      });
      REQUIRE(r.optimal);
      CHECK(r.obj == doctest::Approx(50.0));
    }
  }
}

TEST_CASE("LinDistFlow loop rows: phase shift and taps circulate")  // NOLINT
{
  // Two parallel transformers 1→2 (r, x at 10 kV), no load: only φ or
  // an unequal tap drives a flow, the circulating one around the pair.
  //   φ_B:  P_A = φ·V²·x / (2(r² + x²)),   Q_A = −r·P_A / x
  //   t_B:  Q_A = x·(1 − 1/t²)·V² / (4(r² + x²)),   P_A = r·Q_A / x
  constexpr double r = 0.1;
  constexpr double x = 1.0;
  constexpr double v2 = 100.0;
  const std::string buses = source_bus() + "," + bus(2);
  const auto pair = [](std::string_view extra_b)
  { return line(1, 1, 2, r, x) + "," + line(2, 1, 2, r, x, extra_b); };

  SUBCASE("phase shift")
  {
    const double phi = 1.0 * std::numbers::pi / 180.0;
    const double p_a = phi * v2 * x / (2.0 * ((r * r) + (x * x)));
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const auto res = solve({
          .options = on,
          .buses = buses,
          .lines = pair(R"(, "phase_shift_deg": 1.0)"),
          .load_bus = 2,
          .lmax = 0.0,
      });
      REQUIRE(res.optimal);
      CHECK(res.lines.at(Uid {1}).p == doctest::Approx(p_a));
      CHECK(res.lines.at(Uid {2}).p == doctest::Approx(-p_a));
      CHECK(res.lines.at(Uid {1}).q == doctest::Approx(-r * p_a / x));
    }
  }

  SUBCASE("unequal taps")
  {
    constexpr double t = 1.02;
    const double q_a =
        x * (1.0 - (1.0 / (t * t))) * v2 / (4.0 * ((r * r) + (x * x)));
    for (const auto& on : mesh_forms()) {
      CAPTURE(on);
      const auto res = solve({
          .options = on,
          .buses = buses,
          .lines = pair(R"(, "tap_ratio": 1.02)"),
          .load_bus = 2,
          .lmax = 0.0,
      });
      REQUIRE(res.optimal);
      CHECK(res.lines.at(Uid {1}).q == doctest::Approx(q_a));
      CHECK(res.lines.at(Uid {2}).q == doctest::Approx(-q_a));
      CHECK(res.lines.at(Uid {1}).p == doctest::Approx(r * q_a / x));
    }
  }
}

namespace ldf_loops_test
{
namespace
{

/// Bus with an explicit nominal voltage [kV].
std::string vbus(int uid, double kv, std::string_view extra = "")
{
  return std::format(
      R"({{"uid": {0}, "name": "b{0}", "voltage": {1}{2}}})", uid, kv, extra);
}

/// Line with an explicit voltage [kV] (impedance referred to that side).
std::string vline(int uid, int a, int b, double kv, double r, double x)
{
  return std::format(
      R"({{"uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
          "voltage": {3}, "resistance": {4}, "reactance": {5}}})",
      uid,
      a,
      b,
      kv,
      r,
      x);
}

}  // namespace
}  // namespace ldf_loops_test

TEST_CASE("LinDistFlow mixed model: DC zone above the threshold")  // NOLINT
{
  // 110 kV bus 1 (source) – 110 kV bus 2 – transformer – 12 kV bus 3
  // (load 1 MW at pf 0.8: Q = 0.75 MVAr).  ldf_voltage_max = 50 kV:
  // l1 is a DC line, l2 the boundary branch.
  const std::string buses = vbus(1, 110, R"(, "reference_theta": 0)") + ","
      + vbus(2, 110) + "," + vbus(3, 12);
  const std::string lines =
      vline(1, 1, 2, 110, 1.0, 10.0) + "," + vline(2, 2, 3, 12, 0.1, 1.0);
  const auto run = [&](std::string_view extra)
  {
    return solve({
        .options = std::format(R"(, "ldf_voltage_max": 50{})", extra),
        .buses = buses,
        .lines = lines,
    });
  };

  SUBCASE("free boundary Q: the load is served through the boundary")
  {
    const auto r = run(R"(, "ldf_boundary_q": "free")");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(50.0));
    CHECK(r.lines.at(Uid {2}).p == doctest::Approx(1.0));
    CHECK(r.lines.at(Uid {2}).q == doctest::Approx(0.75));
    CHECK(r.lines.at(Uid {1}).p == doctest::Approx(1.0));
    CHECK(r.lines.at(Uid {1}).q == doctest::Approx(0.0));  // no LDF rows
  }

  SUBCASE("default pf band 0.95 cannot carry a pf 0.8 load: shed")
  {
    const auto r = run("");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(1000.0));
    CHECK(r.lines.at(Uid {2}).p == doctest::Approx(0.0).epsilon(1e-6));
  }

  SUBCASE("a wider band (pf 0.7) serves it")
  {
    const auto r = run(R"(, "ldf_boundary_pf": 0.7)");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(50.0));
  }

  SUBCASE("priced boundary Q")
  {
    const auto r =
        run(R"(, "ldf_boundary_q": "free", "ldf_boundary_q_cost": 10)");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(50.0 + (10.0 * 0.75)));
  }

  SUBCASE("Bus.network_model overrides the threshold")
  {
    // bus 2 forced to LinDistFlow: l1 becomes the boundary branch.
    const std::string b2 = vbus(1, 110, R"(, "reference_theta": 0)") + ","
        + vbus(2, 110, R"(, "network_model": "lindistflow")") + ","
        + vbus(3, 12);
    const auto r = solve({
        .options = R"(, "ldf_voltage_max": 50, "ldf_boundary_q": "free")",
        .buses = b2,
        .lines = lines,
    });
    REQUIRE(r.optimal);
    CHECK(r.lines.at(Uid {1}).q == doctest::Approx(0.75));
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow mixed model: a loop through the DC zone, two voltage bases")
{
  // AT: buses 1, 2 at 110 kV joined by l1 (DC, 242 Ω → 0.02 on 110 kV).
  // MT: buses 3, 4 at 12 kV; transformers l2 (1→3), l3 (2→4) and the MT
  // line l4 (3→4), 1.44 Ω → 0.01 each on 12 kV.  Load 1 MW at bus 4.
  // Lossless (r = 0) the split is the DC one:
  //   path A = l2 + l4 (0.02), path B = l1 + l3 (0.03) → P_A = 0.6.
  // Referring l1 to the 12 kV base (242/144 = 1.68) would give 0.988.
  const std::string buses = vbus(1, 110, R"(, "reference_theta": 0)") + ","
      + vbus(2, 110) + "," + vbus(3, 12) + "," + vbus(4, 12);
  const std::string lines = vline(1, 1, 2, 110, 0.0, 242.0) + ","
      + vline(2, 1, 3, 12, 0.0, 1.44) + "," + vline(3, 2, 4, 12, 0.0, 1.44)
      + "," + vline(4, 3, 4, 12, 0.0, 1.44);
  const auto check_split = [](const ldf_loops_test::Result& r)
  {
    REQUIRE(r.optimal);
    CHECK(r.lines.at(Uid {4}).p == doctest::Approx(0.6).epsilon(1e-6));
    CHECK(r.lines.at(Uid {3}).p == doctest::Approx(0.4).epsilon(1e-6));
    CHECK(r.lines.at(Uid {1}).p == doctest::Approx(0.4).epsilon(1e-6));
  };

  SUBCASE("mixed model, angle form")
  {
    check_split(solve({
        .options = R"(, "ldf_voltage_max": 50, "ldf_boundary_q": "free",
                      "ldf_loop_rows": "auto")",
        .buses = buses,
        .lines = lines,
        .load_bus = 4,
    }));
  }

  SUBCASE("all LinDistFlow gives the same split")
  {
    check_split(solve({
        .options = R"(, "ldf_loop_rows": "auto")",
        .buses = buses,
        .lines = lines,
        .load_bus = 4,
    }));
  }
}
