/**
 * @file      kirchhoff_tie_cycle.hpp
 * @brief Cycles of zero-impedance ties: split rows 
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A zero-impedance tie (Kirchhoff `LineKvlKind::tie`, LinDistFlow
 * `LineLP::ldf_tie`; the one test is `acpf::is_lp_tie`, shared with the
 * AC check merge) keeps a free, costless flow column in both bus
 * balances: its KVL / drop row has no flow term.  A loop of such ties
 * (two parallel ties, a triangle, ...) therefore admits a free
 * circulating flow.  The LP is degenerate along it, and the solver's
 * vertex may report flows up to the ties' ratings in opposite
 * directions, with the objective and the duals unchanged.
 *
 * Under `model_options.tie_cycle_mode = split` (default), every
 * fundamental cycle `C` of the stage's tie subgraph (built with
 * `kirchhoff::cycle_basis::build_fundamental_cycles`) gets one row per
 * block
 *
 *     Σ_{e ∈ C} ε_e · (w_min / w_e) · f_e = 0
 *
 * with `w_e` the rating of tie `e` at the block (the bound of its
 * signed flow column) and `w_min` the smallest one of the cycle (row
 * normalisation).  The ties then carry the unique flows of a network
 * whose impedances are `∝ 1 / w_e`: parallel ties share any transfer in
 * proportion to their ratings (equal ratings → equal shares) and their
 * summed rating stays available.  The LinDistFlow reactive flows of the
 * ties get the same row.  Bus angles, balances and duals are unchanged.
 *
 * Only ties that circulate for free take part: a built, lossless (one
 * signed flow column), non-expansion, non-switchable tie whose flow
 * bounds are symmetric (`lowb = −uppb`) in every block.  Every cycle is
 * reported (`tie_cycle_mode = keep`: listed in one warning, no row).
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/line_lp.hpp>

namespace gtopt
{
class LinearProblem;
class ScenarioLP;
class StageLP;
class SystemContext;
}  // namespace gtopt

namespace gtopt::kirchhoff::tie_cycle
{

/// The tie cycles of one (scenario, stage) and the rows emitted.
struct TieCycleReport
{
  /// One entry per fundamental tie cycle: the names of its ties.
  std::vector<std::vector<std::string>> cycles {};
  /// Split rows added (P and Q rows, every block).
  std::size_t rows {0};
};

/// Find the cycles of zero-impedance ties at (@p scenario, @p stage)
/// and, under `tie_cycle_mode = split`, add their split rows.  Call it
/// after every `LineLP::add_to_lp` of the (scenario, stage).
///
/// @param switchable  per line (indexed like @p lines; empty = none):
///                    the line has a `LineCommitment` (left out).
[[nodiscard]] TieCycleReport add_split_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const Collection<BusLP>& buses,
    const Collection<LineLP>& lines,
    const std::vector<bool>& switchable);

/// One log line for @p report (`split`: info; `keep`: warning listing
/// the cycles, up to 10).  Silent when there is no tie cycle.
void log_report(const TieCycleReport& report, bool split, const StageLP& stage);

}  // namespace gtopt::kirchhoff::tie_cycle
