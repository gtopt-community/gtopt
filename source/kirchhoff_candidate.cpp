// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <optional>
#include <queue>
#include <stdexcept>
#include <utility>

#include <gtopt/expansion_capacity_bound.hpp>
#include <gtopt/integer_variable.hpp>
#include <gtopt/kirchhoff_candidate.hpp>
#include <gtopt/line_direction.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt::kirchhoff::candidate
{

namespace
{

constexpr double kInf = std::numeric_limits<double>::infinity();

/// Finite part of an LP bound: a bound that reached the solver's
/// infinity (or DblMax) is +inf.
[[nodiscard]] double finite_or_inf(double v, const LinearProblem& lp) noexcept
{
  return v < std::min(lp.infinity(), LinearProblem::DblMax / 2) ? v : kInf;
}

[[nodiscard]] bool has_flow_col(const LineLP& line,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                BlockUid buid)
{
  return line.flowp_cols_at(scenario, stage).contains(buid)
      || line.flown_cols_at(scenario, stage).contains(buid)
      || line.flowp_seg_cols_at(scenario, stage).contains(buid)
      || line.flown_seg_cols_at(scenario, stage).contains(buid)
      || line.flows_cols_at(scenario, stage).contains(buid);
}

/// One edge of the existing-line graph.
struct PathEdge
{
  std::size_t to;
  double length;  ///< |x_τ|·F_max + |φ| [rad], never negative
};

/// Dijkstra distance between two buses; +inf when not connected.  Every
/// bus is expanded once, so the search ends whatever the edge lengths.
[[nodiscard]] double shortest_path(
    const std::vector<std::vector<PathEdge>>& adj,
    std::size_t from,
    std::size_t to)
{
  std::vector<double> dist(adj.size(), kInf);
  std::vector<bool> settled(adj.size(), false);
  using Item = std::pair<double, std::size_t>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> heap;
  dist[from] = 0.0;
  heap.emplace(0.0, from);
  while (!heap.empty()) {
    const auto [d, u] = heap.top();
    heap.pop();
    if (u == to) {
      return d;
    }
    if (settled[u]) {
      continue;
    }
    settled[u] = true;
    for (const auto& e : adj[u]) {
      const double nd = d + e.length;
      if (!settled[e.to] && nd < dist[e.to]) {
        dist[e.to] = nd;
        heap.emplace(nd, e.to);
      }
    }
  }
  return kInf;
}

}  // namespace

double line_flow_bound(const LineLP& line,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       BlockUid buid,
                       const LinearProblem& lp)
{
  bool any = false;
  double fwd = 0.0;
  double bwd = 0.0;
  const auto ub = [&](ColIndex c)
  { return finite_or_inf(lp.get_col_uppb(c), lp); };
  const auto lb_mag = [&](ColIndex c)
  { return finite_or_inf(-lp.get_col_lowb(c), lp); };

  if (const auto& m = line.flowp_cols_at(scenario, stage); m.contains(buid)) {
    fwd = std::max(fwd, ub(m.at(buid)));
    any = true;
  }
  if (const auto& m = line.flown_cols_at(scenario, stage); m.contains(buid)) {
    bwd = std::max(bwd, ub(m.at(buid)));
    any = true;
  }
  if (const auto& m = line.flowp_seg_cols_at(scenario, stage); m.contains(buid))
  {
    double s = 0.0;
    for (const auto& c : m.at(buid)) {
      s += ub(c);
    }
    fwd = std::max(fwd, s);
    any = true;
  }
  if (const auto& m = line.flown_seg_cols_at(scenario, stage); m.contains(buid))
  {
    double s = 0.0;
    for (const auto& c : m.at(buid)) {
      s += ub(c);
    }
    bwd = std::max(bwd, s);
    any = true;
  }
  if (const auto& m = line.flows_cols_at(scenario, stage); m.contains(buid)) {
    fwd = std::max(fwd, ub(m.at(buid)));
    bwd = std::max(bwd, lb_mag(m.at(buid)));
    any = true;
  }
  if (!any) {
    return kInf;
  }
  double bound = std::max(fwd, bwd);
  // An expandable line's flow is capped by `capainst` (capacity rows).
  if (const auto cap = line.capacity_col_at(stage)) {
    bound = std::min(bound, ub(*cap));
  }
  return bound;
}

namespace
{

/// End buses of a line as bus element indices; nullopt when a bus is
/// unknown or the line is a self loop.
[[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> line_ends(
    const LineLP& line, const Collection<BusLP>& buses, std::size_t nbus)
{
  std::size_t a = 0;
  std::size_t b = 0;
  try {
    a = static_cast<std::size_t>(buses.element_index(line.bus_a_sid()));
    b = static_cast<std::size_t>(buses.element_index(line.bus_b_sid()));
  } catch (const std::out_of_range&) {
    return std::nullopt;
  }
  if (a >= nbus || b >= nbus || a == b) {
    return std::nullopt;
  }
  return std::pair {a, b};
}

/// The bus @p sid refers to, or nullptr when it is unknown.
template<typename Sid>
[[nodiscard]] const BusLP* find_bus(const Collection<BusLP>& buses,
                                    const Sid& sid)
{
  try {
    const auto i = static_cast<std::size_t>(buses.element_index(sid));
    return i < buses.elements().size() ? &buses.elements()[i] : nullptr;
  } catch (const std::out_of_range&) {
    return nullptr;
  }
}

/// |φ| [rad] of a line at a stage; for a controllable PST the largest
/// |α| of its angle range.
[[nodiscard]] double abs_phi_rad(const LineLP& line, StageUid suid)
{
  if (line.is_controllable_pst()) {
    return line.pst_abs_max_rad(suid);
  }
  return std::abs(line.param_phase_shift_deg(suid).value_or(0.0))
      * std::numbers::pi / 180.0;
}

/// A candidate line (no installed capacity, expansion column).
struct PendingCandidate
{
  std::size_t li;
  std::size_t a;
  std::size_t b;
  ColIndex cap_col;
};

/// The always-on existing network of one (scenario, stage) as a path
/// graph, plus the candidate lines found while scanning.
struct ExistingGraph
{
  std::vector<std::vector<PathEdge>> adj;
  std::vector<PendingCandidate> pending;
  std::vector<double> drops;  ///< |x_τ|·F_max of the existing path edges
};

[[nodiscard]] ExistingGraph build_existing_graph(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const LinearProblem& lp,
    const Collection<BusLP>& buses,
    const Collection<LineLP>& lines,
    const std::vector<bool>& switchable)
{
  const auto& elems = lines.elements();
  const auto& opts = sc.options();
  const auto& blocks = stage.blocks();
  const auto suid = stage.uid();
  const auto nbus = buses.elements().size();
  ExistingGraph g;
  g.adj.resize(nbus);
  auto& adj = g.adj;
  auto& pending = g.pending;
  auto& drops = g.drops;

  for (std::size_t li = 0; li < elems.size(); ++li) {
    const auto& line = elems[li];
    if (li < switchable.size() && switchable[li]) {
      continue;  // OTS line: neither candidate nor a fixed path edge
    }
    if (!line.is_active(stage) || line.is_loop()
        || line.effective_flow_direction(sc)
            == line_direction::Verdict::dead_end)
    {
      continue;
    }
    if (opts.ldf_mixed() && !line.qflow_cols_at(scenario, stage).empty()) {
      continue;  // LinDistFlow branch: no DC voltage law
    }
    const auto x_opt = line.param_reactance(suid);
    const auto kind = line.kvl_kind(suid, opts);
    if (kind == LineKvlKind::dc) {
      continue;
    }
    const double tau = line.param_tap_ratio(suid).value_or(1.0);
    // V² of the impedance base: kV², or line_pu_base_mva (#968)
    const double x_tau = (kind == LineKvlKind::tie) ? 0.0
                                                    : tau * x_opt.value_or(0.0)
            / line.impedance_v2(suid, sc.options().line_pu_base_mva());
    if (kind == LineKvlKind::ac && x_tau == 0.0) {
      continue;
    }
    const double phi = abs_phi_rad(line, suid);

    const auto ends = line_ends(line, buses, nbus);
    if (!ends) {
      continue;
    }
    const auto [a, b] = *ends;

    const auto cap_col = line.capacity_col_at(stage);
    if (cap_col && line.capacity_at(stage, 0.0) <= 0.0) {
      pending.push_back({.li = li, .a = a, .b = b, .cap_col = *cap_col});
      continue;
    }

    // Existing line: a path edge only when it carries its KVL row in
    // every block of the stage (no intra-stage outage) and its flow is
    // bounded.
    double fmax = 0.0;
    bool usable = true;
    for (const auto& block : blocks) {
      if (!has_flow_col(line, scenario, stage, block.uid())) {
        usable = false;
        break;
      }
      if (x_tau != 0.0) {
        fmax = std::max(
            fmax, line_flow_bound(line, scenario, stage, block.uid(), lp));
      }
    }
    if (!usable || !std::isfinite(fmax)) {
      continue;
    }
    // |x_τ|: a series-compensated line (x < 0) turns the angle by up to
    // |x_τ|·F_max too.  A signed length would cancel the other lines of
    // the path (M too small, feasible points cut off).
    const double drop = std::abs(x_tau) * fmax;
    const double length = drop + phi;
    if (x_tau != 0.0) {
      drops.push_back(drop);
    }
    adj[a].push_back({.to = b, .length = length});
    adj[b].push_back({.to = a, .length = length});
  }

  return g;
}

}  // namespace

CandidateKvls resolve(SystemContext& sc,
                      const ScenarioLP& scenario,
                      const StageLP& stage,
                      LinearProblem& lp,
                      const Collection<BusLP>& buses,
                      const Collection<LineLP>& lines,
                      const std::vector<bool>& switchable)
{
  const auto& elems = lines.elements();
  CandidateKvls out(elems.size());
  const auto& blocks = stage.blocks();
  const auto suid = stage.uid();
  const auto nbus = buses.elements().size();
  if (elems.empty() || blocks.empty() || nbus == 0) {
    return out;
  }

  auto graph =
      build_existing_graph(sc, scenario, stage, lp, buses, lines, switchable);
  const auto& adj = graph.adj;
  const auto& pending = graph.pending;
  auto& drops = graph.drops;

  // Sentinel-rating guard: a path bound far above the typical line drop
  // (M > 1e4 · median(|x_τ|·F)) means sentinel ratings (e.g. tmax 9900):
  // the big-M is as loose as the sentinel.  Warned at the horizon start
  // only (one line per candidate), debug elsewhere.
  constexpr double kLooseBigMRatio = 1e4;
  double median_drop = 0.0;
  if (!drops.empty()) {
    const auto mid =
        drops.begin() + static_cast<std::ptrdiff_t>(drops.size() / 2);
    std::ranges::nth_element(drops, mid);
    median_drop = *mid;
  }

  const bool integer_phase = !sc.simulation().phase_is_continuous(stage);
  const auto cname = LineLP::Element::class_name.full_name();

  for (const auto& p : pending) {
    const auto& line = elems[p.li];
    const auto cap_col = p.cap_col;
    double cmax = finite_or_inf(lp.get_col_uppb(cap_col), lp);
    // Capacity unset and no finite expansion limit: the indicator
    // u = capainst/C_max needs a finite C_max — the fallback bound (by
    // voltage, else default_expansion_capacity_bound), unless the mode
    // is `off` (then the plain equality below, as before).
    if (!std::isfinite(cmax) || cmax >= expansion_unbounded_threshold) {
      if (const auto b = line.bound_unset_expansion(
              sc, stage, lp, "the candidate KVL big-M (C_max)"))
      {
        cmax = *b;
      }
    }
    if (!std::isfinite(cmax) || cmax <= 0.0) {
      SPDLOG_WARN(
          "candidate_line_kvl_disjunctive: line '{}' has no finite "
          "capainst bound at stage {} — its KVL row stays an equality",
          line.line().name,
          suid);
      continue;
    }

    CandidateKvl cand {
        .u_col = cap_col,
        .u_coef = 1.0 / cmax,
    };

    // Integer modules (or `candidate_line_kvl_indicator = binary`): one
    // built module closes the circuit, so the build indicator is a binary
    // with capainst ≤ C_max·u (u = C/C_max would leave a partly expanded
    // line half-open).
    if (integer_phase
        && (line.line().integer_expmod.value_or(false)
            || sc.options().candidate_line_kvl_indicator()
                == CandidateKvlIndicator::binary))
    {
      const auto ctx = make_stage_context(scenario.uid(), suid);
      const auto ucol =
          sc.add_integer_col(lp,
                             IntegerVariable::key(scenario,
                                                  stage,
                                                  LineLP::Element::class_name,
                                                  line.uid(),
                                                  LineLP::KvlBuildName,
                                                  IntegerScope::Phase),
                             SparseCol {
                                 .lowb = 0.0,
                                 .uppb = 1.0,
                                 .pin_scale = true,
                                 .class_name = cname,
                                 .variable_name = LineLP::KvlBuildName,
                                 .variable_uid = line.uid(),
                                 .context = ctx,
                             },
                             IntegerDomain::Binary,
                             IntegerScope::Phase,
                             unknown_group,
                             std::span<const BlockUid> {});
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = LineLP::KvlBuildName,
              .variable_uid = line.uid(),
              .context = ctx,
          }
              .less_equal(0.0);
      row[cap_col] = 1.0;
      row[ucol] = -cmax;
      std::ignore = lp.add_row(std::move(row));
      cand.u_col = ucol;
      cand.u_coef = 1.0;
    }

    if (const auto m = line.line().kvl_big_m; m && *m > 0.0) {
      cand.big_m = *m;
    }
    // Existing-path bound on |θ_b − θ_a + φ_l|: path length + |φ_l|.
    cand.path_m = shortest_path(adj, p.a, p.b) + abs_phi_rad(line, suid);
    if (!line.line().kvl_big_m && median_drop > 0.0
        && std::isfinite(cand.path_m)
        && cand.path_m > kLooseBigMRatio * median_drop)
    {
      if (stage.is_horizon_first()) {
        SPDLOG_WARN(
            "candidate_line_kvl_disjunctive: line '{}' big-M {:.3g} rad "
            "is {:.3g}x the median line drop x*F ({:.3g} rad): sentinel "
            "flow ratings make the KVL disjunction loose; set real "
            "tmax or Line.kvl_big_m",
            line.line().name,
            cand.path_m,
            cand.path_m / median_drop,
            median_drop);
      } else {
        SPDLOG_DEBUG(
            "candidate_line_kvl_disjunctive: line '{}' stage {} loose "
            "big-M {:.3g} rad (median drop {:.3g})",
            line.line().name,
            suid,
            cand.path_m,
            median_drop);
      }
    }
    SPDLOG_DEBUG(
        "candidate_line_kvl_disjunctive: line '{}' stage {} cap={:.6g} "
        "path={:.6g} rad ({})",
        line.line().name,
        suid,
        cand.big_m,
        cand.path_m,
        cand.u_coef == 1.0 ? "binary kvlbuild" : "capainst/C_max");
    out[p.li] = cand;
  }

  return out;
}

std::vector<double> path_bounds(const SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                const LinearProblem& lp,
                                const Collection<BusLP>& buses,
                                const Collection<LineLP>& lines,
                                const std::vector<bool>& switchable)
{
  const auto& elems = lines.elements();
  std::vector<double> out(elems.size(), kInf);
  const auto nbus = buses.elements().size();
  if (elems.empty() || stage.blocks().empty() || nbus == 0) {
    return out;
  }
  const auto graph =
      build_existing_graph(sc, scenario, stage, lp, buses, lines, switchable);
  const auto suid = stage.uid();
  for (std::size_t li = 0; li < elems.size() && li < switchable.size(); ++li) {
    if (!switchable[li]) {
      continue;
    }
    const auto& line = elems[li];
    if (const auto ends = line_ends(line, buses, nbus)) {
      out[li] = shortest_path(graph.adj, ends->first, ends->second)
          + abs_phi_rad(line, suid);
    }
  }
  return out;
}

std::size_t rewrite_node_angle_rows(const SystemContext& sc,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp,
                                    const Collection<BusLP>& buses,
                                    const Collection<LineLP>& lines,
                                    const CandidateKvls& candidates)
{
  std::size_t rewritten = 0;
  const auto& elems = lines.elements();
  const double theta_max = sc.options().theta_max();
  const bool use_path =
      sc.options().kvl_big_m_mode() == KvlBigMMode::shortest_path;
  const auto cname = LineLP::Element::class_name.full_name();
  double m_min = kInf;
  double m_max = 0.0;

  for (std::size_t li = 0; li < candidates.size() && li < elems.size(); ++li) {
    const auto& cand = candidates[li];
    if (!cand) {
      continue;
    }
    const auto& line = elems[li];
    const auto& trows = line.theta_rows_at(scenario, stage);
    if (trows.empty()) {
      continue;
    }
    // Checked lookup (an unknown bus has nothing to rewrite), never an
    // unchecked `elements()[element_index(...)]`.
    const auto* const bus_a_ptr = find_bus(buses, line.bus_a_sid());
    const auto* const bus_b_ptr = find_bus(buses, line.bus_b_sid());
    if (bus_a_ptr == nullptr || bus_b_ptr == nullptr) {
      continue;
    }
    const auto& bus_a = *bus_a_ptr;
    const auto& bus_b = *bus_b_ptr;

    for (const auto& [buid, rix] : trows) {
      auto& row = lp.row_at(rix);
      if (row.lowb != row.uppb) {
        continue;  // already a disjunction (LineCommitment)
      }
      const double rhs = row.uppb;  // = −φ (0 for a controllable PST)
      // A controllable PST's angle column α is in the row (`(π/180)·α`),
      // free in its range while the line is unbuilt: M covers max|α|.
      const double pst_rad = line.pst_abs_max_rad(stage.uid());

      // Bus-angle bound: max |θ_b − θ_a − rhs| over the column bounds.
      double m_theta = (2.0 * theta_max) + std::abs(rhs) + pst_rad;
      const auto ta = bus_a.lookup_theta_col(scenario, stage, buid);
      const auto tb = bus_b.lookup_theta_col(scenario, stage, buid);
      if (ta && tb) {
        const double hi = lp.get_col_uppb(*tb) - lp.get_col_lowb(*ta) - rhs;
        const double lo = lp.get_col_lowb(*tb) - lp.get_col_uppb(*ta) - rhs;
        const double span = std::max(std::abs(hi), std::abs(lo)) + pst_rad;
        if (std::isfinite(span)) {
          m_theta = std::min(m_theta, span);
        }
      }
      const double big_m = std::min(
          {cand->big_m,
           m_theta,
           use_path ? cand->path_m : std::numeric_limits<double>::infinity()});
      const double coef = big_m * cand->u_coef;

      // −θ_a + θ_b + x_τ·f + M·u ≤ M + rhs   (the `theta` row)
      // −θ_a + θ_b + x_τ·f − M·u ≥ −M + rhs  (the `theta_minus` row)
      SparseRow lower {
          .lowb = -big_m + rhs,
          .uppb = SparseRow::DblMax,
          .cmap = row.cmap,
          .scale = row.scale,
          .post_scale = row.post_scale,
          .class_name = cname,
          .constraint_name = LineLP::ThetaMinusName,
          .variable_uid = line.uid(),
          .context = row.context,
      };
      lower[cand->u_col] = -coef;
      row[cand->u_col] = coef;
      row.uppb = big_m + rhs;
      row.lowb = -SparseRow::DblMax;
      std::ignore = lp.add_row(std::move(lower));
      ++rewritten;
      m_min = std::min(m_min, big_m);
      m_max = std::max(m_max, big_m);
    }
  }
  if (rewritten > 0 && stage.is_horizon_first()) {
    SPDLOG_INFO(
        "candidate_line_kvl_disjunctive: {} node-angle disjunction(s), "
        "big-M in [{:.4g}, {:.4g}] rad (kvl_big_m_mode={}, scenario={}, "
        "stage={})",
        rewritten,
        m_min,
        m_max,
        enum_name(sc.options().kvl_big_m_mode()),
        scenario.uid(),
        stage.uid());
  }
  return rewritten;
}

}  // namespace gtopt::kirchhoff::candidate
