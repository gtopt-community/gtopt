/**
 * @file      kirchhoff_candidate.hpp
 * @brief     Disjunctive (big-M) DC voltage law of candidate lines
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A candidate line has no installed capacity and an expansion column
 * `C = capainst` (a new corridor).  With the plain KVL equality
 *
 *     −θ_a + θ_b + x_τ·f = −φ
 *
 * an UNBUILT candidate (`C = 0` ⇒ `f = 0`) still forces
 * `θ_b − θ_a = −φ`: the unbuilt corridor acts as a zero-impedance angle
 * tie between its end buses.  `model_options.candidate_line_kvl_
 * disjunctive = true` replaces it by the Binato-Pereira-Granville
 * (2001) disjunctive pair
 *
 *     |−θ_a + θ_b + x_τ·f + φ| ≤ M·(1 − u)
 *
 * with `u` the build indicator: `u = C / C_max` (LP, or one integer
 * module of size `C_max`), or a binary `kvlbuild` column with
 * `C ≤ C_max·u` when the line has `integer_expmod` (several modules:
 * one built module already closes the circuit).  The capacity rows of
 * the line keep `|f| ≤ C`, so the unbuilt line carries no flow and its
 * end angles are free; the built line obeys the exact equality.
 *
 * `M` [rad] per line follows `model_options.kvl_big_m_mode`
 * (`KvlBigMMode`): the bus-angle span in `node_angle` / the per-cycle
 * bound in `cycle_basis`, and under `shortest_path` (default) also the
 * shortest path `P_l` between the line ends over EXISTING lines (no
 * candidates, no switchable lines, in service in every block) with edge
 * length `|x_τ|·F_max + |φ|` (`F_max` from the flow column bounds), plus
 * the line's own `|φ_l|`.  `Line.kvl_big_m` caps it in every mode.
 * Any feasible operating point satisfies `|θ_b − θ_a + φ_l| ≤ P_l`, so
 * the bound never cuts it off (Binato, Pereira, Granville 2001).
 *
 * `cycle_basis`: candidate edges join the spanning tree last, so a
 * candidate whose ends are joined by existing lines lies in exactly one
 * fundamental cycle, whose row gets the same disjunction (per-edge
 * slack `M_l·(1 − u_l)`).
 */

#pragma once

#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include <gtopt/block.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{
class LinearProblem;
class ScenarioLP;
class StageLP;
class SystemContext;
}  // namespace gtopt

namespace gtopt::kirchhoff::candidate
{

/// Build indicator and big-M of one candidate line at one
/// (scenario, stage).
struct CandidateKvl
{
  ColIndex u_col {};  ///< `capainst` or the binary `kvlbuild` column
  double u_coef {1.0};  ///< `u = u_coef · u_col` (1/C_max on capainst)
  /// User cap [rad] on the big-M (`Line.kvl_big_m`); +inf when unset.
  double big_m {std::numeric_limits<double>::infinity()};
  /// Existing-path bound `P_l` [rad] on `|θ_b − θ_a + φ|` while
  /// unbuilt; +inf when the ends are not joined by existing lines.
  double path_m {std::numeric_limits<double>::infinity()};
};

/// One entry per line of the `Collection<LineLP>` (same order); empty
/// for every non-candidate line.
using CandidateKvls = std::vector<std::optional<CandidateKvl>>;

/// Largest flow magnitude [MW] the LP columns of @p line allow at
/// block @p buid (both directions; `capainst`'s upper bound caps an
/// expandable line).  +inf when unbounded or without a flow column.
[[nodiscard]] double line_flow_bound(const LineLP& line,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     BlockUid buid,
                                     const LinearProblem& lp);

/// Identify the candidate lines of (scenario, stage), add their binary
/// `kvlbuild` column + `kvlbuild` row under `integer_expmod`, and
/// compute each line's big-M.  @p switchable flags lines that carry a
/// `LineCommitment` (indexed like @p lines; may be shorter): they are
/// neither candidates nor part of the existing-path graph.
[[nodiscard]] CandidateKvls resolve(SystemContext& sc,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp,
                                    const Collection<BusLP>& buses,
                                    const Collection<LineLP>& lines,
                                    const std::vector<bool>& switchable);

/// Existing-path bound `P_l` [rad] of every line flagged in
/// @p switchable (indexed like @p lines; +inf elsewhere and when no
/// always-on path joins the line ends): the shortest path over the
/// existing lines that are neither switchable nor candidates, edge
/// length `|x_τ|·F_max + |φ|`, plus the line's own `|φ|`.
[[nodiscard]] std::vector<double> path_bounds(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const LinearProblem& lp,
    const Collection<BusLP>& buses,
    const Collection<LineLP>& lines,
    const std::vector<bool>& switchable);

/// `node_angle`: rewrite the KVL equality of every candidate into the
/// big-M pair (`theta` ≤ half, `theta_minus` ≥ half).  Returns the
/// number of rows rewritten.
std::size_t rewrite_node_angle_rows(const SystemContext& sc,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp,
                                    const Collection<BusLP>& buses,
                                    const Collection<LineLP>& lines,
                                    const CandidateKvls& candidates);

}  // namespace gtopt::kirchhoff::candidate
