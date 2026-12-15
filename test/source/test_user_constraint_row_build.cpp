// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_row_build.cpp
 * @brief     Exact LP rows emitted by user constraints over several blocks
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pins the coefficients and bounds of every row a user constraint emits
 * across the blocks of a stage, for the shapes whose resolution is
 * memoised per constraint build (perf/lp-build):
 *
 *  - `sum(...)` over an explicit id list and over a filtered `all` set:
 *    the member list is expanded once per (scenario, stage) and reused on
 *    every block — each row must still stamp its own block's columns;
 *  - `<attr>_prev`: the previous block is found by position, not by a
 *    uid scan — block b's row must reference block b−1's column, and the
 *    first block (horizon start) none;
 *  - a named `param` (lazy parameter index) and a range constraint
 *    (bounds built without copying the expression).
 */

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/user_param.hpp>

using namespace gtopt;

namespace uc_row_build
{
namespace
{

constexpr int kBlocks = 4;

/// 2 buses, 3 generators (g1 on b1; g2, g3 on b2), one chronological
/// stage of kBlocks hourly blocks, one scenario.
[[nodiscard]] auto make_case()
{
  struct TC
  {
    System system;
    Simulation simulation;
  };
  TC tc;
  tc.system.name = "uc_row_build";
  tc.system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
      {
          .uid = Uid {2},
          .name = "b2",
      },
  };
  tc.system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };
  tc.system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 10.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {2},
          .name = "g2",
          .bus = Uid {2},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 20.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {3},
          .name = "g3",
          .bus = Uid {2},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 30.0,
          .capacity = 100.0,
      },
  };
  tc.system.user_param_array = {
      {
          .name = "cap",
          .value = 42.0,
      },
  };
  tc.system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "uc_sum_ids",
          .expression = Name {"sum(generator('g1', 'g3').generation) <= 50"},
      },
      {
          .uid = Uid {2},
          .name = "uc_sum_filter",
          .expression =
              Name {"2 * sum(generator(all : bus = 2).generation) <= 80"},
      },
      {
          .uid = Uid {3},
          .name = "uc_ramp",
          .expression =
              Name {
                  "generator('g1').generation - generator('g1').generation_prev"
                  " <= 30"},
      },
      {
          .uid = Uid {4},
          .name = "uc_param",
          .expression = Name {"generator('g2').generation <= cap"},
      },
      {
          .uid = Uid {5},
          .name = "uc_range",
          .expression = Name {"5 <= generator('g3').generation <= 60"},
      },
  };
  for (int b = 0; b < kBlocks; ++b) {
    tc.simulation.block_array.push_back({
        .uid = Uid {b},
        .duration = 1.0,
    });
  }
  tc.simulation.stage_array = {
      {
          .uid = Uid {0},
          .first_block = 0,
          .count_block = kBlocks,
          .chronological = true,
      },
  };
  tc.simulation.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return tc;
}

[[nodiscard]] PlanningOptions make_options()
{
  PlanningOptions opts;
  // Multi-bus (transport, no lines): the `bus` metadata the filtered
  // sum reads is the generator's own bus, not the merged single bus.
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.scale_objective = 1.0;
  return opts;
}

[[nodiscard]] LpMatrixOptions naming_flat_opts()
{
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.row_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_name_map = true;
  return flat_opts;
}

/// Rows whose label contains `name`, in emission (= block) order.
[[nodiscard]] std::vector<RowIndex> uc_build_rows_of(const LinearInterface& li,
                                                     std::string_view name)
{
  std::vector<RowIndex> out;
  for (const auto& [label, idx] : li.row_name_map()) {
    if (label.contains(name)) {
      out.push_back(idx);
    }
  }
  std::ranges::sort(out);
  return out;
}

/// Generation column of generator `uid` at block ordinal `b`.
[[nodiscard]] ColIndex gen_col(const SystemLP& sys,
                               const SimulationLP& sim,
                               Uid uid,
                               int b)
{
  for (const auto& g : sys.elements<GeneratorLP>()) {
    if (g.generator().uid == uid) {
      const auto& stage = sim.stages().front();
      const auto& cols = g.generation_cols_at(sim.scenarios().front(), stage);
      return cols.at(stage.blocks()[static_cast<std::size_t>(b)].uid());
    }
  }
  FAIL("generator not found");
  return ColIndex {unknown_index};
}

