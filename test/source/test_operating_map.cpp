// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_operating_map.cpp
 * @brief     OperatingMap stage 1: λ helper, geometry,
 *            fixed / indexed / modes on a CarrierProcess, the mode cap,
 *            AMPL params, PAMPL data forms and interp() parity
 * @date      Mon Dec 14 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The test system: a heat source SRC (1 $/MWh-th) feeds an absorption
 * chiller "ads" (input HEAT ratio 1, output COLD ratio = COP) that must
 * serve a fixed 6 MW-th cooling demand.  The objective is the heat the
 * chiller burns, 6 / COP per block, so every formulation has a closed
 * form.
 */

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/carrier_process_lp.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/lambda_interp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/operating_map_geometry.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace opmap_test
{

/// One stage of two 1-hour blocks.
constexpr std::string_view two_blocks = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]
  }
})";

/// SRC → HEAT → ads → COLD (6 MW-th demand).  `ads` has the scalar COP
/// 0.6; a map replaces it.
constexpr std::string_view chiller = R"({
  "name": "chiller",
  "commodity_node_array": [{"uid": 1, "name": "HEAT"},
                           {"uid": 2, "name": "COLD"}],
  "commodity_demand_array": [
    {"uid": 1, "name": "cool", "commodity_node": "COLD", "lmin": 6,
     "lmax": 6}
  ],
  "carrier_process_array": [
    {"uid": 1, "name": "SRC", "vcost": 1, "outputs": [{"node": "HEAT"}]},
    {"uid": 2, "name": "ads", "inputs": [{"node": "HEAT", "ratio": 1}],
     "outputs": [{"node": "COLD", "ratio": 0.6}]}
  ]
})";

/// A 1-D indexed map: COP over the condenser temperature, 0.7 at 22 °C
/// and 0.4 at 28 °C; the schedule gives 24 °C and 26 °C (COP 0.6, 0.5).
constexpr std::string_view indexed_map = R"({
  "uid": 1, "name": "ads_cop", "host": "ads", "formulation": "indexed",
  "axes": [{"name": "t_cond", "unit": "degC", "value": [[24, 26]]}],
  "values": [{"name": "cop", "unit": "kW/kW"}],
  "points": [[22, 0.7], [28, 0.4]],
  "flows": [{"flow": "outputs[0]", "value": "cop"}]
})";

[[nodiscard]] Planning make_case(std::string_view system_json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(two_blocks);
  planning.system = gtopt::test_json::system_from_json_strict(system_json);
  return planning;
}

/// @p planning with the OperatingMap @p map_json added.
[[nodiscard]] Planning with_map(Planning planning, std::string_view map_json)
{
  const auto sys = gtopt::test_json::system_from_json_strict(
      std::format(R"({{"name": "m", "operating_map_array": [{}]}})", map_json));
  for (const auto& m : sys.operating_map_array) {
    planning.system.operating_map_array.push_back(m);
  }
  return planning;
}

/// A planning case expanded, built and solved.
struct OpmapCase
{
  Planning planning;
  PlanningOptionsLP options;
  SimulationLP simulation;
  SystemLP system;
  std::vector<double> sol;
  double obj {0.0};

  static Planning expanded(Planning p)
  {
    const PlanningOptionsLP opts(p.options);
    p.system.expand_operating_maps(opts.operating_map_mode());
    return p;
  }

  explicit OpmapCase(Planning pplanning)
      : planning(expanded(std::move(pplanning)))
      , options(planning.options)
      , simulation(planning.simulation, options)
      , system(planning.system, simulation)
  {
    auto&& li = system.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    const auto view = li.get_col_sol();
    sol.assign(view.begin(), view.end());
    obj = li.get_obj_value();
  }

  [[nodiscard]] const CarrierProcessLP& process(std::string_view name) const
  {
    for (const auto& p : system.elements<CarrierProcessLP>()) {
      if (p.carrier_process().name == name) {
        return p;
      }
    }
    FAIL("no process " << name);
    return system.elements<CarrierProcessLP>().front();
  }

  [[nodiscard]] const OperatingMapLP& map() const
  {
    REQUIRE_FALSE(system.elements<OperatingMapLP>().empty());
    return system.elements<OperatingMapLP>().front();
  }

  [[nodiscard]] ColIndex activity_col(std::string_view name,
                                      std::size_t block,
                                      int mode = 1) const
  {
    const auto& scenario = system.scene().scenarios()[0];
    const auto& stage = system.phase().stages()[0];
    const auto& cols = process(name).activity_cols_at(scenario, stage, mode);
    REQUIRE(cols.size() > block);
    auto it = cols.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(block));
    return it->second;
  }

  [[nodiscard]] double activity(std::string_view name,
                                std::size_t block,
                                int mode = 1) const
  {
    return sol[activity_col(name, block, mode)];
  }
};

