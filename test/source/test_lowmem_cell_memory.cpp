// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lowmem_cell_memory.cpp
 * @brief     Per-cell resident memory of low-memory (compress) SDDP cells
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Invariants of a low-memory cell between its visits:
 *
 *  - a cell built under `compress` holds no solver backend until its
 *    first touch (the constructor's empty backend is dropped by
 *    `defer_initial_load`);
 *  - an untouched compress cell reports the same flatten() LP statistics
 *    as an `off` cell (SDDP auto `scale_alpha` reads them before any
 *    cell is visited);
 *  - `sddp_options.share_cell_scales`: the scenes of a phase share one
 *    copy of the scale metadata, values and results unchanged;
 *  - the SDDP α / state-link setup streams its cells: the peak number of
 *    cells materialised from their snapshot (`MaterializedCellGauge`)
 *    stays within the concurrent scene tasks, not the cell count.
 */

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/materialized_cell_gauge.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// min 2 x1 + 3 x2  s.t.  x1 + x2 >= 5,  0 <= x1, x2 <= 10  (obj 10).
[[nodiscard]] FlatLinearProblem make_cell_memory_flat_lp()
{
  LinearProblem lp;
  const auto c1 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 2.0,
  });
  const auto c2 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 3.0,
  });
  const auto r = lp.add_row({
      .lowb = 5.0,
      .uppb = SparseRow::DblMax,
  });
  lp.set_coeff(r, c1, 1.0);
  lp.set_coeff(r, c2, 1.0);
  return lp.flatten({});
}

/// Build the 2-scene 3-phase hydro fixture as an SDDP PlanningLP with the
/// given low-memory mode.
[[nodiscard]] Planning make_cell_memory_planning(LowMemoryMode mode)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = mode;
  if (mode == LowMemoryMode::off) {
    // `release_backends` (default true) would resolve `off` to compress.
    planning.options.sddp_options.release_backends = false;
  }
  return planning;
}

/// Visit every forward (scene, phase) cell of @p plp.
template<typename Fn>
void for_each_cell(PlanningLP& plp, const Fn& fn)
{
  const auto& sim = plp.simulation();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      fn(si, pi, plp.system(si, pi).linear_interface());
    }
  }
}

struct CellMemoryRun
{
  double ub {0.0};
  double lb {0.0};
};

[[nodiscard]] CellMemoryRun run_cell_memory_sddp(
    PlanningLP& plp, SDDPOptions opts = gtopt::test::engine_sddp_options())
{
  opts.max_iterations = 4;
  opts.convergence_tol = 1e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = plp.options().sddp_low_memory();
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      .ub = results->back().upper_bound,
      .lb = results->back().lower_bound,
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "LinearInterface - a deferred low-memory load holds no solver backend")
{
  const auto flat = make_cell_memory_flat_lp();

  SUBCASE("compress: no backend until the first touch")
  {
    LinearInterface li;
    REQUIRE(li.has_backend());  // the constructor opens an empty one
    li.set_low_memory(LowMemoryMode::compress);
    li.defer_initial_load(FlatLinearProblem {flat});

    CHECK(li.is_backend_released());
    CHECK_FALSE(li.has_backend());
    // Released-state readers stay served without a backend.
    CHECK(li.get_numcols() == flat.ncols);
    CHECK(li.get_numrows() == flat.nrows);
    CHECK(li.get_prob_name().empty());
    CHECK_FALSE(li.is_optimal());
    CHECK(li.get_status() == -1);
    CHECK_FALSE(li.has_backend());

    // First touch: a fresh backend from the snapshot.
    li.reconstruct_backend();
    CHECK(li.has_backend());
    CHECK_FALSE(li.is_backend_released());
    auto r = li.resolve();
    REQUIRE(r.has_value());
    CHECK(li.get_obj_value_raw() == doctest::Approx(10.0));

    // A release drops it again; a second cycle gives the same optimum.
    li.release_backend();
    CHECK_FALSE(li.has_backend());
    li.reconstruct_backend();
    auto r2 = li.resolve();
    REQUIRE(r2.has_value());
    CHECK(li.get_obj_value_raw() == doctest::Approx(10.0));
  }

  SUBCASE("ensure_backend is the same first touch as reconstruct_backend")
  {
    LinearInterface li;
    li.set_low_memory(LowMemoryMode::compress);
    li.defer_initial_load(FlatLinearProblem {flat});
    REQUIRE_FALSE(li.has_backend());
    li.ensure_backend();
    CHECK(li.has_backend());
    CHECK(li.get_numcols() == flat.ncols);
    auto r = li.resolve();
    REQUIRE(r.has_value());
    CHECK(li.get_obj_value_raw() == doctest::Approx(10.0));
  }

  SUBCASE("off: the backend is kept (no low-memory mode, no release)")
  {
    LinearInterface li;
    li.defer_initial_load(FlatLinearProblem {flat});
    CHECK(li.has_backend());
    li.reconstruct_backend();
    auto r = li.resolve();
    REQUIRE(r.has_value());
    CHECK(li.get_obj_value_raw() == doctest::Approx(10.0));
  }
}

