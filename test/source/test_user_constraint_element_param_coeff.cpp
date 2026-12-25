// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_element_param_coeff.cpp
 * @brief     Element parameters as coefficients of a user-constraint product
 *
 * `generator('g1').heat_rate * demand('d1').load` multiplies a decision
 * variable by an element PARAMETER: a per-block coefficient read like a
 * bare parameter term, so the product is linear.  The parser records the
 * element factor; the LP assembly picks the variable and rejects a
 * product of two variables.
 */

#include <stdexcept>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// One bus, a generator g1 (gcost 1, heat_rate @p heat_rate per block,
/// pmax 100) and a demand d1 (capacity 100, fail cost 100) under one user
/// constraint.  Returns the optimal objective; throws on LP build errors.
[[nodiscard]] double epc_solve(const std::string& expression,
                               std::vector<double> heat_rate)
{
  const auto n_blocks = heat_rate.size();
  const Array<Bus> bus_array = {{.uid = Uid {1}, .name = "b1"}};
  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .pmax = 100.0,
          .gcost = 1.0,
          .heat_rate = std::vector<std::vector<double>> {std::move(heat_rate)},
          .capacity = 200.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .fcost = 100.0,
          .capacity = 100.0,
      },
  };
  const Array<UserConstraint> ucs = {
      {
          .uid = Uid {1},
          .name = "epc",
          .expression = expression,
      },
  };
  Array<Block> blocks;
  for (std::size_t b = 0; b < n_blocks; ++b) {
    blocks.push_back({
        .uid = Uid {static_cast<int>(b) + 1},
        .duration = 1.0,
    });
  }
  const Simulation simulation = {
      .block_array = std::move(blocks),
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = n_blocks,
              },
          },
      .scenario_array = {{.uid = Uid {0}}},
  };
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.demand_fail_cost = 100.0;
  const System system {
      .name = "ElementParamCoeff",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .user_constraint_array = ucs,
  };
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  return lp.get_obj_value();
}

/// Message of the LP-build error of @p expression (empty when none).
[[nodiscard]] std::string epc_error(const std::string& expression)
{
  try {
    static_cast<void>(epc_solve(expression, {4.0}));
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

}  // namespace

TEST_CASE("Element param coefficient: parser records the element factor")
{
  const auto expr = ConstraintParser::parse(
      "operating_map('m').ratio_2 * carrier_process('p').capainst >= 0");
  REQUIRE(expr.terms.size() == 1);
  const auto& t = expr.terms.front();
  REQUIRE(t.element.has_value());
  REQUIRE(t.element_param_factors.size() == 1);
  // Both references survive; the LP assembly decides which is the column.
  CHECK(((t.element ? t.element->attribute : std::string {}) == "ratio_2"));
  CHECK(t.element_param_factors.front().attribute == "capainst");

  // param * (var + constant): the constant term keeps the element as a
  // parameter shift with its named-param factor.
  const auto e2 = ConstraintParser::parse(
      "a * generator('g').heat_rate * (demand('d').load + 3) <= 0");
  REQUIRE(e2.terms.size() == 2);
  CHECK(e2.terms[0].element_param_factors.size() == 1);
  CHECK(e2.terms[1].element_param_factors.empty());
  CHECK(e2.terms[1].param_factors == std::vector<std::string> {"a"});
  CHECK(e2.terms[1].coefficient == doctest::Approx(3.0));

  // Singletons are not elements: still a parse-time non-linear product.
  CHECK_THROWS_AS(static_cast<void>(ConstraintParser::parse(
                      "stage.month * generator('g').generation <= 1")),
                  ConstraintParseError);
}

TEST_CASE("Element param coefficient: param * var and var * param")
{
  // heat_rate = 4: 4 * load <= 200 => load <= 50.
  // 50 MW served at 1 $/MWh + 50 MW unserved at 100 $/MWh = 5050 $.
  CHECK(epc_solve("generator('g1').heat_rate * demand('d1').load <= 200", {4.0})
        == doctest::Approx(5050.0));
  CHECK(epc_solve("demand('d1').load * generator('g1').heat_rate <= 200", {4.0})
        == doctest::Approx(5050.0));
}

TEST_CASE("Element param coefficient: param * param * var")
{
  // 0.5 * 4 * 4 * load = 8 load <= 400 => load <= 50 => 5050 $.
  CHECK(epc_solve("0.5 * generator('g1').heat_rate * generator('g1').heat_rate"
                  " * demand('d1').load <= 400",
                  {4.0})
        == doctest::Approx(5050.0));
  // Two element params with no variable: a constant shift.
  // load + 4 * 100 <= 450 => load <= 50 => 5050 $.
  CHECK(epc_solve("demand('d1').load + generator('g1').heat_rate"
                  " * generator('g1').pmax <= 450",
                  {4.0})
        == doctest::Approx(5050.0));
}

TEST_CASE("Element param coefficient: a scheduled param is read per block")
{
  // heat_rate = {4, 2}: block 1 load <= 50 (5050 $), block 2 load <= 100
  // (100 $): 5150 $.  A stage-wide value would give 10100 or 200.
  CHECK(epc_solve("generator('g1').heat_rate * demand('d1').load <= 200",
                  {4.0, 2.0})
        == doctest::Approx(5150.0));
}

TEST_CASE("Element param coefficient: variable * variable stays non-linear")
{
  for (const auto* src :
       {
           "generator('g1').generation * demand('d1').load <= 10",
           "generator('g1').heat_rate * generator('g1').generation"
           " * demand('d1').load <= 10",
           // `capainst` is a variable even when it reads like a datum.
           "generator('g1').capainst * demand('d1').load <= 10",
       })
  {
    INFO(src);
    const auto err = epc_error(src);
    CHECK(err.find("non-linear product") != std::string::npos);
    CHECK(err.find("'epc'") != std::string::npos);
  }
}
