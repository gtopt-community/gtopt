// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_input_validation_guards.cpp
 * @brief     Option / input validation: rejected up front by
 *            validate_planning, and guarded again where the value is used
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Each input below used to reach arithmetic that is undefined or
 * non-finite (a `std::clamp` with lo > hi, a division by 0, an
 * unbounded LP, an out-of-range read, unbounded recursion).  The checks
 * are in validate_planning (all errors together, element named) and at
 * the use site, for a planning built through the library API without
 * validation.
 */

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/units.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] Planning ivg_planning()
{
  Planning p;
  p.simulation.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  p.simulation.stage_array = {
      {
          .uid = Uid {1},
          .count_block = 1,
      },
  };
  p.simulation.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  p.system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  p.system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      },
  };
  p.system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 200.0,
      },
  };
  return p;
}

[[nodiscard]] bool ivg_has_error(const ValidationResult& r,
                                 std::string_view needle)
{
  return std::ranges::any_of(
      r.errors, [needle](const std::string& m) { return m.contains(needle); });
}

/// Build the LP of @p p (no validation) and return the LpBuildError.
[[nodiscard]] LpBuildErrorInfo ivg_build_error(const Planning& p)
{
  const PlanningOptionsLP options(p.options);
  SimulationLP simulation_lp(p.simulation, options);
  try {
    const SystemLP system_lp(p.system, simulation_lp);
  } catch (const LpBuildError& err) {
    return err.info();
  }
  FAIL("expected an LpBuildError");
  return {};
}

}  // namespace

TEST_CASE("kvl_row_clamp must be finite and >= 1")  // NOLINT
{
  SUBCASE("validate_planning rejects it")
  {
    for (const double k : {0.5, 0.0, -2.0, std::nan("")}) {
      auto p = ivg_planning();
      p.options.lp_matrix_options.kvl_row_clamp = k;
      const auto r = validate_planning(p);
      CHECK(ivg_has_error(r, "lp_matrix_options.kvl_row_clamp"));
    }
    auto p = ivg_planning();
    p.options.lp_matrix_options.kvl_row_clamp = 1.0;
    CHECK_FALSE(ivg_has_error(validate_planning(p), "kvl_row_clamp"));
  }

  SUBCASE("the row factor stays finite without validation")
  {
    PlanningOptions po;
    po.lp_matrix_options.kvl_row_scale = true;
    po.lp_matrix_options.kvl_x_ref = 0.02;
    po.lp_matrix_options.kvl_row_clamp = 0.5;  // lo = 2 > hi = 0.5
    const PlanningOptionsLP bad(po);
    // An invalid clamp is the identity factor, never lo > hi (UB).
    CHECK(bad.kvl_row_factor(0.001) == doctest::Approx(1.0));

    po.lp_matrix_options.kvl_row_clamp = 0.0;  // 1/k = inf
    const PlanningOptionsLP zero(po);
    CHECK(std::isfinite(zero.kvl_row_factor(0.001)));

    po.lp_matrix_options.kvl_row_clamp = 10.0;
    const PlanningOptionsLP good(po);
    CHECK(good.kvl_row_factor(0.001) == doctest::Approx(10.0));
  }
}

TEST_CASE("water_dual_clamp must be finite and >= 1")  // NOLINT
{
  SUBCASE("validate_planning rejects it")
  {
    auto p = ivg_planning();
    p.options.lp_matrix_options.water_dual_clamp = 0.0;
    CHECK(ivg_has_error(validate_planning(p),
                        "lp_matrix_options.water_dual_clamp"));
  }

  SUBCASE("a hinted row stays finite without validation")
  {
    LinearProblem lp("water_dual_clamp");
    const auto col = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 10.0,
    });
    SparseRow row {
        .dual_hint = 5.0,
    };
    row[col] = 1.0;
    std::ignore = lp.add_row(std::move(row).less_equal(1.0));

    const auto flat = lp.flatten({
        .water_dual_target = 1.0,
        .water_dual_clamp = 0.0,  // 1/k = inf would scale the row by inf
    });
    REQUIRE(flat.matval.size() == 1);
    CHECK(std::isfinite(flat.matval.front()));
    CHECK(std::ranges::all_of(flat.rowub,
                              [](double v) { return std::isfinite(v); }));
  }
}

TEST_CASE("Stage.period_hours must be finite and > 0")  // NOLINT
{
  for (const double ph : {0.0, -24.0, std::numeric_limits<double>::infinity()})
  {
    auto p = ivg_planning();
    p.simulation.stage_array.front().period_hours = ph;
    CHECK(ivg_has_error(validate_planning(p), "period_hours"));
  }
  auto p = ivg_planning();
  p.simulation.stage_array.front().period_hours = 24.0;
  CHECK_FALSE(ivg_has_error(validate_planning(p), "period_hours"));
}

TEST_CASE(
    "global demand_fail_segments above the cap fail the LP build")  // NOLINT
{
  auto p = ivg_planning();
  std::vector<ScalarFailSegment> segs;
  for (std::size_t k = 0; k <= max_fail_segments; ++k) {
    segs.push_back({
        .fraction = 1.0 / static_cast<double>(max_fail_segments + 1),
        .cost = 100.0 + static_cast<double>(k),
    });
  }
  p.options.model_options.demand_fail_segments = segs;
  // The library path (no validate_planning) used to build it and then
  // read the static output names out of range.
  const auto info = ivg_build_error(p);
  CHECK(info.class_name == "Demand");
  CHECK(info.field == "model_options.demand_fail_segments");

  // max_fail_segments itself still builds.
  segs.pop_back();
  p.options.model_options.demand_fail_segments = segs;
  const PlanningOptionsLP options(p.options);
  SimulationLP simulation_lp(p.simulation, options);
  CHECK_NOTHROW(SystemLP(p.system, simulation_lp));
}