/// The build error of @p planning ("" when it builds).
[[nodiscard]] std::string opmap_build_error(Planning planning)
{
  try {
    const OpmapCase c(std::move(planning));
  } catch (const std::exception& err) {
    return err.what();
  }
  return {};
}

/// True when an error of @p result contains @p text.
[[nodiscard]] bool opmap_has_error(const ValidationResult& result,
                                   std::string_view text)
{
  return std::ranges::any_of(
      result.errors, [&](const std::string& e) { return e.contains(text); });
}

/// Every coefficient, bound and cost of two LPs is the same.
void check_same_lp(const OpmapCase& a, const OpmapCase& b)
{
  const auto& la = a.system.linear_interface();
  const auto& lb = b.system.linear_interface();
  REQUIRE(la.get_numrows() == lb.get_numrows());
  REQUIRE(la.get_numcols() == lb.get_numcols());
  const auto same = [](auto x, auto y) { return std::ranges::equal(x, y); };
  CHECK(same(la.get_col_low_raw(), lb.get_col_low_raw()));
  CHECK(same(la.get_col_upp_raw(), lb.get_col_upp_raw()));
  CHECK(same(la.get_obj_coeff(), lb.get_obj_coeff()));
  CHECK(same(la.get_row_low_raw(), lb.get_row_low_raw()));
  CHECK(same(la.get_row_upp_raw(), lb.get_row_upp_raw()));
  for (Index r = 0; r < la.get_numrows(); ++r) {
    for (Index col = 0; col < la.get_numcols(); ++col) {
      CAPTURE(r);
      CAPTURE(col);
      CHECK(la.get_coeff_raw(RowIndex {r}, ColIndex {col})
            == lb.get_coeff_raw(RowIndex {r}, ColIndex {col}));
    }
  }
}

// ── λ helper and geometry ─────────────────────────────────────────────

TEST_CASE("lambda_interp: multilinear on a full grid")  // NOLINT
{
  // 2 × 2 grid, row-major points (x, y).
  const std::vector<double> coords {0, 0, 0, 1, 1, 0, 1, 1};
  const auto grid = LambdaGrid::build(2, coords);
  REQUIRE(grid.has_value());
  CHECK(grid->domain() == LambdaDomain::rectangular);
  CHECK(grid->num_points() == 4U);

  SUBCASE("exact at a point")
  {
    const std::vector<double> s {1, 0};
    const auto w = grid->weights(s);
    REQUIRE(w.has_value());
    REQUIRE(w->size() == 1U);
    CHECK(w->front().point == 2U);
    CHECK(w->front().weight == doctest::Approx(1.0));
  }
  SUBCASE("bilinear in the middle")
  {
    const std::vector<double> values {0, 1, 2, 3};  // v = 2x + y
    const std::vector<double> s {0.25, 0.5};
    const auto w = grid->weights(s);
    REQUIRE(w.has_value());
    double sum = 0.0;
    for (const auto& lw : *w) {
      sum += lw.weight;
    }
    CHECK(sum == doctest::Approx(1.0));
    CHECK(lambda_dot(*w, values, 1, 0) == doctest::Approx(1.0));
  }
  SUBCASE("outside: error, or clamp")
  {
    const std::vector<double> s {1.5, 0.5};
    CHECK_FALSE(grid->weights(s).has_value());
    const auto w = grid->weights(s, /*clamp=*/true);
    REQUIRE(w.has_value());
    const std::vector<double> values {0, 1, 2, 3};
    CHECK(lambda_dot(*w, values, 1, 0) == doctest::Approx(2.5));
  }
}

TEST_CASE("lambda_interp: partial grid uses the Kuhn simplex")  // NOLINT
{
  // Trapezoid: (1, 1) is missing.
  const std::vector<double> coords {0, 0, 0, 1, 1, 0};
  const auto grid = LambdaGrid::build(2, coords);
  REQUIRE(grid.has_value());
  CHECK(grid->domain() == LambdaDomain::partial);
  const std::vector<double> values {0, 1, 2};  // v = 2x + y (affine)

  SUBCASE("below the diagonal: the simplex of the present corners")
  {
    const std::vector<double> s {0.25, 0.5};
    const auto w = grid->weights(s);
    REQUIRE(w.has_value());
    CHECK(lambda_dot(*w, values, 1, 0) == doctest::Approx(1.0));
  }
  SUBCASE("above the diagonal: the simplex needs the missing corner")
  {
    const std::vector<double> s {0.75, 0.5};
    const auto w = grid->weights(s);
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().contains("0.75"));
  }
}

