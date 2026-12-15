// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_alpha_floor_batch.cpp
 * @brief     Invariants of the batch cut installers `add_cut_rows` /
 *            `bound_alpha_for_cuts`: one α re-floor per batch
 *            (`AlphaFloorBatchMode::batched`) must leave every cell in
 *            exactly the state the legacy one-re-floor-per-cut sequence
 *            (`AlphaFloorBatchMode::per_cut`) leaves it in.
 *
 * Every case builds two identical `PlanningLP`s, installs the same cuts
 * under each mode and compares the full observable state of the cell:
 * row count, active-cut count, and the raw lower / upper bound of every
 * α column — live and after a `release_backend` + `ensure_lp_built`
 * replay cycle.
 */

#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_store_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/sparse_row.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Restores the process-wide batch mode on scope exit.
class AlphaBatchModeGuard
{
public:
  explicit AlphaBatchModeGuard(AlphaFloorBatchMode mode) noexcept
      : m_saved_(alpha_floor_batch_mode())
  {
    set_alpha_floor_batch_mode(mode);
  }
  ~AlphaBatchModeGuard() { set_alpha_floor_batch_mode(m_saved_); }
  AlphaBatchModeGuard(const AlphaBatchModeGuard&) = delete;
  AlphaBatchModeGuard& operator=(const AlphaBatchModeGuard&) = delete;
  AlphaBatchModeGuard(AlphaBatchModeGuard&&) = delete;
  AlphaBatchModeGuard& operator=(AlphaBatchModeGuard&&) = delete;

private:
  AlphaFloorBatchMode m_saved_;
};

/// One-scene hydro `PlanningLP` whose last phase carries `n_alpha` future
/// cost columns (`n_alpha == 1`: the plain α; `> 1`: φ_j columns).
struct AlphaBatchFixture
{
  std::unique_ptr<PlanningLP> plp;
  SceneIndex scene {0};
  PhaseIndex last_phase {0};
  std::vector<ColIndex> alpha_cols;
  ColIndex state_col {unknown_index};

  explicit AlphaBatchFixture(std::size_t n_alpha = 1)
  {
    plp = std::make_unique<PlanningLP>(make_nphase_simple_hydro_planning(2));
    last_phase = plp->simulation().last_phase_index();
    register_alpha_variables(*plp,
                             scene,
                             /*scale_alpha=*/1.0,
                             CutSharingMode::none,
                             BoundaryCutSharingMode::per_scene,
                             /*register_as_state_variable=*/true,
                             /*markov=*/nullptr,
                             /*terminal_phi_count=*/n_alpha > 1 ? n_alpha : 0);
    plp->system(scene, last_phase).ensure_lp_built();
    for (const auto& [col, uid] :
         alpha_cols_on_cell(plp->simulation(), scene, last_phase))
    {
      alpha_cols.push_back(col);
    }
    REQUIRE(alpha_cols.size() == n_alpha);
    for (const auto& [key, svar] :
         plp->simulation().state_variables(scene, last_phase))
    {
      if (key.col_name == std::string_view {"efin"}) {
        state_col = svar.col();
      }
    }
    REQUIRE(state_col != ColIndex {unknown_index});
  }

  [[nodiscard]] LinearInterface& li() const
  {
    return plp->system(scene, last_phase).linear_interface();
  }

  /// `φ_k + coef · v ≥ rhs` in physical units.
  [[nodiscard]] SparseRow cut(std::size_t k, double coef, double rhs) const
  {
    return SparseRow {
        .lowb = rhs,
        .uppb = SparseRow::DblMax,
        .cmap = {{alpha_cols.at(k), 1.0}, {state_col, coef}},
        .scale = 1.0,
    };
  }

  /// A row that does not reference any α column.
  [[nodiscard]] SparseRow state_only_cut(double coef, double rhs) const
  {
    return SparseRow {
        .lowb = rhs,
        .uppb = SparseRow::DblMax,
        .cmap = {{state_col, coef}},
        .scale = 1.0,
    };
  }

  void cycle_backend() const
  {
    auto& sys = plp->system(scene, last_phase);
    sys.release_backend();
    sys.ensure_lp_built();
  }
};

/// Observable state of the fixture's last-phase cell.
struct CellState
{
  std::size_t rows {};
  std::size_t active_cuts {};
  std::vector<std::pair<double, double>> alpha_bounds;
};

