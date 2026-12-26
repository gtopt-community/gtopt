// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lowmem_pass_scale_sharing.cpp
 * @brief     share_cell_scales across the SDDP passes (low_memory compress)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `sddp_options.share_cell_scales` shares the scale
 * metadata of a (scene, phase) cell with its sibling scenes through the
 * snapshot dedup registry.  The cells were interned after the setup and
 * by the sync end-of-iteration sweep only, so a visit that left a cell
 * with private copies equal to its siblings' kept them until that sweep
 * — and for ever in the async and simulation passes, which have none.
 * Every pass now interns the cell right after its release:
 *
 *  - forward (training, simulation, aperture re-forward): a released
 *    cell shares its scales again before the next phase starts, so the
 *    private bytes of a scene stay at zero instead of growing with the
 *    number of cells visited;
 *  - async: the per-scene release interns too;
 *  - backward / apertures: same, at their per-cell release points;
 *  - bounds, cuts and solutions are identical with the option on / off
 *    and against `low_memory = off`.
 *
 * A cell with cuts keeps its own row scales; the pass
 * invariants below check the column part, and every scale vector before
 * the first cut lands.
 */

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// min 2 x1 + 3 x2  s.t.  x1 + x2 >= 5,  0 <= x1, x2 <= 10, with a
/// non-unit column scale and a non-unit row scale (both vectors matter),
/// optimum 10.
[[nodiscard]] FlatLinearProblem make_pass_scale_flat_lp()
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
      .scale = 4.0,
  });
  lp.set_coeff(r, c1, 1.0);
  lp.set_coeff(r, c2, 1.0);
  // No equilibration: a cut row then gets scale 1 (no row-scale entry),
  // while the explicit row scale above still fills `row_scales`.
  return lp.flatten({
      .equilibration_method = LpEquilibrationMethod::none,
  });
}

/// A deferred compress cell attached to @p registry under one phase key.
[[nodiscard]] LinearInterface make_pass_sibling(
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

/// Private bytes of the column-side vectors (column scales + both cost
/// scale-type vectors): everything but the row scales a cut privatises.
[[nodiscard]] std::size_t col_private_bytes(const LinearInterface& li)
{
  return li.private_scale_bytes() - li.private_row_scale_bytes();
}

/// Leave @p li with private copies of its column / row scales holding the
/// same values — what any privatising path (a write, a reconstruct whose
/// replay re-adds rows) leaves behind.  Returns the bytes made private.
std::size_t privatise_scales_in_place(LinearInterface& li)
{
  const auto before = li.private_scale_bytes();
  if (!li.get_col_scales().empty()) {
    const double v = li.get_col_scale(ColIndex {0});
    li.set_col_scale(ColIndex {0}, v + 1.0);
    li.set_col_scale(ColIndex {0}, v);
  }
  if (!li.get_row_scales().empty()) {
    const double v = li.get_row_scale(RowIndex {0});
    li.set_row_scale(RowIndex {0}, v + 1.0);
    li.set_row_scale(RowIndex {0}, v);
  }
  const auto after = li.private_scale_bytes();
  return after > before ? after - before : 0;
}

}  // namespace

// ── LinearInterface: the case a reconstruct cannot keep ───────────────────