TEST_CASE("lambda_interp: input errors")  // NOLINT
{
  SUBCASE("non-monotone declared grid")
  {
    const std::vector<double> coords {1, 2};
    const std::vector<std::vector<double>> declared {{2, 1}};
    const auto g = LambdaGrid::build(1, coords, declared);
    REQUIRE_FALSE(g.has_value());
    CHECK(g.error().contains("increasing"));
  }
  SUBCASE("a point off the declared grid")
  {
    const std::vector<double> coords {1, 1.5};
    const std::vector<std::vector<double>> declared {{1, 2}};
    CHECK_FALSE(LambdaGrid::build(1, coords, declared).has_value());
  }
  SUBCASE("duplicate point")
  {
    const std::vector<double> coords {1, 1};
    CHECK_FALSE(LambdaGrid::build(1, coords).has_value());
  }
  SUBCASE("non-finite coordinate")
  {
    const std::vector<double> coords {1, std::nan("")};
    CHECK_FALSE(LambdaGrid::build(1, coords).has_value());
  }
}

TEST_CASE("MapGeometry: affine fit, noise and report")  // NOLINT
{
  MapGeometryInput in;
  in.axis_names = {"x", "y"};
  in.value_names = {"affine", "bumpy"};
  for (const double x : {0.0, 1.0, 2.0}) {
    for (const double y : {0.0, 1.0}) {
      in.coords.push_back(x);
      in.coords.push_back(y);
      in.values.push_back(1.0 + (2.0 * x) + (3.0 * y));
      in.values.push_back(x == 1.0 ? 5.0 : 0.0);
    }
  }
  const auto g = MapGeometry::build(in);
  REQUIRE(g.has_value());
  CHECK(g->num_points() == 6U);
  CHECK(g->value_index("bumpy").value_or(9) == 1U);
  CHECK_FALSE(g->value_index("nope").has_value());
  CHECK(g->fits()[0].affine_max_abs == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(g->fits()[1].noise_max_abs > 1.0);
  const std::vector<double> s {0.5, 0.5};
  CHECK(g->eval(s, 0).value_or(-1) == doctest::Approx(1.0 + 1.0 + 1.5));
  CHECK(g->report().contains("rectangular"));
}

// ── Formulations on a CarrierProcess ──────────────────────────────────

TEST_CASE("OperatingMap: no map keeps the LP of the process")  // NOLINT
{
  // A `fixed` map at the scalar ratio and an `indexed` map with a
  // constant schedule at it stamp exactly the coefficients of the plain
  // process: no extra column, row or cost.
  const OpmapCase plain(make_case(chiller));
  CHECK(plain.obj == doctest::Approx(20.0));

  SUBCASE("fixed at the reference")
  {
    const OpmapCase c(with_map(make_case(chiller), R"({
      "uid": 1, "name": "m", "host": "ads", "formulation": "fixed",
      "axes": [{"name": "t", "unit": "degC", "reference": 25}],
      "values": [{"name": "cop", "unit": "kW/kW"}],
      "points": [[22, 0.6], [28, 0.6]],
      "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));
    check_same_lp(plain, c);
  }
  SUBCASE("indexed on a constant schedule")
  {
    const OpmapCase c(with_map(make_case(chiller), R"({
      "uid": 1, "name": "m", "host": "ads", "formulation": "indexed",
      "axes": [{"name": "t", "unit": "degC", "value": 22}],
      "values": [{"name": "cop", "unit": "kW/kW"}],
      "points": [[22, 0.6], [28, 0.3]],
      "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));
    check_same_lp(plain, c);
  }
}

TEST_CASE("OperatingMap: fixed")  // NOLINT
{
  // COP at 25 °C = 0.55: heat = 6 / 0.55 per block.
  const OpmapCase c(with_map(make_case(chiller), R"({
    "uid": 1, "name": "m", "host": "ads", "formulation": "fixed",
    "axes": [{"name": "t_cond", "unit": "degC", "reference": 25}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[22, 0.7], [28, 0.4]],
    "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));
  CHECK(c.planning.system.carrier_process_array[1].outputs[0].ratio
        == doctest::Approx(0.55));
  CHECK(c.obj == doctest::Approx(2.0 * 6.0 / 0.55));
}

TEST_CASE("OperatingMap: indexed gives per-block ratios")  // NOLINT
{
  const OpmapCase c(with_map(make_case(chiller), indexed_map));
  // COP 0.6 then 0.5: activity 10 and 12 MW-th of heat.
  CHECK(c.activity("ads", 0) == doctest::Approx(10.0));
  CHECK(c.activity("ads", 1) == doctest::Approx(12.0));
  CHECK(c.obj == doctest::Approx(22.0));
  CHECK(c.map().formulation() == MapFormulation::indexed);
  CHECK(c.map().has_block_ratios());

  const auto& stage = c.system.phase().stages()[0];
  const auto s = stage.uid();
  const auto b1 = stage.blocks()[0].uid();
  const auto b2 = stage.blocks()[1].uid();
  CHECK(c.map().param_ratio(0, s, b1).value_or(-1) == doctest::Approx(0.6));
  CHECK(c.map().param_ratio(0, s, b2).value_or(-1) == doctest::Approx(0.5));
  CHECK(c.map().param_state(0, s, b2).value_or(-1) == doctest::Approx(26.0));
  CHECK_FALSE(c.map().param_ratio(3, s, b1).has_value());
  CHECK_FALSE(c.map().param_capacity_value(s, b1).has_value());

  SUBCASE("a state outside the table is a build error naming the block")
  {
    const auto err = opmap_build_error(with_map(make_case(chiller), R"({
      "uid": 1, "name": "ads_cop", "host": "ads",
      "axes": [{"name": "t_cond", "unit": "degC", "value": [[24, 30]]}],
      "values": [{"name": "cop", "unit": "kW/kW"}],
      "points": [[22, 0.7], [28, 0.4]],
      "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));
    CHECK(err.contains("ads_cop"));
    CHECK(err.contains("30"));
  }
  SUBCASE("extrapolate clamp holds the edge value")
  {
    const OpmapCase k(with_map(make_case(chiller), R"({
      "uid": 1, "name": "ads_cop", "host": "ads", "extrapolate": "clamp",
      "axes": [{"name": "t_cond", "unit": "degC", "value": [[24, 30]]}],
      "values": [{"name": "cop", "unit": "kW/kW"}],
      "points": [[22, 0.7], [28, 0.4]],
      "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));
    CHECK(k.activity("ads", 1) == doctest::Approx(6.0 / 0.4));
  }
  SUBCASE("operating_map_mode overrides the formulation")
  {
    auto planning = with_map(make_case(chiller), R"({
      "uid": 1, "name": "m", "host": "ads", "formulation": "indexed",
      "axes": [{"name": "t", "unit": "degC", "value": [[24, 26]],
                "reference": 25}],
      "values": [{"name": "cop", "unit": "kW/kW"}],
      "points": [[22, 0.7], [28, 0.4]],
      "flows": [{"flow": "outputs[0]", "value": "cop"}]})");
    planning.options.model_options.operating_map_mode = "fixed";
    const OpmapCase k(std::move(planning));
    CHECK(k.obj == doctest::Approx(2.0 * 6.0 / 0.55));
  }
}

TEST_CASE("OperatingMap: modes over a choice axis")  // NOLINT
{
  // Generator temperature is a choice (two modes), the condenser
  // temperature a schedule.  Mode 1 (48.6 °C): heat 1.0, COP 0.6 → 0.3;
  // mode 2 (51.31 °C): heat 1.5, COP 1.0 → 0.7 over 22 → 28 °C.
  constexpr std::string_view two_value_chiller = R"({
    "name": "chiller",
    "commodity_node_array": [{"uid": 1, "name": "HEAT"},
                             {"uid": 2, "name": "COLD"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "cool", "commodity_node": "COLD", "lmin": 6,
       "lmax": 6}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "SRC", "vcost": 1, "outputs": [{"node": "HEAT"}]},
      {"uid": 2, "name": "ads", "inputs": [{"node": "HEAT", "ratio": 1}],
       "outputs": [{"node": "COLD", "ratio": 1}]}
    ]
  })";
  constexpr std::string_view modes_map = R"({
    "uid": 1, "name": "ads_map", "host": "ads", "formulation": "modes",
    "axes": [{"name": "t_gen", "source": "choice", "unit": "degC"},
             {"name": "t_cond", "unit": "degC", "value": [[25, 25]]}],
    "values": [{"name": "heat", "unit": "kW/kW"},
               {"name": "cop", "unit": "kW/kW"}],
    "points": [[48.6, 22, 1.0, 0.6], [48.6, 28, 1.0, 0.3],
               [51.31, 22, 1.5, 1.0], [51.31, 28, 1.5, 0.7]],
    "flows": [{"flow": "inputs[0]", "value": "heat"},
              {"flow": "outputs[0]", "value": "cop"}]})";
  const OpmapCase c(with_map(make_case(two_value_chiller), modes_map));
  CHECK(c.process("ads").num_modes() == 2U);
  // At 25 °C: mode 1 burns 1.0 / 0.45 per unit of cold, mode 2
  // 1.5 / 0.85 (cheaper): the LP runs mode 2 only.
  CHECK(c.activity("ads", 0, 1) == doctest::Approx(0.0));
  CHECK(c.activity("ads", 0, 2) == doctest::Approx(6.0 / 0.85));
  CHECK(c.obj == doctest::Approx(2.0 * 6.0 * 1.5 / 0.85));

  SUBCASE("the expansion is idempotent")
  {
    auto planning = with_map(make_case(two_value_chiller), modes_map);
    planning.system.expand_operating_maps();
    planning.system.expand_operating_maps();
    CHECK(planning.system.carrier_process_array[1].inputs.size() == 2U);
    CHECK(planning.system.carrier_process_array[1].outputs.size() == 2U);
  }
  SUBCASE("a multi-mode host is rejected")
  {
    auto planning = with_map(make_case(two_value_chiller), modes_map);
    planning.system.carrier_process_array[1].outputs[0].mode = 3;
    CHECK_THROWS_WITH_AS(planning.system.expand_operating_maps(),
                         doctest::Contains("single-mode host"),
                         std::invalid_argument);
  }
}

TEST_CASE("OperatingMap: more than 8 modes")  // NOLINT
{
  // Twelve choice points: the host gets 12 modes, beyond the 8 named
  // ones; the LP picks the best COP (the last point).
  std::string points;
  for (int k = 0; k < 12; ++k) {
    points +=
        std::format("{}[{}, {}]", k == 0 ? "" : ", ", 40 + k, 0.3 + (0.05 * k));
  }
  const auto map = std::format(R"({{
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{{"name": "t_gen", "source": "choice", "unit": "degC"}}],
    "values": [{{"name": "cop", "unit": "kW/kW"}}],
    "points": [{}],
    "flows": [{{"flow": "outputs[0]", "value": "cop"}}]}})",
                               points);
  auto planning = with_map(make_case(chiller), map);
  // The 12 map modes pass the mode cap.  (The commodity-only fixture has
  // no bus, a structural-completeness error unrelated to the map.)
  const auto validation = validate_planning(planning);
  CHECK_FALSE(opmap_has_error(validation, "out of range"));
  CHECK_FALSE(opmap_has_error(validation, "OperatingMap"));
  const OpmapCase c(std::move(planning));
  CHECK(c.process("ads").num_modes() == 12U);
  CHECK(c.map().formulation() == MapFormulation::modes);
  CHECK(c.activity("ads", 0, 12) == doctest::Approx(6.0 / 0.85));
  CHECK(c.obj == doctest::Approx(2.0 * 6.0 / 0.85));
  CHECK(CarrierProcessLP::mode_activity_name(11) == "activity_12");
  CHECK(CarrierProcessLP::mode_activity_name(0) == "activity");

  SUBCASE("hand-written mode 9: an error by default, allowed by the option")
  {
    auto p = make_case(chiller);
    p.system.carrier_process_array[1].outputs[0].mode = 9;
    p.system.carrier_process_array[1].inputs[0].mode = 9;
    CHECK(opmap_has_error(validate_planning(p), "out of range [1, 8]"));
    p.options.model_options.process_max_modes = 9;
    CHECK_FALSE(opmap_has_error(validate_planning(p), "out of range"));
    const OpmapCase k(std::move(p));
    CHECK(k.activity("ads", 0, 9) == doctest::Approx(10.0));
  }
}

TEST_CASE("OperatingMap: validation and load errors")  // NOLINT
{
  const auto errors_of = [](std::string_view map_json)
  {
    auto planning = with_map(make_case(chiller), map_json);
    return validate_planning(planning);
  };

  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "nope",
    "axes": [{"name": "t", "unit": "degC", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2, 1]]})"),
                        "not a CarrierProcess"));
  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{"name": "t", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2, 1]]})"),
                        "axis 't' has no unit"));
  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{"name": "t", "unit": "degC", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2]]})"),
                        "ragged table"));
  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "ads", "formulation": "hull",
    "axes": [{"name": "t", "unit": "degC", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2, 1]]})"),
                        "not available yet"));
  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{"name": "t", "unit": "degC", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2, 1]],
    "flows": [{"flow": "outputs[3]", "value": "cop"}]})"),
                        "not a flow of the host"));
  CHECK(opmap_has_error(errors_of(R"({
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{"name": "t", "unit": "degC", "value": 1}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[1, 1], [2, 1]],
    "flows": [{"flow": "outputs[0]", "value": "eta"}]})"),
                        "unknown value 'eta'"));
}

