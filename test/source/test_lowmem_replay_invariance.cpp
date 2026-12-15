// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lowmem_replay_invariance.cpp
 * @brief     Every LP mutation survives a low_memory=compress reconstruct
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Twin-LP invariance: the same mutation is applied to a live LP (`off`,
 * never released) and to a `compress` LP that is released and rebuilt
 * from its flat-LP snapshot + replay buffer.  After every operation the
 * FULL readable state (`lp_state_dump.hpp`: sizes, column / row bounds,
 * objective, coefficient matrix, integrality, objective constant,
 * scales) must be identical, and so must the re-solve.  The same state
 * must also come out of `clone_from_flat` (the SDDP aperture / elastic
 * clone route, a reconstruct in disguise that runs even under `off`).
 *
 * A mutation the replay does not carry shows up here as a diff, whatever
 * the caller is — this is the generic guard for future mutation paths.
 */

#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/sddp_enums.hpp>

#include "lp_state_dump.hpp"

using namespace gtopt;
using gtopt::test::diff_lp_solution;
using gtopt::test::diff_lp_state;
using gtopt::test::dump_lp_solution;
using gtopt::test::dump_lp_state;
using gtopt::test::format_lp_diff;

namespace
{

constexpr double kInf = LinearProblem::DblMax;

/// Small scaled LP with every row sense (>=, =, <=, ranged), column
/// scales and row equilibration, so raw ≠ physical everywhere.
///   min 2 x0 + 3 x1 + 1 x2 + 4 x3
///   r0:  x0 + 2 x1           >= 3
///   r1:        x1 - x2        = 1
///   r2:             x2 + x3  <= 8
///   r3:  1 <= x0      + x3   <= 9
[[nodiscard]] FlatLinearProblem make_replay_flat(bool with_integer = false)
{
  LinearProblem lp;
  const auto x0 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 2.0,
      .scale = 2.0,
  });
  const auto x1 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 3.0,
  });
  const auto x2 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 1.0,
      .scale = 0.5,
  });
  const auto x3 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 4.0,
      .is_integer = with_integer,
  });
  const auto r0 = lp.add_row({.lowb = 3.0, .uppb = kInf});
  lp.set_coeff(r0, x0, 1.0);
  lp.set_coeff(r0, x1, 2.0);
  const auto r1 = lp.add_row({.lowb = 1.0, .uppb = 1.0});
  lp.set_coeff(r1, x1, 1.0);
  lp.set_coeff(r1, x2, -1.0);
  const auto r2 = lp.add_row({.lowb = -kInf, .uppb = 8.0});
  lp.set_coeff(r2, x2, 1.0);
  lp.set_coeff(r2, x3, 1.0);
  const auto r3 = lp.add_row({.lowb = 1.0, .uppb = 9.0});
  lp.set_coeff(r3, x0, 1.0);
  lp.set_coeff(r3, x3, 1.0);

  LpMatrixOptions opts;
  opts.equilibration_method = LpEquilibrationMethod::row_max;
  opts.scale_objective = 10.0;
  return lp.flatten(opts);
}

/// The live `off` LP and its `compress` twin.
struct Twin
{
  LinearInterface off;
  LinearInterface cmp;
};

[[nodiscard]] Twin make_twin(const FlatLinearProblem& flat,
                             CompressionCodec codec = CompressionCodec::lz4,
                             bool checksum = true)
{
  Twin t;
  // `off` exactly as SystemLP builds it: eager load + inert snapshot.
  t.off.load_flat(flat);
  t.off.save_snapshot(FlatLinearProblem {flat});
  t.off.save_base_numrows();
  // `compress`: deferred load, snapshot compressed at install.
  t.cmp.set_low_memory(LowMemoryMode::compress, codec);
  t.cmp.set_memory_checksum(checksum);
  t.cmp.defer_initial_load(FlatLinearProblem {flat});
  t.cmp.save_base_numrows();
  return t;
}

