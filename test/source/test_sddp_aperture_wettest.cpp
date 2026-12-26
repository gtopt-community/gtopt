// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_wettest.cpp
 * @brief     `aperture_failure_value = wettest`: a proven-infeasible
 *            backward aperture transfers its probability to the next
 *            wetter feasible aperture of its cell (the default since 1.4)
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Owner rule (2026-12-12, replaces the 2026-12-10 fill): a proven-
 * infeasible aperture k TRANSFERS its whole probability p_k to the
 * nearest feasible aperture on the WET side of the ordered wetness list
 * — the feasible aperture with the greatest rank strictly smaller than
 * k's in the wettest → driest `Phase.apertures` list — by adding p_k to
 * that cut's weight in the cell's expected optimality cut: no new row,
 * no renormalisation, the cell keeps its full mass (several failures may
 * collapse on one target, accumulating there).
 *
 * Valid under-estimator: the cost-to-go is non-increasing in the
 * inflow, so for t wetter than k c_t(x) ≤ Q_t(x) ≤ Q_k(x) wherever Q_k
 * is finite — the transferred expectation stays below the true cell
 * cost-to-go at every state.  Improvement over the 1.4.0 wet fill: that
 * one valued EVERY failure with the cut of the WETTEST feasible
 * aperture; the nearest wetter feasible aperture carries a higher
 * (tighter) valid cut, so the cell's lower bound is at least as good.
 *
 * Coverage:
 *  (a) `next_wetter_feasible_aperture_target`: next immediate feasible,
 *      skipping wetter failed positions, arrival order does not decide,
 *      no target when the failure is the wettest, several failures one
 *      target.
 *  (a2) wetness rank stays the Phase.apertures position, never the
 *      solve order.
 *  (b) fill + aggregation: the failed mass joins the target's weight,
 *      the cell cut keeps every row's count (no extra row), two
 *      failures on one target keep all the mass there.
 *  (c) a memo-hit duplicate uid transfers once (no double accumulation).
 *  (c2) a non-proven failure (timed out) never transfers.
 *  (d) no feasible aperture wetter than the failure → the handler gets
 *      no target (stale / drop_weighting fallback, as today).
 *  (e) option names (wettest / cheapest), default, the old values.
 *  (f) small SDDP solves: the flood aperture transfers / falls back by
 *      its wetness rank; LB ≤ UB at convergence under the default.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sparse_row.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace sddp_wettest_fill_test
{
namespace
{

constexpr ColIndex wtf_alpha {0};
constexpr ColIndex wtf_x {1};

/// Per-aperture Benders cut  α − g·x ≥ rhs  (α coefficient 1).
[[nodiscard]] SparseRow wtf_cut(double g, double rhs)
{
  SparseRow row;
  row[wtf_alpha] = 1.0;
  row[wtf_x] = -g;
  row.lowb = rhs;
  row.uppb = LinearProblem::DblMax;
  return row;
}

[[nodiscard]] double wtf_coeff(const SparseRow& row, ColIndex col)
{
  const auto it = row.cmap.find(col);
  return it == row.cmap.end() ? 0.0 : it->second;
}

/// The cell cut the aggregation builds when every failure transferred:
/// `probability_preserving_aperture_cut` with no failed mass left.
[[nodiscard]] SparseRow wtf_cell_cut(std::vector<SparseRow> cuts,
                                     std::vector<double> weights)
{
  return probability_preserving_aperture_cut(std::move(cuts),
                                             std::move(weights),
                                             /*failed_weight=*/0.0,
                                             /*floor=*/0.0,
                                             wtf_alpha);
}

/// A proven-infeasible failure of @p uid at @p weight.
[[nodiscard]] ApertureCutResult wtf_failure(ApertureUid uid, double weight)
{
  return ApertureCutResult {
      .ap_uid = uid,
      .weight = weight,
      .failure_kind = "infeasible",
  };
}

/// Mirrors the collector's `handle_failed_aperture` transfer branch:
/// record every call, and move the mass (once per distinct uid) onto
/// the target cut's weight — `weights` parallels the cell's cuts.
struct MockCell
{
  std::vector<double> weights {};
  double total_weight {0.0};
  int n_valued_wettest {0};
  std::vector<ApertureUid> transferred_uids {};
  std::vector<std::pair<ApertureUid, std::optional<std::size_t>>> calls {};

  void handle(ApertureCutResult& result, std::optional<std::size_t> target)
  {
    calls.emplace_back(result.ap_uid, target);
    if (target.has_value()
        && !std::ranges::contains(transferred_uids, result.ap_uid))
    {
      transferred_uids.push_back(result.ap_uid);
      weights[*target] += result.weight;
      total_weight += result.weight;
      ++n_valued_wettest;
    }
  }
};

/// Run `sddp_aperture_fill_wettest` against a MockCell; returns it.
[[nodiscard]] MockCell wtf_fill(std::vector<ApertureCutResult> deferred,
                                std::span<const Uid> wetness,
                                std::span<const std::size_t> feasible_positions,
                                std::span<const SddpApertureFeasible> feasible,
                                std::size_t n_cuts)
{
  MockCell cell {.weights = std::vector<double>(n_cuts, 0.0)};
  const auto handler =
      [&cell](ApertureCutResult& result, std::optional<std::size_t> target)
  { cell.handle(result, target); };
  sddp_aperture_fill_wettest(deferred,
                             wetness,
                             {},
                             feasible_positions,
                             feasible,
                             IterationIndex {1},
                             make_uid<Scene>(1),
                             make_uid<Phase>(1),
                             handler);
  return cell;
}

}  // namespace
}  // namespace sddp_wettest_fill_test

