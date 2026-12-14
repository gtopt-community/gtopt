// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_energy_equivalent_factor.cpp
 * @brief     Validation-time fill of `energy_equivalent_factor`
 *
 * Rules (energy_equivalent_factor.hpp): reservoir = downstream chain sum of
 * per-plant average production factors (max branch at splits, through
 * downstream reservoirs) / flow_conversion_rate; LNG = mean 1/heat_rate;
 * storages = output efficiency; else 1 with a warning; explicit wins.
 */
#include <algorithm>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double eef_fcr = Reservoir::default_flow_conversion_rate;

[[nodiscard]] System eef_parse_system(std::string_view json)
{
  return daw::json::from_json<System>(json);
}

/// j1 (R1) --ww1[T1 pf 2]--> j2 (R2) --ww2[T2 pf mean(1,3) x eff 0.5]-->
/// j3 --built-in T3 pf 0.5--> sink.   A run-of-river T4 (flow mode,
/// pf 50) and a pumping waterway j2 -> j5 [T5 pf 100] must not count.
constexpr std::string_view eef_chain_json = R"({
  "name": "chain",
  "junction_array": [
    {"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2"},
    {"uid": 3, "name": "j3"}, {"uid": 5, "name": "j5"}
  ],
  "waterway_array": [
    {"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2},
    {"uid": 2, "name": "ww2", "junction_a": "j2", "junction_b": "j3"},
    {"uid": 3, "name": "wwp", "junction_a": 2, "junction_b": 5},
    {"uid": 4, "name": "ww5", "junction_a": 5}
  ],
  "turbine_array": [
    {"uid": 1, "name": "t1", "waterway": 1, "generator": 1,
     "production_factor": 2.0},
    {"uid": 2, "name": "t2", "waterway": "ww2", "generator": 2,
     "production_factor": [1.0, 3.0], "efficiency": 0.5},
    {"uid": 3, "name": "t3", "junction_a": 3, "generator": 3,
     "production_factor": 0.5},
    {"uid": 4, "name": "t4", "flow": 1, "generator": 4,
     "production_factor": 50.0},
    {"uid": 5, "name": "t5", "waterway": 4, "generator": 5,
     "production_factor": 100.0}
  ],
  "pump_array": [
    {"uid": 1, "name": "p1", "waterway": 3, "demand": 1}
  ],
  "reservoir_array": [
    {"uid": 1, "name": "r1", "junction": 1},
    {"uid": 2, "name": "r2", "junction": "j2"}
  ]
})";

}  // namespace

TEST_CASE(
    "energy_equivalent_factor - 3-plant chain through a reservoir")  // NOLINT
{
  auto sys = eef_parse_system(eef_chain_json);
  // r1: T1 (2) + T2 (mean 2 x 0.5 = 1) + T3 (0.5) = 3.5 MW/(m3/s).
  CHECK(reservoir_chain_energy_factor(sys, 0)
        == doctest::Approx(3.5 / eef_fcr));
  // r2 (downstream): T2 + T3 = 1.5; the pump branch to T5 is excluded.
  CHECK(reservoir_chain_energy_factor(sys, 1)
        == doctest::Approx(1.5 / eef_fcr));

  const auto summary = fill_energy_equivalent_factors(sys);
  CHECK(summary.filled == 2);
  CHECK(summary.fallback == 0);
  CHECK(sys.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(3.5 / eef_fcr));
  CHECK(sys.reservoir_array[1].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.5 / eef_fcr));
}

TEST_CASE(
    "energy_equivalent_factor - bifurcation takes the largest branch")  // NOLINT
{
  // j1 splits: A -> sink through a pf-1 plant; B -> j4 (no plant) -> C ->
  // sink through a pf-3 plant.  The chain value is max(1, 0 + 3) = 3.
  auto sys = eef_parse_system(R"({
    "name": "split",
    "junction_array": [{"uid": 1, "name": "j1"}, {"uid": 4, "name": "j4"}],
    "waterway_array": [
      {"uid": 1, "name": "a", "junction_a": 1},
      {"uid": 2, "name": "b", "junction_a": 1, "junction_b": 4},
      {"uid": 3, "name": "c", "junction_a": 4}
    ],
    "turbine_array": [
      {"uid": 1, "name": "ta", "waterway": 1, "generator": 1,
       "production_factor": 1.0},
      {"uid": 3, "name": "tc", "waterway": 3, "generator": 3,
       "production_factor": 3.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "r", "junction": 1, "flow_conversion_rate": 1.0}
    ]
  })");
  CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(3.0));
}

