// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_power_scale_mode.cpp — `model_options.power_scale_mode = "area"`:
// per-area power base for LinDistFlow zones.
//
// A 3 MW, 12.47 kV feeder hangs off a 100 MW-class transmission bus
// (mixed model, `ldf_voltage_max = 50` kV).  `area` scales every power
// column of the feeder by s_a = 1 / median(|kr| + |kx|) (power of two);
// the LP is an exact change of variable, so the objective, the LMPs and
// the flows must match `off` to 1e-9, while the matrix range shrinks.

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace power_scale_test
{
namespace
{

// T1 (220 kV, cheap g1) -- l12 (100 MW) -- T2 (220 kV, dear g2, 150 MW
// load).  Transformer l13 (T1 -> F0, 12.47 kV) feeds the radial feeder
// F0 - F1 - F2 - F3 with 1 MW loads at F1..F3 (pf 0.95) and a 0.5 MW PV
// at F3.  The source generator g1 carries a 1e4 MW sentinel capacity.
constexpr std::string_view ps_feeder_json = R"json({
  "options": {
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "ldf_voltage_max": 50, "ldf_boundary_q": "free",
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "feeder_behind_tx",
    "bus_array": [
      {"uid": 1, "name": "t1", "voltage": 220, "reference_theta": 0},
      {"uid": 2, "name": "t2", "voltage": 220},
      {"uid": 3, "name": "f0", "voltage": 12.47,
       "vmin_pu": 0.95, "vmax_pu": 1.05},
      {"uid": 4, "name": "f1", "voltage": 12.47,
       "vmin_pu": 0.95, "vmax_pu": 1.05},
      {"uid": 5, "name": "f2", "voltage": 12.47,
       "vmin_pu": 0.95, "vmax_pu": 1.05},
      {"uid": 6, "name": "f3", "voltage": 12.47,
       "vmin_pu": 0.95, "vmax_pu": 1.05}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "t1", "gcost": 20, "pmax": 10000,
       "capacity": 10000, "qmin": -100, "qmax": 100},
      {"uid": 2, "name": "g2", "bus": "t2", "gcost": 60, "pmax": 300,
       "capacity": 300, "qmin": -100, "qmax": 100},
      {"uid": 3, "name": "pv", "bus": "f3", "gcost": 0, "pmax": 0.5,
       "capacity": 0.5, "qmin": 0, "qmax": 0}
    ],
    "demand_array": [
      {"uid": 1, "name": "dt2", "bus": "t2", "lmax": [[150.0]]},
      {"uid": 2, "name": "d1", "bus": "f1", "lmax": [[1.0]],
       "power_factor": 0.95},
      {"uid": 3, "name": "d2", "bus": "f2", "lmax": [[1.0]],
       "power_factor": 0.95},
      {"uid": 4, "name": "d3", "bus": "f3", "lmax": [[1.0]],
       "power_factor": 0.95}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": "t1", "bus_b": "t2",
       "voltage": 220, "resistance": 0, "reactance": 40,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "tr13", "bus_a": "t1", "bus_b": "f0",
       "voltage": 12.47, "resistance": 0.05, "reactance": 1.5,
       "tmax_ab": 10, "tmax_ba": 10},
      {"uid": 3, "name": "f01", "bus_a": "f0", "bus_b": "f1",
       "voltage": 12.47, "resistance": 0.3, "reactance": 0.5,
       "tmax_ab": 10000, "tmax_ba": 10000},
      {"uid": 4, "name": "f12", "bus_a": "f1", "bus_b": "f2",
       "voltage": 12.47, "resistance": 0.4, "reactance": 0.45,
       "tmax_ab": 10000, "tmax_ba": 10000},
      {"uid": 5, "name": "f23", "bus_a": "f2", "bus_b": "f3",
       "voltage": 12.47, "resistance": 0.5, "reactance": 0.4,
       "tmax_ab": 10000, "tmax_ba": 10000}
    ]
  }
})json";

struct PsRun
{
  bool ok {false};  ///< solve succeeded
  double obj {0.0};
  double ratio {0.0};  ///< max/min |A| after equilibration
  std::map<std::string, double> sol;  ///< every named column (physical)
  std::map<std::string, double> lmps;  ///< bus balance duals
  std::map<std::string, double> scales;  ///< "Class.var.uid" -> scale
  std::optional<double> f01_tmax;  ///< f01 tmax_ab after the pre-pass
};

