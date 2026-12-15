// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_losses_placeholder_tmax.cpp
 * @brief     Loss PWL of unrated lines: no tmax or the 9999 placeholder
 *
 *. WSCC 9-bus (MATPOWER case9, 345 kV, branch R/X in Ω
 * on Z_base = 345²/100 Ω, linear costs c1) with RATE_A = 0, which the
 * converters wrote as ``tmax = 9999``.  The loss PWL was spread over
 * ±9999 MW: four segments 2500 MW wide, so the first secant booked
 * ≈ 2500/f times the quadratic loss of a flow f.  The DC LP then lost
 * 508 MWh (AC check: 48.5 MWh), shed load and ran every unit at pmax.
 *
 * An unrated line (no tmax, or tmax ≥ `line_losses::tmax_placeholder`)
 * now spreads its loss model over the physical range of the system,
 * ``min(Σ pmax, 1.2 · peak Σ lmax)`` (`line_losses::physical_loss_range`),
 * as a decoupled envelope: the flow cap is unchanged.
 */

#include <array>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kWsccLoad = 315.0;  ///< 90 + 100 + 125 MW
constexpr double kWsccKv = 345.0;

struct WsccResult
{
  bool optimal {};
  double obj {};
  double load {};  ///< served load [MW]
  double lp_loss {};  ///< Σ generation − served load [MW]
  double quad_loss {};  ///< Σ R·f²/V² at the LP flows [MW]
};

/// @p tmax_field: JSON fragment appended to every line ("" = unrated).
WsccResult solve_wscc9(std::string_view mode, std::string_view tmax_field)
{
  struct Br
  {
    int a;
    int b;
    double r;
    double x;
  };
  constexpr std::array branches {
      Br {.a = 1, .b = 4, .r = 0.0, .x = 68.5584},
      Br {.a = 4, .b = 5, .r = 20.2343, .x = 109.503},
      Br {.a = 5, .b = 6, .r = 46.4198, .x = 202.3425},
      Br {.a = 3, .b = 6, .r = 0.0, .x = 69.7486},
      Br {.a = 6, .b = 7, .r = 14.164, .x = 119.9772},
      Br {.a = 7, .b = 8, .r = 10.1171, .x = 85.698},
      Br {.a = 8, .b = 2, .r = 0.0, .x = 74.3906},
      Br {.a = 8, .b = 9, .r = 38.088, .x = 191.6303},
      Br {.a = 9, .b = 4, .r = 11.9025, .x = 101.1713},
  };
  std::string lines;
  for (std::size_t i = 0; i < branches.size(); ++i) {
    const auto& br = branches.at(i);
    lines += std::format(
        R"({}{{"uid": {}, "name": "l{}_{}", "bus_a": {}, "bus_b": {},
           "voltage": {}, "resistance": {}, "reactance": {}{}}})",
        i == 0 ? "" : ",",
        i + 1,
        br.a,
        br.b,
        br.a,
        br.b,
        kWsccKv,
        br.r,
        br.x,
        tmax_field);
  }
  std::string buses;
  for (int b = 1; b <= 9; ++b) {
    buses += std::format(R"({}{{"uid": {}, "name": "b{}"{}}})",
                         b == 1 ? "" : ",",
                         b,
                         b,
                         b == 1 ? R"(, "reference_theta": 0)" : "");
  }
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "line_losses_mode": "{}", "loss_segments": 4,
      "unlimited_line_losses": "keep",
      "scale_objective": 1, "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "wscc9",
    "bus_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 5.0, "pmin": 10,
        "pmax": 250, "capacity": 250}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 1.2, "pmin": 10,
        "pmax": 300, "capacity": 300}},
      {{"uid": 3, "name": "g3", "bus": 3, "gcost": 1.0, "pmin": 10,
        "pmax": 270, "capacity": 270}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d5", "bus": 5, "lmax": 90}},
      {{"uid": 2, "name": "d7", "bus": 7, "lmax": 100}},
      {{"uid": 3, "name": "d9", "bus": 9, "lmax": 125}}
    ],
    "line_array": [{}]
  }}
}})",
      mode,
      buses,
      lines);

  PlanningLP plp(gtopt::test_json::planning_from_json_strict(json));
  auto& sys = plp.systems().front().front();
  auto& li = sys.linear_interface();
  REQUIRE(plp.resolve().has_value());
  WsccResult r;
  r.optimal = li.is_optimal();
  r.obj = li.get_obj_value_raw();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  double gen = 0.0;
  for (const auto& g : sys.elements<GeneratorLP>()) {
    gen += sol[g.generation_cols_at(scenario, stage).at(buid)];
  }
  for (const auto& d : sys.elements<DemandLP>()) {
    r.load += sol[d.load_cols_at(scenario, stage).at(buid)];
  }
  r.lp_loss = gen - r.load;
  const double v2 = kWsccKv * kWsccKv;
  for (const auto& [i, line] : enumerate(sys.elements<LineLP>())) {
    const auto val = [&](const auto& cols)
    {
      const auto it = cols.find(buid);
      return it == cols.end() ? 0.0 : sol[it->second];
    };
    const double f = val(line.flows_cols_at(scenario, stage))
        + val(line.flowp_cols_at(scenario, stage))
        - val(line.flown_cols_at(scenario, stage));
    r.quad_loss += branches.at(static_cast<std::size_t>(i)).r * f * f / v2;
  }
  return r;
}

}  // namespace