TEST_CASE(
    "energy_equivalent_factor - a cycle does not depend on the order")  // NOLINT
{
  // Bogota-like loop: r_up -> [T up pf 1] -> j_e.  j_e (Espi-Alic) exits
  // through T e (pf 2) to j_down or, with no plant, to j_m (Muna); j_m
  // exits through T m (pf 4) to j_down and spills back to j_e through a
  // pf-0.7 plant.  j_down -> T down (pf 0.5) -> sink.
  //   j_down 0.5;  j_m = max(4 + 0.5, 0.7 + (2 + 0.5)) = 4.5;
  //   j_e = max(2 + 0.5, 0 + 4.5) = 4.5;  r_up = 1 + 4.5 = 5.5.
  // The memoised walk cut the cycle at j_m when r_m came first and cached
  // j_e = 2.5, so r_up got 3.5.
  constexpr std::string_view junctions_fwd =
      R"([{"uid": 1, "name": "j_up"}, {"uid": 2, "name": "j_e"},
          {"uid": 3, "name": "j_m"}, {"uid": 4, "name": "j_down"}])";
  constexpr std::string_view junctions_rev =
      R"([{"uid": 4, "name": "j_down"}, {"uid": 3, "name": "j_m"},
          {"uid": 2, "name": "j_e"}, {"uid": 1, "name": "j_up"}])";
  constexpr std::string_view reservoirs_fwd =
      R"([{"uid": 1, "name": "r_up", "junction": "j_up",
           "flow_conversion_rate": 1.0},
          {"uid": 2, "name": "r_e", "junction": "j_e",
           "flow_conversion_rate": 1.0},
          {"uid": 3, "name": "r_m", "junction": "j_m",
           "flow_conversion_rate": 1.0}])";
  constexpr std::string_view reservoirs_rev =
      R"([{"uid": 3, "name": "r_m", "junction": "j_m",
           "flow_conversion_rate": 1.0},
          {"uid": 2, "name": "r_e", "junction": "j_e",
           "flow_conversion_rate": 1.0},
          {"uid": 1, "name": "r_up", "junction": "j_up",
           "flow_conversion_rate": 1.0}])";
  const auto make = [](std::string_view junctions, std::string_view reservoirs)
  {
    return eef_parse_system(std::format(R"({{
      "name": "cycle",
      "junction_array": {},
      "waterway_array": [
        {{"uid": 1, "name": "w_up", "junction_a": "j_up",
          "junction_b": "j_e"}},
        {{"uid": 2, "name": "w_em", "junction_a": "j_e",
          "junction_b": "j_m"}},
        {{"uid": 3, "name": "w_me", "junction_a": "j_m",
          "junction_b": "j_e"}}
      ],
      "turbine_array": [
        {{"uid": 1, "name": "t_up", "waterway": "w_up", "generator": 1,
          "production_factor": 1.0}},
        {{"uid": 2, "name": "t_e", "junction_a": "j_e",
          "junction_b": "j_down", "generator": 2, "production_factor": 2.0}},
        {{"uid": 3, "name": "t_m", "junction_a": "j_m",
          "junction_b": "j_down", "generator": 3, "production_factor": 4.0}},
        {{"uid": 4, "name": "t_spill", "waterway": "w_me", "generator": 4,
          "production_factor": 0.7}},
        {{"uid": 5, "name": "t_down", "junction_a": "j_down",
          "generator": 5, "production_factor": 0.5}}
      ],
      "reservoir_array": {}
    }})",
                                        junctions,
                                        reservoirs));
  };
  const auto factor = [](const System& sys, std::string_view name)
  {
    for (const auto& rsv : sys.reservoir_array) {
      if (rsv.name == name) {
        return rsv.energy_equivalent_factor.value_or(-1.0);
      }
    }
    return -1.0;
  };

  for (const auto& [junctions, reservoirs] :
       {
           std::pair {junctions_fwd, reservoirs_fwd},
           std::pair {junctions_fwd, reservoirs_rev},
           std::pair {junctions_rev, reservoirs_fwd},
           std::pair {junctions_rev, reservoirs_rev},
       })
  {
    auto sys = make(junctions, reservoirs);
    const auto summary = fill_energy_equivalent_factors(sys);
    CHECK(summary.filled == 3);
    CHECK(factor(sys, "r_up") == doctest::Approx(5.5));
    CHECK(factor(sys, "r_e") == doctest::Approx(4.5));
    CHECK(factor(sys, "r_m") == doctest::Approx(4.5));
  }

  // One fresh walk per reservoir agrees with the shared one.
  const auto sys = make(junctions_rev, reservoirs_rev);
  CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(4.5));
  CHECK(reservoir_chain_energy_factor(sys, 1) == doctest::Approx(4.5));
  CHECK(reservoir_chain_energy_factor(sys, 2) == doctest::Approx(5.5));
}

TEST_CASE("energy_equivalent_factor - in-cycle plants count once")  // NOLINT
{
  // j_a -> [pf 3] -> j_b -> [pf 1] -> j_a, j_b -> [pf 2] -> sink.
  // From j_a: 3 + max(2, 1 + cut) = 5; from j_b: max(2, 1 + 3 + cut) = 4.
  auto sys = eef_parse_system(R"({
    "name": "loop",
    "junction_array": [{"uid": 1, "name": "j_a"}, {"uid": 2, "name": "j_b"}],
    "waterway_array": [
      {"uid": 1, "name": "ab", "junction_a": 1, "junction_b": 2},
      {"uid": 2, "name": "ba", "junction_a": 2, "junction_b": 1},
      {"uid": 3, "name": "out", "junction_a": 2}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t_ab", "waterway": 1, "generator": 1,
       "production_factor": 3.0},
      {"uid": 2, "name": "t_ba", "waterway": 2, "generator": 2,
       "production_factor": 1.0},
      {"uid": 3, "name": "t_out", "waterway": 3, "generator": 3,
       "production_factor": 2.0}
    ],
    "reservoir_array": [
      {"uid": 2, "name": "r_b", "junction": 2, "flow_conversion_rate": 1.0},
      {"uid": 1, "name": "r_a", "junction": 1, "flow_conversion_rate": 1.0}
    ]
  })");
  CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(4.0));
  CHECK(reservoir_chain_energy_factor(sys, 1) == doctest::Approx(5.0));
  std::ignore = fill_energy_equivalent_factors(sys);
  CHECK(sys.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(4.0));
  CHECK(sys.reservoir_array[1].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(5.0));
}