// ── AMPL interface ────────────────────────────────────────────────────

TEST_CASE("OperatingMap: a user constraint reads ratio_1")  // NOLINT
{
  // A second, expensive chiller (3 heat per cold) backs up `ads`, whose
  // activity the UC caps at 16 × ratio_1 (9.6 then 8.0):
  //   block 1: ads 9.6 → cold 5.76, backup 0.24 → heat 9.6 + 0.72;
  //   block 2: ads 8.0 → cold 4.00, backup 2.00 → heat 8.0 + 6.00.
  auto planning = with_map(make_case(chiller), indexed_map);
  planning.system.carrier_process_array.push_back(CarrierProcess {
      .uid = Uid {3},
      .name = "backup",
      .inputs = {{.node = SingleId {Name {"HEAT"}}, .ratio = 3.0}},
      .outputs = {{.node = SingleId {Name {"COLD"}}}},
  });
  planning.system.user_constraint_array.push_back(UserConstraint {
      .uid = Uid {1},
      .name = "ads_cap",
      .expression = "carrier_process('ads').activity <= 16 * "
                    "operating_map('ads_cop').ratio_1",
  });
  const OpmapCase c(std::move(planning));
  CHECK(c.activity("ads", 0) == doctest::Approx(9.6));
  CHECK(c.activity("ads", 1) == doctest::Approx(8.0));
  CHECK(c.obj == doctest::Approx(9.6 + 0.72 + 8.0 + 6.0));
}

