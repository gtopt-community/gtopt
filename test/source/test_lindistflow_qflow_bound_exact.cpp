// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_qflow_bound_exact.cpp
 * @brief     `model_options.ldf_qflow_bound = "rating"`: the exact extent
 *            `R·ldf_polygon_q_factor(n)` of the MVA polygon along Q
 *
 * The polygon `cos θ_k·P + sin θ_k·Q ≤ R` (θ_k = 2πk/n) has its vertices
 * at 2π(k + ½)/n, distance R/cos(π/n), so `|Q| ≤ R·ldf_polygon_q_factor(n)`
 * holds for every feasible point and is attained at a vertex: the box cuts
 * nothing, for every n (odd n included).  `free` (default) keeps Q
 * ∈ (−∞, +∞).
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// Largest |Q| over the polygon by brute force: every vertex (the
/// intersection of rows k and k+1) checked against every row.
double brute_q_max(int n, double radius)
{
  double best = 0.0;
  for (int k = 0; k < n; ++k) {
    const double phi = 2.0 * std::numbers::pi * (k + 0.5) / n;
    const double rho = radius / std::cos(std::numbers::pi / n);
    const double p = rho * std::cos(phi);
    const double q = rho * std::sin(phi);
    for (int j = 0; j < n; ++j) {
      const double th = 2.0 * std::numbers::pi * j / n;
      REQUIRE((std::cos(th) * p) + (std::sin(th) * q) <= radius * (1 + 1e-12));
    }
    best = std::max(best, std::abs(q));
  }
  return best;
}

struct QbSpec
{
  std::string opts {};  ///< extra model options (leading comma)
  std::string line2 {};  ///< extra fields of l2 (leading comma)
};

std::string qb_json(const QbSpec& s)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "network_model": "lindistflow",
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "qb",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 12, "reference_theta": 0}},
      {{"uid": 2, "name": "m", "voltage": 12, "vmin_pu": 0.95}},
      {{"uid": 3, "name": "b", "voltage": 12, "vmin_pu": 0.95}},
      {{"uid": 4, "name": "c", "voltage": 12}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "var", "bus": 3, "gcost": 0, "pmax": 0,
        "qmin": -2, "qmax": 2}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "dm", "bus": 2, "lmax": 2, "power_factor": 0.9}},
      {{"uid": 2, "name": "db", "bus": 3, "lmax": [[3, 4]],
        "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 12,
        "resistance": 0.5, "reactance": 0.8, "tmax_ab": 9, "tmax_ba": 9}},
      {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3, "voltage": 12,
        "resistance": 0.4, "reactance": 0.6, "tmax_ab": 6,
        "tmax_ba": 6{}}},
      {{"uid": 3, "name": "l3", "bus_a": 1, "bus_b": 3, "voltage": 12,
        "resistance": 1.0, "reactance": 1.5, "in_service": 0}},
      {{"uid": 4, "name": "l4", "bus_a": 2, "bus_b": 4, "voltage": 12,
        "resistance": 0.2, "reactance": 0.3}}
    ]
  }}
}})",
      s.opts,
      s.line2);
}

struct QbOut
{
  double obj {0.0};
  int free_cols {0};
  /// line name → |Q| bound per block (inf = free)
  std::map<std::string, std::vector<double>> qbound {};
};

QbOut qb_run(const QbSpec& s)
{
  auto planning = gtopt::test_json::planning_from_json_strict(qb_json(s));
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& sim = sys.system_context().simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  QbOut out;
  out.obj = li.get_obj_value();
  const auto lo = li.get_col_low();
  const auto up = li.get_col_upp();
  const double inf = li.infinity();
  for (std::size_t c = 0; std::cmp_less(c, li.get_numcols()); ++c) {
    if (lo[c] <= -inf && up[c] >= inf) {
      ++out.free_cols;
    }
  }
  for (const auto& line : sys.elements<LineLP>()) {
    auto& v = out.qbound[line.line().name];
    for (const auto& block : stage.blocks()) {
      const auto& q = line.qflow_cols_at(scenario, stage);
      if (const auto it = q.find(block.uid()); it != q.end()) {
        const auto c = static_cast<std::size_t>(it->second.value_of());
        // a symmetric box (±inf on HiGHS when free: Approx(inf) fails)
        if (std::isfinite(up[c])) {
          CHECK(lo[c] == doctest::Approx(-up[c]));
        } else {
          CHECK(std::isinf(lo[c]));
        }
        v.push_back(up[c] >= inf ? std::numeric_limits<double>::infinity()
                                 : up[c]);
      }
    }
  }
  return out;
}

}  // namespace