TEST_CASE("energy_equivalent_factor - head curve: mean factor first")  // NOLINT
{
  auto sys = eef_parse_system(R"({
    "name": "curve",
    "junction_array": [{"uid": 1, "name": "j1"}],
    "waterway_array": [{"uid": 1, "name": "w", "junction_a": 1}],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": 1, "generator": 1,
       "production_factor": 9.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "r", "junction": 1, "flow_conversion_rate": 1.0,
       "eini": 150}
    ],
    "reservoir_production_factor_array": [
      {"uid": 1, "name": "pf", "turbine": 1, "reservoir": 1,
       "mean_production_factor": 7.0,
       "segments": [
         {"volume": 0, "slope": 0.01, "constant": 1.0},
         {"volume": 100, "slope": 0.005, "constant": 2.0},
         {"volume": 200, "slope": 0.0, "constant": 3.0}
       ]}
    ]
  })");
  // An explicit mean_production_factor wins over the curve and the
  // turbine's 9.
  CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(7.0));

  SUBCASE("no segments: the element's mean_production_factor")
  {
    sys.reservoir_production_factor_array[0].segments.clear();
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(7.0));
  }

  SUBCASE("mean 0: the curve at eini, not the mean of the constants")
  {
    sys.reservoir_production_factor_array[0].mean_production_factor = 0.0;
    // min(1 + 0.01*150, 2 + 0.005*50, 3 + 0) = min(2.5, 2.25, 3) = 2.25;
    // the plain mean of the constants would be 2.
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(2.25));
  }
}

namespace
{

/// CANUTILLAR head curve from plp_2y (plpcenre.dat): pf(V) =
/// min(-0.274 + 0.00958 (V - 89.9), 1.88), mean_production_factor 2.0.
/// The plain mean of the constants (0.803) was the old, wrong value.
/// @p mean_pf nullopt leaves the JSON key absent (unset).
[[nodiscard]] System eef_canutillar(std::string_view reservoir_extra,
                                    std::optional<double> mean_pf)
{
  auto sys = eef_parse_system(std::string(R"({
    "name": "canutillar",
    "junction_array": [{"uid": 1, "name": "j1"}],
    "waterway_array": [{"uid": 1, "name": "w", "junction_a": 1}],
    "turbine_array": [
      {"uid": 1, "name": "CANUTILLAR", "waterway": 1, "generator": 1}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "CHAPO", "junction": 1,
       "flow_conversion_rate": 1.0)")
                              + std::string(reservoir_extra) + R"(}
    ],
    "reservoir_production_factor_array": [
      {"uid": 1, "name": "pf_canutillar", "turbine": "CANUTILLAR",
       "reservoir": "CHAPO",
       "segments": [
         {"volume": 89.9, "slope": 0.00958, "constant": -0.274},
         {"volume": 224.9, "slope": 0.0, "constant": 1.88}
       ]}
    ]
  })");
  sys.reservoir_production_factor_array[0].mean_production_factor = mean_pf;
  return sys;
}

}  // namespace

TEST_CASE("energy_equivalent_factor - CANUTILLAR head curve")  // NOLINT
{
  constexpr double mean_of_constants = (-0.274 + 1.88) / 2.0;

  SUBCASE("mean_production_factor 2.0 wins")
  {
    auto sys = eef_canutillar(R"(, "eini": 400)", 2.0);
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(2.0));
    const auto summary = fill_energy_equivalent_factors(sys);
    CHECK(summary.filled == 1);
    CHECK(sys.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(2.0));
  }

  SUBCASE("no mean: pf at eini (full head)")
  {
    // V = 400: min(-0.274 + 0.00958*310.1, 1.88) = min(2.6968, 1.88).
    auto sys = eef_canutillar(R"(, "eini": 400)", 0.0);
    const double e = reservoir_chain_energy_factor(sys, 0);
    CHECK(e == doctest::Approx(1.88));
    CHECK(e != doctest::Approx(mean_of_constants));
  }

  SUBCASE("no mean: eini differs from the emin/emax midpoint")
  {
    // eini 200: -0.274 + 0.00958*110.1 = 0.780758.
    auto at_eini = eef_canutillar(R"(, "eini": 200, "emin": 300, "emax": 500)",
                                  std::nullopt);
    CHECK(reservoir_chain_energy_factor(at_eini, 0)
          == doctest::Approx(-0.274 + (0.00958 * 110.1)));
    // No eini: midpoint (300 + 500) / 2 = 400 -> 1.88.
    auto at_mid = eef_canutillar(R"(, "emin": 300, "emax": 500)", std::nullopt);
    CHECK(reservoir_chain_energy_factor(at_mid, 0) == doctest::Approx(1.88));
    // Midpoint of the schedule means: emin mean 100, emax mean 300 -> 200.
    auto sched = eef_canutillar(R"(, "emin": [[50, 150]], "emax": [[300]])",
                                std::nullopt);
    CHECK(reservoir_chain_energy_factor(sched, 0)
          == doctest::Approx(-0.274 + (0.00958 * 110.1)));

    // E follows the volume: a fuller reservoir has more head.
    const auto s1 = fill_energy_equivalent_factors(at_eini);
    const auto s2 = fill_energy_equivalent_factors(at_mid);
    CHECK(s1.filled == 1);
    CHECK(s2.filled == 1);
    CHECK(at_eini.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
          < at_mid.reservoir_array[0].energy_equivalent_factor.value_or(-1.0));
  }

  SUBCASE("no mean_production_factor key: the curve, not the 1.0 default")
  {
    auto sys = eef_canutillar(R"(, "eini": 400)", std::nullopt);
    REQUIRE_FALSE(
        sys.reservoir_production_factor_array[0].mean_production_factor);
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(1.88));
    // Every other consumer still reads the 1.0 default.
    CHECK(sys.reservoir_production_factor_array[0]
              .mean_production_factor_or_default()
          == doctest::Approx(1.0));
    // An explicit 1.0 is a value, and it wins over the curve.
    sys.reservoir_production_factor_array[0].mean_production_factor = 1.0;
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(1.0));
  }

  SUBCASE("no mean, no volume: largest-volume breakpoint")
  {
    // V = 224.9: min(-0.274 + 0.00958*135, 1.88) = 1.0193.
    auto sys = eef_canutillar("", std::nullopt);
    CHECK(reservoir_chain_energy_factor(sys, 0)
          == doctest::Approx(-0.274 + (0.00958 * 135.0)));
  }

  SUBCASE("inline reservoir production_factor uses its own reservoir")
  {
    auto sys = eef_canutillar(R"(, "eini": 400)", std::nullopt);
    auto rpf = sys.reservoir_production_factor_array[0];
    rpf.reservoir = SingleId {unknown_uid};
    sys.reservoir_production_factor_array.clear();
    sys.reservoir_array[0].production_factor.push_back(rpf);
    CHECK(reservoir_chain_energy_factor(sys, 0) == doctest::Approx(1.88));
  }
}