// ─── (a) next_wetter_feasible_aperture_target ──────────────────────────────

TEST_CASE(  // NOLINT
    "wettest transfer - the next wetter feasible position in wetness "
    "order is the target")
{
  // Feasible at ranks 0 and 1 (as collected, in chunk-arrival order).
  const std::array<std::size_t, 2> positions {0, 1};
  // The failure at rank 2 transfers UP to rank 1 (the nearest wetter
  // feasible one).
  CHECK(next_wetter_feasible_aperture_target(positions, 2).value_or(99) == 1);
  CHECK(next_wetter_feasible_aperture_target(positions, 1).value_or(99) == 0);
  // Same rank is not "wetter" (a duplicate of the target itself), and
  // nothing is wetter than the wettest feasible rank.
  CHECK_FALSE(next_wetter_feasible_aperture_target(positions, 0).has_value());
  // A failure between two feasible ones takes the next wetter feasible
  // one.
  const std::array<std::size_t, 2> sparse {1, 4};
  CHECK(next_wetter_feasible_aperture_target(sparse, 5).value_or(99) == 1);
  CHECK(next_wetter_feasible_aperture_target(sparse, 4).value_or(99) == 0);
  CHECK(next_wetter_feasible_aperture_target(sparse, 2).value_or(99) == 0);
}

TEST_CASE(  // NOLINT
    "wettest transfer - skips wetter failed positions to the first "
    "feasible one above the failure")
{
  // Wetness ranks 1 and 4 solved; 2 and 3 failed too.
  const std::array<std::size_t, 2> positions {1, 4};
  CHECK(next_wetter_feasible_aperture_target(positions, 5).value_or(99) == 1);
  CHECK(next_wetter_feasible_aperture_target(positions, 4).value_or(99) == 0);
  CHECK(next_wetter_feasible_aperture_target(positions, 3).value_or(99) == 0);
  CHECK(next_wetter_feasible_aperture_target(positions, 2).value_or(99) == 0);
  // The failure IS the wettest feasible rank: nothing wetter to take it.
  CHECK_FALSE(next_wetter_feasible_aperture_target(positions, 1).has_value());
  CHECK_FALSE(next_wetter_feasible_aperture_target(positions, 0).has_value());
  // No feasible aperture at all.
  CHECK_FALSE(
      next_wetter_feasible_aperture_target(std::span<const std::size_t> {}, 5)
          .has_value());
}

TEST_CASE(  // NOLINT
    "wettest transfer - arrival order does not decide, the wetness rank "
    "does")
{
  // Feasible results arrived as ranks 4, 1, 2 (chunk-future order).
  const std::array<std::size_t, 3> positions {4, 1, 2};
  // Rank 5 fails: the target is rank 4 — the first element, the nearest
  // wetter feasible one.
  CHECK(next_wetter_feasible_aperture_target(positions, 5).value_or(99) == 0);
  // Rank 3 fails: rank 2 (the driest of the three arrivals), never the
  // wet rank 4 a full three positions away.
  CHECK(next_wetter_feasible_aperture_target(positions, 3).value_or(99) == 2);
  // Rank 2 fails: rank 1, the second arrival.
  CHECK(next_wetter_feasible_aperture_target(positions, 2).value_or(99) == 1);
  // Ranks 1 and 0 fail: nothing wetter.
  CHECK_FALSE(next_wetter_feasible_aperture_target(positions, 1).has_value());
  CHECK_FALSE(next_wetter_feasible_aperture_target(positions, 0).has_value());
}

TEST_CASE(  // NOLINT
    "wettest transfer - several failures collapse on one target")
{
  // Only rank 1 solved; 2, 3 and 5 all transfer onto it.
  const std::array<std::size_t, 1> positions {1};
  CHECK(next_wetter_feasible_aperture_target(positions, 2).value_or(99) == 0);
  CHECK(next_wetter_feasible_aperture_target(positions, 3).value_or(99) == 0);
  CHECK(next_wetter_feasible_aperture_target(positions, 5).value_or(99) == 0);
}

// ─── (a2) wetness rank: the phase list, never the solve order ──────────────

TEST_CASE(  // NOLINT
    "wettest transfer - wetness rank is the Phase.apertures position")
{
  const std::array<Uid, 5> wetness {
      Uid {4},
      Uid {1},
      Uid {5},
      Uid {2},
      Uid {3},
  };
  const std::array<Aperture, 3> defs {
      Aperture {.uid = Uid {7}},
      Aperture {.uid = Uid {8}},
      Aperture {.uid = Uid {9}},
  };
  CHECK(aperture_wetness_position(wetness, defs, Uid {4}) == 0);
  CHECK(aperture_wetness_position(wetness, defs, Uid {5}) == 2);
  CHECK(aperture_wetness_position(wetness, defs, Uid {3}) == 4);
  // Absent from the list: ranks driest (never a target's source list
  // position ambiguity).
  CHECK(aperture_wetness_position(wetness, defs, Uid {8}) == wetness.size());
  // Empty list ("every definition"): the definitions' order.
  CHECK(aperture_wetness_position({}, defs, Uid {7}) == 0);
  CHECK(aperture_wetness_position({}, defs, Uid {9}) == 2);
  CHECK(aperture_wetness_position({}, defs, Uid {4}) == defs.size());
}