[[nodiscard]] PsRun ps_solve_feeder(
    std::optional<std::string> mode,
    std::optional<std::string> equilibration = std::nullopt)
{
  Planning planning;
  planning.merge(parse_planning_json(ps_feeder_json));
  planning.options.model_options.power_scale_mode = std::move(mode);
  if (equilibration) {
    planning.options.lp_matrix_options.equilibration_method =
        enum_from_name<LpEquilibrationMethod>(*equilibration);
  }
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  flat_opts.compute_stats = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  if (!planning_lp.resolve().has_value()) {
    return {};
  }
  auto& li = planning_lp.systems().front().front().linear_interface();
  PsRun run;
  run.ok = true;
  run.obj = li.get_obj_value();
  run.ratio = li.lp_stats_max_abs() / li.lp_stats_min_abs();
  const auto sol = li.get_col_sol();
  for (const auto& [name, idx] : li.col_name_map()) {
    // Lines: net flow f = flowp - flown (a lossless line may carry both
    // directions at once, a degenerate split).
    if (name.starts_with("line_flown_")) {
      run.sol["line_flowp_" + std::string {name.substr(11)}] -=
          sol[value_of(idx)];
    } else {
      run.sol[std::string {name}] += sol[value_of(idx)];
    }
  }
  const auto& popts = planning_lp.planning().options;
  for (const auto& vs : popts.variable_scales) {
    run.scales[vs.class_name + "." + vs.variable + "."
               + std::to_string(vs.uid)] = vs.scale;
  }
  for (const auto& line : planning_lp.planning().system.line_array) {
    if (line.name == "f01" && line.tmax_ab
        && std::holds_alternative<Real>(*line.tmax_ab))
    {
      run.f01_tmax = std::get<Real>(*line.tmax_ab);
    }
  }
  const auto duals = li.get_row_dual();
  for (const auto& [name, idx] : li.row_name_map()) {
    if (name.starts_with("bus_balance")) {
      run.lmps[std::string {name}] = duals[value_of(idx)];
    }
  }
  return run;
}

}  // namespace
}  // namespace power_scale_test

using namespace power_scale_test;

TEST_CASE("power_scale_mode area is an exact change of variable")  // NOLINT
{
  const auto off = ps_solve_feeder(std::nullopt);
  const auto off2 = ps_solve_feeder("off");
  const auto area = ps_solve_feeder("area");
  REQUIRE(off.ok);
  REQUIRE(off2.ok);
  REQUIRE(area.ok);

  SUBCASE("off is the default")
  {
    CHECK(off2.obj == doctest::Approx(off.obj).epsilon(1e-12));
    CHECK(off2.ratio == doctest::Approx(off.ratio).epsilon(1e-12));
  }

  SUBCASE("objective, LMPs and every column match to 1e-9")
  {
    // g1 serves the feeder (3 − 0.5 MW) and 100 MW to t2; g2 the rest.
    CHECK(off.obj == doctest::Approx((20.0 * 102.5) + (60.0 * 50.0)));
    CHECK(area.obj == doctest::Approx(off.obj).epsilon(1e-9));
    REQUIRE(area.lmps.size() == off.lmps.size());
    for (const auto& [name, v] : off.lmps) {
      CHECK(area.lmps.at(name) == doctest::Approx(v).epsilon(1e-9));
    }
    REQUIRE(area.sol.size() == off.sol.size());
    for (const auto& [name, v] : off.sol) {
      INFO(name);
      CHECK(area.sol.at(name) == doctest::Approx(v).epsilon(1e-9));
    }
  }

  SUBCASE("feeder columns scaled, transmission columns not")
  {
    CHECK(off.scales.empty());
    // k = 2(r + x)/V² of f01, f12, f23: median 2·0.85/12.47² = 1.09e-2,
    // s_a = 1/k = 91.5 -> 128 (nearest power of two).
    const double s_a = 128.0;
    CHECK(area.scales.at("Line.flowp.3") == doctest::Approx(s_a));
    CHECK(area.scales.at("Line.qflow.5") == doctest::Approx(s_a));
    CHECK(area.scales.at("Generator.generation.3") == doctest::Approx(s_a));
    CHECK(area.scales.at("Demand.load.2") == doctest::Approx(s_a));
    // Transformer (boundary): the larger of the two bases.
    CHECK(area.scales.at("Line.flowp.2") == doctest::Approx(s_a));
    // Transmission keeps 1 (no entry).
    CHECK_FALSE(area.scales.contains("Line.flowp.1"));
    CHECK_FALSE(area.scales.contains("Generator.generation.1"));
    CHECK_FALSE(area.scales.contains("Demand.load.1"));
    // Feeder line sentinels clamped to 100x (3 MW load + 0.5 MW PV).
    CHECK(area.f01_tmax.value_or(0.0) == doctest::Approx(350.0));
    CHECK(off.f01_tmax.value_or(0.0) == doctest::Approx(10000.0));
  }

  SUBCASE("coefficient range shrinks")
  {
    MESSAGE("max/min |A| off " << off.ratio << ", area " << area.ratio);
    CHECK(area.ratio < off.ratio);
  }
}