TEST_CASE("energy_equivalent_factor - LNG, battery and storages")  // NOLINT
{
  auto sys = eef_parse_system(R"({
    "name": "fuels",
    "lng_terminal_array": [
      {"uid": 1, "name": "lng",
       "generators": [{"generator": 1, "heat_rate": 0.2},
                      {"generator": 2, "heat_rate": 0.25}]},
      {"uid": 2, "name": "lng_orphan"}
    ],
    "battery_array": [
      {"uid": 1, "name": "b90", "output_efficiency": 0.9},
      {"uid": 2, "name": "b_default"},
      {"uid": 3, "name": "b_curve", "output_efficiency": [[0.8, 1.0]]}
    ],
    "hydrogen_storage_array": [
      {"uid": 1, "name": "h2", "output_efficiency": 0.6}
    ],
    "thermal_storage_array": [{"uid": 1, "name": "tes"}],
    "allowance_pool_array": [{"uid": 1, "name": "pool"}]
  })");
  const auto summary = fill_energy_equivalent_factors(sys);

  // 2-consumer gas tank: mean(1/0.2, 1/0.25) = mean(5, 4).
  CHECK(sys.lng_terminal_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(4.5));
  // No consuming unit: fallback 1 with a warning naming the element.
  CHECK(sys.lng_terminal_array[1].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.0));
  REQUIRE(summary.warnings.size() == 1);
  CHECK(summary.warnings[0].find("lng_orphan") != std::string::npos);
  CHECK(summary.fallback == 1);

  CHECK(sys.battery_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(0.9));
  CHECK(sys.battery_array[1].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.0));
  CHECK(sys.battery_array[2].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(0.9));
  CHECK(sys.hydrogen_storage_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(0.6));
  CHECK(sys.thermal_storage_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.0));
  CHECK(summary.exempt == 1);
}

TEST_CASE(
    "energy_equivalent_factor - explicit, alias, fallback, idempotent")  // NOLINT
{
  auto sys = eef_parse_system(R"({
    "name": "misc",
    "junction_array": [{"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2"}],
    "waterway_array": [{"uid": 1, "name": "w", "junction_a": 1}],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": 1, "generator": 1,
       "production_factor": 2.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "explicit", "junction": 1,
       "energy_equivalent_factor": 42.0},
      {"uid": 2, "name": "alias", "junction": 1,
       "mean_production_factor": 7.0},
      {"uid": 3, "name": "dry_end", "junction": 2}
    ]
  })");
  const auto first = fill_energy_equivalent_factors(sys);
  CHECK(sys.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(42.0));
  CHECK(sys.reservoir_array[1].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(7.0));
  // No plant downstream of j2: 1 with a warning naming the reservoir.
  CHECK(sys.reservoir_array[2].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.0));
  CHECK(first.explicit_set == 2);
  CHECK(first.fallback == 1);
  REQUIRE(first.warnings.size() == 1);
  CHECK(first.warnings[0].find("dry_end") != std::string::npos);

  const auto second = fill_energy_equivalent_factors(sys);
  CHECK(second.filled == 0);
  CHECK(second.fallback == 0);
  CHECK(second.explicit_set == 3);
}

TEST_CASE("energy_equivalent_factor - validate_planning fills it")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  REQUIRE_FALSE(
      planning.system.reservoir_array[0].energy_equivalent_factor.has_value());
  std::ignore = validate_planning(planning);
  // pf 1 / flow_conversion_rate 1.
  CHECK(
      planning.system.reservoir_array[0].energy_equivalent_factor.value_or(-1.0)
      == doctest::Approx(1.0));
}

TEST_CASE("energy_equivalent_factor - the LP never sees it unset")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  planning.system.turbine_array[0].production_factor = 2.5;
  PlanningLP plp(std::move(planning));
  CHECK(plp.planning()
            .system.reservoir_array[0]
            .energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(2.5));

  // The efin StateVariable carries the factor.
  const auto& sim = plp.simulation();
  bool found = false;
  for (const auto& [key, svar] :
       sim.state_variables(first_scene_index(), PhaseIndex {0}))
  {
    if (key.class_name == Reservoir::class_name) {
      found = true;
      CHECK(svar.energy_equivalent_factor() == doctest::Approx(2.5));
    }
  }
  CHECK(found);
}

// ── E4: elastic VOLL = demand_fail_cost ─────────────────────────────────