TEST_CASE(  // NOLINT
    "wettest transfer - a failure between feasible apertures takes the "
    "next wetter one, whatever the solve order")
{
  // Wettest → driest: 4, 1, 5, 2, 3.  Aperture 5 failed, 4 and 2 solved
  // (1 and 3 failed too).  The cell is solved in REVERSE order (the
  // `aperture_solve_order` default): the feasible results arrive as
  // 2 (rank 3), 4 (rank 0).  The target of 5 (rank 2) is rank 0 = 4 —
  // the next feasible on the wet side, never 2 (rank 3, drier: c_2 ≰
  // Q_5 does not follow).
  const std::array<Uid, 5> wetness {
      Uid {4},
      Uid {1},
      Uid {5},
      Uid {2},
      Uid {3},
  };
  const std::array<Uid, 2> feasible_in_solve_order {Uid {2}, Uid {4}};
  std::vector<std::size_t> ranks;
  ranks.reserve(feasible_in_solve_order.size());
  for (const auto uid : feasible_in_solve_order) {
    ranks.push_back(aperture_wetness_position(wetness, {}, uid));
  }
  const auto target = next_wetter_feasible_aperture_target(
      ranks, aperture_wetness_position(wetness, {}, Uid {5}));
  REQUIRE(target.has_value());
  CHECK((target && feasible_in_solve_order.at(*target) == Uid {4}));
  // The driest failure 3 (rank 4) takes the next wetter feasible rank 3
  // = 2; the wettest itself (rank 0) has no wetter target.
  CHECK(next_wetter_feasible_aperture_target(
            ranks, aperture_wetness_position(wetness, {}, Uid {3}))
            .value_or(99)
        == 0);
  CHECK_FALSE(next_wetter_feasible_aperture_target(
                  ranks, aperture_wetness_position(wetness, {}, Uid {4}))
                  .has_value());

  // Read in SOLVE order (the pre-fix bug) the ranks are inverted: the
  // reversed list makes 3 the "wettest" and 4 the "driest", so 5 would
  // be transferred from 2 — a DRIER aperture, invalid.
  std::array<Uid, 5> solve_order = wetness;
  std::ranges::reverse(solve_order);
  std::vector<std::size_t> wrong;
  wrong.reserve(feasible_in_solve_order.size());
  for (const auto uid : feasible_in_solve_order) {
    wrong.push_back(aperture_wetness_position(solve_order, {}, uid));
  }
  const auto wrong_target = next_wetter_feasible_aperture_target(
      wrong, aperture_wetness_position(solve_order, {}, Uid {5}));
  CHECK(feasible_in_solve_order.at(wrong_target.value_or(1)) == Uid {2});
}

// ─── (b) fill: mass moves onto the target's weight ─────────────────────────

TEST_CASE(  // NOLINT
    "wettest transfer - the fill moves each failure's mass onto its "
    "target cut's weight")
{
  namespace t = sddp_wettest_fill_test;
  // Wetness: 4 (rank 0), 1 (rank 1), 5 (rank 2, failed), 2 (rank 3),
  // 3 (rank 4).  Feasible results arrived as 2 (rank 3), 4 (rank 0).
  const std::array<Uid, 5> wetness {
      Uid {4}, Uid {1}, Uid {5}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {3, 0};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 7, .uid = make_uid<Scenario>(Uid {2})},
      {.cut_index = 9, .uid = make_uid<Scenario>(Uid {4})},
  };
  auto cell = t::wtf_fill({t::wtf_failure(make_uid<Scenario>(Uid {5}), 0.2)},
                          wetness,
                          positions,
                          feasible,
                          /*n_cuts=*/10);
  // One call, target = rank 0 = cut_index 9; the drier feasible cut
  // (index 7) is untouched.
  REQUIRE(cell.calls.size() == 1);
  CHECK(cell.calls.front().first == make_uid<Scenario>(Uid {5}));
  CHECK(cell.calls.front().second == std::optional<std::size_t> {9});
  CHECK(cell.weights.at(9) == doctest::Approx(0.2));
  CHECK(cell.weights.at(7) == doctest::Approx(0.0));
  CHECK(cell.total_weight == doctest::Approx(0.2));
  CHECK(cell.n_valued_wettest == 1);
}