[[nodiscard]] CellState cell_state(const AlphaBatchFixture& fix)
{
  const auto& li = fix.li();
  CellState st {
      .rows = static_cast<std::size_t>(li.get_numrows()),
      .active_cuts = li.active_cuts().size(),
      .alpha_bounds = {},
  };
  const auto low = li.get_col_low_raw();
  const auto upp = li.get_col_upp_raw();
  for (const auto& col : fix.alpha_cols) {
    st.alpha_bounds.emplace_back(low[col], upp[col]);
  }
  return st;
}

void check_same_state(const CellState& a, const CellState& b)
{
  CHECK(a.rows == b.rows);
  CHECK(a.active_cuts == b.active_cuts);
  REQUIRE(a.alpha_bounds.size() == b.alpha_bounds.size());
  for (std::size_t i = 0; i < a.alpha_bounds.size(); ++i) {
    CAPTURE(i);
    // Bit-identical: both modes run the same arithmetic on the same data.
    CHECK(a.alpha_bounds[i].first == b.alpha_bounds[i].first);
    CHECK(a.alpha_bounds[i].second == b.alpha_bounds[i].second);
  }
}

/// Install `cuts` with `add_cut_rows` under `mode`; return the cell state
/// live and after a backend replay cycle.
[[nodiscard]] auto install_with_add_cut_rows(AlphaFloorBatchMode mode,
                                             std::size_t n_alpha,
                                             const auto& make_cuts,
                                             CutType type = CutType::Optimality)
    -> std::pair<CellState, CellState>
{
  const AlphaBatchModeGuard guard {mode};
  const AlphaBatchFixture fix {n_alpha};
  const std::vector<SparseRow> cuts = make_cuts(fix);
  const auto rows_before = fix.li().get_numrows();
  const auto first =
      add_cut_rows(*fix.plp, fix.scene, fix.last_phase, type, cuts);
  if (cuts.empty()) {
    CHECK(first == RowIndex {unknown_index});
  } else {
    CHECK(first == RowIndex {static_cast<int>(rows_before)});
  }
  auto live = cell_state(fix);
  fix.cycle_backend();
  return {std::move(live), cell_state(fix)};
}

void check_add_cut_rows_parity(std::size_t n_alpha,
                               const auto& make_cuts,
                               CutType type = CutType::Optimality)
{
  const auto [batched_live, batched_replay] = install_with_add_cut_rows(
      AlphaFloorBatchMode::batched, n_alpha, make_cuts, type);
  const auto [legacy_live, legacy_replay] = install_with_add_cut_rows(
      AlphaFloorBatchMode::per_cut, n_alpha, make_cuts, type);
  check_same_state(batched_live, legacy_live);
  check_same_state(batched_replay, legacy_replay);
  // The replay cycle must reproduce the live bounds in either mode.
  check_same_state(batched_live, batched_replay);
}

}  // namespace

TEST_CASE("AlphaFloorBatchMode — default and override")  // NOLINT
{
  const auto saved = alpha_floor_batch_mode();
  {
    const AlphaBatchModeGuard guard {AlphaFloorBatchMode::per_cut};
    CHECK(alpha_floor_batch_mode() == AlphaFloorBatchMode::per_cut);
    {
      const AlphaBatchModeGuard inner {AlphaFloorBatchMode::batched};
      CHECK(alpha_floor_batch_mode() == AlphaFloorBatchMode::batched);
    }
    CHECK(alpha_floor_batch_mode() == AlphaFloorBatchMode::per_cut);
  }
  CHECK(alpha_floor_batch_mode() == saved);
}

TEST_CASE("add_cut_rows — batched equals per-cut, single α")  // NOLINT
{
  SUBCASE("several cuts, the binding one in the middle")
  {
    check_add_cut_rows_parity(1,
                              [](const AlphaBatchFixture& fix)
                              {
                                return std::vector<SparseRow> {
                                    fix.cut(0, 2.0, 300.0),
                                    fix.cut(0, -3.0, 40.0),
                                    fix.cut(0, 1.0, 120.0),
                                    fix.cut(0, 0.5, 10.0),
                                };
                              });
  }

  SUBCASE("the floor is the tightest cut-derived one")
  {
    const AlphaBatchModeGuard guard {AlphaFloorBatchMode::batched};
    const AlphaBatchFixture fix {1};
    // v ∈ [0, 100]: floors are 300 - 200 = 100 and 120 - 100 = 20; the
    // column floor must be valid for every cut, i.e. the smallest (20).
    const std::vector<SparseRow> cuts {
        fix.cut(0, 2.0, 300.0),
        fix.cut(0, 1.0, 120.0),
    };
    std::ignore = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Optimality, cuts);
    const auto st = cell_state(fix);
    CHECK(st.alpha_bounds.front().first == doctest::Approx(20.0));
    CHECK(st.active_cuts == 2);
  }

  SUBCASE("large batch")
  {
    check_add_cut_rows_parity(
        1,
        [](const AlphaBatchFixture& fix)
        {
          std::vector<SparseRow> cuts;
          cuts.reserve(200);
          for (int i = 0; i < 200; ++i) {
            const auto x = static_cast<double>(i);
            cuts.push_back(fix.cut(
                0, ((i % 7) - 3) * 0.75, 50.0 + (13.0 * x) - (0.05 * x * x)));
          }
          return cuts;
        });
  }
}