TEST_CASE("OperatingMap: interp() in a user constraint = the native map")
// NOLINT
{
  // Native: the indexed map stamps cop(s_b) into the COLD balance.
  // PAMPL: `ads` has no cold output; `cold_src` (free) delivers
  //   cold_src = interp(cop, [24, 26]) * ads
  // so the two LPs have the same solution, and the UC coefficient is the
  // native balance coefficient (same table, same λ weights).
  auto native_planning = make_case(chiller);
  native_planning.system.user_set_array.push_back(UserSet {
      .name = "TC",
      .elements = {22, 28},
  });
  native_planning.system.user_table_array.push_back(UserTable {
      .name = "cop",
      .index_sets = {"TC"},
      .keys = {{22}, {28}},
      .values = {0.7, 0.4},
  });
  auto pampl_planning = native_planning;
  native_planning = with_map(std::move(native_planning), R"({
    "uid": 1, "name": "ads_cop", "host": "ads",
    "axes": [{"name": "t_cond", "unit": "degC", "value": [[24, 26]],
              "grid": "set:TC"}],
    "values": [{"name": "cop", "unit": "kW/kW", "param": "param:cop"}],
    "flows": [{"flow": "outputs[0]", "value": "cop"}]})");
  auto& procs = pampl_planning.system.carrier_process_array;
  procs[1].outputs.clear();
  procs.push_back(CarrierProcess {
      .uid = Uid {3},
      .name = "cold_src",
      .outputs = {{.node = SingleId {Name {"COLD"}}}},
  });
  pampl_planning.system.user_constraint_array.push_back(UserConstraint {
      .uid = Uid {1},
      .name = "ads_cold",
      .expression = "carrier_process('cold_src').activity - interp(cop, "
                    "[24, 26]) * carrier_process('ads').activity = 0",
  });

  const OpmapCase native(std::move(native_planning));
  const OpmapCase pampl(std::move(pampl_planning));
  CHECK(native.obj == doctest::Approx(22.0));
  CHECK(pampl.obj == doctest::Approx(native.obj));
  for (std::size_t b = 0; b < 2; ++b) {
    CAPTURE(b);
    CHECK(pampl.activity("ads", b)
          == doctest::Approx(native.activity("ads", b)));
    // The coefficient of `ads` in the UC row equals −ratio_1.
    const auto& li = pampl.system.linear_interface();
    const auto ads = pampl.activity_col("ads", b);
    const auto src = pampl.activity_col("cold_src", b);
    const auto& stage = native.system.phase().stages()[0];
    const double ratio =
        native.map()
            .param_ratio(0, stage.uid(), stage.blocks()[b].uid())
            .value_or(-1);
    bool found = false;
    for (Index r = 0; r < li.get_numrows(); ++r) {
      const double a = li.get_coeff(RowIndex {r}, ads);
      const double s = li.get_coeff(RowIndex {r}, src);
      if (s != 0.0 && a != 0.0) {
        CHECK(-a / s == doctest::Approx(ratio).epsilon(1e-14));
        found = true;
      }
    }
    CHECK(found);
  }
}