TEST_CASE(  // NOLINT
    "wettest transfer - failures collapsing on one target accumulate "
    "there")
{
  namespace t = sddp_wettest_fill_test;
  // Wetness: 4 (rank 0, feasible), 1 (rank 1, failed), 5 (rank 2,
  // failed), 2 (rank 3, failed), 3 (rank 4, feasible).  All three
  // failures take rank 0 — the only feasible aperture wetter than them.
  const std::array<Uid, 5> wetness {
      Uid {4}, Uid {1}, Uid {5}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {4, 0};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 3, .uid = make_uid<Scenario>(Uid {3})},
      {.cut_index = 5, .uid = make_uid<Scenario>(Uid {4})},
  };
  auto cell = t::wtf_fill({t::wtf_failure(make_uid<Scenario>(Uid {1}), 0.3),
                           t::wtf_failure(make_uid<Scenario>(Uid {5}), 0.2),
                           t::wtf_failure(make_uid<Scenario>(Uid {2}), 0.1)},
                          wetness,
                          positions,
                          feasible,
                          /*n_cuts=*/6);
  REQUIRE(cell.calls.size() == 3);
  for (const auto& [uid, target] : cell.calls) {
    CAPTURE(uid);
    CHECK(target == std::optional<std::size_t> {5});
  }
  CHECK(cell.weights.at(5) == doctest::Approx(0.6));
  CHECK(cell.weights.at(3) == doctest::Approx(0.0));
  CHECK(cell.total_weight == doctest::Approx(0.6));
  CHECK(cell.n_valued_wettest == 3);
}

TEST_CASE(  // NOLINT
    "wettest transfer - cell cut: the failed mass joins the target's "
    "weight, no extra row")
{
  namespace t = sddp_wettest_fill_test;
  // Ranks 0 (wet) and 1 (mid) feasible, rank 2 (dry) infeasible.  The
  // dry failure transfers UP onto the mid aperture (nearest feasible
  // wetter one): the cell cut is p_w·c_w + (p_m + p_d)·c_m — two rows,
  // the original probabilities, no renormalisation.
  constexpr double p_w = 0.5;
  constexpr double p_m = 0.3;
  constexpr double p_d = 0.2;  // failed, transfers
  const auto c_w = t::wtf_cut(/*g=*/-1.0, /*rhs=*/10.0);
  const auto c_m = t::wtf_cut(/*g=*/-2.0, /*rhs=*/16.0);

  const std::array<std::size_t, 2> feasible_positions {0, 1};
  const auto target =
      next_wetter_feasible_aperture_target(feasible_positions,
                                           /*failed_position=*/2);
  REQUIRE(target.has_value());
  CHECK(target.value_or(0)
        == 1);  // the mid aperture: the nearest WETTER feasible one

  const auto cell = t::wtf_cell_cut({c_w, c_m}, {p_w, p_m + p_d});

  // Expected: Σ pₖ cₖ with the ORIGINAL probabilities (Σ p = 1).
  const double exp_g = (p_w * -1.0) + ((p_m + p_d) * -2.0);
  const double exp_rhs = (p_w * 10.0) + ((p_m + p_d) * 16.0);
  CHECK(t::wtf_coeff(cell, t::wtf_alpha) == doctest::Approx(1.0));
  CHECK(t::wtf_coeff(cell, t::wtf_x) == doctest::Approx(-exp_g));
  CHECK(cell.lowb == doctest::Approx(exp_rhs));

  // Not the renormalised-over-feasible cut: rhs 12.25.
  const double renorm_rhs = ((p_w * 10.0) + (p_m * 16.0)) / (p_w + p_m);
  CHECK(cell.lowb != doctest::Approx(renorm_rhs));
  // Not the 1.4.0 global wet fill (the failed mass on the WETTEST cut
  // c_w): rhs 11.8.
  const double old_fill_rhs = (p_w * 10.0) + (p_m * 16.0) + (p_d * 10.0);
  CHECK(cell.lowb != doctest::Approx(old_fill_rhs));

  // The nearer-wetter target pays over the 1.4.0 global fill: with the
  // failure at rank 2 and feasible ranks 0 and 1, the transfer lands on
  // rank 1 (c_m), while the global fill used rank 0 (c_w) — a LOWER
  // cut.  (c_m ≥ c_w on the sample states: 16 − 2x ≥ 10 − x for x ≤ 6.)
  for (const double x : {0.0, 2.0, 5.0}) {
    CAPTURE(x);
    const double cw = 10.0 - x;  // α ≥ 10 − x
    const double cm = 16.0 - (2.0 * x);
    const double cell_val = cell.lowb - (t::wtf_coeff(cell, t::wtf_x) * x);
    CHECK(cell_val == doctest::Approx((p_w * cw) + ((p_m + p_d) * cm)));
    CHECK(cell_val > (p_w * cw) + (p_m * cm) + (p_d * cw));  // > the 1.4.0 fill
  }
}

TEST_CASE(  // NOLINT
    "wettest transfer - two failures on one target keep all the mass "
    "there")
{
  namespace t = sddp_wettest_fill_test;
  // Only the wettest aperture (rank 0) solved; the other two failed and
  // both transfer onto it: the cell cut is the full mass on c_w.
  constexpr double p_w = 0.5;
  constexpr double p_1 = 0.3;
  constexpr double p_2 = 0.2;
  const auto c_w = t::wtf_cut(/*g=*/-1.0, /*rhs=*/10.0);

  const std::array<std::size_t, 1> feasible_positions {0};
  CHECK(next_wetter_feasible_aperture_target(feasible_positions, 1).value_or(99)
        == 0);
  CHECK(next_wetter_feasible_aperture_target(feasible_positions, 2).value_or(99)
        == 0);
  // The wettest itself has no wetter target.
  CHECK_FALSE(
      next_wetter_feasible_aperture_target(feasible_positions, 0).has_value());

  const auto cell = t::wtf_cell_cut({c_w}, {p_w + p_1 + p_2});
  CHECK(t::wtf_coeff(cell, t::wtf_alpha) == doctest::Approx(1.0));
  CHECK(t::wtf_coeff(cell, t::wtf_x) == doctest::Approx(1.0));
  CHECK(cell.lowb == doctest::Approx(10.0));
}