TEST_CASE("elastic_voll - max(1 USD/MWh, demand_fail_cost)")  // NOLINT
{
  PlanningOptions po;
  SUBCASE("default: the built-in demand_fail_cost")
  {
    CHECK(
        PlanningOptionsLP(po).elastic_voll()
        == doctest::Approx(Real {PlanningOptionsLP::default_demand_fail_cost}));
  }
  SUBCASE("explicit demand_fail_cost")
  {
    po.model_options.demand_fail_cost = 5000.0;
    CHECK(PlanningOptionsLP(po).elastic_voll() == doctest::Approx(5000.0));
  }
  SUBCASE("demand_fail_cost 492.4 USD/MWh: base 492.4 USD/MWh")
  {
    po.model_options.demand_fail_cost = 492.4;
    CHECK(PlanningOptionsLP(po).elastic_voll() == doctest::Approx(492.4));
  }
  SUBCASE("demand_fail_cost 0 (no VOLL): base 1 USD/MWh, never 0")
  {
    po.model_options.demand_fail_cost = 0.0;
    const PlanningOptionsLP lp_opts(po);
    CHECK(lp_opts.elastic_voll() == doctest::Approx(1.0));
    // The demand side keeps its own value: no curtailment price.
    CHECK(lp_opts.demand_fail_cost() == doctest::Approx(0.0));
  }
  SUBCASE("demand_fail_cost 0.5 USD/MWh: base 1 USD/MWh")
  {
    po.model_options.demand_fail_cost = 0.5;
    CHECK(PlanningOptionsLP(po).elastic_voll() == doctest::Approx(1.0));
  }
  SUBCASE("demand_fail_cost 1 USD/MWh: exactly the fallback price")
  {
    po.model_options.demand_fail_cost = 1.0;
    CHECK(PlanningOptionsLP(po).elastic_voll() == doctest::Approx(1.0));
  }
  SUBCASE("negative demand_fail_cost: base 1 USD/MWh")
  {
    po.model_options.demand_fail_cost = -3.0;
    CHECK(PlanningOptionsLP(po).elastic_voll() == doctest::Approx(1.0));
  }
  CHECK(PlanningOptionsLP::voll_fallback_price == doctest::Approx(1.0));
}

TEST_CASE(
    "system_voll - per-demand fcost when demand_fail_cost is 0")  // NOLINT
{
  PlanningOptions po;
  SUBCASE("dfc 0, demands priced 467.2 USD/MWh: VOLL 467.2 USD/MWh")
  {
    po.model_options.demand_fail_cost = 0.0;
    const PlanningOptionsLP lp_opts(po, 467.2);
    CHECK(lp_opts.system_voll() == doctest::Approx(467.2));
    CHECK(lp_opts.elastic_voll() == doctest::Approx(467.2));
    CHECK(lp_opts.loss_overflow_cost() == doctest::Approx(467.2));
    CHECK_FALSE(lp_opts.loss_overflow_cost_is_fallback());
    // Demand curtailment keeps the raw global value.
    CHECK(lp_opts.demand_fail_cost() == doctest::Approx(0.0));
  }
  SUBCASE("dfc 0, no priced demand: the fallbacks are unchanged")
  {
    po.model_options.demand_fail_cost = 0.0;
    const PlanningOptionsLP lp_opts(po, 0.0);
    CHECK(lp_opts.system_voll() == doctest::Approx(0.0));
    CHECK(lp_opts.elastic_voll() == doctest::Approx(1.0));
    CHECK(lp_opts.loss_overflow_cost() == doctest::Approx(1000.0));
    CHECK(lp_opts.loss_overflow_cost_is_fallback());
  }
  SUBCASE("dfc 0, demand prices below 1 USD/MWh: elastic fallback 1")
  {
    po.model_options.demand_fail_cost = 0.0;
    CHECK(PlanningOptionsLP(po, 0.25).elastic_voll() == doctest::Approx(1.0));
  }
  SUBCASE("non-finite or negative demand price: ignored")
  {
    po.model_options.demand_fail_cost = 0.0;
    CHECK(PlanningOptionsLP(po, -5.0).system_voll() == doctest::Approx(0.0));
    CHECK(PlanningOptionsLP(po, std::numeric_limits<double>::infinity())
              .system_voll()
          == doctest::Approx(0.0));
  }
  SUBCASE("positive dfc wins over a dearer demand: unchanged")
  {
    po.model_options.demand_fail_cost = 492.4;
    const PlanningOptionsLP lp_opts(po, 6000.0);
    CHECK(lp_opts.system_voll() == doctest::Approx(492.4));
    CHECK(lp_opts.elastic_voll() == doctest::Approx(492.4));
    CHECK(lp_opts.loss_overflow_cost() == doctest::Approx(492.4));
  }
  SUBCASE("dfc unset: the built-in 1000 USD/MWh, unchanged")
  {
    CHECK(PlanningOptionsLP(po, 6000.0).elastic_voll()
          == doctest::Approx(1000.0));
  }
  SUBCASE("dfc 0, global demand_fail_segments: their dearest cost")
  {
    po.model_options.demand_fail_cost = 0.0;
    po.model_options.demand_fail_segments = Array<ScalarFailSegment> {
        {
            .fraction = 0.5,
            .cost = 300.0,
        },
        {
            .cost = 800.0,
        },
    };
    CHECK(PlanningOptionsLP(po, 467.2).system_voll() == doctest::Approx(800.0));
  }
}

TEST_CASE("System::max_demand_fail_price")  // NOLINT
{
  System sys;
  CHECK(sys.max_demand_fail_price() == doctest::Approx(0.0));
  sys.demand_array = {
      {
          .uid = Uid {1},
          .name = "d_scalar",
          .fcost = 467.2,
      },
      {
          .uid = Uid {2},
          .name = "d_tb",
          .fcost =
              std::vector<std::vector<double>> {
                  {100.0, 900.0},
                  {std::numeric_limits<double>::infinity(), 50.0},
              },
      },
      {
          .uid = Uid {3},
          .name = "d_file",
          .fcost = FileSched {"fcost"},
      },
      {
          .uid = Uid {4},
          .name = "d_forced",
          .fcost = 1.0e6,
          .forced = true,
      },
      {
          .uid = Uid {5},
          .name = "d_unpriced",
      },
  };
  // The dearest finite inline price of a sheddable demand.
  CHECK(sys.max_demand_fail_price() == doctest::Approx(900.0));
  sys.demand_array[0].fail_segments = {
      {
          .fraction = 0.5,
          .cost = 1500.0,
      },
  };
  CHECK(sys.max_demand_fail_price() == doctest::Approx(1500.0));
}