TEST_CASE("Bus vmin_pu / vmax_pu voltage band")  // NOLINT
{
  SUBCASE("validate_planning")
  {
    const auto errs = [](OptReal lo, OptReal hi)
    {
      auto p = ivg_planning();
      p.system.bus_array.front().vmin_pu = lo;
      p.system.bus_array.front().vmax_pu = hi;
      return validate_planning(p);
    };
    CHECK(ivg_has_error(errs(-0.9, 1.1), "vmin_pu (-0.9)"));
    CHECK(ivg_has_error(errs(0.9, 0.0), "vmax_pu (0)"));
    CHECK(ivg_has_error(errs(1.1, 0.9), "vmin_pu (1.1) > vmax_pu (0.9)"));
    CHECK_FALSE(ivg_has_error(errs(0.9, 1.1), "vmin_pu"));
    CHECK_FALSE(ivg_has_error(errs(0.0, 1.1), "vmin_pu"));
  }

  SUBCASE("LinDistFlow build rejects a negative vmin_pu")
  {
    // Two-bus feeder; vmin_pu = -0.9 used to give w >= 0.81, i.e. a
    // silently inverted voltage floor.
    constexpr std::string_view json = R"({
  "options": {"model_options": {"use_single_bus": false,
    "use_kirchhoff": true, "scale_objective": 1,
    "network_model": "lindistflow"}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {"name": "ldf_band",
    "bus_array": [
      {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
      {"uid": 2, "name": "b", "voltage": 10, "vmin_pu": -0.9,
       "vmax_pu": 1.1}],
    "generator_array": [{"uid": 1, "name": "src", "bus": 1, "gcost": 50,
      "pmax": 100, "qmin": -100, "qmax": 100}],
    "demand_array": [{"uid": 1, "name": "d", "bus": 2, "lmax": 1}],
    "line_array": [{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
      "voltage": 10, "resistance": 1.0, "reactance": 2.0}]}})";
    const auto p = gtopt::test_json::planning_from_json_strict(json);
    const auto info = ivg_build_error(p);
    CHECK(info.class_name == "Bus");
    CHECK(info.name == "b");
    CHECK(info.field == "vmin_pu / vmax_pu");
  }
}

TEST_CASE(
    "HydrogenDemand with a price needs a node or a finite lmax")  // NOLINT
{
  const auto planning = [](bool with_lmax)
  {
    auto p = ivg_planning();
    HydrogenDemand hd {
        .uid = Uid {1},
        .name = "h2_export",
        .price = 50.0,
    };
    if (with_lmax) {
      hd.lmax = 10.0;
    }
    p.system.hydrogen_demand_array = {hd};
    return p;
  };

  SUBCASE("validate_planning")
  {
    auto unbounded = planning(false);
    CHECK(ivg_has_error(validate_planning(unbounded),
                        "HydrogenDemand 'h2_export'"));
    auto bounded = planning(true);
    CHECK_FALSE(ivg_has_error(validate_planning(bounded), "HydrogenDemand"));
  }

  SUBCASE("the LP build refuses the unbounded column")
  {
    const auto info = ivg_build_error(planning(false));
    CHECK(info.class_name == "HydrogenDemand");
    CHECK(info.field == "lmax");
  }
}

TEST_CASE("unit expressions: nesting depth and length are capped")  // NOLINT
{
  using units::kMaxUnitExpressionLength;
  using units::kMaxUnitParenDepth;
  using units::UnitCatalog;
  using units::UnitErrorCode;
  const auto nested = [](int depth)
  {
    return std::string(static_cast<std::size_t>(depth), '(') + "MW"
        + std::string(static_cast<std::size_t>(depth), ')');
  };
  const auto& cat = UnitCatalog::instance();

  CHECK(cat.parse(nested(kMaxUnitParenDepth)).has_value());

  const auto deep = cat.parse(nested(kMaxUnitParenDepth + 1));
  REQUIRE_FALSE(deep.has_value());
  CHECK(deep.error().code == UnitErrorCode::syntax);
  CHECK(deep.error().message.contains("nested"));

  // 100k '(' used to recurse once per level and overflow the stack.
  const auto huge = cat.parse(std::string(100000, '('));
  REQUIRE_FALSE(huge.has_value());
  CHECK(huge.error().code == UnitErrorCode::syntax);

  const auto longer = cat.parse(std::string(kMaxUnitExpressionLength + 1, 'W'));
  REQUIRE_FALSE(longer.has_value());
  CHECK(longer.error().code == UnitErrorCode::syntax);
  CHECK(longer.error().message.contains("longer than"));
}

TEST_CASE(
    "Stage with an empty block span is rejected at the LP build")  // NOLINT
{
  // count_block = 0 selects no block.  validate_planning rejects it; a
  // planning built through the library API without validation must not
  // reach the elements' unguarded stage.blocks().front() / .back() reads
  // (UB on an empty span): the LP build throws, naming the stage.
  auto p = ivg_planning();
  p.simulation.stage_array.front().count_block = 0;
  CHECK(ivg_has_error(validate_planning(p), "count_block"));

  const auto info = ivg_build_error(p);
  CHECK(info.class_name == "Stage");
  CHECK(info.field == "count_block");
  CHECK(info.detail.contains("selects no blocks"));

  // The one-block stage builds.
  auto ok = ivg_planning();
  const PlanningOptionsLP options(ok.options);
  SimulationLP simulation_lp(ok.simulation, options);
  CHECK_NOTHROW([&] { const SystemLP built(ok.system, simulation_lp); }());
}