// ─── (c) a memo-hit duplicate uid transfers once ───────────────────────────

TEST_CASE(  // NOLINT
    "wettest transfer - a memo-hit duplicate uid never transfers twice")
{
  namespace t = sddp_wettest_fill_test;
  // Wetness: 4 (rank 0), 1 (rank 1), 5 (rank 2, failed twice by memo),
  // 2 (rank 3), 3 (rank 4).  The duplicate copies the original's result
  // (same uid, own weight): the fill must value the uid ONCE.
  const std::array<Uid, 5> wetness {
      Uid {4}, Uid {1}, Uid {5}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {3, 0};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 7, .uid = make_uid<Scenario>(Uid {2})},
      {.cut_index = 9, .uid = make_uid<Scenario>(Uid {4})},
  };
  const auto dup = t::wtf_failure(make_uid<Scenario>(Uid {5}), 0.2);
  auto cell =
      t::wtf_fill({t::wtf_failure(make_uid<Scenario>(Uid {5}), 0.2), dup},
                  wetness,
                  positions,
                  feasible,
                  /*n_cuts=*/10);
  // The duplicate never reaches the handler: one call, and the target
  // weight moved by 0.2 exactly once (not 0.4).
  REQUIRE(cell.calls.size() == 1);
  CHECK(cell.calls.front().second == std::optional<std::size_t> {9});
  CHECK(cell.weights.at(9) == doctest::Approx(0.2));
  CHECK(cell.n_valued_wettest == 1);
}

// ─── (c2) a non-proven failure never transfers ─────────────────────────────

TEST_CASE(  // NOLINT
    "wettest transfer - a timed-out failure gets no target")
{
  namespace t = sddp_wettest_fill_test;
  const std::array<Uid, 5> wetness {
      Uid {4}, Uid {1}, Uid {5}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {3, 0};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 7, .uid = make_uid<Scenario>(Uid {2})},
      {.cut_index = 9, .uid = make_uid<Scenario>(Uid {4})},
  };
  ApertureCutResult timed_out {
      .ap_uid = make_uid<Scenario>(Uid {5}),
      .weight = 0.2,
      .failure_kind = "timed_out",
  };
  auto cell =
      t::wtf_fill({timed_out}, wetness, positions, feasible, /*n_cuts=*/10);
  REQUIRE(cell.calls.size() == 1);
  CHECK(cell.calls.front().second == std::nullopt);
  CHECK(cell.n_valued_wettest == 0);
  CHECK(cell.total_weight == doctest::Approx(0.0));
}

// ─── (d) the wettest failure has no target: today's fallback ───────────────

TEST_CASE(  // NOLINT
    "wettest transfer - no feasible aperture wetter than the failure: "
    "no target")
{
  namespace t = sddp_wettest_fill_test;
  // Feasible: 1 (rank 1), 2 (rank 3); the failure 4 sits at rank 0, the
  // wettest position: nothing wetter to take it → the handler receives
  // no target (stale, then drop_weighting, as today).
  const std::array<Uid, 5> wetness {
      Uid {4}, Uid {1}, Uid {5}, Uid {2}, Uid {3}};
  const std::vector<std::size_t> positions {1, 3};
  const std::vector<SddpApertureFeasible> feasible {
      {.cut_index = 7, .uid = make_uid<Scenario>(Uid {1})},
      {.cut_index = 9, .uid = make_uid<Scenario>(Uid {2})},
  };
  auto cell = t::wtf_fill({t::wtf_failure(make_uid<Scenario>(Uid {4}), 0.2)},
                          wetness,
                          positions,
                          feasible,
                          /*n_cuts=*/10);
  REQUIRE(cell.calls.size() == 1);
  CHECK(cell.calls.front().second == std::nullopt);
  CHECK(cell.n_valued_wettest == 0);
  CHECK(cell.total_weight == doctest::Approx(0.0));
  // No feasible aperture at all: same, whatever the failure's rank.
  auto cell_none =
      t::wtf_fill({t::wtf_failure(make_uid<Scenario>(Uid {5}), 0.2)},
                  wetness,
                  std::vector<std::size_t> {},
                  std::vector<SddpApertureFeasible> {},
                  /*n_cuts=*/10);
  REQUIRE(cell_none.calls.size() == 1);
  CHECK(cell_none.calls.front().second == std::nullopt);
}

// ─── (e) option plumbing ───────────────────────────────────────────────────