TEST_CASE(  // NOLINT
    "PlanningLP compress build - no cell holds a backend before its visit")
{
  SUBCASE("compress: every cell is released with no backend")
  {
    PlanningLP plp(make_cell_memory_planning(LowMemoryMode::compress));
    std::size_t cells = 0;
    for_each_cell(plp,
                  [&](SceneIndex, PhaseIndex, const LinearInterface& li)
                  {
                    ++cells;
                    CHECK(li.is_backend_released());
                    CHECK_FALSE(li.has_backend());
                    CHECK(li.get_numcols() > 0);
                    CHECK(li.get_numrows() > 0);
                  });
    CHECK(cells == 6);
  }

  SUBCASE("off: every cell keeps its live backend")
  {
    PlanningLP plp(make_cell_memory_planning(LowMemoryMode::off));
    for_each_cell(plp,
                  [&](SceneIndex, PhaseIndex, const LinearInterface& li)
                  {
                    CHECK_FALSE(li.is_backend_released());
                    CHECK(li.has_backend());
                  });
  }

  SUBCASE("compress SDDP bounds equal the off bounds")
  {
    PlanningLP off_lp(make_cell_memory_planning(LowMemoryMode::off));
    PlanningLP cmp_lp(make_cell_memory_planning(LowMemoryMode::compress));
    SDDPOptions off_opts = gtopt::test::engine_sddp_options();
    off_opts.release_backends = false;
    const auto off = run_cell_memory_sddp(off_lp, off_opts);
    const auto cmp = run_cell_memory_sddp(cmp_lp);
    CHECK(cmp.ub == doctest::Approx(off.ub).epsilon(1e-6));
    CHECK(cmp.lb == doctest::Approx(off.lb).epsilon(1e-6));
    // After the run every compress cell is released again.
    for_each_cell(cmp_lp,
                  [&](SceneIndex, PhaseIndex, const LinearInterface& li)
                  { CHECK(li.is_backend_released()); });
  }
}