TEST_CASE(  // NOLINT
    "share_cell_scales - a replayed scale-1 cut leaves an equal private copy "
    "that intern shares")
{
  const auto flat = make_pass_scale_flat_lp();
  REQUIRE(flat.col_scales.size() == 2);
  REQUIRE_FALSE(flat.row_scales.empty());
  auto registry = std::make_shared<FlatLpDedupRegistry>();

  auto a = make_pass_sibling(flat, registry, /*share=*/true);
  auto b = make_pass_sibling(flat, registry, /*share=*/true);
  for (auto* li : {&a, &b}) {
    li->reconstruct_backend();
    li->release_backend();
    li->intern_cell_scales();
  }
  REQUIRE(a.row_scales_identity() == b.row_scales_identity());
  REQUIRE(a.private_scale_bytes() == 0);
  const auto rows_n = a.get_row_scales().size();

  // A cut of scale 1 adds no row scale, but the replay re-adds it, so
  // the next reconstruct rebuilds the row scales instead of keeping them.
  a.reconstruct_backend();
  const SparseRow cut {
      .lowb = 6.0,
      .uppb = SparseRow::DblMax,
      .cmap = {{ColIndex {0}, 1.0}, {ColIndex {1}, 1.0}},
  };
  // As the SDDP cut paths do: bulk add, then record for the replay.
  a.add_rows(std::span<const SparseRow> {&cut, 1});
  a.record_cut_row(cut);
  a.release_backend();
  a.intern_cell_scales();
  CHECK(a.private_scale_bytes() == 0);

  SUBCASE("the rebuilt copy is private until interned, then shared again")
  {
    a.reconstruct_backend();
    CHECK(a.get_numrows() == static_cast<Index>(rows_n) + 1);
    CHECK(a.get_row_scales().size() == rows_n);
    CHECK(a.private_row_scale_bytes() == rows_n * sizeof(double));
    CHECK(a.row_scales_identity() != b.row_scales_identity());
    // Columns are kept (no dynamic column to re-add): still shared.
    CHECK(col_private_bytes(a) == 0);
    a.release_backend();
    CHECK(a.private_row_scale_bytes() == rows_n * sizeof(double));

    CHECK(a.intern_cell_scales());
    CHECK(a.private_scale_bytes() == 0);
    CHECK(a.row_scales_identity() == b.row_scales_identity());
    CHECK(a.get_row_scale(RowIndex {0}) == doctest::Approx(4.0));
  }

  SUBCASE("values and the solve are the same as the sibling without a cut")
  {
    a.reconstruct_backend();
    auto ra = a.resolve();
    REQUIRE(ra.has_value());
    // x1 + x2 >= 6 now binds instead of >= 5: obj = 2 * 6.
    CHECK(a.get_obj_value_raw() == doctest::Approx(12.0));
    a.release_backend();
    a.intern_cell_scales();
    b.reconstruct_backend();
    auto rb = b.resolve();
    REQUIRE(rb.has_value());
    CHECK(b.get_obj_value_raw() == doctest::Approx(10.0));
    b.release_backend();
    b.intern_cell_scales();
    CHECK(a.get_col_scale(ColIndex {0}) == doctest::Approx(2.0));
    CHECK(b.get_col_scale(ColIndex {0}) == doctest::Approx(2.0));
    CHECK(a.private_scale_bytes() == 0);
    CHECK(b.private_scale_bytes() == 0);
  }

  SUBCASE("off: the rebuilt copy stays private (the previous behaviour)")
  {
    a.set_share_cell_scales(/*share=*/false);
    a.reconstruct_backend();
    a.release_backend();
    CHECK_FALSE(a.intern_cell_scales());
    CHECK(a.private_scale_bytes() > 0);
  }
}

TEST_CASE(  // NOLINT
    "share_cell_scales - interning an already shared cell changes nothing")
{
  const auto flat = make_pass_scale_flat_lp();
  auto registry = std::make_shared<FlatLpDedupRegistry>();
  auto a = make_pass_sibling(flat, registry, /*share=*/true);
  a.reconstruct_backend();
  a.release_backend();
  REQUIRE(a.intern_cell_scales());
  const auto* cols = a.col_scales_identity();
  const auto* rows = a.row_scales_identity();
  const auto hits = registry->interned_hits();
  const auto published = registry->interned_published();
  const auto misses = registry->interned_misses();

  // Every pass now interns at each release: repeated calls are idempotent
  // and cheap (pointer compare, no byte compare, no counter moves).
  for (int i = 0; i < 5; ++i) {
    CHECK(a.intern_cell_scales());
  }
  CHECK(a.col_scales_identity() == cols);
  CHECK(a.row_scales_identity() == rows);
  CHECK(registry->interned_hits() == hits);
  CHECK(registry->interned_published() == published);
  CHECK(registry->interned_misses() == misses);
  CHECK(a.private_scale_bytes() == 0);
}

TEST_CASE(  // NOLINT
    "share_cell_scales - a clone keeps its vectors when the source interns")
{
  const auto flat = make_pass_scale_flat_lp();
  auto registry = std::make_shared<FlatLpDedupRegistry>();
  auto a = make_pass_sibling(flat, registry, /*share=*/true);
  auto b = make_pass_sibling(flat, registry, /*share=*/true);
  for (auto* li : {&a, &b}) {
    li->reconstruct_backend();
    li->release_backend();
    li->intern_cell_scales();
  }
  a.reconstruct_backend();
  REQUIRE(privatise_scales_in_place(a) > 0);
  const auto* private_cols = a.col_scales_identity();
  {
    // An aperture / elastic clone taken from the cell (shallow: it shares
    // the scale vectors) holds its own references: interning the source
    // must not invalidate them.
    auto clone = a.clone(LinearInterface::CloneKind::shallow);
    a.release_backend();
    CHECK(a.intern_cell_scales());
    CHECK(a.col_scales_identity() == b.col_scales_identity());
    CHECK(clone.col_scales_identity() == private_cols);
    CHECK(clone.get_col_scale(ColIndex {0}) == doctest::Approx(2.0));
    auto r = clone.resolve();
    REQUIRE(r.has_value());
    CHECK(clone.get_obj_value_raw() == doctest::Approx(10.0));
  }
  CHECK(a.private_scale_bytes() == 0);
}