TEST_CASE(
    "OperatingMap: data from JSON, inline AMPL and an AMPL table "
    "build the same LP")  // NOLINT
{
  constexpr std::string_view map_ref = R"({
    "uid": 1, "name": "ads_cop", "host": "ads",
    "axes": [{"name": "t_gen", "unit": "degC", "value": [[50, 50]],
              "grid": "set:TGEN"},
             {"name": "t_cond", "unit": "degC", "value": [[24, 26]],
              "grid": "set:TCOND"}],
    "values": [{"name": "cop", "unit": "kW/kW", "param": "param:cop"}],
    "flows": [{"flow": "outputs[0]", "value": "cop"}]})";
  const auto from_pampl = [&](std::string_view src)
  {
    auto planning = make_case(chiller);
    auto parsed = PamplParser::parse(src);
    planning.system.user_set_array = std::move(parsed.user_sets);
    planning.system.user_table_array = std::move(parsed.user_tables);
    return with_map(std::move(planning), map_ref);
  };

  const OpmapCase json(with_map(make_case(chiller), R"({
    "uid": 1, "name": "ads_cop", "host": "ads",
    "axes": [{"name": "t_gen", "unit": "degC", "value": [[50, 50]]},
             {"name": "t_cond", "unit": "degC", "value": [[24, 26]]}],
    "values": [{"name": "cop", "unit": "kW/kW"}],
    "points": [[48, 22, 0.6], [48, 28, 0.3], [52, 22, 0.8], [52, 28, 0.5]],
    "flows": [{"flow": "outputs[0]", "value": "cop"}]})"));

  const OpmapCase table_form(from_pampl(R"(
    set TGEN := 48 52;
    set TCOND := 22 28;
    param cop{TGEN, TCOND}:  22   28 :=
                       48    0.6  0.3
                       52    0.8  0.5 ;
  )"));
  check_same_lp(json, table_form);

  const OpmapCase list_form(from_pampl(R"(
    set TGEN := 48 52;
    set TCOND := 22 28;
    param cop{TGEN, TCOND} := 48 22 0.6  48 28 0.3  52 22 0.8  52 28 0.5;
  )"));
  check_same_lp(json, list_form);

  const auto dir = gtopt::test::unique_test_dir("opmap_table");
  {
    std::ofstream csv(dir / "ads_map.csv");
    csv << "TGEN,TCOND,cop\n48,22,0.6\n48,28,0.3\n52,22,0.8\n52,28,0.5\n";
  }
  const OpmapCase csv_form(
      from_pampl(std::format(R"(
    set TGEN;
    set TCOND;
    table ads_map IN "{}": [TGEN, TCOND], cop;
    read table ads_map;
  )",
                             (dir / "ads_map.csv").string())));
  check_same_lp(json, csv_form);
  std::filesystem::remove_all(dir);
}