TEST_CASE(  // NOLINT
    "PlanningLP compress build - LP stats are reported before the first visit")
{
  LpMatrixOptions flat_opts;
  flat_opts.compute_stats = true;

  PlanningLP off_lp(make_cell_memory_planning(LowMemoryMode::off), flat_opts);
  PlanningLP cmp_lp(make_cell_memory_planning(LowMemoryMode::compress),
                    flat_opts);

  std::vector<double> off_max;
  std::vector<std::size_t> off_nnz;
  for_each_cell(off_lp,
                [&](SceneIndex, PhaseIndex, const LinearInterface& li)
                {
                  off_max.push_back(li.lp_stats_max_abs());
                  off_nnz.push_back(li.lp_stats_nnz());
                });

  std::size_t i = 0;
  for_each_cell(cmp_lp,
                [&](SceneIndex, PhaseIndex, const LinearInterface& li)
                {
                  // Still untouched: no backend, yet the stats are there.
                  CHECK(li.is_backend_released());
                  CHECK_FALSE(li.has_backend());
                  REQUIRE(i < off_max.size());
                  CHECK(li.lp_stats_max_abs() > 0.0);
                  CHECK(li.lp_stats_nnz() > 0);
                  CHECK(li.lp_stats_max_abs() == off_max[i]);
                  CHECK(li.lp_stats_nnz() == off_nnz[i]);
                  ++i;
                });
  CHECK(i == off_max.size());

  SUBCASE("a reconstruct keeps the same stats")
  {
    auto& li = cmp_lp.system(first_scene_index(), first_phase_index())
                   .linear_interface();
    const auto before = li.lp_stats_max_abs();
    li.ensure_backend();
    CHECK(li.lp_stats_max_abs() == before);
    li.release_backend();
    CHECK(li.lp_stats_max_abs() == before);
  }

  SUBCASE("SDDP auto scale_alpha is the same under off and compress")
  {
    const auto auto_scale = [](PlanningLP& plp)
    {
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 1;
      opts.enable_api = false;
      opts.scale_alpha = 0.0;  // auto
      opts.low_memory_mode = plp.options().sddp_low_memory();
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());
      return sddp.options().scale_alpha;
    };
    const auto off_scale = auto_scale(off_lp);
    const auto cmp_scale = auto_scale(cmp_lp);
    CHECK(off_scale > 0.0);
    CHECK(cmp_scale == off_scale);
  }
}

// ── share_cell_scales: interning registry ──────────────────────────────────

TEST_CASE(
    "FlatLpDedupRegistry::intern - publish, hit, miss, replace")  // NOLINT
{
  using Vec = std::vector<double>;
  FlatLpDedupRegistry reg;
  const std::string key = "k0_p1";

  auto a = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
  const auto* a_raw = a.get();

  SUBCASE("first caller publishes, an equal copy gets the canonical")
  {
    auto first = reg.intern(key, "col_scales", a);
    CHECK(first.get() == a_raw);
    CHECK(reg.interned_published() == 1);

    auto b = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
    auto got = reg.intern(key, "col_scales", b);
    CHECK(got.get() == a_raw);  // private copy b can be freed
    CHECK(reg.interned_hits() == 1);
    // The registry keeps its own reference: a holder sees it shared, so
    // copy-on-write never writes the canonical in place.
    CHECK(got.use_count() > 2);
  }

  SUBCASE("a differing vector or another slot is kept private")
  {
    std::ignore = reg.intern(key, "col_scales", a);
    auto c = std::make_shared<Vec>(Vec {1.0, 2.0, 4.0});
    CHECK(reg.intern(key, "col_scales", c).get() == c.get());
    auto d = std::make_shared<Vec>(Vec {1.0, 2.0});
    CHECK(reg.intern(key, "col_scales", d).get() == d.get());
    CHECK(reg.interned_misses() == 2);
    // Same bytes under another slot / key: a separate canonical.
    auto e = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
    CHECK(reg.intern(key, "row_scales", e).get() == e.get());
    auto f = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
    CHECK(reg.intern("k0_p2", "col_scales", f).get() == f.get());
    CHECK(reg.interned_published() == 3);
  }

  SUBCASE("bit equality: -0.0 and 0.0 are different scales")
  {
    auto z = std::make_shared<Vec>(Vec {0.0});
    std::ignore = reg.intern(key, "s", z);
    auto nz = std::make_shared<Vec>(Vec {-0.0});
    CHECK(reg.intern(key, "s", nz).get() == nz.get());
  }

  SUBCASE("a differing vector becomes a variant; the unused base stays")
  {
    std::ignore = reg.intern(key, "col_scales", a);
    a.reset();  // the registry is now the only holder
    auto c = std::make_shared<Vec>(Vec {7.0});
    CHECK(reg.intern(key, "col_scales", c).get() == c.get());
    CHECK(reg.interned_published() == 2);
    auto c2 = std::make_shared<Vec>(Vec {7.0});
    CHECK(reg.intern(key, "col_scales", c2).get() == c.get());
    // The base was not evicted.
    auto a2 = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
    CHECK(reg.intern(key, "col_scales", a2).get() == a_raw);
  }

  SUBCASE("null and empty vectors pass through")
  {
    std::shared_ptr<Vec> null_vec;
    CHECK(reg.intern(key, "s", null_vec) == nullptr);
    auto empty = std::make_shared<Vec>();
    CHECK(reg.intern(key, "s", empty).get() == empty.get());
    CHECK(reg.interned_published() == 0);
  }
}