TEST_CASE("add_cut_rows — degenerate batches")  // NOLINT
{
  SUBCASE("empty batch is a no-op")
  {
    check_add_cut_rows_parity(
        1, [](const AlphaBatchFixture&) { return std::vector<SparseRow> {}; });

    const AlphaBatchFixture fix {1};
    const auto before = cell_state(fix);
    const auto first = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Optimality, {});
    CHECK(first == RowIndex {unknown_index});
    check_same_state(before, cell_state(fix));
  }

  SUBCASE("single cut equals add_cut_row")
  {
    const AlphaBatchFixture batch {1};
    const AlphaBatchFixture single {1};
    const std::vector<SparseRow> cuts {batch.cut(0, 2.0, 300.0)};
    const auto r_batch = add_cut_rows(
        *batch.plp, batch.scene, batch.last_phase, CutType::Optimality, cuts);
    const auto r_single = add_cut_row(*single.plp,
                                      single.scene,
                                      single.last_phase,
                                      CutType::Optimality,
                                      single.cut(0, 2.0, 300.0));
    CHECK(r_batch == r_single);
    check_same_state(cell_state(batch), cell_state(single));
  }

  SUBCASE("no cut references α: the bootstrap pin stays")
  {
    const auto make = [](const AlphaBatchFixture& fix)
    {
      return std::vector<SparseRow> {
          fix.state_only_cut(1.0, 5.0),
          fix.state_only_cut(1.0, 7.0),
      };
    };
    check_add_cut_rows_parity(1, make);

    const AlphaBatchModeGuard guard {AlphaFloorBatchMode::batched};
    const AlphaBatchFixture fix {1};
    const auto pinned = cell_state(fix).alpha_bounds;
    std::ignore = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Optimality, make(fix));
    CHECK(cell_state(fix).alpha_bounds == pinned);
  }

  SUBCASE("feasibility cuts never release α")
  {
    const auto make = [](const AlphaBatchFixture& fix)
    {
      return std::vector<SparseRow> {
          fix.cut(0, 2.0, 300.0),
          fix.cut(0, 1.0, 120.0),
      };
    };
    check_add_cut_rows_parity(1, make, CutType::Feasibility);

    const AlphaBatchModeGuard guard {AlphaFloorBatchMode::batched};
    const AlphaBatchFixture fix {1};
    const auto pinned = cell_state(fix).alpha_bounds;
    std::ignore = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Feasibility, make(fix));
    CHECK(cell_state(fix).alpha_bounds == pinned);
    CHECK(cell_state(fix).active_cuts == 2);
  }

  SUBCASE("mixed batch: α cuts and state-only rows")
  {
    check_add_cut_rows_parity(1,
                              [](const AlphaBatchFixture& fix)
                              {
                                return std::vector<SparseRow> {
                                    fix.state_only_cut(1.0, 5.0),
                                    fix.cut(0, 2.0, 300.0),
                                    fix.state_only_cut(-1.0, -90.0),
                                    fix.cut(0, 1.0, 120.0),
                                };
                              });
  }
}