TEST_CASE("ApertureFailureValue - wettest / cheapest, default")  // NOLINT
{
  CHECK(enum_name(ApertureFailureValue::wettest) == "wettest");
  CHECK(enum_from_name<ApertureFailureValue>("wettest")
        == ApertureFailureValue::wettest);
  CHECK(enum_from_name<ApertureFailureValue>("cheapest")
        == ApertureFailureValue::wettest);
  // The old values are unchanged.
  CHECK(enum_from_name<ApertureFailureValue>("drop_weighting")
        == ApertureFailureValue::drop_weighting);
  CHECK(enum_from_name<ApertureFailureValue>("elastic")
        == ApertureFailureValue::elastic);
  CHECK(enum_from_name<ApertureFailureValue>("stale")
        == ApertureFailureValue::stale);
  CHECK(enum_name(ApertureFailureValue::drop_weighting) == "drop_weighting");
  CHECK(static_cast<int>(ApertureFailureValue::drop_weighting) == 0);
  CHECK(static_cast<int>(ApertureFailureValue::elastic) == 1);
  CHECK(static_cast<int>(ApertureFailureValue::stale) == 2);
  CHECK_FALSE(
      enum_from_name<ApertureFailureValue>("wettest_first").has_value());

  // The default is the one entry of the defaults file.
  CHECK(default_aperture_failure_value == ApertureFailureValue::wettest);
  const SDDPOptions runtime {};
  CHECK(runtime.aperture_failure_value == ApertureFailureValue::wettest);

  SUBCASE("JSON: alias parses, canonical name written")
  {
    const auto opts = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_failure_value": "cheapest"})"});
    CHECK(opts.aperture_failure_value.value_or(
              ApertureFailureValue::drop_weighting)
          == ApertureFailureValue::wettest);
    CHECK(daw::json::to_json(opts).contains(
        R"("aperture_failure_value":"wettest")"));
    for (const auto* name : {"drop_weighting", "elastic", "stale"}) {
      CAPTURE(name);
      const auto json =
          std::string {R"({"aperture_failure_value": ")"} + name + "\"}";
      const auto old = daw::json::from_json<SddpOptions>(json);
      CHECK(old.aperture_failure_value.value_or(ApertureFailureValue::wettest)
            == enum_from_name<ApertureFailureValue>(name).value_or(
                ApertureFailureValue::wettest));
    }
  }
  SUBCASE("PlanningOptionsLP accessor")
  {
    {
      const PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
      CHECK(plp.options().sddp_aperture_failure_value()
            == ApertureFailureValue::wettest);
    }
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_failure_value =
        ApertureFailureValue::drop_weighting;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_failure_value()
          == ApertureFailureValue::drop_weighting);
  }
}

// ─── SDDP runs on the hard-efin 4-aperture fixture ─────────────────────────

namespace sddp_wettest_fill_test
{
namespace
{

struct WtfRun
{
  std::vector<SDDPIterationResult> results;
  ApertureSummary summary {};
};

/// Aperture 5, sourced from a scenario whose inflow (1000 per phase) no
/// reservoir can absorb (no spillway, generation capped by the demand):
/// infeasible for EVERY incoming state, no feasibility cut can be built.
/// @p position is its index in the per-phase wettest → driest list
/// (0 = the head, the WETTEST position, as its inflow is; past the end =
/// the tail).
void wtf_add_flood_aperture(Planning& planning, std::size_t position)
{
  constexpr int num_phases = 10;
  planning.simulation.scenario_array.push_back(Scenario {
      .uid = Uid {5},
      .probability_factor = 0.2,
  });
  using Vec3D = std::vector<std::vector<std::vector<double>>>;
  for (auto& flow : planning.system.flow_array) {
    if (!flow.discharge.has_value()) {
      continue;
    }
    auto* vec3d = std::get_if<Vec3D>(&*flow.discharge);
    if (vec3d == nullptr) {
      continue;
    }
    vec3d->emplace_back(num_phases, std::vector<double> {1000.0});
  }
  planning.simulation.aperture_array.push_back(Aperture {
      .uid = Uid {5},
      .source_scenario = Uid {5},
      .probability_factor = 0.2,
  });
  for (auto& phase : planning.simulation.phase_array) {
    const auto at = std::min(position, phase.apertures.size());
    phase.apertures.insert(
        phase.apertures.begin() + static_cast<std::ptrdiff_t>(at), Uid {5});
  }
}

enum class WtfFlood : std::uint8_t
{
  none,
  last,
  first,
  /// Between the wet pair (4, 1) and the dry pair (2, 3).
  middle,
};

[[nodiscard]] constexpr std::size_t wtf_flood_position(WtfFlood flood) noexcept
{
  switch (flood) {
    case WtfFlood::first:
      return 0;
    case WtfFlood::middle:
      return 2;
    case WtfFlood::none:
    case WtfFlood::last:
      break;
  }
  return std::numeric_limits<std::size_t>::max();
}

/// Default `aperture_failure_value` (wettest) unless @p value is given,
/// default `aperture_solve_order` (reverse: driest solved first) unless
/// @p order is given.  Per-phase apertures sorted wettest → driest:
/// 4 (wet), 1, 2, 3 (dry); the flood aperture 5 lands at @p flood.
[[nodiscard]] auto wtf_run(const std::string& solver,
                           WtfFlood flood,
                           int max_iterations,
                           std::optional<ApertureFailureValue> value = {},
                           std::optional<ApertureSolveOrder> order = {})
    -> WtfRun
{
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {Uid {4}, Uid {1}, Uid {2}, Uid {3}};
  }
  if (flood != WtfFlood::none) {
    wtf_add_flood_aperture(planning, wtf_flood_position(flood));
  }
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = max_iterations;
  o.forward_crossover_with_simulation = true;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.forward_param_profile = ForwardParamProfile::warm;
  if (value.has_value()) {
    o.aperture_failure_value = *value;
  }
  if (order.has_value()) {
    o.aperture_solve_order = *order;
  }
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return WtfRun {
      .results = std::move(*results),
      .summary = sddp.aperture_drop_tracker().summary(),
  };
}

/// Drops of @p uid in the summary's top list (0 when not listed).
[[nodiscard]] int wtf_drops(const WtfRun& r, Uid uid)
{
  const auto it =
      std::ranges::find(r.summary.top_apertures, uid, &ApertureDropCount::uid);
  return it == r.summary.top_apertures.end() ? 0 : it->drops;
}

void wtf_check_bounds(const WtfRun& r)
{
  for (const auto& it : r.results) {
    CHECK(std::isfinite(it.lower_bound));
    if (it.converged) {
      const double tol = (1e-6 * std::max(1.0, std::abs(it.upper_bound)));
      CHECK(it.lower_bound <= it.upper_bound + tol);
    }
  }
}

/// Number of per-cell log lines transferring @p failed to @p target.
[[nodiscard]] int wtf_transfer_lines(const gtopt::test::LogCapture& logs,
                                     std::string_view failed,
                                     std::string_view target)
{
  int n = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains("transferred to the next wetter feasible aperture")
        && m.contains(failed) && m.contains(target))
    {
      ++n;
    }
  }
  return n;
}

}  // namespace
}  // namespace sddp_wettest_fill_test

