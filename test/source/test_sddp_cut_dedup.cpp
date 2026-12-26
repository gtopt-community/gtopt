// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_cut_dedup.cpp
 * @brief     A backward cut equal to an installed one is not added again
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every iteration of a stateless SDDP run (and any trial point met again)
 * produced the same constant cut: the cut store and the LP kept one
 * parallel copy per iteration.  `same_stored_cut` compares type, phase,
 * columns, right-hand side and coefficients within c·eps (c = 1e3)
 * relative to their magnitude; the backward pass skips a match.
 */

#include <cstddef>
#include <limits>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sparse_row.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SparseRow dedup_make_cut(double rhs, double c0, double c1)
{
  SparseRow row {};
  row.lowb = rhs;
  row.uppb = SparseRow::DblMax;
  row[ColIndex {0}] = c0;
  row[ColIndex {1}] = c1;
  return row;
}

[[nodiscard]] StoredCut dedup_stored_of(const SparseRow& row,
                                        CutType type = CutType::Optimality,
                                        PhaseUid phase = make_uid<Phase>(2))
{
  StoredCut sc {
      .type = type,
      .phase_uid = phase,
      .rhs = row.lowb,
  };
  for (const auto& [col, coef] : row.cmap) {
    sc.coefficients.emplace_back(col, coef);
  }
  return sc;
}

constexpr double kDedupEps = std::numeric_limits<double>::epsilon();

}  // namespace