TEST_CASE("FlatLpDedupRegistry::intern - concurrent callers agree")  // NOLINT
{
  using Vec = std::vector<double>;
  FlatLpDedupRegistry reg;
  constexpr int kThreads = 8;
  std::vector<std::shared_ptr<Vec>> got(kThreads);
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back(
          [&reg, &got, t]
          {
            auto own = std::make_shared<Vec>(Vec(1000, 1.5));
            got[static_cast<std::size_t>(t)] =
                reg.intern("k0_p0", "col_scales", std::move(own));
          });
    }
  }
  for (const auto& g : got) {
    REQUIRE(g != nullptr);
    CHECK(g.get() == got.front().get());
    CHECK(g->size() == 1000);
  }
  CHECK(reg.interned_published() == 1);
  CHECK(reg.interned_hits() == kThreads - 1);
}

// ── share_cell_scales: LinearInterface ─────────────────────────────────────

namespace
{

/// A flat LP with a non-unit column scale (so `col_scales` matters).
[[nodiscard]] FlatLinearProblem make_scaled_cell_flat_lp()
{
  LinearProblem lp;
  const auto c1 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 2.0,
      .scale = 2.0,
  });
  const auto c2 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 3.0,
  });
  const auto r = lp.add_row({
      .lowb = 5.0,
      .uppb = SparseRow::DblMax,
  });
  lp.set_coeff(r, c1, 1.0);
  lp.set_coeff(r, c2, 1.0);
  return lp.flatten({});
}

/// A deferred compress cell attached to @p registry under @p key.
[[nodiscard]] LinearInterface make_sibling_cell(
    const FlatLinearProblem& flat,
    const std::shared_ptr<FlatLpDedupRegistry>& registry,
    bool share)
{
  LinearInterface li;
  li.set_low_memory(LowMemoryMode::compress);
  li.set_snapshot_dedup(registry, "k0_p0");
  li.defer_initial_load(FlatLinearProblem {flat});
  li.set_share_cell_scales(share);
  return li;
}

/// First touch of a cell as the SDDP setup does it: reconstruct, add a
/// scaled dynamic column (α), release, intern.
void touch_like_alpha_setup(LinearInterface& li)
{
  std::ignore = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 0.0,
      .cost = 1.0,
      .scale = 1000.0,
  });
  li.release_backend();
  li.intern_cell_scales();
}

}  // namespace