TEST_CASE("add_cut_rows — batched equals per-cut, several φ columns")  // NOLINT
{
  SUBCASE("each cut on its own φ_j")
  {
    check_add_cut_rows_parity(3,
                              [](const AlphaBatchFixture& fix)
                              {
                                return std::vector<SparseRow> {
                                    fix.cut(0, 2.0, 300.0),
                                    fix.cut(1, -1.0, 80.0),
                                    fix.cut(2, 0.5, 60.0),
                                    fix.cut(0, 1.0, 150.0),
                                    fix.cut(1, 3.0, 400.0),
                                };
                              });
  }

  SUBCASE("only a subset of the φ_j is referenced")
  {
    check_add_cut_rows_parity(3,
                              [](const AlphaBatchFixture& fix)
                              {
                                return std::vector<SparseRow> {
                                    fix.cut(1, 2.0, 300.0),
                                    fix.cut(1, 1.0, 150.0),
                                };
                              });
  }

  SUBCASE("a row with two φ columns keeps the per-cut sequence")
  {
    // One φ's floor reads the other's bounds here, so repeating the
    // re-floor is not a no-op: the batch path must detect the layout and
    // run exactly the legacy sequence.
    check_add_cut_rows_parity(3,
                              [](const AlphaBatchFixture& fix)
                              {
                                auto two = fix.cut(0, 2.0, 300.0);
                                two.cmap.emplace(fix.alpha_cols.at(1), 1.0);
                                return std::vector<SparseRow> {
                                    fix.cut(1, 1.0, 150.0),
                                    two,
                                    fix.cut(0, 1.0, 90.0),
                                    fix.cut(2, -2.0, 10.0),
                                    fix.cut(1, 0.25, 30.0),
                                };
                              });
  }
}

TEST_CASE("bound_alpha_for_cuts — rows recorded in bulk first")  // NOLINT
{
  // The `share_cuts_for_phase` / cut-file loader sequence: `add_rows`,
  // `record_cut_row` per cut, then the α release for the batch.
  const auto run = [](AlphaFloorBatchMode mode, std::size_t n_alpha)
  {
    const AlphaBatchModeGuard guard {mode};
    const AlphaBatchFixture fix {n_alpha};
    std::vector<SparseRow> cuts;
    cuts.reserve(24);
    for (int i = 0; i < 24; ++i) {
      cuts.push_back(fix.cut(static_cast<std::size_t>(i) % n_alpha,
                             ((i % 5) - 2) * 1.5,
                             40.0 + (17.0 * i)));
    }
    auto& li = fix.li();
    li.add_rows(cuts, /*eps=*/0.0);
    for (const auto& cut : cuts) {
      li.record_cut_row(cut);
    }
    bound_alpha_for_cuts(*fix.plp, fix.scene, fix.last_phase, cuts);
    auto live = cell_state(fix);
    fix.cycle_backend();
    return std::pair {std::move(live), cell_state(fix)};
  };

  for (const std::size_t n_alpha : {std::size_t {1}, std::size_t {3}}) {
    CAPTURE(n_alpha);
    const auto [batched_live, batched_replay] =
        run(AlphaFloorBatchMode::batched, n_alpha);
    const auto [legacy_live, legacy_replay] =
        run(AlphaFloorBatchMode::per_cut, n_alpha);
    check_same_state(batched_live, legacy_live);
    check_same_state(batched_replay, legacy_replay);
    CHECK(batched_live.active_cuts == 24);
  }
}

TEST_CASE("bound_alpha_for_cuts — repeated batches accumulate")  // NOLINT
{
  // Two batches in a row: the second re-floor must see the first batch's
  // cuts too (the floor is derived from every active cut of the cell).
  const auto run = [](AlphaFloorBatchMode mode)
  {
    const AlphaBatchModeGuard guard {mode};
    const AlphaBatchFixture fix {1};
    const std::vector<SparseRow> first {
        fix.cut(0, 2.0, 300.0),
        fix.cut(0, 1.0, 180.0),
    };
    const std::vector<SparseRow> second {
        fix.cut(0, 1.0, 120.0),
        fix.cut(0, 3.0, 500.0),
    };
    std::ignore = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Optimality, first);
    const auto after_first = cell_state(fix);
    std::ignore = add_cut_rows(
        *fix.plp, fix.scene, fix.last_phase, CutType::Optimality, second);
    return std::pair {after_first, cell_state(fix)};
  };
  const auto [b1, b2] = run(AlphaFloorBatchMode::batched);
  const auto [l1, l2] = run(AlphaFloorBatchMode::per_cut);
  check_same_state(b1, l1);
  check_same_state(b2, l2);
  // v ∈ [0, 100]: first batch floors {100, 80} → 80; adding {20, 200} → 20.
  CHECK(b1.alpha_bounds.front().first == doctest::Approx(80.0));
  CHECK(b2.alpha_bounds.front().first == doctest::Approx(20.0));
  CHECK(b2.active_cuts == 4);
}