TEST_CASE("ldf_polygon_q_factor is the polygon's exact |Q| max")  // NOLINT
{
  for (int n = 3; n <= 16; ++n) {
    for (const bool inscribed : {false, true}) {
      CAPTURE(n);
      CAPTURE(inscribed);
      const double radius = inscribed ? std::cos(std::numbers::pi / n) : 1.0;
      CHECK(radius * ldf_polygon_q_factor(n)
            == doctest::Approx(brute_q_max(n, radius)));
      // never above the vertex distance R / cos(π/n) (the former bound)
      CHECK(ldf_polygon_q_factor(n)
            <= (1.0 / std::cos(std::numbers::pi / n)) + 1e-12);
      // never below the radius: the polygon contains the circle
      CHECK(ldf_polygon_q_factor(n) >= 1.0 - 1e-12);
      // inscribed: the box never exceeds the rating
      if (inscribed) {
        CHECK(radius * ldf_polygon_q_factor(n) <= 1.0 + 1e-12);
      }
    }
  }
  CHECK(ldf_polygon_q_factor(3) == doctest::Approx(std::sqrt(3.0)));
  CHECK(ldf_polygon_q_factor(4) == doctest::Approx(1.0));
  CHECK(ldf_polygon_q_factor(8) == doctest::Approx(1.0));
  CHECK(ldf_polygon_q_factor(6)
        == doctest::Approx(1.0 / std::cos(std::numbers::pi / 6.0)));
  CHECK(ldf_polygon_q_factor(2) == 0.0);
  CHECK(ldf_polygon_q_factor(0) == 0.0);
}

TEST_CASE("ldf_qflow_bound = rating: exact box, optimum unchanged")  // NOLINT
{
  for (const int n : {3, 4, 5, 6, 7, 8}) {
    for (const bool inscribed : {false, true}) {
      CAPTURE(n);
      CAPTURE(inscribed);
      const auto poly = std::format(R"(, "mva_polygon_sides": {}, )"
                                    R"("mva_polygon_inscribed": {})",
                                    n,
                                    inscribed ? "true" : "false");
      const auto off = qb_run(QbSpec {.opts = poly});
      const auto on = qb_run(QbSpec {
          .opts = poly + R"(, "ldf_qflow_bound": "rating")",
      });
      CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
      CHECK(on.free_cols < off.free_cols);
      const double f = (inscribed ? std::cos(std::numbers::pi / n) : 1.0)
          * ldf_polygon_q_factor(n);
      REQUIRE(on.qbound.at("l1").size() == 2);
      for (const double b : on.qbound.at("l1")) {
        CHECK(b == doctest::Approx(9.0 * f));
      }
      for (const double b : on.qbound.at("l2")) {
        CHECK(b == doctest::Approx(6.0 * f));
      }
      for (const double b : off.qbound.at("l1")) {
        CHECK(std::isinf(b));
      }
      // the open line has no Q column at all
      CHECK(on.qbound.at("l3").empty());
    }
  }
}

TEST_CASE(
    "ldf_qflow_bound = rating: per-block derate, unrated lines")  // NOLINT
{
  const auto on = qb_run(QbSpec {
      .opts = R"(, "ldf_qflow_bound": "rating")",
      .line2 = R"(, "ldf_rating_factor": [[1.0, 0.5]])",
  });
  const auto off = qb_run(QbSpec {
      .line2 = R"(, "ldf_rating_factor": [[1.0, 0.5]])",
  });
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  REQUIRE(on.qbound.at("l2").size() == 2);
  CHECK(on.qbound.at("l2")[0] == doctest::Approx(6.0));
  CHECK(on.qbound.at("l2")[1] == doctest::Approx(3.0));
  // an unrated line stays free
  REQUIRE(on.qbound.at("l4").size() == 2);
  CHECK(std::isinf(on.qbound.at("l4")[0]));
}
