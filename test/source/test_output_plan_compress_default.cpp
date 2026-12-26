// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_plan_compress_default.cpp
 * @brief     `lp_matrix_options.output_plan` unset under `low_memory =
 *            compress` resolves to `rebuild`; the kept types of a capture
 *            are counted
 * @date      2026-12-22
 *
 * A captured cell keeps every element type its output plan cannot replay
 * (generators, lines, demands, batteries, reservoirs, ... whose output
 * reads the solution) resident until write-out.  On the CEN 3-year half
 * case (540 cells, under `output_plan_max_cells`) that was ~12 MB per
 * cell, +5.4 GiB of build delta, so under `compress` the unset default is
 * `rebuild`.  Invariants:
 *  - `PlanningOptionsLP::output_plan(LowMemoryMode)`: unset = `rebuild`
 *    under `compress`, `capture` otherwise; an explicit value always wins;
 *  - an SDDP `compress` build without the option keeps no plan and no
 *    unplanned type resident; explicit `capture` keeps the previous one;
 *  - SDDP `off` (collections dropped) still captures by default;
 *  - the kept bytes / cells of a capture are counted once per plan, also
 *    across the forward / aperture re-drops of an SDDP solve;
 *  - SDDP bounds are bit-identical with the default and with `capture`.
 * Helpers are prefixed `opcd_` for unity builds.
 */

#include <bit>
#include <cstdint>
#include <optional>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/output_plan.hpp>
#include <gtopt/reservoir_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// 2 scenes x 3 phases = 6 cells, SDDP; @p mode unset = the default.
[[nodiscard]] auto opcd_planning(std::optional<OutputPlanMode> mode) -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning();
  planning.options.method = MethodType::sddp;
  planning.options.lp_matrix_options.output_plan = mode;
  return planning;
}

[[nodiscard]] auto opcd_flat_opts(LowMemoryMode low_memory) -> LpMatrixOptions
{
  LpMatrixOptions opts;
  opts.low_memory_mode = low_memory;
  return opts;
}

struct OpcdCells
{
  int cells {0};
  int with_plan {0};
  int reservoir_resident {0};
};

[[nodiscard]] auto opcd_count(PlanningLP& planning_lp) -> OpcdCells
{
  OpcdCells out;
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

[[nodiscard]] auto opcd_bounds(PlanningLP& planning_lp)
    -> std::pair<std::uint64_t, std::uint64_t>
{
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 4;
  sddp_opts.convergence_tol = 1e-6;
  sddp_opts.enable_api = false;
  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      std::bit_cast<std::uint64_t>(results->back().lower_bound),
      std::bit_cast<std::uint64_t>(results->back().upper_bound),
  };
}

}  // namespace

TEST_CASE("output_plan(LowMemoryMode) - default follows compress")  // NOLINT
{
  PlanningOptions popts;
  const PlanningOptionsLP unset(popts);
  CHECK(unset.output_plan(LowMemoryMode::compress) == OutputPlanMode::rebuild);
  CHECK(unset.output_plan(LowMemoryMode::off) == OutputPlanMode::capture);
  // `off` + `release_backends` resolves to `compress` with an
  // uncompressed snapshot: still `off` for the user, so `capture`.
  CHECK(
      unset.output_plan(LowMemoryMode::compress, CompressionCodec::uncompressed)
      == OutputPlanMode::capture);
  CHECK(unset.output_plan(LowMemoryMode::compress, CompressionCodec::zstd)
        == OutputPlanMode::rebuild);
  // The low-memory-blind accessor keeps its default.
  CHECK(unset.output_plan() == OutputPlanMode::capture);

  popts.lp_matrix_options.output_plan = OutputPlanMode::capture;
  const PlanningOptionsLP capture(popts);
  CHECK(capture.output_plan(LowMemoryMode::compress)
        == OutputPlanMode::capture);
  CHECK(capture.output_plan(LowMemoryMode::off) == OutputPlanMode::capture);

  popts.lp_matrix_options.output_plan = OutputPlanMode::rebuild;
  const PlanningOptionsLP rebuild(popts);
  CHECK(rebuild.output_plan(LowMemoryMode::compress)
        == OutputPlanMode::rebuild);
  CHECK(rebuild.output_plan(LowMemoryMode::off) == OutputPlanMode::rebuild);
  CHECK(rebuild.output_plan(LowMemoryMode::compress,
                            CompressionCodec::uncompressed)
        == OutputPlanMode::rebuild);
}

TEST_CASE(  // NOLINT
    "output_plan compress default - no plan, no unplanned resident type")
{
  const auto s0 = SystemLP::output_plan_stats();
  PlanningLP planning_lp(opcd_planning(std::nullopt),
                         opcd_flat_opts(LowMemoryMode::compress));
  const auto c = opcd_count(planning_lp);
  REQUIRE(c.cells == 6);
  CHECK(c.with_plan == 0);
  // ReservoirLP output reads the solution: kept only by a capture.
  CHECK(c.reservoir_resident == 0);
  const auto s1 = SystemLP::output_plan_stats();
  CHECK(s1.captured == s0.captured);
  CHECK(s1.kept_cells == s0.kept_cells);
  CHECK(s1.kept_bytes == s0.kept_bytes);
}

TEST_CASE(  // NOLINT
    "output_plan compress + explicit capture - plans and kept bytes")
{
  const auto s0 = SystemLP::output_plan_stats();
  PlanningLP planning_lp(opcd_planning(OutputPlanMode::capture),
                         opcd_flat_opts(LowMemoryMode::compress));
  const auto c = opcd_count(planning_lp);
  REQUIRE(c.cells == 6);
  CHECK(c.with_plan == 6);
  CHECK(c.reservoir_resident == 6);
  const auto s1 = SystemLP::output_plan_stats();
  CHECK(s1.captured - s0.captured == 6);
  CHECK(s1.kept_cells - s0.kept_cells == 6);
  // At least the kept ReservoirLP objects themselves.
  CHECK(s1.kept_bytes - s0.kept_bytes >= 6 * sizeof(ReservoirLP));

  SUBCASE("counted once per plan across the SDDP re-drops")
  {
    std::ignore = opcd_bounds(planning_lp);
    const auto s2 = SystemLP::output_plan_stats();
    CHECK(s2.kept_cells == s1.kept_cells);
    CHECK(s2.kept_bytes == s1.kept_bytes);
  }
}

TEST_CASE(  // NOLINT
    "output_plan SDDP off - dropping cells still capture by default")
{
  auto planning = opcd_planning(std::nullopt);
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
  PlanningLP planning_lp(std::move(planning),
                         opcd_flat_opts(LowMemoryMode::off));
  const auto c = opcd_count(planning_lp);
  REQUIRE(c.cells == 6);
  CHECK(c.with_plan == 6);
  CHECK(c.reservoir_resident == 6);
}

TEST_CASE(  // NOLINT
    "output_plan compress default - SDDP bounds equal the capture run")
{
  PlanningLP rebuild_lp(opcd_planning(std::nullopt),
                        opcd_flat_opts(LowMemoryMode::compress));
  PlanningLP capture_lp(opcd_planning(OutputPlanMode::capture),
                        opcd_flat_opts(LowMemoryMode::compress));
  const auto rebuild = opcd_bounds(rebuild_lp);
  const auto capture = opcd_bounds(capture_lp);
  CHECK(rebuild.first == capture.first);
  CHECK(rebuild.second == capture.second);
}