TEST_CASE("same_stored_cut - equality within the c·eps roundoff")  // NOLINT
{
  const auto base = dedup_make_cut(93'000.0, 1.0, -2.5);
  const auto sc = dedup_stored_of(base);
  const auto phase = make_uid<Phase>(2);

  SUBCASE("identical cut")
  {
    CHECK(same_stored_cut(base, CutType::Optimality, phase, sc));
  }
  SUBCASE("rhs differs by roundoff (10 eps relative)")
  {
    const auto cut =
        dedup_make_cut(93'000.0 * (1.0 + (10.0 * kDedupEps)), 1.0, -2.5);
    CHECK(same_stored_cut(cut, CutType::Optimality, phase, sc));
  }
  SUBCASE("rhs differs beyond the floor (1e-9 relative)")
  {
    const auto cut = dedup_make_cut(93'000.0 * (1.0 + 1e-9), 1.0, -2.5);
    CHECK_FALSE(same_stored_cut(cut, CutType::Optimality, phase, sc));
  }
  SUBCASE("a coefficient differs")
  {
    const auto cut = dedup_make_cut(93'000.0, 1.0, -2.5 * (1.0 + 1e-9));
    CHECK_FALSE(same_stored_cut(cut, CutType::Optimality, phase, sc));
  }
  SUBCASE("other phase or type")
  {
    CHECK_FALSE(
        same_stored_cut(base, CutType::Optimality, make_uid<Phase>(3), sc));
    CHECK_FALSE(same_stored_cut(base, CutType::Feasibility, phase, sc));
  }
  SUBCASE("other columns")
  {
    SparseRow cut {};
    cut.lowb = 93'000.0;
    cut.uppb = SparseRow::DblMax;
    cut[ColIndex {0}] = 1.0;
    cut[ColIndex {5}] = -2.5;
    CHECK_FALSE(same_stored_cut(cut, CutType::Optimality, phase, sc));
    cut[ColIndex {1}] = -2.5;
    CHECK_FALSE(same_stored_cut(cut, CutType::Optimality, phase, sc));
  }
  SUBCASE("a finite upper side is not a cut row")
  {
    auto cut = base;
    cut.uppb = 1e6;
    CHECK_FALSE(same_stored_cut(cut, CutType::Optimality, phase, sc));
  }
}

TEST_CASE(  // NOLINT
    "SDDP cut dedup - constant cuts of a stateless run are stored once")
{
  // `stateless_mode = train`: every iteration rebuilds the same two
  // constant cuts (α ≥ 2 phases of cost on p1, α ≥ 1 on p2).
  auto planning = make_3phase_hydro_planning();
  planning.system.junction_array.clear();
  planning.system.waterway_array.clear();
  planning.system.flow_array.clear();
  planning.system.reservoir_array.clear();
  planning.system.turbine_array.clear();
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  opts.stateless_mode = StatelessMode::train;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE(results->size() >= 3);
  CHECK(sddp.num_stored_cuts() == 2);
  // Only the first backward pass adds cuts.
  CHECK(results->front().cuts_added == 2);
  CHECK(results->at(1).cuts_added == 0);
  CHECK(results->back().upper_bound
        == doctest::Approx(results->back().lower_bound));
}

TEST_CASE(  // NOLINT
    "SDDP cut dedup - cut_dedup = off installs every copy")
{
  // The same stateless run with the option off: both iterations (the
  // exact zero gap stops it at i2) store their two constant cuts.
  auto planning = make_3phase_hydro_planning();
  planning.system.junction_array.clear();
  planning.system.waterway_array.clear();
  planning.system.flow_array.clear();
  planning.system.reservoir_array.clear();
  planning.system.turbine_array.clear();
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  opts.stateless_mode = StatelessMode::train;
  opts.cut_dedup = CutDedupMode::off;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  // 2 training iterations + the simulation pass.
  REQUIRE(results->size() == 3);
  CHECK(results->at(0).cuts_added == 2);
  CHECK(results->at(1).cuts_added == 2);
  CHECK(sddp.num_stored_cuts() == 4);
}

namespace
{

struct CutDedupHydroRun
{
  std::size_t iterations {0};
  double upper {0.0};
  double lower {0.0};
  std::ptrdiff_t stored {0};
};

[[nodiscard]] CutDedupHydroRun cut_dedup_hydro_run(Planning planning,
                                                   CutDedupMode dedup,
                                                   CutSharingMode sharing)
{
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 50;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  opts.cut_sharing = sharing;
  opts.cut_dedup = dedup;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return CutDedupHydroRun {
      .iterations = results->size(),
      .upper = results->back().upper_bound,
      .lower = results->back().lower_bound,
      .stored = static_cast<std::ptrdiff_t>(sddp.num_stored_cuts()),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP cut dedup - a stateful case keeps every cut by default")
{
  // `cut_dedup = stateless` (default) leaves a problem with states as it
  // was: the same run as `off`.
  const auto dflt = cut_dedup_hydro_run(make_3phase_hydro_planning(),
                                        CutDedupMode::stateless,
                                        CutSharingMode::none);
  const auto off = cut_dedup_hydro_run(
      make_3phase_hydro_planning(), CutDedupMode::off, CutSharingMode::none);
  CHECK(dflt.iterations == off.iterations);
  CHECK(dflt.stored == off.stored);
  CHECK(dflt.upper == doctest::Approx(off.upper));
  CHECK(dflt.lower == doctest::Approx(off.lower));
}

TEST_CASE(  // NOLINT
    "SDDP cut dedup - all: a stateful case converges to the same bounds")
{
  // `all`: a skipped cut is a parallel copy of an installed row, so the
  // run converges to the bounds of the run that installs every copy and
  // stores at most as many cuts.
  const auto all = cut_dedup_hydro_run(
      make_3phase_hydro_planning(), CutDedupMode::all, CutSharingMode::none);
  const auto off = cut_dedup_hydro_run(
      make_3phase_hydro_planning(), CutDedupMode::off, CutSharingMode::none);
  CHECK(all.upper == doctest::Approx(off.upper).epsilon(1e-6));
  CHECK(all.lower == doctest::Approx(off.lower).epsilon(1e-6));
  CHECK(all.upper == doctest::Approx(all.lower).epsilon(1e-6));
  CHECK(all.stored > 0);
  CHECK(all.stored <= off.stored);
}

TEST_CASE(  // NOLINT
    "SDDP cut dedup - off under cut sharing across scenes")
{
  // The shared / averaged cuts are built from each scene's stored cuts
  // of the iteration: with sharing across 2 scenes nothing is skipped,
  // even under `all`; the run is that of `off`.
  for (const auto sharing :
       {CutSharingMode::multicut, CutSharingMode::exchangeable})
  {
    CAPTURE(enum_name(sharing));
    const auto all = cut_dedup_hydro_run(
        make_2scene_3phase_hydro_planning(), CutDedupMode::all, sharing);
    const auto off = cut_dedup_hydro_run(
        make_2scene_3phase_hydro_planning(), CutDedupMode::off, sharing);
    CHECK(all.iterations == off.iterations);
    CHECK(all.stored == off.stored);
    CHECK(all.upper == doctest::Approx(off.upper));
    CHECK(all.lower == doctest::Approx(off.lower));
  }
}
