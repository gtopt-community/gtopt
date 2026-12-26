// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_plan_max_cells.cpp
 * @brief     `lp_matrix_options.output_plan_max_cells`: capture only up to
 *            a cell count, rebuild above it
 * @date      2026-12-05
 *
 * A captured cell keeps the element types its output plan cannot replay
 * resident until write-out (tens of MB per cell on a large system), so a
 * run with many cells must not capture on every cell.  Invariants:
 *  - the cap predicate: positive cap below the cell count only;
 *  - option default 1024, JSON round trip, merge / fill_unset_from;
 *  - over the cap no cell keeps a plan or an unplanned resident type;
 *    at / under the cap, or cap 0, the previous capture behaviour;
 *  - an explicit cell-level `rebuild` is never turned into capture;
 *  - SDDP bounds are bit-identical with and without the cap.
 * Helpers are prefixed `opmc_` for unity builds.
 */

#include <bit>
#include <cstdint>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/output_plan.hpp>
#include <gtopt/reservoir_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// 2 scenes x 3 phases = 6 cells, SDDP, compress (collections dropped).
[[nodiscard]] auto opmc_planning(OptInt max_cells) -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning();
  planning.options.method = MethodType::sddp;
  planning.options.lp_matrix_options.output_plan_max_cells = max_cells;
  // Explicit: under `compress` the unset default is `rebuild`.
  planning.options.lp_matrix_options.output_plan = OutputPlanMode::capture;
  return planning;
}

[[nodiscard]] auto opmc_flat_opts() -> LpMatrixOptions
{
  LpMatrixOptions opts;
  opts.low_memory_mode = LowMemoryMode::compress;
  return opts;
}

struct OpmcCells
{
  int with_plan {0};
  int reservoir_resident {0};
  int cells {0};
};

[[nodiscard]] auto opmc_count(PlanningLP& planning_lp) -> OpmcCells
{
  OpmcCells out;
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& sys : phase_systems) {
      ++out.cells;
      if (sys.output_plan() != nullptr) {
        ++out.with_plan;
      }
      if (!sys.elements<ReservoirLP>().empty()) {
        ++out.reservoir_resident;
      }
    }
  }
  return out;
}

}  // namespace

TEST_CASE("output_plan_capped - predicate")  // NOLINT
{
  CHECK_FALSE(output_plan_capped(4998, 0));
  CHECK_FALSE(output_plan_capped(4998, -1));
  CHECK_FALSE(output_plan_capped(1024, 1024));
  CHECK_FALSE(output_plan_capped(1, 1024));
  CHECK_FALSE(output_plan_capped(0, 1));
  CHECK(output_plan_capped(1025, 1024));
  CHECK(output_plan_capped(4998, 1024));
  CHECK(output_plan_capped(2, 1));
  static_assert(output_plan_capped(7, 6));
  static_assert(!output_plan_capped(6, 6));
}

TEST_CASE("output_plan_max_cells - default, merge, JSON")  // NOLINT
{
  PlanningOptions popts;
  CHECK(PlanningOptionsLP(popts).output_plan_max_cells() == 1024);
  CHECK(PlanningOptionsLP::default_output_plan_max_cells == 1024);
  popts.lp_matrix_options.output_plan_max_cells = 0;
  CHECK(PlanningOptionsLP(popts).output_plan_max_cells() == 0);
  popts.lp_matrix_options.output_plan_max_cells = 12;
  CHECK(PlanningOptionsLP(popts).output_plan_max_cells() == 12);

  SUBCASE("merge: set value wins, unset keeps")
  {
    LpMatrixOptions a;
    LpMatrixOptions b;
    b.output_plan_max_cells = 5;
    a.merge(b);
    CHECK(a.output_plan_max_cells.value_or(-1) == 5);
    const LpMatrixOptions empty;
    a.merge(empty);
    CHECK(a.output_plan_max_cells.value_or(-1) == 5);
  }

  SUBCASE("fill_unset_from: explicit value wins")
  {
    LpMatrixOptions base;
    base.output_plan_max_cells = 7;
    LpMatrixOptions unset;
    unset.fill_unset_from(base);
    CHECK(unset.output_plan_max_cells.value_or(-1) == 7);
    LpMatrixOptions set;
    set.output_plan_max_cells = 0;
    set.fill_unset_from(base);
    CHECK(set.output_plan_max_cells.value_or(-1) == 0);
  }

  SUBCASE("JSON round trip")
  {
    const auto opts = daw::json::from_json<LpMatrixOptions>(
        R"({"output_plan": "capture", "output_plan_max_cells": 3})");
    CHECK(opts.output_plan_max_cells.value_or(-1) == 3);
    const auto text = daw::json::to_json(opts);
    CHECK(text.find(R"("output_plan_max_cells":3)") != std::string::npos);
    const auto back = daw::json::from_json<LpMatrixOptions>(text);
    CHECK(back.output_plan_max_cells.value_or(-1) == 3);
    const auto none = daw::json::from_json<LpMatrixOptions>("{}");
    CHECK_FALSE(none.output_plan_max_cells.has_value());
  }
}

