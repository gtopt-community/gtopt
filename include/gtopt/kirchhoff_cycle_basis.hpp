/**
 * @file      kirchhoff_cycle_basis.hpp
 * @brief     Fundamental-cycle builder for the loop-flow KVL formulation
 * @date      2026-04-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure-graph utilities for the cycle-basis (loop-flow) Kirchhoff
 * Voltage Law formulation.  No LP / SystemContext / LineLP coupling
 * — this module knows about edges and buses only.  The PR 2b LP
 * integration layer (`kirchhoff::cycle_basis::add_kvl_rows`, system-
 * level dispatch in `system_lp.cpp`) consumes the output of
 * `build_fundamental_cycles` and stamps the per-cycle KVL rows.
 *
 * Algorithm: BFS spanning tree per connected component (island).
 * Each non-tree (co-tree) edge closes exactly one fundamental cycle —
 * the unique simple cycle obtained by adding that edge to the tree.
 * For a connected graph with `|B|` buses and `|L|` edges, this yields
 * `|L| − |B| + 1` cycles; with `k` islands, `|L| − |B| + k` cycles.
 *
 * The sign of each edge in a cycle is determined by traversal
 * orientation: `+1` if the cycle traversal direction matches the
 * edge's `bus_a → bus_b` orientation, `−1` otherwise.  This matches
 * PyPSA's `find_cycles` convention
 * (`pypsa/network/power_flow.py:find_cycles`).
 *
 * Parallel edges (two or more edges between the same pair of buses)
 * are handled correctly: BFS picks one as a tree edge; each remaining
 * parallel edge becomes a co-tree edge whose fundamental cycle is the
 * 2-edge loop formed with the tree edge.
 *
 * Reference: Hörsch, Hofmann, Schlachtberger, Brown,
 *            "PyPSA: Python for Power System Analysis",
 *            J. Open Research Software 6(1), 2018.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <vector>

// BusLP / LineLP must be complete here so the `add_kvl_rows`
// signature can instantiate `Collection<BusLP>` and
// `Collection<LineLP>` (Collection's template constraints require
// the type to be complete).
#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/kirchhoff_candidate.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/strong_index_vector.hpp>

namespace gtopt
{
class LinearProblem;
class ScenarioLP;
class StageLP;
class SystemContext;
}  // namespace gtopt

namespace gtopt::kirchhoff::cycle_basis
{

/// One undirected edge in the bus-line topology graph.  `bus_a` /
/// `bus_b` are 0-based bus indices; `line_index` is the caller's
/// opaque handle for the edge (typically an index into the active-line
/// array, used later to recover per-edge LP columns and metadata).
struct Edge
{
  std::size_t line_index;
  std::size_t bus_a;
  std::size_t bus_b;
};

/// One edge of one fundamental cycle: the original edge index plus the
/// traversal sign `+1` (bus_a → bus_b) or `−1` (bus_b → bus_a).
struct CycleEdge
{
  std::size_t line_index;
  int sign;  ///< +1 or −1
};

/// A fundamental cycle: an ordered list of edges in traversal order.
/// The first and last edges close the loop; the order matters for
/// sign-consistent KVL row assembly.
using Cycle = std::vector<CycleEdge>;

/// Build the fundamental cycle basis for an undirected multigraph.
///
/// @param num_buses  number of buses (vertices); bus indices are
///                   `[0, num_buses)`.
/// @param edges      input edges; bus indices must be `< num_buses`.
///                   Self-loops (`bus_a == bus_b`) are silently
///                   skipped — they do not contribute to KVL.
///
/// @return One fundamental cycle per non-tree edge.  For a connected
///         graph with `|L|` edges and `|B|` buses, `|L| − |B| + 1`
///         cycles; with `k` islands, `|L| − |B| + k`.  Empty when the
///         graph is a forest (no cycles).
/// @param deferred   optional per-edge flags (parallel to @p edges):
///                   flagged edges join the spanning forest only when no
///                   unflagged path connects their ends, so each one
///                   that closes a loop through unflagged edges lies in
///                   exactly one fundamental cycle (its own).  Used for
///                   candidate lines.  Empty: plain BFS tree (default).
[[nodiscard]] std::vector<Cycle> build_fundamental_cycles(
    std::size_t num_buses,
    std::span<const Edge> edges,
    const std::vector<bool>& deferred = {});

/// Per-edge OTS hookup used by `add_kvl_rows` when the cycle contains a
/// switchable line.  `u_col` is the binary status column (or its [0,1]
/// LP relaxation) introduced by `LineCommitmentLP::add_to_lp`.
/// `big_m` is the optional per-line override `LineCommitment.kvl_big_m`
/// [rad] (0 = unset); it caps the cycle big-M of this line.  See the
/// formulation document (`docs/formulation/mathematical-formulation.md`
/// §OTS) and `KvlBigMMode` for the big-M rules.
struct SwitchableEdge
{
  ColIndex u_col;
  double big_m {0.0};  ///< `LineCommitment.kvl_big_m` [rad]; 0 = unset
  /// Existing-path bound `P_l` [rad] (`candidate::path_bounds`); +inf
  /// when unknown or not computed (mode other than `shortest_path`).
  double path_m {std::numeric_limits<double>::infinity()};
};

/// Caller-supplied lookup that maps `(line_index, BlockUid)` → optional
/// switchable-edge info.  Returns `std::nullopt` when the line is not
/// a switching candidate at this block (the default for every line
/// when no `LineCommitment` rows exist).  Used by `add_kvl_rows` to
/// decide whether a cycle KVL row needs the big-M disjunctive form
/// (any switchable line in the cycle ⇒ disjunctive) or the standard
/// equality form (no switchable lines in the cycle ⇒ equality, the
/// pre-OTS behaviour).
using SwitchableLineLookup = std::function<std::optional<SwitchableEdge>(
    std::size_t line_index, BlockUid buid)>;

/// System-level KVL row assembler for the loop-flow formulation.
///
/// Called once per (scenario, stage) AFTER every `LineLP::add_to_lp`
/// has finished creating its flow vars.  Builds the cycle basis from
/// the active-line topology, then emits one KVL row per cycle per
/// block in the physical form [rad]
///
///   Σ_{l ∈ C} ε_l · x_τ_l · (f_p_l − f_n_l)  =  −Σ_{l ∈ C} ε_l · φ_l
///
/// with `SparseRow::scale = 1 / row_scale`, `row_scale = scale_theta`
/// (adaptive, mirrors PyPSA's hardcoded `× 1e5`): the LP row is the
/// physical row times `scale_theta` (same coefficients as the node-angle
/// strategy before equilibration) and the dual reads back in $/rad.
/// The node-angle `kvl_row_scale` post-scale applies with the cycle's
/// largest `x_τ`.
///
/// Skips lines that are inactive at this stage, are self-loops
/// (`bus_a == bus_b`), or have zero / missing `x_τ` (DC / HVDC).
///
/// When `switchable_lookup` is provided and at least one line in a
/// cycle is switchable at the current block, the equality row is
/// replaced by the OTS disjunctive form:
///
///   −Σ_{l ∈ C∩sw} M_l · (1 − u_l)
///       ≤  LHS − RHS_eq
///       ≤  +Σ_{l ∈ C∩sw} M_l · (1 − u_l)
///
/// with `M_l` per `model_options.kvl_big_m_mode`: `per_cycle`
/// `M_l = Σ_{e ∈ C, e ≠ l} |x_τ_e|·F_e + |Σ ε_e φ_e|` from the
/// flow-column bounds `F_e` at the block; `shortest_path` (default)
/// `min(per_cycle, P_l)` with `P_l` the existing-path bound
/// (`SwitchableEdge::path_m`, `CandidateKvl::path_m`); `global_theta`
/// (legacy) `M_C = 2·θ_max·|C| + Σ |φ_e|`.  `LineCommitment.kvl_big_m`
/// / `Line.kvl_big_m` cap `M_l`.  At `u_l = 1 ∀ l ∈ C∩sw` the two inequalities
/// collapse to the original equality; at any `u_l = 0` (open line, `f_l = 0`)
/// the cycle slacks enough to let that branch open.
///
/// @p candidates (indexed like @p lines; empty = none) marks candidate
/// lines (`model_options.candidate_line_kvl_disjunctive`): they join
/// the spanning tree last and every cycle through one gets the
/// disjunction with per-edge slack `M_l·(1 − u_l)`,
/// `M_l = min(M_l^cycle, big_m_l)`, `u_l = u_coef · u_col`.
///
/// @return The number of cycle KVL rows added (counts both halves of a
///         disjunctive pair as 2).
std::size_t add_kvl_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const Collection<BusLP>& buses,
    const Collection<LineLP>& lines,
    const SwitchableLineLookup& switchable_lookup = {},
    std::span<const std::optional<candidate::CandidateKvl>> candidates = {});

}  // namespace gtopt::kirchhoff::cycle_basis