TEST_CASE("physical_loss_range rule")  // NOLINT
{
  using line_losses::physical_loss_range;
  CHECK(physical_loss_range(820.0, 315.0) == doctest::Approx(378.0));
  CHECK(physical_loss_range(100.0, 315.0) == doctest::Approx(100.0));
  CHECK(physical_loss_range(0.0, 315.0) == doctest::Approx(378.0));
  CHECK(physical_loss_range(820.0, 0.0) == doctest::Approx(820.0));
  CHECK(physical_loss_range(0.0, 0.0) == doctest::Approx(0.0));
  CHECK(physical_loss_range(INFINITY, 10.0) == doctest::Approx(12.0));
  CHECK(line_losses::is_unrated_flow_cap(0.0));
  CHECK(line_losses::is_unrated_flow_cap(9999.0));
  CHECK(line_losses::is_unrated_flow_cap(INFINITY));
  CHECK_FALSE(line_losses::is_unrated_flow_cap(400.0));
}

TEST_CASE("WSCC 9 unrated lines: no phantom losses (#970)")  // NOLINT
{
  for (const std::string_view mode :
       {
           "piecewise",
           "bidirectional",
           "tangent_signed_flow",
       })
  {
    CAPTURE(mode);
    const auto rated = solve_wscc9(mode, R"(, "tmax_ab": 400, "tmax_ba": 400)");
    REQUIRE(rated.optimal);
    for (const std::string_view tmax :
         {
             std::string_view {""},
             std::string_view {R"(, "tmax_ab": 9999, "tmax_ba": 9999)"},
         })
    {
      CAPTURE(tmax);
      const auto r = solve_wscc9(mode, tmax);
      MESSAGE(std::format(
          "{} tmax='{}': obj {:.2f} USD/h, LP losses {:.3f} MW, "
          "quadratic {:.3f} MW, served {:.2f} MW (400 MW rated: obj "
          "{:.2f} USD/h, losses {:.3f} MW)",
          mode,
          tmax,
          r.obj,
          r.lp_loss,
          r.quad_loss,
          r.load,
          rated.obj,
          rated.lp_loss));
      REQUIRE(r.optimal);
      // No load shed, and the losses stay near the quadratic ones (the
      // 9999 PWL booked > 10× them and shed load).
      CHECK(r.load == doctest::Approx(kWsccLoad).epsilon(1e-6));
      CHECK(r.lp_loss >= -1e-6);
      CHECK(r.lp_loss <= (3.0 * r.quad_loss) + 0.5);
      // Same accuracy as a realistic 400 MW rating.
      CHECK(r.obj == doctest::Approx(rated.obj).epsilon(0.02));
    }
  }
}