// ── Registry: the base canonical is pinned ────────────────
TEST_CASE(  // NOLINT
    "FlatLpDedupRegistry::intern - an unused base is never evicted")
{
  using Vec = std::vector<double>;
  FlatLpDedupRegistry reg;
  const std::string key = "k0_p3";
  auto base = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
  const auto* base_raw = base.get();
  std::ignore = reg.intern(key, "row_scales", base);

  // Every sibling is mid-visit with a private copy: nobody holds the base.
  base.reset();
  // A sibling with cuts interns its longer vector meanwhile.
  auto with_cuts = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0, 5.0});
  CHECK(reg.intern(key, "row_scales", with_cuts).get() == with_cuts.get());
  // The mid-visit sibling still finds the base when it releases.
  auto again = std::make_shared<Vec>(Vec {1.0, 2.0, 3.0});
  CHECK(reg.intern(key, "row_scales", again).get() == base_raw);
  CHECK(reg.interned_hits() == 1);
}

TEST_CASE(  // NOLINT
    "FlatLpDedupRegistry::intern - a new value is published only when no "
    "canonical is in use")
{
  using Vec = std::vector<double>;
  FlatLpDedupRegistry reg;
  const std::string key = "k0_p4";
  const auto make = [](double v) { return std::make_shared<Vec>(Vec {v}); };

  auto base = reg.intern(key, "s", make(0.0));
  // The base is in use: a differing value stays private.
  auto other = make(1.0);
  CHECK(reg.intern(key, "s", other).get() == other.get());
  CHECK(reg.interned_misses() == 1);

  // Nobody uses the base: new values become variants, up to the cap.
  base.reset();
  std::vector<std::shared_ptr<Vec>> got;
  for (std::size_t i = 1; i < FlatLpDedupRegistry::kMaxInternVariants; ++i) {
    auto v = make(static_cast<double>(10 * i));
    got.push_back(reg.intern(key, "s", v));
    CHECK(got.back().get() == v.get());
    got.back().reset();  // the cell moves on: nothing in use again
  }
  CHECK(reg.interned_published() == FlatLpDedupRegistry::kMaxInternVariants);
  // A variant is found again by an equal copy.
  auto ten = make(10.0);
  auto ten_got = reg.intern(key, "s", ten);
  CHECK(ten_got.get() != ten.get());

  // Full, the variant `10` in use: a new value stays private.
  auto extra = make(100.0);
  CHECK(reg.intern(key, "s", extra).get() == extra.get());
  CHECK(reg.interned_misses() == 2);

  // Full, nothing in use: a non-base variant is replaced ...
  ten_got.reset();
  auto extra2 = make(100.0);
  CHECK(reg.intern(key, "s", extra2).get() == extra2.get());
  auto extra3 = make(100.0);
  CHECK(reg.intern(key, "s", extra3).get() == extra2.get());
  // ... and the base is still there.
  auto zero = make(0.0);
  auto zero_got = reg.intern(key, "s", zero);
  CHECK(zero_got.get() != zero.get());
  CHECK((*zero_got)[0] == doctest::Approx(0.0));
}

TEST_CASE(  // NOLINT
    "share_cell_scales - a sibling adding cuts mid-visit does not strand "
    "a private copy")
{
  // The async race of, made deterministic: cell `a` is
  // mid-visit with a private copy equal to the shared one while sibling
  // `c` (another scene, already in its next iteration) releases with a
  // cut that extends its row scales.
  const auto flat = make_pass_scale_flat_lp();
  auto registry = std::make_shared<FlatLpDedupRegistry>();
  auto a = make_pass_sibling(flat, registry, /*share=*/true);
  auto b = make_pass_sibling(flat, registry, /*share=*/true);
  auto c = make_pass_sibling(flat, registry, /*share=*/true);
  for (auto* li : {&a, &b, &c}) {
    li->reconstruct_backend();
    li->release_backend();
    li->intern_cell_scales();
  }
  const auto* shared_rows = b.row_scales_identity();

  a.reconstruct_backend();
  b.reconstruct_backend();
  REQUIRE(privatise_scales_in_place(a) > 0);
  REQUIRE(privatise_scales_in_place(b) > 0);

  c.reconstruct_backend();
  const SparseRow cut {
      .lowb = 6.0,
      .uppb = SparseRow::DblMax,
      .cmap = {{ColIndex {0}, 1.0}, {ColIndex {1}, 1.0}},
      .scale = 5.0,
  };
  c.add_rows(std::span<const SparseRow> {&cut, 1});
  c.record_cut_row(cut);
  c.release_backend();
  c.intern_cell_scales();
  CHECK(c.get_row_scales().size() > a.get_row_scales().size());

  for (auto* li : {&a, &b}) {
    li->release_backend();
    CHECK(li->intern_cell_scales());
    CHECK(li->private_scale_bytes() == 0);
    CHECK(li->row_scales_identity() == shared_rows);
  }
  CHECK(a.get_row_scale(RowIndex {0}) == doctest::Approx(4.0));
}