TEST_CASE(  // NOLINT
    "LinearInterface share_cell_scales - siblings share one copy")
{
  const auto flat = make_scaled_cell_flat_lp();
  REQUIRE(flat.col_scales.size() == 2);
  auto registry = std::make_shared<FlatLpDedupRegistry>();

  SUBCASE("on: one copy, identical values, kept across reconstructs")
  {
    auto a = make_sibling_cell(flat, registry, /*share=*/true);
    auto b = make_sibling_cell(flat, registry, /*share=*/true);
    touch_like_alpha_setup(a);
    touch_like_alpha_setup(b);

    CHECK(a.col_scales_identity() == b.col_scales_identity());
    CHECK(a.col_cost_scale_types_identity()
          == b.col_cost_scale_types_identity());
    CHECK(a.private_scale_bytes() == 0);
    CHECK(b.private_scale_bytes() == 0);
    CHECK(a.get_col_scale(ColIndex {0}) == doctest::Approx(2.0));
    CHECK(a.get_col_scale(ColIndex {2}) == doctest::Approx(1000.0));
    CHECK(b.get_col_scale(ColIndex {2}) == doctest::Approx(1000.0));

    // A reconstruct (forward pass) keeps the shared copy: no private
    // vector is materialised, the replayed α scale is a no-op write.
    const auto* shared_cols = a.col_scales_identity();
    a.reconstruct_backend();
    CHECK(a.col_scales_identity() == shared_cols);
    CHECK(a.private_scale_bytes() == 0);
    CHECK(a.get_numcols() == 3);
    CHECK(a.get_col_scale(ColIndex {2}) == doctest::Approx(1000.0));
    auto r = a.resolve();
    REQUIRE(r.has_value());
    CHECK(a.get_obj_value_raw() == doctest::Approx(10.0));
    a.release_backend();
    CHECK(a.col_scales_identity() == shared_cols);
  }

  SUBCASE("a cut on one cell gives it its own row scales, not its sibling")
  {
    auto a = make_sibling_cell(flat, registry, /*share=*/true);
    auto b = make_sibling_cell(flat, registry, /*share=*/true);
    touch_like_alpha_setup(a);
    touch_like_alpha_setup(b);
    const auto* b_rows = b.row_scales_identity();
    const auto b_rows_n = b.get_row_scales().size();

    a.reconstruct_backend();
    std::ignore = a.add_row(SparseRow {
        .lowb = 1.0,
        .uppb = SparseRow::DblMax,
        .cmap = {{ColIndex {0}, 3.0}, {ColIndex {1}, 1.0}},
        .scale = 5.0,
    });
    a.release_backend();
    a.intern_cell_scales();
    // b is untouched: same storage, same size.
    CHECK(b.row_scales_identity() == b_rows);
    CHECK(b.get_row_scales().size() == b_rows_n);
    CHECK(a.get_row_scales().size() > b_rows_n);
    // Columns are still shared.
    CHECK(a.col_scales_identity() == b.col_scales_identity());
  }

  SUBCASE("off: every cell owns its copy (the previous behaviour)")
  {
    auto a = make_sibling_cell(flat, registry, /*share=*/false);
    auto b = make_sibling_cell(flat, registry, /*share=*/false);
    touch_like_alpha_setup(a);
    touch_like_alpha_setup(b);
    CHECK(a.col_scales_identity() != b.col_scales_identity());
    CHECK(a.private_scale_bytes() > 0);
    CHECK(b.private_scale_bytes() > 0);
    CHECK(a.get_col_scale(ColIndex {2}) == doctest::Approx(1000.0));
    CHECK_FALSE(a.intern_cell_scales());
  }

  SUBCASE("no registry or not compress: intern is a no-op")
  {
    LinearInterface li;
    li.set_low_memory(LowMemoryMode::compress);
    li.defer_initial_load(FlatLinearProblem {flat});
    li.set_share_cell_scales(/*share=*/true);
    CHECK_FALSE(li.intern_cell_scales());

    LinearInterface live;
    live.load_flat(flat);
    live.set_share_cell_scales(/*share=*/true);
    CHECK_FALSE(live.intern_cell_scales());
  }
}