TEST_CASE(  // NOLINT
    "SDDPMethod - wettest transfer: a dry failure transfers to the next "
    "wetter feasible aperture, not dropped")
{
  namespace t = sddp_wettest_fill_test;
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  // The flood sits at the driest position; a4, a1, a2, a3 are all
  // wetter, so a5 always has a transfer target (under the default
  // reverse solve order the next wetter feasible one is a3).
  const gtopt::test::LogCapture logs {1U << 18U};
  const auto r = t::wtf_run(solver, t::WtfFlood::last, /*max_iterations=*/3);
  MESSAGE("wettest(flood last): transferred=",
          r.summary.valued_wettest,
          " fcuts=",
          r.summary.fcuts,
          " fallbacks=",
          r.summary.fcut_fallbacks,
          " infeasible=",
          r.summary.infeasible);
  // The flood aperture (driest position, no feasibility cut possible)
  // transfers its probability to the next wetter feasible aperture
  // instead of being dropped.
  // Soft-window failures (fcuts still in progress) transfer; a hard
  // failure no fcut recovers takes the real-cost elastic cut instead
  // (owner rule), so valued_elastic may be > 0.
  CHECK(r.summary.valued_wettest > 0);
  CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a3") > 0);
  t::wtf_check_bounds(r);

  // Against drop_weighting the flood aperture is dropped: the transfer
  // strictly reduces the drops.
  const auto old = t::wtf_run(solver,
                              t::WtfFlood::last,
                              /*max_iterations=*/3,
                              ApertureFailureValue::drop_weighting);
  CHECK(old.summary.valued_wettest == 0);
  MESSAGE("a5 drops: wettest=",
          t::wtf_drops(r, Uid {5}),
          " drop_weighting=",
          t::wtf_drops(old, Uid {5}));
  CHECK(t::wtf_drops(old, Uid {5}) > 0);
  CHECK(t::wtf_drops(r, Uid {5}) < t::wtf_drops(old, Uid {5}));
}

