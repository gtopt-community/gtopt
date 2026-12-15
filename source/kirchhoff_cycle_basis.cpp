// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

#include <algorithm>
#include <cassert>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <queue>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/kirchhoff_candidate.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::kirchhoff::cycle_basis
{

namespace
{

/// Walk parent pointers from `start` up to (but not including) `stop`,
/// emitting each visited bus (except `start` itself when
/// `include_start = false`).  Used to materialise the
/// path-from-bus-to-LCA in the spanning tree.
[[nodiscard]] std::vector<std::size_t> walk_to_ancestor(
    std::size_t start,
    std::size_t stop,
    std::span<const std::optional<std::size_t>> parent_bus)
{
  std::vector<std::size_t> path;
  auto cur = start;
  while (cur != stop) {
    path.push_back(cur);
    const auto& p = parent_bus[cur];
    if (!p.has_value()) {
      // Should not happen if `stop` was found via `walk_up_collect`
      // — but guard against pathological inputs.
      break;
    }
    cur = *p;
  }
  return path;
}

}  // namespace

std::vector<Cycle> build_fundamental_cycles(std::size_t num_buses,
                                            std::span<const Edge> edges,
                                            const std::vector<bool>& deferred)
{
  if (num_buses == 0) {
    return {};
  }

  // 1. Build adjacency list.  For each bus, store (neighbor_bus,
  //    edge_index) pairs.  Self-loops are skipped — they cannot be
  //    part of a meaningful KVL cycle (θ_a − θ_a = 0 trivially).
  std::vector<std::vector<std::pair<std::size_t, std::size_t>>> adj(num_buses);
  for (std::size_t e = 0; e < edges.size(); ++e) {
    const auto& edge = edges[e];
    if (edge.bus_a == edge.bus_b) {
      continue;
    }
    assert(edge.bus_a < num_buses);
    assert(edge.bus_b < num_buses);
    adj[edge.bus_a].emplace_back(edge.bus_b, e);
    adj[edge.bus_b].emplace_back(edge.bus_a, e);
  }

  // 2. BFS spanning tree per island.  `parent_bus[v]` and
  //    `parent_edge[v]` are set when `v` is first discovered; they
  //    stay `nullopt` for the BFS root of each island.
  std::vector<std::optional<std::size_t>> parent_bus(num_buses);
  std::vector<std::optional<std::size_t>> parent_edge(num_buses);
  std::vector<bool> visited(num_buses, false);
  std::vector<bool> is_tree_edge(edges.size(), false);

  // Deferred edges (candidate lines): pick the spanning forest with
  // union-find, every non-deferred edge first, so a deferred edge is a
  // tree edge only when no non-deferred path joins its ends.  The BFS
  // below then walks the chosen tree edges only.
  std::vector<bool> allowed;
  if (!deferred.empty()) {
    allowed.assign(edges.size(), false);
    std::vector<std::size_t> root_of(num_buses);
    for (std::size_t b = 0; b < num_buses; ++b) {
      root_of[b] = b;
    }
    const auto find = [&root_of](std::size_t b)
    {
      while (root_of[b] != b) {
        root_of[b] = root_of[root_of[b]];
        b = root_of[b];
      }
      return b;
    };
    for (const bool pass_deferred : {false, true}) {
      for (std::size_t e = 0; e < edges.size(); ++e) {
        const bool is_deferred = e < deferred.size() && deferred[e];
        if (is_deferred != pass_deferred) {
          continue;
        }
        const auto ra = find(edges[e].bus_a);
        const auto rb = find(edges[e].bus_b);
        if (ra != rb) {
          root_of[ra] = rb;
          allowed[e] = true;
        }
      }
    }
  }

  for (std::size_t root = 0; root < num_buses; ++root) {
    if (visited[root]) {
      continue;
    }
    visited[root] = true;
    std::queue<std::size_t> q;
    q.push(root);
    while (!q.empty()) {
      const auto u = q.front();
      q.pop();
      for (const auto& [v, e_idx] : adj[u]) {
        if (visited[v] || (!allowed.empty() && !allowed[e_idx])) {
          continue;
        }
        visited[v] = true;
        parent_bus[v] = u;
        parent_edge[v] = e_idx;
        is_tree_edge[e_idx] = true;
        q.push(v);
      }
    }
  }

  // 3. For each non-tree edge, build the fundamental cycle:
  //    walk u → LCA, walk v → LCA (reversed), close with the edge.
  std::vector<Cycle> cycles;
  cycles.reserve(edges.size());  // rough upper bound

  for (std::size_t e = 0; e < edges.size(); ++e) {
    if (is_tree_edge[e]) {
      continue;
    }
    const auto& edge = edges[e];
    if (edge.bus_a == edge.bus_b) {
      continue;  // self-loop (already filtered, but defensive)
    }
    const auto u = edge.bus_a;
    const auto v = edge.bus_b;

    // Find LCA by collecting u's path-to-root, then walking v upward
    // until we hit a bus on u's path.
    std::unordered_set<std::size_t> u_ancestors;
    {
      auto cur = u;
      u_ancestors.insert(cur);
      while (true) {
        const auto& p = parent_bus[cur];
        if (!p.has_value()) {
          break;
        }
        cur = *p;
        u_ancestors.insert(cur);
      }
    }

    auto lca = v;
    while (!u_ancestors.contains(lca)) {
      const auto& p = parent_bus[lca];
      if (!p.has_value()) {
        // u and v are in different islands — should be impossible for
        // a non-tree edge whose endpoints are both visited by BFS.
        // Defensive: skip.
        break;
      }
      lca = *p;
    }
    if (!u_ancestors.contains(lca)) {
      continue;  // pathological — skip this edge
    }

    const auto u_to_lca = walk_to_ancestor(u, lca, parent_bus);
    const auto v_to_lca = walk_to_ancestor(v, lca, parent_bus);

    Cycle cycle;
    cycle.reserve(u_to_lca.size() + v_to_lca.size() + 1);

    // 3a. Walk u → LCA along tree edges.  Each edge is traversed
    //     FROM the "from-bus" TO its parent.  Sign: +1 if the edge's
    //     bus_a is the "from-bus" (i.e., we walk bus_a → bus_b),
    //     −1 otherwise.
    for (const auto from : u_to_lca) {
      const auto& edge_idx_opt = parent_edge[from];
      if (!edge_idx_opt.has_value()) {
        continue;
      }
      const auto e_idx = *edge_idx_opt;
      const int sign = (edges[e_idx].bus_a == from) ? +1 : -1;
      cycle.push_back({
          .line_index = edges[e_idx].line_index,
          .sign = sign,
      });
    }

    // 3b. Walk LCA → v (reverse of v's path-to-LCA).  Each edge is
    //     traversed FROM parent TO the "to-bus".  Sign: +1 if the
    //     edge's bus_a is the parent (we walk bus_a → bus_b),
    //     −1 otherwise.  Equivalent: +1 if edge.bus_a != to-bus.
    for (const auto to_bus : v_to_lca | std::views::reverse) {
      const auto& edge_idx_opt = parent_edge[to_bus];
      if (!edge_idx_opt.has_value()) {
        continue;
      }
      const auto e_idx = *edge_idx_opt;
      const int sign = (edges[e_idx].bus_a == to_bus) ? -1 : +1;
      cycle.push_back({
          .line_index = edges[e_idx].line_index,
          .sign = sign,
      });
    }

    // 3c. Closing edge: v → u (the non-tree edge `e`).  Sign: +1 if
    //     edge.bus_a == v (we walk bus_a → bus_b), −1 otherwise.
    const int closing_sign = (edge.bus_a == v) ? +1 : -1;
    cycle.push_back({.line_index = edge.line_index, .sign = closing_sign});

    cycles.push_back(std::move(cycle));
  }

  return cycles;
}

// ── LP integration: cycle-basis KVL row assembler ────────────────────

namespace
{

/// Per-line scalars resolved at (scenario, stage) granularity.  Cached
/// once at the start of `add_kvl_rows` so the inner cycle loop can
/// stamp coefficients without re-reading schedules per block.
struct ResolvedLine
{
  const LineLP* line;  ///< owner; used for flow-col lookup
  double x_tau;  ///< τ · X / V², row coefficient on signed flow (0: tie)
  double phi_rad;  ///< phase-shift contribution to RHS
  bool active;  ///< false ⇒ skip in cycle building
  /// Controllable PST: per-block angle columns α [deg] (LHS terms in
  /// place of `phi_rad`, which is then 0), and max |α| [rad] for the
  /// big-M bounds.  nullptr / 0 for a fixed-angle line.
  const BIndexHolder<ColIndex>* pst_cols {nullptr};
  double pst_abs_max_rad {0.0};
};

}  // namespace

std::size_t add_kvl_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const Collection<BusLP>& buses,
    const Collection<LineLP>& lines,
    const SwitchableLineLookup& switchable_lookup,
    std::span<const std::optional<candidate::CandidateKvl>> candidates)
{
  const auto& line_elements = lines.elements();
  if (line_elements.empty()) {
    return 0;
  }

  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return 0;
  }

  // ── Row-scale factor ───────────────────────────────────────────────
  // PyPSA hardcodes `× 1e5` in `define_kirchhoff_voltage_constraints`
  // to push per-unit-reactance coefficients off the LP solver's
  // numerical noise floor.  gtopt instead uses the adaptive
  // `scale_theta = 1 / (3 · median(|x_τ|))` (θ_LP = scale_theta · θ)
  // already computed by `PlanningLP::auto_scale_theta` for the
  // `node_angle` strategy:
  //
  //   row_scale = scale_theta   ≈   1 / (3 · median(|x_τ|))
  //
  // so cycle KVL coefficients land at `x_τ · row_scale` ≈ 1/3 for the
  // median line, matching the post-θ-col-scale magnitude of the
  // `node_angle` row (there the θ_LP coefficient is
  // 1 / scale_theta ≈ 3 · median(|x_τ|), against the x_τ flow terms).
  // Cross-mode coefficient consistency.
  //
  // The rows are stored in physical units (rad: coefficients x_τ, RHS
  // −Σ ε·φ, big-M in rad) with `SparseRow::scale = 1 / row_scale`, so
  // `flatten()` emits the same `x_τ · row_scale` LP coefficients and the
  // dual reads back in physical $/rad (independent of scale_theta).
  const double scale_theta_value = sc.options().scale_theta();
  const double row_scale = (scale_theta_value > 0.0) ? scale_theta_value : 1.0;

  // ── Resolve per-line scalars + build the edge list ─────────────────
  std::vector<ResolvedLine> resolved;
  resolved.reserve(line_elements.size());

  std::vector<Edge> edges;
  edges.reserve(line_elements.size());

  for (std::size_t li = 0; li < line_elements.size(); ++li) {
    const auto& line = line_elements[li];
    ResolvedLine rl {
        .line = &line,
        .x_tau = 0.0,
        .phi_rad = 0.0,
        .active = false,
    };

    // Mixed per-zone LinDistFlow model: a line with LinDistFlow rows
    // (LinDistFlow zone or boundary branch) is not a DC KVL edge.
    if (sc.options().ldf_mixed()
        && !line.qflow_cols_at(scenario, stage).empty())
    {
      resolved.push_back(rl);
      continue;
    }

    // A structural dead-end line (``line_direction_mode``) emits no
    // flow column at all: drop it from the KVL graph up front (it is a
    // bridge, so it is in no cycle) instead of re-deriving the basis
    // in every block.
    if (!line.is_active(stage) || line.is_loop()
        || line.effective_flow_direction(sc)
            == line_direction::Verdict::dead_end)
    {
      resolved.push_back(rl);
      continue;
    }

    // `param_reactance` is a member fn that already returns
    // `OptReal` (= reactance.at(stage.uid())).  No need to go through
    // `sc.stage_reactance` here — cycle_basis is only called when
    // use_kirchhoff is true, so the gate inside `stage_reactance`
    // is irrelevant.
    if (!sc.options().use_kirchhoff()) {
      resolved.push_back(rl);
      continue;
    }
    // DC links (reactance unset, or 0 / sub-threshold under
    // `tiny_reactance_mode = dc`) are not KVL edges.  A zero-impedance
    // tie (0 / sub-threshold under `tiny_reactance_mode = tie`) IS an edge,
    // with `x = 0`: it closes loops and contributes only its phase
    // shift φ to the cycle RHS (τ multiplies x and is irrelevant).
    const auto x_opt = line.param_reactance(stage.uid());
    const auto kind = line.kvl_kind(stage.uid(), sc.options());
    if (kind == LineKvlKind::dc) {
      resolved.push_back(rl);
      continue;
    }
    const double tau = line.param_tap_ratio(stage.uid()).value_or(1.0);
    // V² of the impedance base: kV², or line_pu_base_mva (#968)
    const double x_tau = (kind == LineKvlKind::tie) ? 0.0
                                                    : tau * x_opt.value_or(0.0)
            / line.impedance_v2(stage.uid(), sc.options().line_pu_base_mva());
    if (kind == LineKvlKind::ac && x_tau == 0.0) {
      resolved.push_back(rl);
      continue;
    }
    // A controllable PST moves its angle to the LHS as the column α
    // (`LineLP::add_phase_shift_cols`); the fixed φ is then not used.
    const bool pst = line.is_controllable_pst();
    const double phi_deg =
        pst ? 0.0 : line.param_phase_shift_deg(stage.uid()).value_or(0.0);
    const double phi_rad = phi_deg * std::numbers::pi / 180.0;

    rl.x_tau = x_tau;
    rl.phi_rad = phi_rad;
    rl.active = true;
    if (pst) {
      rl.pst_cols = &line.phase_shift_cols_at(scenario, stage);
      rl.pst_abs_max_rad = line.pst_abs_max_rad(stage.uid());
    }

    // Resolve bus indices via Collection's uid/name maps.  Skipped
    // (line excluded from cycle topology) if either bus is unknown.
    try {
      const auto idx_a =
          static_cast<std::size_t>(buses.element_index(line.bus_a_sid()));
      const auto idx_b =
          static_cast<std::size_t>(buses.element_index(line.bus_b_sid()));
      edges.push_back(Edge {.line_index = li, .bus_a = idx_a, .bus_b = idx_b});
    } catch (const std::out_of_range&) {
      rl.active = false;
    }

    resolved.push_back(rl);
  }

  if (edges.empty()) {
    return 0;
  }

  // Candidate and switchable lines (disjunctive KVL) join the spanning
  // tree last.  As co-tree edges each one lies in exactly one
  // fundamental cycle, its own, so relaxing that cycle when the line is
  // open (or unbuilt) keeps every loop of the remaining network: the
  // other fundamental cycles do not contain the line and still span the
  // cycle space of the network without it.  The same holds for a tree
  // edge in exactly one cycle.  A line in several cycles would relax all
  // of them, also dropping the loops their sum closes without the line.
  const auto first_block_uid = blocks.front().uid();
  const auto switchable_at = [&](std::size_t line_index)
  {
    return switchable_lookup
        && switchable_lookup(line_index, first_block_uid).has_value();
  };
  const auto candidate_at =
      [&](std::size_t line_index) -> const candidate::CandidateKvl*
  {
    if (line_index < candidates.size() && candidates[line_index]) {
      return &*candidates[line_index];
    }
    return nullptr;
  };
  const auto deferred_mask = [&](std::span<const Edge> es)
  {
    std::vector<bool> mask;
    if (!candidates.empty() || switchable_lookup) {
      mask.reserve(es.size());
      for (const auto& e : es) {
        mask.push_back(candidate_at(e.line_index) != nullptr
                       || switchable_at(e.line_index));
      }
    }
    // No deferred edge: keep the plain BFS tree (LP unchanged).
    if (std::ranges::find(mask, true) == mask.end()) {
      mask.clear();
    }
    return mask;
  };

  // ── Build fundamental cycles ───────────────────────────────────────
  const auto stage_deferred = deferred_mask(edges);
  const auto cycles =
      build_fundamental_cycles(buses.elements().size(), edges, stage_deferred);
  if (cycles.empty()) {
    return 0;
  }

  // A candidate in more than one fundamental cycle is a tree edge: no
  // existing-line path joins its ends (e.g. a new bus reached only by
  // candidates).  Relaxing each such cycle while it is unbuilt would
  // also relax the loop two BUILT candidates across the same cut close.
  // `PlanningLP::resolve_candidate_kirchhoff_mode` switches such inputs
  // to node_angle up front; reaching this point means the topology
  // changed below its static view — fail instead of a wrong result.
  if (!candidates.empty() || switchable_lookup) {
    std::map<std::size_t, std::size_t> cand_cycles;
    for (const auto& cycle : cycles) {
      for (const auto& ce : cycle) {
        if (candidate_at(ce.line_index) != nullptr
            || switchable_at(ce.line_index))
        {
          ++cand_cycles[ce.line_index];
        }
      }
    }
    for (const auto& [li, n] : cand_cycles) {
      if (n > 1) {
        throw std::runtime_error(std::format(
            "kirchhoff_mode=cycle_basis: {} line '{}' lies in {} cycles at "
            "stage {} (no firm existing path closes a loop around it), so "
            "its loops cannot be kept exact — set "
            "model_options.kirchhoff_mode=node_angle",
            candidate_at(li) != nullptr ? "candidate" : "switchable",
            line_elements[li].line().name,
            n,
            stage.uid()));
      }
    }
  }

  // ── Emit one KVL row per cycle per block ───────────────────────────
  // Pre-resolve `param_reactance` accessors are not invariant per
  // block, but `x_tau` IS (per stage), so the inner loop only varies
  // the per-block flow-col references.
  static constexpr std::string_view class_name = kirchhoff_class_name;
  static constexpr std::string_view constraint_name =
      kirchhoff_cycle_constraint_name;
  static constexpr std::string_view constraint_name_upper =
      kirchhoff_cycle_constraint_name;  // upper half of disjunctive pair
  static constexpr std::string_view constraint_name_lower = "kvl_minus";

  // ── Big-M for the OTS disjunctive form ─────────────────────────────
  // The deviation `D = LHS − RHS_eq = Σ_{e ∈ C} ε_e (x_τ_e f_e + φ_e)`
  // [rad] must stay within `Σ_{l open} M_l` whenever a switchable /
  // candidate line `l` of the cycle is open (`u_l = 0` ⇒ `f_l = 0`).
  //
  // - `per_cycle`: `M_l = Σ_{e ∈ C, e ≠ l} |x_τ_e|·F_e +
  //   |Σ_e ε_e φ_e|`, `F_e` the flow-column bound at the block
  //   (`candidate::line_flow_bound`).  A valid bound of `|D|` with
  //   `f_l = 0`; falls back to the global bound when some `F_e` is
  //   unbounded.
  // - `shortest_path` (default): `min(per_cycle, P_l)`, `P_l` the
  //   shortest path between the ends of `l` over the always-on existing
  //   lines (`candidate::path_bounds`, Binato 2001 / Fattahi 2019).  At
  //   any physical operating point an open `l` contributes
  //   `ε_l (φ_l − Δθ_l)` to `D`, and `|Δθ_l| + |φ_l| ≤ P_l`, so the
  //   bound is valid with several open lines in the cycle too.
  // - `global_theta` (legacy): `M_C = 2·θ_max·|C| + Σ_e |φ_e|` (Fisher
  //   2008 baseline refined for phase shifts) with the global
  //   `theta_max` (auto-set by `PlanningLP::auto_scale_theta` to
  //   `Σ_l |x_τ_l|·tmax_l`): orders of magnitude looser on large
  //   networks (118-bus: M ~ 1e7 against O(1) flow coefficients after
  //   scaling, so the KVL drops sink below the feasibility tolerance).
  //
  // `LineCommitment.kvl_big_m` / `Line.kvl_big_m` [rad] cap `M_l` in
  // every mode.
  const double theta_max = sc.options().theta_max();
  const auto big_m_mode = sc.options().kvl_big_m_mode();
  const bool per_cycle_big_m = big_m_mode != KvlBigMMode::global_theta;
  const bool use_path = big_m_mode == KvlBigMMode::shortest_path;

  std::size_t total_rows = 0;

  // `kvl_row_scale` post-equilibration factor (node-angle parity), from
  // the cycle's largest x_τ.  1 when the option is off.
  const auto kvl_factor = [&](double max_x_tau)
  { return max_x_tau > 0.0 ? sc.options().kvl_row_factor(max_x_tau) : 1.0; };

  // Legacy global big-M of one cycle [rad] (block-invariant: depends
  // only on the cycle's edges' `phi_rad`s and the global `theta_max`).
  // Also the `per_cycle` fallback when a flow column is unbounded.
  const auto cycle_big_m = [&](const Cycle& cycle)
  {
    double sum_abs_phi = 0.0;
    for (const auto& ce : cycle) {
      const auto& rl = resolved[ce.line_index];
      sum_abs_phi += std::abs(rl.phi_rad) + rl.pst_abs_max_rad;
    }
    return (2.0 * theta_max * static_cast<double>(cycle.size())) + sum_abs_phi;
  };
  const double inv_row_scale = 1.0 / row_scale;
  // Big-M range of the disjunctive terms (summary log).
  double m_min = std::numeric_limits<double>::infinity();
  double m_max = 0.0;
  std::size_t m_count = 0;

  // Emit the KVL row(s) of `cycle` (basis index `cycle_idx`) at `block`.
  // Every edge of `cycle` must have a flow column at the block.
  const auto emit_cycle_block = [&](const Cycle& cycle,
                                    std::size_t cycle_idx,
                                    double M_global,
                                    const auto& block)
  {
    const auto buid = block.uid();

    // ── Collect switchable lines on this cycle (OTS disjunctive
    //    form is needed iff at least one u_l column exists).
    std::vector<std::pair<std::size_t, SwitchableEdge>> sw_edges;
    if (switchable_lookup) {
      sw_edges.reserve(cycle.size());
      for (const auto& ce : cycle) {
        if (auto sw = switchable_lookup(ce.line_index, buid)) {
          sw_edges.emplace_back(ce.line_index, *sw);
        }
      }
    }
    // Candidate lines on this cycle: per-edge slack M_l·(1 − u_l) with
    // M_l = min(M_l^cycle, big_m_l) and u_l = u_coef·u_col.
    struct CandTerm
    {
      std::size_t line_index {};
      ColIndex col {};
      double u_coef {};  ///< u_l = u_coef · u_col
      double big_m {};  ///< `Line.kvl_big_m` cap [rad] (+inf = unset)
      double path_m {};  ///< existing-path bound [rad] (+inf = none)
    };
    std::vector<CandTerm> cand_terms;
    if (!candidates.empty()) {
      for (const auto& ce : cycle) {
        if (const auto* cand = candidate_at(ce.line_index)) {
          cand_terms.push_back({
              .line_index = ce.line_index,
              .col = cand->u_col,
              .u_coef = cand->u_coef,
              .big_m = cand->big_m,
              .path_m = cand->path_m,
          });
        }
      }
    }
    const bool disjunctive = !sw_edges.empty() || !cand_terms.empty();

    double rhs = 0.0;
    double max_x_tau = 0.0;
    // Σ max|α| [rad] of the controllable PSTs in the cycle: widens the
    // per_cycle big-M like |rhs| does for the fixed shifts.
    double pst_slack = 0.0;
    // per_cycle big-M: Σ_e |x_τ_e|·F_e over the cycle (only when the row
    // is disjunctive) and each edge's own term, so M_l excludes l.
    double drop_sum = 0.0;
    std::vector<std::pair<std::size_t, double>> edge_drop;
    if (disjunctive && per_cycle_big_m) {
      edge_drop.reserve(cycle.size());
    }
    // Build a "core" sparse map of flow coefficients first (shared
    // between upper and lower rows when disjunctive).  `flat_map` has
    // no `reserve`; the inserts amortise.
    SparseRow::cmap_t flow_coeffs;

    for (const auto& ce : cycle) {
      const auto& rl = resolved[ce.line_index];
      if (!rl.active) {
        continue;  // defensive — should not happen for cycle members
      }
      const double coef_base = ce.sign * rl.x_tau;
      rhs += ce.sign * rl.phi_rad;
      // Controllable PST: ε·(π/180)·α [deg → rad] on the LHS.
      if (rl.pst_cols != nullptr) {
        if (const auto it = rl.pst_cols->find(buid); it != rl.pst_cols->end()) {
          flow_coeffs[it->second] += ce.sign * std::numbers::pi / 180.0;
          pst_slack += rl.pst_abs_max_rad;
        }
      }
      if (coef_base == 0.0) {
        continue;  // zero-impedance tie: no flow term, only φ
      }
      max_x_tau = std::max(max_x_tau, std::abs(rl.x_tau));
      if (disjunctive && per_cycle_big_m) {
        const double drop = std::abs(rl.x_tau)
            * candidate::line_flow_bound(*rl.line, scenario, stage, buid, lp);
        edge_drop.emplace_back(ce.line_index, drop);
        drop_sum += drop;
      }

      // Stamp flow cols.  In `piecewise_direct` line-loss mode the
      // flowp / flown aggregators are absent and segments stamp
      // directly with the same per-edge coefficient.
      const auto& fpc = rl.line->flowp_cols_at(scenario, stage);
      if (const auto it = fpc.find(buid); it != fpc.end()) {
        flow_coeffs[it->second] += coef_base;
      }
      const auto& fnc = rl.line->flown_cols_at(scenario, stage);
      if (const auto it = fnc.find(buid); it != fnc.end()) {
        flow_coeffs[it->second] -= coef_base;
      }
      const auto& fpsegc = rl.line->flowp_seg_cols_at(scenario, stage);
      if (const auto it = fpsegc.find(buid); it != fpsegc.end()) {
        for (const auto& col : it->second) {
          flow_coeffs[col] += coef_base;
        }
      }
      const auto& fnsegc = rl.line->flown_seg_cols_at(scenario, stage);
      if (const auto it = fnsegc.find(buid); it != fnsegc.end()) {
        for (const auto& col : it->second) {
          flow_coeffs[col] -= coef_base;
        }
      }
      // ``tangent_signed_flow`` mode: single signed flow column carries
      // its own sign, so use a single ``+`` stamp.
      const auto& fsc = rl.line->flows_cols_at(scenario, stage);
      if (const auto it = fsc.find(buid); it != fsc.end()) {
        flow_coeffs[it->second] += coef_base;
      }
    }

    if (!disjunctive && flow_coeffs.empty()) {
      // Cycle made only of zero-impedance ties: the row degenerates to
      // `0 = Σ ε·φ`.  Consistent (Σ ε·φ = 0) ⇒ redundant; otherwise the
      // tie loop imposes contradictory phase shifts and the row would
      // make the LP infeasible — drop it either way, warn once per
      // (cycle, stage) in the inconsistent case.
      if (std::abs(rhs) > 1e-12 && block.uid() == blocks.front().uid()) {
        SPDLOG_WARN(
            "kirchhoff::cycle_basis: cycle {} consists only of "
            "zero-impedance ties with net phase shift {:.6g} rad ≠ 0 "
            "(scenario={}, stage={}) — KVL row dropped",
            cycle_idx,
            rhs,
            scenario.uid(),
            stage.uid());
      }
      return;
    }

    if (!disjunctive) {
      // ── Standard equality row (no OTS in this cycle) ──
      SparseRow row {
          .cmap = std::move(flow_coeffs),
          .scale = inv_row_scale,
          .post_scale = kvl_factor(max_x_tau),
          .class_name = class_name,
          .constraint_name = constraint_name,
          .variable_uid = Uid {static_cast<int>(cycle_idx)},
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      row.equal(-rhs);
      [[maybe_unused]] const auto row_idx = lp.add_row(std::move(row));
      ++total_rows;
      return;
    }

    // ── OTS disjunctive form ──
    //   −Σ M_l · (1 − u_l)  ≤  LHS − (−rhs)  ≤  +Σ M_l · (1 − u_l)
    //
    // Expanded with `u_l` coefficients on the LHS:
    //   LHS + Σ M_l · u_l  ≤  −rhs + Σ M_l        (upper)
    //   LHS − Σ M_l · u_l  ≥  −rhs − Σ M_l        (lower)
    const auto line_big_m =
        [&](std::size_t line_index, double cap, double path_m)
    {
      double m = M_global;
      if (per_cycle_big_m && std::isfinite(drop_sum)) {
        double own = 0.0;
        for (const auto& [li, d] : edge_drop) {
          if (li == line_index) {
            own = d;
          }
        }
        m = drop_sum - own + std::abs(rhs) + pst_slack;
      }
      if (use_path && path_m < m) {
        m = path_m;
      }
      if (cap > 0.0) {
        m = std::min(m, cap);
      }
      return m;
    };
    // (u column, row coefficient, M_l) per open-able line.
    std::vector<std::tuple<ColIndex, double, double>> u_terms;
    u_terms.reserve(sw_edges.size() + cand_terms.size());
    for (const auto& [li, sw] : sw_edges) {
      const double m_l = line_big_m(li, sw.big_m, sw.path_m);
      u_terms.emplace_back(sw.u_col, m_l, m_l);
    }
    for (const auto& t : cand_terms) {
      const double m_l = line_big_m(t.line_index, t.big_m, t.path_m);
      u_terms.emplace_back(t.col, m_l * t.u_coef, m_l);
    }
    double slack = 0.0;
    for (const auto& [col, coef, m_l] : u_terms) {
      slack += m_l;
      m_min = std::min(m_min, m_l);
      m_max = std::max(m_max, m_l);
      ++m_count;
    }
    const double post = kvl_factor(max_x_tau);

    // Upper-side row: LHS + Σ M_l · u_l  ≤  −rhs + slack
    {
      SparseRow::cmap_t upper_coeffs = flow_coeffs;  // copy
      for (const auto& [col, coef, m_l] : u_terms) {
        upper_coeffs[col] += coef;
      }
      SparseRow upper {
          .cmap = std::move(upper_coeffs),
          .scale = inv_row_scale,
          .post_scale = post,
          .class_name = class_name,
          .constraint_name = constraint_name_upper,
          .variable_uid = Uid {static_cast<int>(cycle_idx)},
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      upper.less_equal(-rhs + slack);
      [[maybe_unused]] const auto upper_idx = lp.add_row(std::move(upper));
      ++total_rows;
    }
    // Lower-side row: LHS − Σ M_l · u_l  ≥  −rhs − slack
    {
      SparseRow::cmap_t lower_coeffs = std::move(flow_coeffs);
      for (const auto& [col, coef, m_l] : u_terms) {
        lower_coeffs[col] -= coef;
      }
      SparseRow lower {
          .cmap = std::move(lower_coeffs),
          .scale = inv_row_scale,
          .post_scale = post,
          .class_name = class_name,
          .constraint_name = constraint_name_lower,
          .variable_uid = Uid {static_cast<int>(cycle_idx)},
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      lower.greater_equal(-rhs - slack);
      [[maybe_unused]] const auto lower_idx = lp.add_row(std::move(lower));
      ++total_rows;
    }
  };

  // ── Per-block out-of-service edges ─────────────────────────────────
  // A line active in the stage but without a flow column at a block
  // (``Line.in_service`` = 0 for an intra-stage maintenance window) is
  // an open branch there: KVL does not apply around any loop through it.
  const auto edge_in_service = [&](const Edge& edge, BlockUid buid)
  {
    const auto* line = resolved[edge.line_index].line;
    return line->flowp_cols_at(scenario, stage).contains(buid)
        || line->flown_cols_at(scenario, stage).contains(buid)
        || line->flowp_seg_cols_at(scenario, stage).contains(buid)
        || line->flown_seg_cols_at(scenario, stage).contains(buid)
        || line->flows_cols_at(scenario, stage).contains(buid);
  };
  std::vector<std::vector<std::size_t>> block_out(blocks.size());
  for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
    for (std::size_t e = 0; e < edges.size(); ++e) {
      if (!edge_in_service(edges[e], blocks[bi].uid())) {
        block_out[bi].push_back(e);
      }
    }
  }

  // Blocks with every edge in service: the stage's fundamental basis.
  std::size_t cycle_idx = 0;
  for (const auto& cycle : cycles) {
    const double M_global = cycle_big_m(cycle);
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
      if (block_out[bi].empty()) {
        emit_cycle_block(cycle, cycle_idx, M_global, blocks[bi]);
      }
    }
    ++cycle_idx;
  }

  // Blocks with an outage: rebuild the fundamental basis on the surviving
  // edges, once per distinct outage pattern.  Dropping only the stage
  // cycles that contain the open line would also drop loops that survive
  // it (two cycles sharing the open line combine into one that avoids
  // it), leaving the network under-constrained against `node_angle`.
  std::map<std::vector<std::size_t>, std::vector<std::size_t>> outage_groups;
  for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
    if (!block_out[bi].empty()) {
      outage_groups[block_out[bi]].push_back(bi);
    }
  }
  for (const auto& [out, group] : outage_groups) {
    std::vector<Edge> live;
    live.reserve(edges.size() - out.size());
    for (std::size_t e = 0; e < edges.size(); ++e) {
      if (!std::ranges::binary_search(out, e)) {
        live.push_back(edges[e]);
      }
    }
    const auto live_cycles = build_fundamental_cycles(
        buses.elements().size(), live, deferred_mask(live));
    std::size_t live_idx = 0;
    for (const auto& cycle : live_cycles) {
      const double M_global = cycle_big_m(cycle);
      for (const auto bi : group) {
        emit_cycle_block(cycle, live_idx, M_global, blocks[bi]);
      }
      ++live_idx;
    }
  }

  if (m_count > 0 && stage.is_horizon_first()) {
    SPDLOG_INFO(
        "kirchhoff::cycle_basis: {} disjunctive KVL term(s), big-M in "
        "[{:.4g}, {:.4g}] rad (kvl_big_m_mode={}, scenario={}, stage={})",
        m_count,
        m_min,
        m_max,
        enum_name(big_m_mode),
        scenario.uid(),
        stage.uid());
  }

  SPDLOG_DEBUG(
      "kirchhoff::cycle_basis: emitted {} KVL row(s) "
      "({} cycle(s) × {} block(s), scenario={}, stage={}, row_scale={:.6g})",
      total_rows,
      cycles.size(),
      blocks.size(),
      scenario.uid(),
      stage.uid(),
      row_scale);

  return total_rows;
}

}  // namespace gtopt::kirchhoff::cycle_basis