/// Sum of |coefficients| of `row` over every generation column: catches a
/// stray stamp on another block's column.
[[nodiscard]] double abs_gen_coeffs(const LinearInterface& li,
                                    const SystemLP& sys,
                                    const SimulationLP& sim,
                                    RowIndex row)
{
  double total = 0.0;
  for (const auto& uid : {Uid {1}, Uid {2}, Uid {3}}) {
    for (int b = 0; b < kBlocks; ++b) {
      total += std::abs(li.get_coeff(row, gen_col(sys, sim, uid, b)));
    }
  }
  return total;
}

}  // namespace
}  // namespace uc_row_build

TEST_CASE("UserConstraint rows over several blocks: exact coefficients")
{
  using namespace uc_row_build;
  auto tc = make_case();
  const PlanningOptionsLP options(make_options());
  SimulationLP sim(tc.simulation, options);
  SystemLP sys(tc.system, sim, naming_flat_opts());
  const auto& li = sys.linear_interface();
  const auto low = li.get_row_low();
  const auto upp = li.get_row_upp();

  SUBCASE("sum over explicit ids stamps the row's own block")
  {
    const auto rows = uc_build_rows_of(li, "uc_sum_ids");
    REQUIRE(rows.size() == kBlocks);
    for (int b = 0; b < kBlocks; ++b) {
      const auto r = rows[static_cast<std::size_t>(b)];
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {1}, b))
            == doctest::Approx(1.0));
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {3}, b))
            == doctest::Approx(1.0));
      CHECK(abs_gen_coeffs(li, sys, sim, r) == doctest::Approx(2.0));
      CHECK(upp[r] == doctest::Approx(50.0));
    }
  }

  SUBCASE("filtered sum(all) picks the bus-2 generators on every block")
  {
    const auto rows = uc_build_rows_of(li, "uc_sum_filter");
    REQUIRE(rows.size() == kBlocks);
    for (int b = 0; b < kBlocks; ++b) {
      const auto r = rows[static_cast<std::size_t>(b)];
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {1}, b))
            == doctest::Approx(0.0));
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {2}, b))
            == doctest::Approx(2.0));
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {3}, b))
            == doctest::Approx(2.0));
      CHECK(abs_gen_coeffs(li, sys, sim, r) == doctest::Approx(4.0));
      CHECK(upp[r] == doctest::Approx(80.0));
    }
  }

  SUBCASE("generation_prev references the previous block's column")
  {
    const auto rows = uc_build_rows_of(li, "uc_ramp");
    REQUIRE(rows.size() == kBlocks);
    // Horizon start: no previous column, only gen[0].
    CHECK(li.get_coeff(rows[0], gen_col(sys, sim, Uid {1}, 0))
          == doctest::Approx(1.0));
    CHECK(abs_gen_coeffs(li, sys, sim, rows[0]) == doctest::Approx(1.0));
    for (int b = 1; b < kBlocks; ++b) {
      const auto r = rows[static_cast<std::size_t>(b)];
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {1}, b))
            == doctest::Approx(1.0));
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {1}, b - 1))
            == doctest::Approx(-1.0));
      CHECK(abs_gen_coeffs(li, sys, sim, r) == doctest::Approx(2.0));
      CHECK(upp[r] == doctest::Approx(30.0));
    }
  }

  SUBCASE("named param resolves to the RHS")
  {
    const auto rows = uc_build_rows_of(li, "uc_param");
    REQUIRE(rows.size() == kBlocks);
    for (const auto& r : rows) {
      CHECK(upp[r] == doctest::Approx(42.0));
    }
  }

  SUBCASE("range constraint keeps both bounds")
  {
    const auto rows = uc_build_rows_of(li, "uc_range");
    REQUIRE(rows.size() == kBlocks);
    for (int b = 0; b < kBlocks; ++b) {
      const auto r = rows[static_cast<std::size_t>(b)];
      CHECK(low[r] == doctest::Approx(5.0));
      CHECK(upp[r] == doctest::Approx(60.0));
      CHECK(li.get_coeff(r, gen_col(sys, sim, Uid {3}, b))
            == doctest::Approx(1.0));
    }
  }
}

TEST_CASE("UserConstraint unknown param lists the defined ones")
{
  using namespace uc_row_build;
  auto tc = make_case();
  tc.system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "uc_bad_param",
          .expression = Name {"generator('g1').generation <= nocap"},
      },
  };
  const PlanningOptionsLP options(make_options());
  SimulationLP sim(tc.simulation, options);
  CHECK_THROWS_WITH_AS(SystemLP(tc.system, sim, naming_flat_opts()),
                       doctest::Contains("defined parameters are: cap"),
                       std::runtime_error);
}