TEST_CASE(  // NOLINT
    "output_plan_max_cells - over the cap no cell keeps a plan or an "
    "unplanned resident type")
{
  SUBCASE("cap below the cell count: rebuild on every cell")
  {
    PlanningLP planning_lp(opmc_planning(OptInt {5}), opmc_flat_opts());
    const auto c = opmc_count(planning_lp);
    REQUIRE(c.cells == 6);
    CHECK(c.with_plan == 0);
    CHECK(c.reservoir_resident == 0);
  }

  SUBCASE("cap 1: rebuild on every cell")
  {
    PlanningLP planning_lp(opmc_planning(OptInt {1}), opmc_flat_opts());
    const auto c = opmc_count(planning_lp);
    CHECK(c.with_plan == 0);
    CHECK(c.reservoir_resident == 0);
  }

  for (const auto cap : {OptInt {6}, OptInt {0}, OptInt {}}) {
    CAPTURE(cap.value_or(-1));
    // At the cap, no cap, or the default (1024 > 6): capture as before.
    PlanningLP planning_lp(opmc_planning(cap), opmc_flat_opts());
    const auto c = opmc_count(planning_lp);
    REQUIRE(c.cells == 6);
    CHECK(c.with_plan == 6);
    // ReservoirLP output reads the solution: not planned, kept resident.
    CHECK(c.reservoir_resident == 6);
  }
}

TEST_CASE(  // NOLINT
    "output_plan_max_cells - cell-level options")
{
  SUBCASE("cell-level cap overrides the planning option")
  {
    auto flat = opmc_flat_opts();
    flat.output_plan_max_cells = 2;
    PlanningLP planning_lp(opmc_planning(OptInt {0}), flat);
    CHECK(opmc_count(planning_lp).with_plan == 0);
  }

  SUBCASE("explicit rebuild stays rebuild under any cap")
  {
    auto flat = opmc_flat_opts();
    flat.output_plan = OutputPlanMode::rebuild;
    PlanningLP planning_lp(opmc_planning(OptInt {0}), flat);
    const auto c = opmc_count(planning_lp);
    CHECK(c.with_plan == 0);
    CHECK(c.reservoir_resident == 0);
  }
}

TEST_CASE(  // NOLINT
    "output_plan_max_cells - SDDP bounds bit-identical with and without cap")
{
  const auto run = [](OptInt cap)
  {
    PlanningLP planning_lp(opmc_planning(cap), opmc_flat_opts());
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 4;
    sddp_opts.convergence_tol = 1e-6;
    sddp_opts.enable_api = false;
    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return std::pair {
        std::bit_cast<std::uint64_t>(results->back().lower_bound),
        std::bit_cast<std::uint64_t>(results->back().upper_bound),
    };
  };
  const auto capped = run(OptInt {1});
  const auto legacy = run(OptInt {0});
  CHECK(capped.first == legacy.first);
  CHECK(capped.second == legacy.second);
}