/// Release the compress twin and compare the full state; the dump's
/// first accessor read reconstructs it.  Also checks the `clone_from_flat`
/// route of the live LP (needs a decompressed snapshot: the `off` one is).
void check_same_state(Twin& t, std::string_view what)
{
  INFO("after: " << what);
  t.cmp.release_backend();
  REQUIRE(t.cmp.is_backend_released());
  const auto a = dump_lp_state(t.off);
  const auto b = dump_lp_state(t.cmp);
  const auto d = diff_lp_state(a, b);
  CHECK_MESSAGE(d.empty(), "off vs compress:\n" << format_lp_diff(d));

  // A second cycle replays the same buffer again: idempotent.
  t.cmp.release_backend();
  const auto b2 = dump_lp_state(t.cmp);
  const auto d2 = diff_lp_state(a, b2);
  CHECK_MESSAGE(d2.empty(),
                "off vs compress (2nd cycle):\n"
                    << format_lp_diff(d2));

  auto clone = t.off.clone_from_flat();
  const auto c = dump_lp_state(clone);
  const auto dc = diff_lp_state(a, c);
  CHECK_MESSAGE(dc.empty(), "off vs clone_from_flat:\n" << format_lp_diff(dc));
}

/// Re-solve both twins (compress from a reconstructed backend) and compare
/// the objective, primal and duals.
void check_same_solution(Twin& t, std::string_view what)
{
  INFO("solve after: " << what);
  t.cmp.release_backend();
  const auto ra = t.off.resolve();
  const auto rb = t.cmp.resolve();
  REQUIRE(ra.has_value() == rb.has_value());
  const auto sa = dump_lp_solution(t.off);
  const auto sb = dump_lp_solution(t.cmp);
  const auto d = diff_lp_solution(sa, sb, 1e-8);
  CHECK_MESSAGE(d.empty(), "solution off vs compress:\n" << format_lp_diff(d));
}

using LiOp = std::function<void(LinearInterface&)>;

struct NamedOp
{
  std::string_view name;
  LiOp op;
};