TEST_CASE("PlanningLP - dfc 0 with per-demand fcost: elastic VOLL")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  planning.options.method = MethodType::sddp;
  planning.options.model_options.demand_fail_cost = 0.0;
  for (auto& dem : planning.system.demand_array) {
    dem.fcost = 467.2;
  }
  // Validation: the demands supply the VOLL, no fallback warning.
  const auto r = validate_planning(planning);
  CHECK(std::ranges::none_of(
      r.warnings,
      [](const std::string& w)
      { return w.contains("elastic slack price base = 1 USD/MWh"); }));
  const PlanningLP plp(std::move(planning));
  CHECK(plp.options().system_voll() == doctest::Approx(467.2));
  CHECK(plp.options().elastic_voll() == doctest::Approx(467.2));
  CHECK(plp.options().demand_fail_cost() == doctest::Approx(0.0));
}

TEST_CASE("elastic_voll - dfc < 1 under SDDP: one warning, no error")  // NOLINT
{
  constexpr std::string_view fallback_msg =
      "elastic slack price base = 1 USD/MWh (no VOLL: hard demand)";
  const auto count_fallback = [&](const std::vector<std::string>& lines)
  {
    return std::ranges::count_if(
        lines, [&](const std::string& e) { return e.contains(fallback_msg); });
  };
  const auto old_error = [](const ValidationResult& r)
  {
    return std::ranges::any_of(
        r.errors,
        [](const std::string& e)
        { return e.contains("it prices the SDDP elastic slacks"); });
  };
  SUBCASE("sddp, dfc = 0: one warning, no error")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.model_options.demand_fail_cost = 0.0;
    const auto r = validate_planning(planning);
    CHECK_FALSE(old_error(r));
    CHECK(count_fallback(r.errors) == 0);
    CHECK(count_fallback(r.warnings) == 1);
  }
  SUBCASE("sddp, dfc = 0.5 USD/MWh: the fallback applies, one warning")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.model_options.demand_fail_cost = 0.5;
    const auto r = validate_planning(planning);
    CHECK(count_fallback(r.warnings) == 1);
    CHECK(count_fallback(r.errors) == 0);
  }
  SUBCASE("sddp, dfc = 492.4 USD/MWh: no warning")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.model_options.demand_fail_cost = 492.4;
    CHECK(count_fallback(validate_planning(planning).warnings) == 0);
  }
  SUBCASE("cascade: global 0 and a level overlay < 0: ONE warning")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::cascade;
    planning.options.model_options.demand_fail_cost = 0.0;
    ModelOptions lvl;
    lvl.demand_fail_cost = -1.0;
    planning.options.cascade_options.level_array.push_back(CascadeLevel {
        .model_options = lvl,
    });
    const auto r = validate_planning(planning);
    CHECK_FALSE(old_error(r));
    REQUIRE(count_fallback(r.warnings) == 1);
    const auto it = std::ranges::find_if(r.warnings,
                                         [&](const std::string& w)
                                         { return w.contains(fallback_msg); });
    REQUIRE(it != r.warnings.end());
    CHECK(it->contains("model_options.demand_fail_cost = 0 USD/MWh"));
    CHECK(it->contains(
        "cascade_options.level_array.0.model_options.demand_fail_cost"));
  }
  SUBCASE("every demand forced, dfc unset: VOLL 1000 USD/MWh, no warning")
  {
    // Hard demand without an explicit demand_fail_cost: the option keeps
    // its own 1000 USD/MWh, so the slacks are priced at 1000 USD/MWh and
    // the fallback price does not apply.
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.model_options.demand_fail_cost.reset();
    for (auto& dem : planning.system.demand_array) {
      dem.forced = true;
    }
    CHECK(count_fallback(validate_planning(planning).warnings) == 0);
    CHECK(PlanningOptionsLP(planning.options).elastic_voll()
          == doctest::Approx(1000.0));
  }
  SUBCASE("sddp, dfc unset (1000 USD/MWh): no warning")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.model_options.demand_fail_cost.reset();
    CHECK(count_fallback(validate_planning(planning).warnings) == 0);
  }
  SUBCASE("monolithic, dfc = 0: no warning and it solves")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::monolithic;
    planning.options.model_options.demand_fail_cost = 0.0;
    CHECK(count_fallback(validate_planning(planning).warnings) == 0);
    PlanningLP plp(std::move(planning));
    CHECK(plp.resolve().has_value());
  }
}

namespace
{

/// One bus, one block: a 100 MW generator at 10 USD/MWh and a 40 MW
/// demand (`forced` = hard).
[[nodiscard]] double voll_fallback_demand_solve(const OptReal& dfc,
                                                bool forced,
                                                bool& fail_penalized,
                                                double& served)
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 1,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  const System system {
      .name = "VollFallbackDemand",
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
                  .name = "load",
                  .bus = Uid {1},
                  .lmax = 40.0,
                  .forced = forced,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 100.0,
              },
          },
  };
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.demand_fail_cost = dfc;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(sim, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  const auto& dem = system_lp.elements<DemandLP>().front();
  fail_penalized = dem.fail_penalized();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& block = stage.blocks().front();
  const auto& cols = dem.load_cols_at(scenario, stage);
  const auto it = cols.find(block.uid());
  REQUIRE(it != cols.end());
  served = lp.get_col_sol()[it->second];
  return lp.get_obj_value();
}

}  // namespace

TEST_CASE("elastic_voll fallback - the demand itself is unchanged")  // NOLINT
{
  bool penalized = true;
  double served = 0.0;
  SUBCASE("dfc 0, forced (hard demand): served in full, no fail column")
  {
    const double obj = voll_fallback_demand_solve(
        OptReal {0.0}, /*forced=*/true, penalized, served);
    CHECK_FALSE(penalized);
    CHECK(served == doctest::Approx(40.0));
    CHECK(obj == doctest::Approx(400.0));  // 40 MWh x 10 USD/MWh
  }
  SUBCASE("dfc 0, not forced: still no curtailment price (as before)")
  {
    std::ignore = voll_fallback_demand_solve(
        OptReal {0.0}, /*forced=*/false, penalized, served);
    CHECK_FALSE(penalized);
  }
  SUBCASE("dfc unset: curtailment priced at 1000 USD/MWh (as before)")
  {
    const double obj = voll_fallback_demand_solve(
        OptReal {}, /*forced=*/false, penalized, served);
    CHECK(penalized);
    CHECK(served == doctest::Approx(40.0));
    CHECK(obj == doctest::Approx(400.0));
  }
}