TEST_CASE("OperatingMap: AMPL data errors")  // NOLINT
{
  const auto planning_with = [](std::string_view pampl, std::string_view map)
  {
    auto planning = make_case(chiller);
    auto parsed = PamplParser::parse(pampl);
    planning.system.user_set_array = std::move(parsed.user_sets);
    planning.system.user_table_array = std::move(parsed.user_tables);
    return with_map(std::move(planning), map);
  };
  constexpr std::string_view map = R"({
    "uid": 1, "name": "m", "host": "ads",
    "axes": [{"name": "t", "unit": "degC", "value": [[24, 26]],
              "grid": "set:TC"}],
    "values": [{"name": "cop", "unit": "kW/kW", "param": "param:cop"}],
    "flows": [{"flow": "outputs[0]", "value": "cop"}]})";

  SUBCASE("a non-monotone axis")
  {
    auto p =
        planning_with("set TC := 28 22; param cop{TC} := 22 0.7 28 0.4;", map);
    CHECK_THROWS_WITH_AS(p.system.expand_operating_maps(),
                         doctest::Contains("increasing"),
                         std::invalid_argument);
  }
  SUBCASE("a unit mismatch")
  {
    auto p =
        planning_with("set TC := 22 28; param cop{TC} := 22 0.7 28 0.4;", map);
    p.system.user_set_array.front().unit = "K";
    CHECK_THROWS_WITH_AS(p.system.expand_operating_maps(),
                         doctest::Contains("unit mismatch"),
                         std::invalid_argument);
  }
  SUBCASE("an unknown param")
  {
    auto p = planning_with("set TC := 22 28; param eta{TC} := 22 0.7;", map);
    CHECK_THROWS_WITH_AS(p.system.expand_operating_maps(),
                         doctest::Contains("no multi-dimensional param 'cop'"),
                         std::invalid_argument);
  }
}

// ── PAMPL data forms and interp() parsing ─────────────────────────────

TEST_CASE("PAMPL: numeric sets and multi-dimensional params")  // NOLINT
{
  SUBCASE("table form with a missing entry")
  {
    const auto r = PamplParser::parse(R"(
      set A := 1 2;
      set B := 10 20 30;
      param p{A, B}:  10  20  30 :=
                  1   0.1 0.2 .
                  2   0.4 .   0.6 ;
    )");
    REQUIRE(r.user_sets.size() == 2U);
    REQUIRE(r.user_tables.size() == 1U);
    const auto& t = r.user_tables.front();
    CHECK(t.index_sets == std::vector<Name> {"A", "B"});
    CHECK(t.keys.size() == 4U);  // the two '.' are absent
    CHECK(t.values.size() == 4U);
    CHECK(t.keys[3] == std::vector<double> {2, 30});
    CHECK(t.values[3] == doctest::Approx(0.6));
  }
  SUBCASE("list form")
  {
    const auto r = PamplParser::parse("set A := 1 2; param p{A} := 1 5.5 2 .;");
    REQUIRE(r.user_tables.size() == 1U);
    CHECK(r.user_tables.front().keys.size() == 1U);
    CHECK(r.user_tables.front().values.front() == doctest::Approx(5.5));
  }
  SUBCASE("stage sets keep working")
  {
    const auto r =
        PamplParser::parse("set S within stage := 1 2; param f{S} := 1 3 2 4;");
    CHECK(r.sets.size() == 1U);
    CHECK(r.params.size() == 1U);
    CHECK(r.user_sets.empty());
  }
  SUBCASE("errors")
  {
    // A ragged table row.
    CHECK_THROWS_WITH_AS((void)PamplParser::parse(R"(
      set A := 1 2; set B := 10 20;
      param p{A, B}: 10 20 :=
        1 0.1 0.2
        2 0.4 ;)"),
                         doctest::Contains("ragged table"),
                         PamplParseError);
    // A key that is not a member of its set.
    CHECK_THROWS_WITH_AS(
        (void)PamplParser::parse("set A := 1 2; param p{A} := 3 0.5;"),
        doctest::Contains("not a member of set 'A'"),
        PamplParseError);
    // An entry given twice.
    CHECK_THROWS_WITH_AS(
        (void)PamplParser::parse("set A := 1 2; param p{A} := 1 0.5 1 0.6;"),
        doctest::Contains("given twice"),
        PamplParseError);
    // A duplicate set element.
    CHECK_THROWS_AS((void)PamplParser::parse("set A := 1 1;"), PamplParseError);
    // A table file that does not exist.
    CHECK_THROWS((void)PamplParser::parse(
        "table t IN \"/nonexistent/gtopt.csv\": [A], p;"));
    // read table before its table statement.
    CHECK_THROWS_WITH_AS((void)PamplParser::parse("read table t;"),
                         doctest::Contains("no `table t IN"),
                         PamplParseError);
  }
}