TEST_CASE(  // NOLINT
    "SDDPMethod - wettest transfer: a failure between feasible apertures "
    "takes the next wetter one, under every aperture_solve_order")
{
  namespace t = sddp_wettest_fill_test;
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  // Wettest → driest: 4, 1, 5 (flood, never solves), 2, 3.  The target
  // of a5 (rank 2) is the greatest feasible rank below 2 — never a2 or
  // a3 (drier: c_dry ≰ Q_5, invalid).  `aperture_dedup`: scenarios 1
  // and 2 share one inflow schedule, so a1/a2 are IDENTICAL and solved
  // once — the representative (first in solve order) carries the
  // group's mass and rank.  Under `reverse` the representative is a2
  // (rank 3) and the only feasible rank below 2 is a4's (rank 0); under
  // `given`/`uid` the representative is a1 (rank 1), the next wetter
  // feasible aperture.
  for (const auto order : {ApertureSolveOrder::reverse,
                           ApertureSolveOrder::given,
                           ApertureSolveOrder::uid})
  {
    CAPTURE(enum_name(order));
    const gtopt::test::LogCapture logs {1U << 18U};
    const auto r = t::wtf_run(solver,
                              t::WtfFlood::middle,
                              /*max_iterations=*/3,
                              /*value=*/std::nullopt,
                              order);
    MESSAGE("wettest(flood middle, ",
            enum_name(order),
            "): transferred=",
            r.summary.valued_wettest,
            " fcuts=",
            r.summary.fcuts,
            " fallbacks=",
            r.summary.fcut_fallbacks);
    CHECK(r.summary.valued_wettest > 0);
    // Never a DRIER target: ranks 3 (a2) and 4 (a3) are below the
    // failure (rank 2) and can never carry it.
    CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a2") == 0);
    CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a3") == 0);
    if (order == ApertureSolveOrder::reverse) {
      CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a4") > 0);
    } else {
      CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a1") > 0);
    }
    t::wtf_check_bounds(r);
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - wettest transfer: the wettest failure has no wetter "
    "target → stale, then drop (logged)")
{
  namespace t = sddp_wettest_fill_test;
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const gtopt::test::LogCapture logs {1U << 18U};
  // The flood heads every list (wettest position): no feasible aperture
  // is wetter, the transfer has no target → stale (never seen) →
  // dropped, with the per-cell WARNING — exactly the pre-transfer
  // fallback.
  const auto r = t::wtf_run(solver, t::WtfFlood::first, /*max_iterations=*/3);
  // The flood heads every list (wettest position): no feasible aperture
  // is wetter, so a5's transfer has no target → stale (never seen) →
  // dropped, with the per-cell WARNING naming it.  (The fixture's hard
  // efin also makes the dry a3 fail in later phases; a3 transfers onto
  // the wetter a2, so the summary counts those transfers — a5 itself is
  // never transferred: no transfer line lists it.)
  CHECK(t::wtf_drops(r, Uid {5}) > 0);
  CHECK(t::wtf_transfer_lines(logs, "a5", "aperture a") == 0);
  CHECK(
      logs.contains("a5 failed with no feasible aperture wetter than "
                    "them"));
  CHECK(logs.contains("falling back to stale, then drop_weighting"));
  t::wtf_check_bounds(r);
}

TEST_CASE(  // NOLINT
    "SDDPMethod - wettest transfer: a timed-out aperture stays a dropped "
    "solver failure")
{
  // Only a PROVEN infeasibility transfers its mass.  A vanishing
  // aperture_timeout under the default (`wettest`) drops every timed-out
  // solve and counts it as a solver failure, exactly as under
  // `drop_weighting`.
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 1;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.aperture_timeout = 1e-9;
  o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  REQUIRE(o.aperture_failure_value == ApertureFailureValue::wettest);

  const gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto sum = sddp.aperture_drop_tracker().summary();
  CHECK(sum.solves > 0);
  CHECK(sum.valued_wettest == 0);
  CHECK(sum.valued_stale == 0);
  CHECK_FALSE(logs.contains("probability transferred"));
  if (logs.contains("timed out")) {
    CHECK(sum.failed > 0);
    // The drops sit on the TRAINING row: `results->back()` is the
    // simulation pass, which runs no backward apertures.
    CHECK(std::ranges::any_of(*results,
                              [](const SDDPIterationResult& it)
                              { return it.apertures_dropped > 0; }));
    CHECK_FALSE(results->back().converged);
  } else {
    // The backend finished each LP before checking its clock.
    CHECK(sum.failed == 0);
  }
}

// ─── (f) LB ≤ UB at convergence under the default ──────────────────────────

TEST_CASE(  // NOLINT
    "SDDPMethod - wettest transfer (default): LB <= UB at convergence")
{
  namespace t = sddp_wettest_fill_test;
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto r = t::wtf_run(solver, t::WtfFlood::none, /*max_iterations=*/20);
  const auto& last = r.results.back();
  MESSAGE("wettest default: iters=",
          r.results.size(),
          " transferred=",
          r.summary.valued_wettest,
          " fcuts=",
          r.summary.fcuts,
          " LB=",
          last.lower_bound,
          " UB=",
          last.upper_bound,
          " converged=",
          last.converged);
  t::wtf_check_bounds(r);
}

TEST_CASE(  // NOLINT
    "sddp_aperture_unrecoverable - real-cost elastic cut once no fcut can "
    "recover the aperture")
{
  // fcuts active, no fcut, proven infeasible, hard: unrecoverable
  // (repeat cap / unbuildable / null cut).
  CHECK(sddp_aperture_unrecoverable(true, false, true, true));
  // Soft window: a proven infeasibility not yet hard waits for its fcut
  // (wettest / drop rules still apply).
  CHECK_FALSE(sddp_aperture_unrecoverable(true, false, true, false));
  // Timed out / abandoned / non-optimal: no fcut can ever recover it.
  CHECK(sddp_aperture_unrecoverable(true, false, false, false));
  CHECK(sddp_aperture_unrecoverable(true, false, false, true));
  // A built fcut carries the infeasibility: never valued.
  CHECK_FALSE(sddp_aperture_unrecoverable(true, true, true, true));
  // Feasibility cuts off (aperture_infeasibility = drop): unchanged
  // aperture_failure_value rules.
  CHECK_FALSE(sddp_aperture_unrecoverable(false, false, true, true));
  CHECK_FALSE(sddp_aperture_unrecoverable(false, false, false, false));
}

TEST_CASE(  // NOLINT
    "SDDPMethod - a timed-out aperture under the default options is never "
    "a wettest transfer, valued elastic when its elastic solve succeeds")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 1;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.aperture_timeout = 1e-9;
  // Defaults: feasibility cuts on, aperture_failure_value = wettest.
  REQUIRE(o.aperture_failure_value == ApertureFailureValue::wettest);

  const gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto sum = sddp.aperture_drop_tracker().summary();
  CHECK_FALSE(logs.contains("probability transferred"));
  if (logs.contains("no feasibility cut can recover it")) {
    CHECK(sum.valued_elastic > 0);
  }
}
