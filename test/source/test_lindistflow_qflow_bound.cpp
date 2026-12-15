// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_qflow_bound.cpp
 * @brief     Bounds of the LinDistFlow reactive-flow column `Line.qflow`
 *            (`model_options.ldf_qflow_bound`)
 *
 * Two-bus feeder (slack `s` —line r = 1 Ω, x = 2 Ω at 10 kV→ bus `b`,
 * one load at power factor 0.8).  `free` (default) keeps Q free;
 * `rating` bounds it by the MVA polygon's extent along Q, a bound the
 * polygon rows already imply, so the optimum does not move.
 */

#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <numbers>
#include <string>

#include <doctest/doctest.h>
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

struct QbFeeder
{
  std::string model {};  ///< extra model_options (leading comma)
  std::string line {};  ///< extra fields of the line (leading comma)
  double lmax {0.8};
};

std::string qb_feeder_json(const QbFeeder& f)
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
    "name": "ldfqb",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": {}, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0{}}}
    ]
  }}
}})",
      f.model,
      f.lmax,
      f.line);
}

struct QbResult
{
  double lowb {};  ///< qflow lower bound [MVAr]
  double uppb {};  ///< qflow upper bound [MVAr]
  double infinity {};  ///< solver infinity
  double obj {};  ///< optimal objective [$]
  double qflow {};  ///< optimal qflow [MVAr]
};

QbResult qb_solve(const QbFeeder& f)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(qb_feeder_json(f));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  QbResult r;
  r.infinity = lp.infinity();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto& line = system_lp.elements<LineLP>().front();
  const auto& q = line.qflow_cols_at(scenario, stage);
  const auto it = q.find(buid);
  REQUIRE(it != q.end());
  const auto col = it->second;
  r.lowb = lp.get_col_low()[col];
  r.uppb = lp.get_col_upp()[col];
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(lp.is_optimal());
  r.obj = lp.get_obj_value_raw();
  r.qflow = lp.get_col_sol()[col];
  return r;
}

[[nodiscard]] bool is_free(const QbResult& r)
{
  return r.lowb <= -r.infinity && r.uppb >= r.infinity;
}

constexpr auto rated = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0)";
constexpr auto rating_opt = R"(, "ldf_qflow_bound": "rating")";

}  // namespace

TEST_CASE("ldf_qflow_bound option parsing and default")  // NOLINT
{
  PlanningOptions opts;
  CHECK(PlanningOptionsLP(opts).ldf_qflow_bound() == LdfQflowBound::free);
  opts.model_options.ldf_qflow_bound = "rating";
  CHECK(PlanningOptionsLP(opts).ldf_qflow_bound() == LdfQflowBound::rating);
  opts.model_options.ldf_qflow_bound = "bogus";
  CHECK(PlanningOptionsLP(opts).ldf_qflow_bound() == LdfQflowBound::free);

  ModelOptions a;
  ModelOptions b;
  b.ldf_qflow_bound = "rating";
  CHECK(b.has_any());
  a.merge(b);
  CHECK(a.ldf_qflow_bound.value_or("") == "rating");
}

TEST_CASE("LinDistFlow qflow bound: free by default")  // NOLINT
{
  const auto def = qb_solve(QbFeeder {.line = rated});
  CHECK(is_free(def));
  const auto expl = qb_solve(QbFeeder {
      .model = R"(, "ldf_qflow_bound": "free")",
      .line = rated,
  });
  CHECK(is_free(expl));
}

TEST_CASE("LinDistFlow qflow bound: rating bounds Q")  // NOLINT
{
  SUBCASE("direction rating, octagon (side normal to Q)")
  {
    const auto r = qb_solve(QbFeeder {.model = rating_opt, .line = rated});
    CHECK(r.lowb == doctest::Approx(-1.0));
    CHECK(r.uppb == doctest::Approx(1.0));
  }

  SUBCASE("smax under ldf_use_smax")
  {
    const auto r = qb_solve(QbFeeder {
        .model = R"(, "ldf_qflow_bound": "rating", "ldf_use_smax": true)",
        .line = R"(, "tmax_ab": 1.0, "tmax_ba": 1.0, "smax": 2.5)",
        .lmax = 0.5,
    });
    CHECK(r.lowb == doctest::Approx(-2.5));
    CHECK(r.uppb == doctest::Approx(2.5));
  }

  SUBCASE("hexagon: vertex extent S / cos(pi/6)")
  {
    const auto r = qb_solve(QbFeeder {
        .model = R"(, "ldf_qflow_bound": "rating",
                    "mva_polygon_sides": 6)",
        .line = rated,
    });
    const double ext = 1.0 / std::cos(std::numbers::pi / 6.0);
    CHECK(r.lowb == doctest::Approx(-ext));
    CHECK(r.uppb == doctest::Approx(ext));
  }

  SUBCASE("expandable line: capacity column upper bound")
  {
    // capacity 0 + 20 modules of 0.1 MVA → C_max = 2 MVA
    const auto r = qb_solve(QbFeeder {
        .model = rating_opt,
        .line = R"(, "capacity": 0, "expcap": 0.1, "expmod": 20,
                   "annual_capcost": 8760)",
    });
    CHECK(r.lowb == doctest::Approx(-2.0));
    CHECK(r.uppb == doctest::Approx(2.0));
  }
}

TEST_CASE("LinDistFlow qflow bound: unrated line stays free")  // NOLINT
{
  const auto r = qb_solve(QbFeeder {.model = rating_opt});
  CHECK(is_free(r));
  // no polygon (sides = 0): no implied bound, Q stays free
  const auto r0 = qb_solve(QbFeeder {
      .model = R"(, "ldf_qflow_bound": "rating", "mva_polygon_sides": 0)",
      .line = rated,
  });
  CHECK(is_free(r0));
}

TEST_CASE("LinDistFlow qflow bound: same optimum free vs rating")  // NOLINT
{
  struct Case
  {
    const char* name;
    std::string extra_model;
    std::string line;
    double lmax;
  };
  const std::array cases {
      Case {
          .name = "inside the circle",
          .extra_model = "",
          .line = rated,
          .lmax = 0.8,
      },
      Case {
          .name = "octagon binds",
          .extra_model = "",
          .line = rated,
          .lmax = 0.9,
      },
      Case {
          .name = "hexagon binds",
          .extra_model = R"(, "mva_polygon_sides": 6)",
          .line = rated,
          .lmax = 0.9,
      },
      Case {
          .name = "expansion",
          .extra_model = "",
          .line = R"(, "capacity": 0, "expcap": 0.1, "expmod": 20,
                     "annual_capcost": 8760)",
          .lmax = 0.8,
      },
  };
  for (const auto& c : cases) {
    CAPTURE(c.name);
    const auto fr = qb_solve(QbFeeder {
        .model = c.extra_model,
        .line = c.line,
        .lmax = c.lmax,
    });
    const auto rt = qb_solve(QbFeeder {
        .model = std::string {rating_opt} + c.extra_model,
        .line = c.line,
        .lmax = c.lmax,
    });
    CHECK(rt.obj == doctest::Approx(fr.obj).epsilon(1e-9));
    CHECK(rt.qflow == doctest::Approx(fr.qflow).epsilon(1e-7));
    CHECK(std::abs(rt.qflow) <= rt.uppb + 1e-9);
  }
}