TEST_CASE("power_scale_mode area without equilibration")  // NOLINT
{
  const auto off = ps_solve_feeder(std::nullopt, "none");
  const auto area = ps_solve_feeder("area", "none");
  REQUIRE(off.ok);
  REQUIRE(area.ok);
  CHECK(area.obj == doctest::Approx(off.obj).epsilon(1e-9));
  for (const auto& [name, v] : off.lmps) {
    CHECK(area.lmps.at(name) == doctest::Approx(v).epsilon(1e-9));
  }
  // Without equilibration the feeder balance rows carry s_a = 128 next
  // to the O(1) voltage-drop entries: the range grows.  `area` relies on
  // the default row equilibration (row_max / Ruiz) to balance the rows.
  MESSAGE("no equilibration: max/min |A| off " << off.ratio << ", area "
                                               << area.ratio);
}

TEST_CASE("power_scale_mode area is a no-op on a DC network")  // NOLINT
{
  std::string json {ps_feeder_json};
  const std::string from = R"("network_model": "lindistflow",)";
  json.replace(json.find(from), from.size(), "");
  Planning p1;
  p1.merge(parse_planning_json(json));
  Planning p2 = p1;
  p2.options.model_options.power_scale_mode = "area";
  PlanningLP lp1(std::move(p1));
  PlanningLP lp2(std::move(p2));
  REQUIRE(lp1.resolve().has_value());
  REQUIRE(lp2.resolve().has_value());
  CHECK(lp2.planning().options.variable_scales.empty());
  CHECK(lp2.systems().front().front().linear_interface().get_obj_value()
        == doctest::Approx(
            lp1.systems().front().front().linear_interface().get_obj_value()));
}

TEST_CASE("power_scale_mode area logs the areas in a fixed order")  // NOLINT
{
  // Two LinDistFlow feeders behind t1 and t2: two scaled areas.  The
  // per-area scales live in an ordered map, so the per-area log lines
  // follow the bus order of the area roots, not a hash order.
  constexpr std::string_view second_feeder = R"json({
    "system": {
      "bus_array": [
        {"uid": 7, "name": "h0", "voltage": 12.47,
         "vmin_pu": 0.95, "vmax_pu": 1.05},
        {"uid": 8, "name": "h1", "voltage": 12.47,
         "vmin_pu": 0.95, "vmax_pu": 1.05}
      ],
      "demand_array": [
        {"uid": 5, "name": "dh1", "bus": "h1", "lmax": [[1.0]],
         "power_factor": 0.95}
      ],
      "line_array": [
        {"uid": 6, "name": "tr27", "bus_a": "t2", "bus_b": "h0",
         "voltage": 12.47, "resistance": 0.05, "reactance": 1.5,
         "tmax_ab": 10, "tmax_ba": 10},
        {"uid": 7, "name": "h01", "bus_a": "h0", "bus_b": "h1",
         "voltage": 12.47, "resistance": 0.4, "reactance": 0.45,
         "tmax_ab": 10000, "tmax_ba": 10000}
      ]
    }
  })json";
  Planning planning;
  planning.merge(parse_planning_json(ps_feeder_json));
  planning.merge(parse_planning_json(second_feeder));
  planning.options.model_options.power_scale_mode = "area";

  const auto buses = planning.system.bus_array;
  const gtopt::test::LogCapture logs;
  const PlanningLP planning_lp(std::move(planning));

  std::vector<std::size_t> bus_pos;
  for (const auto& m : logs.messages()) {
    constexpr std::string_view kTag = "area of bus '";
    const auto p = m.find(kTag);
    if (p == std::string::npos) {
      continue;
    }
    const auto start = p + kTag.size();
    const auto name = m.substr(start, m.find('\'', start) - start);
    const auto it = std::ranges::find(buses, name, &Bus::name);
    REQUIRE(it != buses.end());
    bus_pos.push_back(static_cast<std::size_t>(it - buses.begin()));
  }
  CAPTURE(bus_pos.size());
  REQUIRE(bus_pos.size() == 2);
  CHECK(std::ranges::is_sorted(bus_pos));
}