// ── SDDP passes ────────────────────────────────────────────────────────────

namespace
{

struct PassRun
{
  double ub {0.0};
  double lb {0.0};
  std::ptrdiff_t cuts {0};
  /// Largest own-scene column-side private bytes seen at a forward phase
  /// head (every pass: training, re-forward, simulation).
  std::size_t max_col_private {0};
  /// Largest own-scene private bytes (all four vectors) seen at a phase
  /// head of each scene's first forward pass (no cut yet: the row scales
  /// are shared too).
  std::size_t max_first_pass_private {0};
  /// Bytes the probe privatised before the visits.
  std::size_t injected {0};
  std::size_t heads {0};
  /// End of the run, all cells.
  std::size_t end_col_private {0};
  std::size_t end_private {0};
  std::vector<double> cell_obj;
  std::vector<double> col_sol;
  bool converged {false};
};

struct PassRunConfig
{
  bool share {true};
  LowMemoryMode mode {LowMemoryMode::compress};
  int async_spread {0};
  bool apertures {false};
  /// Privatise each cell (same values) right before its forward visit.
  bool inject {true};
};

[[nodiscard]] PassRun run_pass_probe(const PassRunConfig& cfg)
{
  auto planning = cfg.apertures
      ? make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true)
      : make_2scene_10phase_two_reservoir_planning();
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = cfg.mode;
  if (cfg.mode == LowMemoryMode::off) {
    // `release_backends` (default true) would resolve `off` to compress.
    planning.options.sddp_options.release_backends = false;
  }
  if (cfg.apertures) {
    planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
  }
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  // Vertex forward trial states, as these fixtures were designed under
  // (made the training forward interior by default).
  opts.forward_crossover_with_simulation = true;
  opts.convergence_tol = 1e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = plp.options().sddp_low_memory();
  opts.share_cell_scales = cfg.share;
  opts.max_async_spread = cfg.async_spread;
  if (cfg.apertures) {
    opts.apertures = std::nullopt;  // the per-phase apertures
  }
  SDDPMethod sddp(plp, opts);

  const auto& sim = plp.simulation();
  const auto num_scenes = static_cast<std::size_t>(sim.scene_count());
  std::mutex mutex;
  PassRun run;
  // A scene's first forward pass ends at its first phase head that does
  // not advance (the next iteration, a backtrack or a re-forward).
  std::vector<std::optional<PhaseIndex>> last_head(num_scenes);
  std::vector<bool> first_pass(num_scenes, true);

  // Runs on the task of scene `si`: during a forward pass the cells of a
  // scene are touched by that task alone, so reading them is race-free.
  sddp.set_forward_phase_observer(
      [&](SceneIndex si, PhaseIndex pi)
      {
        std::size_t col_bytes = 0;
        std::size_t all_bytes = 0;
        for (const auto q : iota_range<PhaseIndex>(0, sim.phase_count())) {
          const auto& li = plp.system(si, q).linear_interface();
          col_bytes += col_private_bytes(li);
          all_bytes += li.private_scale_bytes();
        }
        std::size_t injected = 0;
        if (cfg.inject) {
          injected =
              privatise_scales_in_place(plp.system(si, pi).linear_interface());
        }
        const std::scoped_lock lock(mutex);
        auto& last = last_head[to_size(si)];
        if (last.has_value() && pi <= *last) {
          first_pass[to_size(si)] = false;
        }
        last = pi;
        ++run.heads;
        run.injected += injected;
        run.max_col_private = std::max(run.max_col_private, col_bytes);
        if (first_pass[to_size(si)]) {
          run.max_first_pass_private =
              std::max(run.max_first_pass_private, all_bytes);
        }
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  run.ub = results->back().upper_bound;
  run.lb = results->back().lower_bound;
  run.cuts = sddp.num_stored_cuts();
  for (const auto& ir : *results) {
    run.converged = run.converged || ir.converged;
  }

  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      const auto& li = plp.system(si, pi).linear_interface();
      run.end_col_private += col_private_bytes(li);
      run.end_private += li.private_scale_bytes();
      run.cell_obj.push_back(li.get_obj_value());
      for (const auto v : li.get_col_sol()) {
        run.col_sol.push_back(v);
      }
    }
  }
  return run;
}