TEST_CASE(
    "PAMPL: table IN reads a CSV (Arrow and gtopt table layer)")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("opmap_pampl_table");
  {
    std::ofstream csv(dir / "m.csv");
    csv << "TG,TC,cop,QCAP\n48,22,0.6,30\n48,28,,25\n52,22,0.8,35\n";
  }
  const auto r = PamplParser::parse(
      std::format(R"(table m IN "csv" "{}": [TG, TC], cop, qcap ~ QCAP;)",
                  (dir / "m.csv").string()));
  REQUIRE(r.user_sets.size() == 2U);
  CHECK(r.user_sets[0].elements == std::vector<double> {48, 52});
  CHECK(r.user_sets[1].elements == std::vector<double> {22, 28});
  REQUIRE(r.user_tables.size() == 2U);
  CHECK(r.user_tables[0].name == "cop");
  CHECK(r.user_tables[0].keys.size() == 2U);  // the empty cell is missing
  CHECK(r.user_tables[1].name == "qcap");
  CHECK(r.user_tables[1].values == std::vector<double> {30, 25, 35});

  SUBCASE("a missing column is an error naming it")
  {
    CHECK_THROWS_WITH_AS(
        (void)PamplParser::parse(std::format(R"(table m IN "{}": [TG], eta;)",
                                             (dir / "m.csv").string())),
        doctest::Contains("no column 'eta'"),
        PamplParseError);
  }

  SUBCASE("a text column is an error naming it, in both table backends")
  {
    {
      std::ofstream csv(dir / "s.csv");
      csv << "TG,label\n48,cold\n52,hot\n";
    }
    // Both backends reject the text column while reading the table
    // ("column 'label': inferred [Arrow ]type 'string' is not numeric");
    // the error reaches the caller as a PamplParseError naming the table.
    std::string what;
    try {
      (void)PamplParser::parse(std::format(
          R"(table s IN "{}": [TG], lab ~ label;)", (dir / "s.csv").string()));
    } catch (const PamplParseError& e) {
      what = e.what();
    }
    CHECK(what.contains("table 's'"));
    CHECK(what.contains("column 'label'"));
    CHECK(what.contains("is not numeric"));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("ConstraintParser: interp() and pwl()")  // NOLINT
{
  const auto e = ConstraintParser::parse(
      "interp(cop, 1.5, tg, [24, 26]) * generator('g').generation <= 5");
  REQUIRE(e.terms.size() == 1U);
  const auto& t = e.terms.front();
  REQUIRE(t.interp_factors.size() == 1U);
  const auto& call = t.interp_factors.front();
  CHECK(call.table == "cop");
  REQUIRE(call.args.size() == 3U);
  CHECK(call.args[0].value.value_or(0) == doctest::Approx(1.5));
  CHECK(call.args[1].param.value_or("") == "tg");
  CHECK(call.args[2].profile.value_or(std::vector<double> {}).size() == 2U);

  const auto p =
      ConstraintParser::parse("pwl(3, curve) * generator('g').generation <= 5");
  REQUIRE(p.terms.front().interp_factors.size() == 1U);
  CHECK(p.terms.front().interp_factors.front().table == "curve");

  // A variable argument is stage 2; a data-only interp has no variable.
  CHECK_THROWS((void)ConstraintParser::parse(
      "interp(cop, generator('g').generation) * generator('g').generation "
      "<= 5"));
  CHECK_THROWS((void)ConstraintParser::parse(
      "generator('g').generation <= interp(cop, 2)"));
}

}  // namespace opmap_test
}  // namespace