TEST_CASE(
    "MaterializedCellGauge - reconstruct counts, release uncounts")  // NOLINT
{
  const auto flat = make_cell_memory_flat_lp();
  const auto base = MaterializedCellGauge::current();
  MaterializedCellGauge::reset_peak();

  {
    LinearInterface a;
    a.set_low_memory(LowMemoryMode::compress);
    a.defer_initial_load(FlatLinearProblem {flat});
    LinearInterface b;
    b.set_low_memory(LowMemoryMode::compress);
    b.defer_initial_load(FlatLinearProblem {flat});
    CHECK(MaterializedCellGauge::current() == base);

    a.reconstruct_backend();
    CHECK(a.is_materialized());
    a.reconstruct_backend();  // already live: counted once
    CHECK(MaterializedCellGauge::current() == base + 1);
    b.ensure_backend();
    CHECK(MaterializedCellGauge::current() == base + 2);
    CHECK(MaterializedCellGauge::peak() == base + 2);

    a.release_backend();
    CHECK_FALSE(a.is_materialized());
    CHECK(MaterializedCellGauge::current() == base + 1);
    a.release_backend();  // idempotent
    CHECK(MaterializedCellGauge::current() == base + 1);

    // Moving the cell moves its membership.
    LinearInterface moved = std::move(b);
    CHECK(moved.is_materialized());
    CHECK(MaterializedCellGauge::current() == base + 1);
  }
  // Destroying a live cell uncounts it.
  CHECK(MaterializedCellGauge::current() == base);
  CHECK(MaterializedCellGauge::peak() == base + 2);
}

// ── share_cell_scales + gauge: SDDP setup ──────────────────────────────────