void check_same_results(const PassRun& a, const PassRun& b, double eps)
{
  CHECK(a.ub == doctest::Approx(b.ub).epsilon(eps));
  CHECK(a.lb == doctest::Approx(b.lb).epsilon(eps));
  CHECK(a.cuts == b.cuts);
  REQUIRE(a.cell_obj.size() == b.cell_obj.size());
  for (std::size_t i = 0; i < a.cell_obj.size(); ++i) {
    CHECK(a.cell_obj[i] == doctest::Approx(b.cell_obj[i]).epsilon(eps));
  }
  REQUIRE(a.col_sol.size() == b.col_sol.size());
  std::size_t differing = 0;
  for (std::size_t i = 0; i < a.col_sol.size(); ++i) {
    if (a.col_sol[i] != doctest::Approx(b.col_sol[i]).epsilon(eps)) {
      ++differing;
    }
  }
  CHECK(differing == 0);
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP forward pass - released cells share their scales at once")
{
  SUBCASE("on: own-scene private bytes stay at zero at every phase head")
  {
    const auto r = run_pass_probe({});
    REQUIRE(r.heads > 0);
    // The probe did privatise the cells it visited ...
    REQUIRE(r.injected > 0);
    // ... and each was shared again before the next phase began: the
    // private bytes do not grow with the number of forward cells.
    CHECK(r.max_col_private == 0);
    // Before the first cut lands, no vector at all is private.
    CHECK(r.max_first_pass_private == 0);
    // The simulation pass (no sweep after it) also leaves none.
    CHECK(r.end_col_private == 0);
  }

  SUBCASE("off: one private copy per visited cell (the previous behaviour)")
  {
    const auto r = run_pass_probe({
        .share = false,
    });
    CHECK(r.max_col_private > 0);
    CHECK(r.end_col_private > 0);
  }

  SUBCASE("no injection: the plain run keeps every column vector shared")
  {
    const auto r = run_pass_probe({
        .inject = false,
    });
    CHECK(r.injected == 0);
    CHECK(r.max_col_private == 0);
    CHECK(r.max_first_pass_private == 0);
    CHECK(r.end_col_private == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward pass - share_cell_scales gives identical results")
{
  const auto shared = run_pass_probe({});
  const auto owned = run_pass_probe({
      .share = false,
  });
  const auto plain = run_pass_probe({
      .inject = false,
  });
  const auto live = run_pass_probe({
      .share = true,
      .mode = LowMemoryMode::off,
      .inject = false,
  });
  // Same LP bytes either way: exact up to round-off.
  check_same_results(shared, owned, 1e-12);
  check_same_results(shared, plain, 1e-12);
  // Against the live backends: same optimum.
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
  // Sharing holds fewer private bytes than one copy per cell.
  CHECK(shared.end_private < owned.end_private);
}

TEST_CASE(  // NOLINT
    "SDDP async passes - released cells share their scales at once")
{
  const auto shared = run_pass_probe({
      .async_spread = 1,
  });
  REQUIRE(shared.injected > 0);
  CHECK(shared.max_col_private == 0);
  CHECK(shared.max_first_pass_private == 0);
  // The async path has no end-of-iteration sweep: the per-visit and the
  // per-scene interning are the only ones.
  CHECK(shared.end_col_private == 0);

  const auto owned = run_pass_probe({
      .share = false,
      .async_spread = 1,
  });
  CHECK(owned.end_col_private > 0);
  check_same_results(shared, owned, 1e-9);
}

TEST_CASE(  // NOLINT
    "SDDP aperture passes - released cells share their scales at once")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt is available (aperture fixture).");
    return;
  }
  const auto shared = run_pass_probe({
      .apertures = true,
  });
  REQUIRE(shared.injected > 0);
  CHECK(shared.max_col_private == 0);
  CHECK(shared.max_first_pass_private == 0);
  CHECK(shared.end_col_private == 0);

  const auto owned = run_pass_probe({
      .share = false,
      .apertures = true,
  });
  CHECK(owned.end_col_private > 0);
  check_same_results(shared, owned, 1e-12);
}