namespace
{

/// One bus, one 1 h block: a 100 MW generator at 0.5 USD/MWh and a
/// 10 MW demand with `emin` = 5 MWh under `emin_mode = "lman"` (the
/// extra load `lman` is rewarded at the emin price), scale_objective 1.
[[nodiscard]] double voll_fallback_emin_obj(const OptReal& dfc,
                                            const OptReal& ecost)
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 1,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  Demand dem {
      .uid = Uid {1},
      .name = "d1",
      .bus = Uid {1},
      .lmax = 10.0,
      .emin = 5.0,
      .emin_mode = Name {"lman"},
  };
  if (ecost) {
    dem.ecost = *ecost;
  }
  const System system {
      .name = "VollFallbackEmin",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              std::move(dem),
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 0.5,
                  .capacity = 100.0,
              },
          },
  };
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.demand_fail_cost = dfc;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(sim, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  return lp.get_obj_value();
}

}  // namespace

TEST_CASE("demand emin (lman) - dfc 0: emin priced at 1 USD/MWh")  // NOLINT
{
  // dfc = 0, no ecost / fcost: the emin price falls back to
  // max(1, demand_fail_cost) = 1 USD/MWh.  The 5 MWh of lman cost
  // 0.5 USD/MWh to generate and earn 1 USD/MWh: the emin binds,
  // obj = 5 x 0.5 - 5 x 1 = -2.5 USD.  (Before: a 0 reward, the emin was
  // vacuous, nothing drawn, obj 0 USD.)  The served load itself has no
  // curtailment price at dfc 0 (unchanged), so it is not served.
  CHECK(voll_fallback_emin_obj(OptReal {0.0}, OptReal {})
        == doctest::Approx(-2.5));
  // The fallback price is exactly an ecost of 1 USD/MWh.
  CHECK(voll_fallback_emin_obj(OptReal {0.0}, OptReal {1.0})
        == doctest::Approx(-2.5));
  // 0.5 USD/MWh is below 1 USD/MWh too: same as an explicit 1 USD/MWh
  // (the served-load baseline of 0.5 USD/MWh is common to both).
  CHECK(
      voll_fallback_emin_obj(OptReal {0.5}, OptReal {})
      == doctest::Approx(voll_fallback_emin_obj(OptReal {0.5}, OptReal {1.0})));
  // An explicit ecost is used as given: 3 USD/MWh -> 2.5 - 15 = -12.5 USD.
  CHECK(voll_fallback_emin_obj(OptReal {0.0}, OptReal {3.0})
        == doctest::Approx(-12.5));
  // An explicit ecost of 0 does not use the fallback: nothing drawn, obj 0 USD.
  CHECK(voll_fallback_emin_obj(OptReal {0.0}, OptReal {0.0})
        == doctest::Approx(0.0));
}

TEST_CASE("elastic_voll - per-level cascade demand_fail_cost")  // NOLINT
{
  ModelOptions base;
  base.demand_fail_cost = 2000.0;
  ModelOptions level_voll;
  level_voll.demand_fail_cost = 7000.0;
  const auto eff =
      [&](const ModelOptions& prev, const std::optional<ModelOptions>& lvl)
  {
    PlanningOptions po;
    po.model_options = resolve_level_model_options(
        base, prev, lvl, ModelOptionsInherit::cumulative);
    return PlanningOptionsLP(po).elastic_voll();
  };
  CHECK(eff(base, std::nullopt) == doctest::Approx(2000.0));
  CHECK(eff(base, level_voll) == doctest::Approx(7000.0));
}

TEST_CASE("state energy factor registered on the StateVariable")  // NOLINT
{
  // Reservoir with chain factor f (pf 2.5 / fcr 1): the efin state
  // carries f; its elastic price is VOLL × f (`StateVarLink::value_cost`).
  const auto factor = [](auto&& tweak)
  {
    auto planning = make_3phase_hydro_planning();
    planning.system.turbine_array[0].production_factor = 2.5;
    tweak(planning);
    PlanningLP plp(std::move(planning));
    for (const auto& [key, svar] :
         plp.simulation().state_variables(first_scene_index(), PhaseIndex {0}))
    {
      if (key.class_name == Reservoir::class_name) {
        return svar.energy_equivalent_factor();
      }
    }
    return -1.0;
  };
  CHECK(factor([](Planning&) {}) == doctest::Approx(2.5));
  CHECK(factor([](Planning& p)
               { p.system.reservoir_array[0].energy_equivalent_factor = 4.0; })
        == doctest::Approx(4.0));
}

TEST_CASE("battery energy factor = output efficiency")  // NOLINT
{
  System sys;
  sys.battery_array.push_back(Battery {
      .uid = Uid {1},
      .name = "b",
      .output_efficiency = 0.9,
  });
  std::ignore = fill_energy_equivalent_factors(sys);
  CHECK(sys.battery_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(0.9));
}

// ── E5: carrier scaling ──────────────────────────────────────────────────