namespace
{

struct SetupProbe
{
  std::size_t peak_materialized {0};
  std::size_t live_after {0};
  std::size_t private_bytes {0};
  bool cols_shared_across_scenes {true};
  std::size_t cells {0};
};

/// Run the SDDP α / state-link setup (`ensure_initialized`) on the
/// 2-scene 10-phase compress fixture and probe the cells.
[[nodiscard]] SetupProbe probe_sddp_setup(SDDPOptions opts)
{
  auto planning = make_2scene_10phase_two_reservoir_planning();
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
  PlanningLP plp(std::move(planning));

  opts.enable_api = false;
  opts.low_memory_mode = LowMemoryMode::compress;
  SDDPMethod sddp(plp, opts);

  const auto base = MaterializedCellGauge::current();
  MaterializedCellGauge::reset_peak();
  REQUIRE(sddp.ensure_initialized().has_value());

  SetupProbe probe;
  probe.peak_materialized = MaterializedCellGauge::peak() - base;
  probe.live_after = MaterializedCellGauge::current() - base;
  const auto& sim = plp.simulation();
  for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
    const auto* first = plp.system(first_scene_index(), pi)
                            .linear_interface()
                            .col_scales_identity();
    for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
      const auto& li = plp.system(si, pi).linear_interface();
      ++probe.cells;
      probe.private_bytes += li.private_scale_bytes();
      probe.cols_shared_across_scenes =
          probe.cols_shared_across_scenes && li.col_scales_identity() == first;
    }
  }
  return probe;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP setup - streams its cells: peak materialised <= scene tasks")
{
  constexpr std::size_t kScenes = 2;
  constexpr std::size_t kCells = 20;

  SUBCASE("default: release after alpha, shared scales")
  {
    const auto p = probe_sddp_setup(gtopt::test::engine_sddp_options());
    CHECK(p.cells == kCells);
    // One scene task holds at most one cell at a time.
    CHECK(p.peak_materialized >= 1);
    CHECK(p.peak_materialized <= kScenes);
    CHECK(p.live_after == 0);
    CHECK(p.cols_shared_across_scenes);
    CHECK(p.private_bytes == 0);
  }

  SUBCASE("share_cell_scales = false: one private copy per cell")
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.share_cell_scales = false;
    const auto p = probe_sddp_setup(opts);
    CHECK(p.peak_materialized <= kScenes);
    CHECK(p.live_after == 0);
    CHECK_FALSE(p.cols_shared_across_scenes);
    CHECK(p.private_bytes > 0);
  }

  SUBCASE("release_after_alpha = false: every cell live (the old peak)")
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.release_after_alpha = false;
    const auto p = probe_sddp_setup(opts);
    // The hook sees the unbounded behaviour: all cells at once (plus
    // the aperture cells, when the case has them).
    CHECK(p.peak_materialized >= kCells);
    // The post-initialisation sweep still releases them all.
    CHECK(p.live_after == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP share_cell_scales - identical bounds, cuts and LPs either way")
{
  struct Run
  {
    double ub {0.0};
    double lb {0.0};
    std::ptrdiff_t cuts {0};
    std::vector<double> col_scale_sum;
    std::size_t private_bytes {0};
    std::size_t peak_materialized {0};
    bool converged {false};
  };
  const auto run = [](bool share, LowMemoryMode mode)
  {
    auto planning = make_2scene_10phase_two_reservoir_planning();
    planning.options.method = MethodType::sddp;
    planning.options.sddp_options.low_memory_mode = mode;
    if (mode == LowMemoryMode::off) {
      planning.options.sddp_options.release_backends = false;
    }
    PlanningLP plp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 4;
    opts.convergence_tol = 1e-9;
    opts.stationary_tol = 0.0;
    opts.enable_api = false;
    opts.low_memory_mode = plp.options().sddp_low_memory();
    opts.share_cell_scales = share;
    SDDPMethod sddp(plp, opts);
    const auto base = MaterializedCellGauge::current();
    MaterializedCellGauge::reset_peak();
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    Run r {
        .ub = results->back().upper_bound,
        .lb = results->back().lower_bound,
        .cuts = sddp.num_stored_cuts(),
        .col_scale_sum = {},
        .private_bytes = 0,
        .peak_materialized = 0,
        .converged = false,
    };
    r.peak_materialized = MaterializedCellGauge::peak() - base;
    for (const auto& ir : *results) {
      r.converged = r.converged || ir.converged;
    }
    const auto& sim = plp.simulation();
    for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
      for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
        const auto& li = plp.system(si, pi).linear_interface();
        double sum = 0.0;
        for (const auto v : li.get_col_scales()) {
          sum += v;
        }
        r.col_scale_sum.push_back(sum);
        r.private_bytes += li.private_scale_bytes();
      }
    }
    return r;
  };

  const auto shared = run(true, LowMemoryMode::compress);
  const auto owned = run(false, LowMemoryMode::compress);
  const auto live = run(true, LowMemoryMode::off);

  CHECK(shared.ub == doctest::Approx(owned.ub).epsilon(1e-12));
  CHECK(shared.lb == doctest::Approx(owned.lb).epsilon(1e-12));
  CHECK(shared.cuts == owned.cuts);
  CHECK(shared.col_scale_sum == owned.col_scale_sum);
  CHECK(shared.ub == doctest::Approx(live.ub).epsilon(1e-6));
  CHECK(shared.lb == doctest::Approx(live.lb).epsilon(1e-6));
  // Against `off` only what is invariant is checked:
  // both runs converge to the same bounds and add cuts.  The forward LPs
  // of this fixture have alternate optima (equal objective, the spend
  // moved between phases), and `off` keeps the basis of its live backend
  // where compress reloads, so HiGHS can walk a different trajectory:
  // different per-iteration feasibility cuts (e.g. 12 vs 2 in one
  // iteration) and a different iteration count (3 vs 4).  Not lost cuts:
  // the two compress runs above, which reload alike, match exactly.
  CHECK(shared.converged);
  CHECK(live.converged);
  CHECK(shared.ub == doctest::Approx(shared.lb).epsilon(1e-6));
  CHECK(live.ub == doctest::Approx(live.lb).epsilon(1e-6));
  CHECK(shared.cuts > 0);
  CHECK(live.cuts > 0);

  // Sharing holds fewer private bytes than one copy per cell (cells
  // with cuts keep private row scales).
  CHECK(shared.private_bytes < owned.private_bytes);
  // Under compress the passes do restore cells from their snapshot.
  CHECK(shared.peak_materialized >= 1);
}