/// Every mutation a production caller can issue on a cell after the
/// snapshot was taken, one per entry (a few are short sequences that hit
/// interactions between replay channels).
[[nodiscard]] std::vector<NamedOp> mutation_ops()
{
  const ColIndex c0 {0};
  const ColIndex c1 {1};
  const ColIndex c2 {2};
  const ColIndex c3 {3};
  const RowIndex r0 {0};
  const RowIndex r1 {1};
  const RowIndex r2 {2};
  const RowIndex r3 {3};
  return {
      {.name = "set_col_low (physical, scaled col)",
       .op = [=](LinearInterface& li) { li.set_col_low(c0, 1.5); }},
      {.name = "set_col_upp (physical)",
       .op = [=](LinearInterface& li) { li.set_col_upp(c1, 7.0); }},
      {.name = "set_col (fix, scaled col)",
       .op = [=](LinearInterface& li) { li.set_col(c2, 2.0); }},
      {.name = "set_col_bounds_raw (bulk L/U)",
       .op =
           [=](LinearInterface& li)
       {
         const std::array idx {c0, c3};
         const std::array<char, 2> lu {'L', 'U'};
         const std::array vals {0.25, 4.0};
         li.set_col_bounds_raw(idx, lu, vals);
       }},
      {.name = "set_row_low_raw",
       .op = [=](LinearInterface& li) { li.set_row_low_raw(r0, 2.5); }},
      {.name = "set_row_upp_raw",
       .op = [=](LinearInterface& li) { li.set_row_upp_raw(r2, 6.0); }},
      {.name = "set_row_equal_to (physical)",
       .op = [=](LinearInterface& li) { li.set_row_equal_to(r1, 0.5); }},
      {.name = "set_row_bounds ranged (physical, low != upp)",
       .op = [=](LinearInterface& li) { li.set_row_bounds(r3, 2.0, 7.0); }},
      {.name = "set_row_bounds_raw ranged then set_row_upp_raw",
       .op =
           [=](LinearInterface& li)
       {
         li.set_row_bounds_raw(r3, 0.2, 0.7);
         li.set_row_upp_raw(r3, 0.6);
       }},
      {.name = "set_row_equal_to then ranged set_row_bounds",
       .op =
           [=](LinearInterface& li)
       {
         li.set_row_equal_to(r3, 4.0);
         li.set_row_bounds(r3, 1.0, 6.0);
       }},
      {.name = "set_row_equal_to then set_row_low_raw",
       .op =
           [=](LinearInterface& li)
       {
         li.set_row_equal_to(r1, 0.5);
         li.set_row_low_raw(r1, -1.0);
       }},
      {.name = "set_row_low_raw then set_row_equal_to",
       .op =
           [=](LinearInterface& li)
       {
         li.set_row_low_raw(r1, -1.0);
         li.set_row_equal_to(r1, 2.0);
       }},
      {.name = "set_coeff (physical)",
       .op = [=](LinearInterface& li) { li.set_coeff(r0, c1, 3.0); }},
      {.name = "set_coeff_raw twice (last write wins)",
       .op =
           [=](LinearInterface& li)
       {
         li.set_coeff_raw(r2, c3, 0.3);
         li.set_coeff_raw(r2, c3, 0.4);
       }},
      {.name = "set_obj_coeff (physical)",
       .op = [=](LinearInterface& li) { li.set_obj_coeff(c2, 5.0); }},
      {.name = "set_obj_coeff_raw",
       .op = [=](LinearInterface& li) { li.set_obj_coeff_raw(c3, 0.125); }},
      {.name = "set_obj_coeffs_raw (bulk)",
       .op =
           [=](LinearInterface& li)
       {
         const std::array vals {0.1, 0.2, 0.3, 0.4};
         li.set_obj_coeffs_raw(vals);
       }},
      {.name = "add_obj_constant",
       .op = [](LinearInterface& li) { li.add_obj_constant(12.0); }},
      {.name = "set_integer",
       .op = [=](LinearInterface& li) { li.set_integer(c3); }},
      {.name = "add_col (dynamic alpha, scaled) + set_col_low on it",
       .op =
           [](LinearInterface& li)
       {
         const auto a = li.add_col(SparseCol {
             .lowb = -kInf,
             .uppb = kInf,
             .cost = 1.0,
             .scale = 4.0,
             .class_name = "Sddp",
             .variable_name = "alpha",
             .variable_uid = Uid {1},
         });
         li.set_col_low(a, 3.0);
       }},
      {.name = "add_col slack + add_row + record_dynamic_row (AC-check shape)",
       .op =
           [=](LinearInterface& li)
       {
         const auto slack = li.add_col(SparseCol {
             .cost = 100.0,
             .class_name = "Bus",
             .variable_name = "vdeficit",
             .variable_uid = Uid {7},
         });
         SparseRow row {.lowb = 2.0, .uppb = kInf};
         row[c1] = 1.0;
         row[slack] = 1.0;
         std::ignore = li.add_row(row);
         li.record_dynamic_row(row);
         // released later, as the AC check does with an older row
         li.set_row_bounds(
             RowIndex {li.get_numrows() - 1}, -li.infinity(), li.infinity());
       }},
      {.name = "add_cut_row",
       .op =
           [=](LinearInterface& li)
       {
         SparseRow cut {.lowb = 1.0, .uppb = kInf};
         cut[c0] = 1.0;
         cut[c1] = 1.0;
         std::ignore = li.add_cut_row(cut);
       }},
      {.name = "add two cuts, delete the first (record_cut_deletion)",
       .op =
           [=](LinearInterface& li)
       {
         SparseRow a {.lowb = 1.0, .uppb = kInf};
         a[c0] = 1.0;
         SparseRow b {.lowb = 2.0, .uppb = kInf};
         b[c1] = 1.0;
         const auto ra = li.add_cut_row(a);
         std::ignore = li.add_cut_row(b);
         const std::array<int, 1> del {static_cast<int>(ra)};
         li.delete_rows(del);
         li.record_cut_deletion(del);
       }},
      {.name = "set_row_low_raw on a cut, then delete an earlier cut",
       .op =
           [=](LinearInterface& li)
       {
         SparseRow a {.lowb = 1.0, .uppb = kInf};
         a[c0] = 1.0;
         SparseRow b {.lowb = 2.0, .uppb = kInf};
         b[c1] = 1.0;
         const auto ra = li.add_cut_row(a);
         const auto rb = li.add_cut_row(b);
         li.set_row_low_raw(rb, 0.75);
         const std::array<int, 1> del {static_cast<int>(ra)};
         li.delete_rows(del);
         li.record_cut_deletion(del);
       }},
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "low_memory replay invariance - each mutation, off vs compress vs "
    "clone_from_flat")
{
  const auto flat = make_replay_flat();
  for (const auto& [name, op] : mutation_ops()) {
    CAPTURE(name);
    auto t = make_twin(flat);
    // A solve first, as SDDP does: the post-solve LI cache (primal, dual,
    // column bounds) is part of what the next reads see.
    REQUIRE(t.off.resolve().has_value());
    REQUIRE(t.cmp.resolve().has_value());

    op(t.off);
    op(t.cmp);
    check_same_state(t, name);
    if (name != "set_integer") {
      check_same_solution(t, name);
    }
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay invariance - all mutations accumulated, every codec")
{
  const auto flat = make_replay_flat();
  for (const auto codec : {CompressionCodec::lz4,
                           CompressionCodec::zstd,
                           CompressionCodec::uncompressed})
  {
    for (const bool checksum : {true, false}) {
      CAPTURE(static_cast<int>(codec));
      CAPTURE(checksum);
      auto t = make_twin(flat, codec, checksum);
      for (const auto& [name, op] : mutation_ops()) {
        if (name == "set_integer") {
          continue;  // keep the accumulated LP continuous for the solves
        }
        op(t.off);
        op(t.cmp);
        // Release between EVERY operation: each op lands on a freshly
        // reconstructed backend whose earlier state came from the replay.
        t.cmp.release_backend();
      }
      check_same_state(t, "all ops");
      check_same_solution(t, "all ops");
    }
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay invariance - relax_integers / set_continuous survive "
    "a reconstruct")
{
  const auto flat = make_replay_flat(/*with_integer=*/true);
  {
    auto t = make_twin(flat);
    std::ignore = t.off.relax_integers();
    std::ignore = t.cmp.relax_integers();
    check_same_state(t, "relax_integers");
    check_same_solution(t, "relax_integers");
  }
  {
    auto t = make_twin(flat);
    t.off.set_continuous(ColIndex {3});
    t.cmp.set_continuous(ColIndex {3});
    check_same_state(t, "set_continuous");
    check_same_solution(t, "set_continuous");
  }
}

TEST_CASE(  // NOLINT
    "low_memory accessors on a released cell read the current state")
{
  const auto flat = make_replay_flat();
  auto t = make_twin(flat);
  REQUIRE(t.off.resolve().has_value());
  REQUIRE(t.cmp.resolve().has_value());

  // Mutate after the solve: the post-solve cache (bounds included) is
  // now stale and must not be served.
  for (auto* li : {&t.off, &t.cmp}) {
    li->set_col_low(ColIndex {0}, 1.25);
    li->set_col_upp(ColIndex {3}, 6.0);
    li->set_row_low_raw(RowIndex {0}, 0.4);
    li->set_obj_coeff(ColIndex {1}, 2.5);
    li->set_coeff(RowIndex {2}, ColIndex {3}, 2.0);
  }
  t.cmp.release_backend();

  SUBCASE("column bounds (raw and physical)")
  {
    CHECK(t.cmp.get_col_low_raw()[0] == t.off.get_col_low_raw()[0]);
    CHECK(t.cmp.get_col_upp_raw()[3] == t.off.get_col_upp_raw()[3]);
    t.cmp.release_backend();
    CHECK(t.cmp.get_col_low()[0] == doctest::Approx(1.25));
    CHECK(t.cmp.get_col_upp()[3] == doctest::Approx(6.0));
  }
  SUBCASE("row bounds")
  {
    CHECK(t.cmp.get_row_low_raw()[0] == t.off.get_row_low_raw()[0]);
    t.cmp.release_backend();
    CHECK(t.cmp.get_row_low()[0] == doctest::Approx(t.off.get_row_low()[0]));
  }
  SUBCASE("objective and coefficients")
  {
    CHECK(t.cmp.get_obj_coeff()[1] == t.off.get_obj_coeff()[1]);
    t.cmp.release_backend();
    // `get_coeff_raw` / `get_coeff` on a released cell must reconstruct,
    // not dereference a null backend.
    CHECK(t.cmp.get_coeff_raw(RowIndex {2}, ColIndex {3})
          == t.off.get_coeff_raw(RowIndex {2}, ColIndex {3}));
    t.cmp.release_backend();
    CHECK(t.cmp.get_coeff(RowIndex {2}, ColIndex {3}) == doctest::Approx(2.0));
  }
  SUBCASE("integrality queries on a released cell")
  {
    CHECK_FALSE(t.cmp.is_integer(ColIndex {3}));
    t.cmp.release_backend();
    CHECK(t.cmp.is_continuous(ColIndex {3}));
  }
  SUBCASE("solution read-back after release is the post-solve one")
  {
    // A solve, then a release: primal / duals / reduced costs come from
    // the LI cache and must equal the live LP's.
    REQUIRE(t.off.resolve().has_value());
    REQUIRE(t.cmp.resolve().has_value());
    const auto live = dump_lp_solution(t.off);
    t.cmp.release_backend();
    REQUIRE(t.cmp.is_backend_released());
    const auto rel = dump_lp_solution(t.cmp);
    const auto d = diff_lp_solution(live, rel, 1e-8);
    CHECK_MESSAGE(d.empty(), format_lp_diff(d));
    // ... and the read did not need the backend.
    CHECK(t.cmp.is_backend_released());
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay invariance - dedup siblings with different bounds")
{
  // Three (scene, phase) siblings share one dedup base (XOR delta), each
  // with its own bound edits; interleaved release / reconstruct must give
  // every cell back its OWN state.
  const auto flat = make_replay_flat();
  auto registry = std::make_shared<FlatLpDedupRegistry>();
  constexpr int kCells = 3;
  std::vector<LinearInterface> live(kCells);
  std::vector<LinearInterface> cells(kCells);
  for (int s = 0; s < kCells; ++s) {
    auto sflat = flat;
    // Scene-specific structural bounds (inflow-like): differ per cell.
    sflat.colub[1] = 10.0 + s;
    sflat.rowlb[0] =
        (3.0 + s) / (sflat.row_scales.empty() ? 1.0 : sflat.row_scales[0]);
    auto& off = live[static_cast<std::size_t>(s)];
    off.load_flat(sflat);
    off.save_snapshot(FlatLinearProblem {sflat});
    off.save_base_numrows();
    auto& li = cells[static_cast<std::size_t>(s)];
    li.set_low_memory(LowMemoryMode::compress, CompressionCodec::lz4);
    li.set_snapshot_dedup(registry, "k0_p0");
    li.defer_initial_load(std::move(sflat));
    li.save_base_numrows();
  }
  CHECK(registry->live_bases() == 1);

  for (int round = 0; round < 3; ++round) {
    for (int s = 0; s < kCells; ++s) {
      const auto i = static_cast<std::size_t>(s);
      const double v = 1.0 + (0.5 * s) + (0.1 * round);
      for (auto* li : {&live[i], &cells[i]}) {
        li->set_col_low(ColIndex {0}, v);
        li->set_row_upp_raw(RowIndex {2}, 7.0 - v);
      }
      cells[i].release_backend();
    }
  }
  for (int s = 0; s < kCells; ++s) {
    CAPTURE(s);
    const auto i = static_cast<std::size_t>(s);
    const auto d =
        diff_lp_state(dump_lp_state(live[i]), dump_lp_state(cells[i]));
    CHECK_MESSAGE(d.empty(), format_lp_diff(d));
    REQUIRE(live[i].resolve().has_value());
    REQUIRE(cells[i].resolve().has_value());
    CHECK(cells[i].get_obj_value_raw()
          == doctest::Approx(live[i].get_obj_value_raw()).epsilon(1e-10));
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay invariance - concurrent reconstruct of dedup siblings")
{
  // The SDDP pool reconstructs the cells of one phase on several threads
  // at once; they share the dedup base and the interned scale vectors.
  const auto flat = make_replay_flat();
  auto registry = std::make_shared<FlatLpDedupRegistry>();
  constexpr int kCells = 8;
  std::vector<LinearInterface> cells(kCells);
  for (int s = 0; s < kCells; ++s) {
    auto sflat = flat;
    sflat.colub[1] = 10.0 + s;
    auto& li = cells[static_cast<std::size_t>(s)];
    li.set_low_memory(LowMemoryMode::compress, CompressionCodec::zstd);
    li.set_snapshot_dedup(registry, "k0_p0");
    li.set_share_cell_scales(/*share=*/true);
    li.defer_initial_load(std::move(sflat));
    li.save_base_numrows();
  }
  std::atomic<int> failures {0};
  {
    std::vector<std::jthread> threads;
    threads.reserve(kCells);
    for (int s = 0; s < kCells; ++s) {
      threads.emplace_back(
          [&cells, &failures, s]
          {
            auto& li = cells[static_cast<std::size_t>(s)];
            for (int k = 0; k < 20; ++k) {
              li.set_col_low(ColIndex {0}, 1.0 + (0.01 * k));
              if (!li.resolve().has_value()) {
                ++failures;
              }
              li.release_backend();
              std::ignore = li.intern_cell_scales();
            }
          });
    }
  }
  CHECK(failures.load() == 0);
  for (int s = 0; s < kCells; ++s) {
    CAPTURE(s);
    auto& li = cells[static_cast<std::size_t>(s)];
    // Each cell still carries its own scene bound and its last edit.
    CHECK(li.get_col_upp()[1] == doctest::Approx(10.0 + s));
    CHECK(li.get_col_low()[0] == doctest::Approx(1.19));
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay - record_dynamic_row keeps the live base row count")
{
  const auto flat = make_replay_flat();
  auto t = make_twin(flat);
  SparseRow row {.lowb = 1.0, .uppb = kInf};
  row[ColIndex {0}] = 1.0;
  for (auto* li : {&t.off, &t.cmp}) {
    std::ignore = li->add_row(row);
    li->record_dynamic_row(row);
    CHECK(li->base_numrows() == 5);
  }
  // A cut after it, then the whole cut range deleted as the cascade's
  // clear_all_cuts does: the structural dynamic row must stay.
  SparseRow cut {.lowb = 0.5, .uppb = kInf};
  cut[ColIndex {1}] = 1.0;
  for (auto* li : {&t.off, &t.cmp}) {
    std::ignore = li->add_cut_row(cut);
    const std::array<int, 1> del {static_cast<int>(li->base_numrows())};
    li->delete_rows(del);
    li->record_cut_deletion(del);
  }
  check_same_state(t, "dynamic row + cut cleared");
  CHECK(t.cmp.get_numrows() == 5);
}

TEST_CASE(  // NOLINT
    "low_memory replay - a structural row recorded after cuts moves ahead "
    "of the cut block")
{
  // Monolithic boundary cuts are loaded before the first solve; the
  // contingency / AC refinement then adds structural rows.  The replay
  // puts structural rows before every cut, so the live LP must too: the
  // record moves the new row ahead of the cuts, keeping later cut edits.
  const auto flat = make_replay_flat();
  auto t = make_twin(flat);
  SparseRow cut1 {.lowb = 0.5, .uppb = kInf};
  cut1[ColIndex {1}] = 1.0;
  SparseRow cut2 {.lowb = 0.25, .uppb = kInf};
  cut2[ColIndex {0}] = 1.0;
  cut2[ColIndex {1}] = 1.0;
  // x0 >= 1.5 keeps the optimum non-degenerate (x0 = 1.5, x1 = 1,
  // x2 = x3 = 0; r0 and r3 slack): check_same_solution compares the
  // duals of the warm-started live LP with those of the cold rebuilt
  // twin, which agree only when they are unique.  x0 >= 1 bound x0
  // exactly where r3 (x0 + x3 >= 1) and r0 (x0 + 2 x1 >= 3) also bind,
  // so the dual was a face: HiGHS put it on r3 warm and on this row
  // cold (row_dual[3] / row_dual[4] swapped, col_cost[3] 0.2 vs 0.4).
  SparseRow row {.lowb = 1.5, .uppb = kInf};
  row[ColIndex {0}] = 1.0;
  SparseRow row2 {.lowb = -kInf, .uppb = 9.0};
  row2[ColIndex {1}] = 1.0;
  for (auto* li : {&t.off, &t.cmp}) {
    REQUIRE(li->resolve().has_value());
    const auto base = li->base_numrows();
    std::ignore = li->add_cut_row(cut1);
    std::ignore = li->add_cut_row(cut2);
    // A recorded bound edit on a cut survives the move.
    li->set_row_upp_raw(RowIndex {base + 1}, 50.0);

    std::ignore = li->add_row(row);
    CHECK(li->record_dynamic_row(row) == RowIndex {base});
    CHECK(li->base_numrows() == base + 1);
    std::ignore = li->add_row(row2);
    CHECK(li->record_dynamic_row(row2) == RowIndex {base + 1});
    CHECK(li->base_numrows() == base + 2);
    CHECK(li->active_cuts_size() == 2);
    REQUIRE(li->get_numrows() == base + 4);
    // Live layout: [structural | row | row2 | cut1 | cut2]; the edit
    // followed cut1 (now at base + 3).
    CHECK(li->get_row_upp_raw()[static_cast<std::size_t>(base) + 3]
          == doctest::Approx(50.0));
  }
  check_same_state(t, "structural rows after cuts");
  check_same_solution(t, "structural rows after cuts");

  // The cut range still sits at [base_numrows, numrows): clearing it
  // (cascade clear_all_cuts) leaves both structural rows.
  for (auto* li : {&t.off, &t.cmp}) {
    const auto base = static_cast<int>(li->base_numrows());
    const std::array<int, 2> del {base, base + 1};  // the two cuts
    li->delete_rows(del);
    li->record_cut_deletion(del);
    CHECK(li->active_cuts_size() == 0);
  }
  check_same_state(t, "cuts cleared after the moved rows");
}

TEST_CASE(  // NOLINT
    "low_memory replay - record_dynamic_row refuses a broken cut layout")
{
  // An unrecorded row between the cuts and the new row: the live layout
  // is not [structural | cuts | new row], so nothing is moved.
  const auto flat = make_replay_flat();
  auto t = make_twin(flat);
  SparseRow cut {.lowb = 0.5, .uppb = kInf};
  cut[ColIndex {1}] = 1.0;
  SparseRow row {.lowb = 1.0, .uppb = kInf};
  row[ColIndex {0}] = 1.0;
  std::ignore = t.off.add_cut_row(cut);
  std::ignore = t.off.add_row(row);
  std::ignore = t.off.add_row(row);
  CHECK_THROWS_AS(std::ignore = t.off.record_dynamic_row(row),
                  std::logic_error);
}

TEST_CASE(  // NOLINT
    "low_memory replay - released cell reports the live row / col count")
{
  // The SDDP cut loader reads `get_numrows()` on a released cell to
  // number the rows it installs (the cut store keeps those numbers, and
  // the cascade's forget deletes by them).  A release without an optimal
  // solve (a cell reconstructed only to add α columns or dynamic rows)
  // kept the snapshot's counts in the cache: the inherited cuts were
  // stored at row indices short by the dynamic rows, and forgetting them
  // deleted structural rows instead.
  const auto flat = make_replay_flat();

  SUBCASE("rows and columns added, never solved")
  {
    auto t = make_twin(flat);
    SparseRow row {.lowb = 1.0, .uppb = kInf};
    row[ColIndex {0}] = 1.0;
    for (auto* li : {&t.off, &t.cmp}) {
      std::ignore = li->add_col(SparseCol {
          .uppb = 10.0,
          .class_name = "Sddp",
          .variable_name = "alpha",
          .variable_uid = Uid {1},
      });
      std::ignore = li->add_row(row);
      li->record_dynamic_row(row);
    }
    t.cmp.release_backend();
    REQUIRE(t.cmp.is_backend_released());
    CHECK(t.cmp.get_numrows() == t.off.get_numrows());
    CHECK(t.cmp.get_numcols() == t.off.get_numcols());
    CHECK(t.cmp.is_backend_released());
    check_same_state(t, "rows and columns added, never solved");
  }

  SUBCASE("a row added after an optimal solve")
  {
    auto t = make_twin(flat);
    for (auto* li : {&t.off, &t.cmp}) {
      REQUIRE(li->initial_solve().has_value());
    }
    t.cmp.release_backend();
    CHECK(t.cmp.get_numrows() == t.off.get_numrows());
    SparseRow cut {.lowb = 0.5, .uppb = kInf};
    cut[ColIndex {1}] = 1.0;
    for (auto* li : {&t.off, &t.cmp}) {
      std::ignore = li->add_cut_row(cut);
    }
    t.cmp.release_backend();
    REQUIRE(t.cmp.is_backend_released());
    CHECK(t.cmp.get_numrows() == t.off.get_numrows());
    CHECK(t.cmp.get_numcols() == t.off.get_numcols());
  }
}

TEST_CASE(  // NOLINT
    "low_memory replay - add_row and add_rows compose a physical row "
    "bit-identically")
{
  // A row installed live goes through the singular `add_row`; its replay
  // after a reconstruct goes through the bulk `add_rows`.  Both share
  // `compose_physical_row`, so the raw LP values must be equal to the
  // bit, not to a tolerance: the singular path used to chain
  // × 1/scale_objective × 1/norm while the bulk path divides once by the
  // product (x0 >= 1.5 on a scale-2 column, scale_objective 10: raw
  // lower bound 0.7500000000000001 live, 0.75 replayed).
  const auto flat = make_replay_flat();
  std::vector<SparseRow> rows;
  for (const double lb : {1.5, 0.3, 1.0 / 3.0, 7.7, 1e-3, 123.456}) {
    SparseRow r {.lowb = lb, .uppb = kInf};
    r[ColIndex {0}] = 1.0;  // col scale 2
    rows.push_back(r);
    SparseRow ranged {.lowb = -lb, .uppb = 3.0 * lb};
    ranged[ColIndex {0}] = 0.7;
    ranged[ColIndex {2}] = -1.3;  // col scale 0.5
    ranged[ColIndex {3}] = 0.1;
    rows.push_back(ranged);
    SparseRow scaled {.lowb = lb, .uppb = kInf, .scale = 3.0};
    scaled[ColIndex {1}] = 0.9;
    scaled[ColIndex {2}] = 2.2;
    rows.push_back(scaled);
    SparseRow cut {.lowb = lb, .uppb = kInf, .pivot_col = ColIndex {1}};
    cut[ColIndex {1}] = 1.0;
    cut[ColIndex {0}] = 0.37;
    cut[ColIndex {3}] = 1e-14;  // below the tiny threshold: dropped
    rows.push_back(cut);
    SparseRow pinned {.lowb = -kInf, .uppb = lb, .pin_scale = true};
    pinned[ColIndex {0}] = 1.0;
    pinned[ColIndex {3}] = -1.0;
    rows.push_back(pinned);
  }

  LinearInterface single;
  single.load_flat(flat);
  single.save_base_numrows();
  for (const auto& r : rows) {
    std::ignore = single.add_row(r);
  }
  LinearInterface bulk;
  bulk.load_flat(flat);
  bulk.save_base_numrows();
  bulk.add_rows(rows);

  REQUIRE(single.get_numrows() == bulk.get_numrows());
  const auto a = dump_lp_state(single);
  const auto b = dump_lp_state(bulk);
  // tol 0: bit-identical bounds, matrix, row scales
  const auto d = diff_lp_state(a, b, 0.0);
  CHECK_MESSAGE(d.empty(), "add_row vs add_rows:\n" << format_lp_diff(d));
  CHECK(a.row_low == b.row_low);
  CHECK(a.matrix == b.matrix);
}