TEST_CASE("energy_factor_scale - modes")  // NOLINT
{
  using M = PlanningLP::EnergyScaleMode;
  // Water ~1000 MWh/hm³: one LP unit = 1e-3 hm³ ≈ 1 MWh.
  CHECK(PlanningLP::energy_factor_scale(1000.0, 10.0, M::energy)
        == doctest::Approx(1.0e-3));
  // 277.8 MWh/hm³: log10 = 2.44 rounds to 2 → s = 1e-2, f·s = 2.78.
  CHECK(PlanningLP::energy_factor_scale(277.8, 10.0, M::energy)
        == doctest::Approx(1.0e-2));
  CHECK(PlanningLP::energy_factor_scale(0.9, 1.0, M::energy)
        == doctest::Approx(1.0));
  // Gas in m³ ~0.01 MWh/m³ → 100 m³ per LP unit.
  CHECK(PlanningLP::energy_factor_scale(0.01, 1.0, M::energy)
        == doctest::Approx(100.0));
  // band: the size rule's 10 gives 1000·10 = 1e4, clamp to the largest
  // decade with f·s ≤ 100 → 0.1.
  CHECK(PlanningLP::energy_factor_scale(1000.0, 10.0, M::band)
        == doctest::Approx(0.1));
  // band keeps an in-range size scale.
  CHECK(PlanningLP::energy_factor_scale(2.0, 10.0, M::band)
        == doctest::Approx(10.0));
  // magnitude: today's rule untouched.
  CHECK(PlanningLP::energy_factor_scale(1000.0, 10.0, M::magnitude)
        == doctest::Approx(10.0));
  // No factor: size rule.
  CHECK(PlanningLP::energy_factor_scale(0.0, 10.0, M::energy)
        == doctest::Approx(10.0));
  for (const double f : {1.0e-3, 0.02, 0.7, 3.0, 55.0, 420.0, 2.0e4}) {
    const double s = PlanningLP::energy_factor_scale(f, 1.0, M::energy);
    CHECK(f * s >= 0.3);
    CHECK(f * s <= 3.2);
    const double b = PlanningLP::energy_factor_scale(f, 1.0, M::band);
    CHECK(f * b >= PlanningLP::energy_factor_band_lo);
    CHECK(f * b <= PlanningLP::energy_factor_band_hi);
  }
}

namespace
{

[[nodiscard]] double eef_energy_scale_of(const Planning& p, Uid uid)
{
  for (const auto& vs : p.options.variable_scales) {
    if (vs.class_name == "Reservoir" && vs.variable == "energy"
        && vs.uid == uid)
    {
      return vs.scale;
    }
  }
  return 1.0;
}

[[nodiscard]] Planning eef_big_water_planning(std::string_view mode)
{
  auto planning = make_3phase_hydro_planning();
  auto& rsv = planning.system.reservoir_array[0];
  rsv.flow_conversion_rate = Reservoir::default_flow_conversion_rate;
  rsv.emax = 5000.0;  // size rule: 10^ceil(log10(5)) = 10
  planning.system.turbine_array[0].production_factor = 3.6;  // 1000 MWh/hm³
  planning.options.model_options.energy_scale_mode = Name {mode};
  std::ignore = fill_energy_equivalent_factors(planning.system);
  return planning;
}

}  // namespace

TEST_CASE("auto_scale_reservoirs - energy, band and magnitude")  // NOLINT
{
  for (const auto& [mode, expected] :
       {
           std::pair {"energy", 1.0e-3},
           std::pair {"band", 0.1},
           std::pair {"magnitude", 10.0},
       })
  {
    CAPTURE(mode);
    auto planning = eef_big_water_planning(mode);
    CHECK(planning.system.reservoir_array[0].energy_equivalent_factor.value_or(
              -1.0)
          == doctest::Approx(1000.0));
    PlanningLP::auto_scale_reservoirs(planning, 1.0e20);
    CHECK(eef_energy_scale_of(planning, Uid {1}) == doctest::Approx(expected));
    const auto warnings = PlanningLP::check_energy_scale_band(planning);
    // Only the historical size rule leaves water out of [0.1, 100].
    CHECK(warnings.size() == (std::string_view {mode} == "magnitude" ? 1 : 0));
  }
}

TEST_CASE("auto_scale_reservoirs - explicit variable_scales wins")  // NOLINT
{
  auto planning = eef_big_water_planning("energy");
  planning.options.variable_scales.push_back(VariableScale {
      .class_name = "Reservoir",
      .variable = "energy",
      .uid = Uid {1},
      .scale = 0.5,
  });
  PlanningLP::auto_scale_reservoirs(planning, 1.0e20);
  CHECK(eef_energy_scale_of(planning, Uid {1}) == doctest::Approx(0.5));
  // 1000 × 0.5 = 500 > 100: warned.
  CHECK(PlanningLP::check_energy_scale_band(planning).size() == 1);
}

TEST_CASE("carrier scaling - batteries and LNG")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  planning.system.lng_terminal_array.push_back(LngTerminal {
      .uid = Uid {7},
      .name = "lng",
      .emax = 150000.0,
      .generators = {LngGeneratorLink {.generator = Uid {2}, .heat_rate = 0.2}},
  });
  planning.system.battery_array.push_back(Battery {
      .uid = Uid {8},
      .name = "bat",
      .output_efficiency = 0.9,
      .emax = 0.5,
  });
  std::ignore = fill_energy_equivalent_factors(planning.system);
  PlanningLP::auto_scale_lng_terminals(planning, 1.0e20);
  PlanningLP::auto_scale_storage(planning, 1.0e20);
  // LNG 5 MWh/m³ → 0.1 (one LP unit = 0.1 m³ = 0.5 MWh); size rule = 1000.
  bool lng_found = false;
  for (const auto& vs : planning.options.variable_scales) {
    if (vs.class_name == "LngTerminal" && vs.uid == Uid {7}) {
      lng_found = true;
      CHECK(vs.scale == doctest::Approx(0.1));
    }
    // Battery 0.9 MWh/MWh → scale 1: no entry (the size rule would have
    // scaled the 0.5 MWh battery by 0.1).
    CHECK_FALSE((vs.class_name == "Battery" && vs.uid == Uid {8}));
  }
  CHECK(lng_found);
  CHECK(PlanningLP::check_energy_scale_band(planning).empty());
}
