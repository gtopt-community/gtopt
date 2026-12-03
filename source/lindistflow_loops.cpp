/**
 * @file      lindistflow_loops.cpp
 * @brief     Loop (KVL) rows of the LinDistFlow model on meshed networks
 * @date      Sat Nov 28 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/lindistflow_loops.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

constexpr std::string_view LdfLoopName {"ldfloop"};
constexpr std::string_view LdfAngleName {"ldfangle"};
constexpr std::string_view LdfThetaName {"ldftheta"};

struct LoopEdge
{
  const LineLP* line {nullptr};
  std::size_t bus_a {};
  std::size_t bus_b {};
  LineLP::LdfStatus status {};
  bool fixed {true};  ///< status ≡ 1 (no disjunction)
  bool dc {false};  ///< DC-zone line (mixed model): its KVL row exists
};

/// Stamp `row = rhs`, or, when *statuses* is not empty, the disjunctive
/// pair |row − rhs| ≤ M·Σ(1 − y_l) with y_l = c_l + Σ coef·col.
std::size_t add_maybe_disjunctive(
    LinearProblem& lp,
    SparseRow row,
    double rhs,
    double m,
    const std::vector<const LineLP::LdfStatus*>& statuses,
    BlockExContext lower_ctx)
{
  if (statuses.empty()) {
    row.equal(rhs);
    std::ignore = lp.add_row(std::move(row));
    return 1;
  }
  double slack_const = 0.0;
  std::map<ColIndex, double> slack_terms;
  for (const auto* st : statuses) {
    slack_const += 1.0 - st->constant;
    for (const auto& [col, coef] : st->terms) {
      slack_terms[col] += coef;
    }
  }
  auto lower = row;
  for (const auto& [col, coef] : slack_terms) {
    row[col] += m * coef;  // row + M·Σ coef·col ≤ rhs + M·Σ(1 − c)
    lower[col] -= m * coef;
  }
  row.less_equal(rhs + (m * slack_const));
  lower.greater_equal(rhs - (m * slack_const));
  lower.context = lower_ctx;
  std::ignore = lp.add_row(std::move(row));
  std::ignore = lp.add_row(std::move(lower));
  return 2;
}

/// Scale *row* (and *rhs*, *m*) so its largest coefficient is 1;
/// false when the row is empty.
bool normalise(SparseRow& row, double& rhs, double& m)
{
  double cmax = 0.0;
  for (const auto& [col, coef] : row.cmap) {
    cmax = std::max(cmax, std::abs(coef));
  }
  if (!(cmax > 0.0)) {
    return false;
  }
  const double s = 1.0 / cmax;
  for (auto&& [col, coef] : row.cmap) {
    coef *= s;
  }
  rhs *= s;
  m *= s;
  return true;
}

}  // namespace

std::size_t add_ldf_loop_rows(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const Collection<BusLP>& buses,
                              const Collection<LineLP>& lines)
{
  namespace cb = kirchhoff::cycle_basis;
  const auto suid = stage.uid();
  const auto line_cname = LineLP::Element::class_name.full_name();
  const auto bus_cname = BusLP::Element::class_name.full_name();

  // Mixed per-zone model with DC angles: loops may run through the DC
  // zone; its buses join the graph with their DC angle columns and its
  // lines as edges that already carry their KVL rows.
  const bool mixed = sc.options().ldf_mixed()
      && sc.options().kirchhoff_mode() == KirchhoffMode::node_angle;

  // Buses with LinDistFlow rows (and DC buses with angles) → indices.
  std::map<Uid, std::size_t> bus_index;
  std::vector<const BusLP*> bus_of;
  std::vector<bool> dc_bus;
  for (const auto& bus : buses.elements()) {
    const bool dc = mixed && bus.needs_kirchhoff(sc);
    if (dc || !bus.vsq_cols_at(scenario, stage).empty()) {
      bus_index.emplace(bus.uid(), bus_of.size());
      bus_of.push_back(&bus);
      dc_bus.push_back(dc);
    }
  }
  if (bus_of.empty()) {
    return 0;
  }

  // In-service LinDistFlow lines (any status) as graph edges.
  std::vector<LoopEdge> loop_edges;
  std::vector<cb::Edge> edges;
  for (const auto& line : lines.elements()) {
    auto st = line.ldf_status(scenario, stage, lp);
    const bool dc_line = !st && mixed && line.is_active(stage);
    if (!st && !dc_line) {
      continue;
    }
    const auto ia = bus_index.find(sc.element<BusLP>(line.bus_a_sid()).uid());
    const auto ib = bus_index.find(sc.element<BusLP>(line.bus_b_sid()).uid());
    if (ia == bus_index.end() || ib == bus_index.end()
        || ia->second == ib->second
        || (dc_line && !(dc_bus[ia->second] && dc_bus[ib->second])))
    {
      continue;
    }
    if (dc_line) {
      st = LineLP::LdfStatus {.constant = 1.0};
    }
    const bool fixed = st->terms.empty() && st->constant >= 1.0;
    edges.push_back({
        .line_index = loop_edges.size(),
        .bus_a = ia->second,
        .bus_b = ib->second,
    });
    loop_edges.push_back({
        .line = &line,
        .bus_a = ia->second,
        .bus_b = ib->second,
        .status = std::move(*st),
        .fixed = fixed,
        .dc = dc_line,
    });
  }

  const auto cycles = cb::build_fundamental_cycles(bus_of.size(), edges);
  if (cycles.empty()) {
    return 0;  // radial: the balances fix every flow
  }
  std::size_t added = 0;

  if (sc.options().ldf_mesh_form() == LdfMeshForm::cycle) {
    for (const auto& [k, cycle] : enumerate(cycles)) {
      for (const auto& block : stage.blocks()) {
        const auto buid = block.uid();
        SparseRow row {
            .class_name = line_cname,
            .constraint_name = LdfLoopName,
            .variable_uid = loop_edges[cycle.front().line_index].line->uid(),
            .context = make_block_context(
                scenario.uid(), suid, buid, static_cast<int>(k)),
        };
        double rhs = 0.0;
        double big_m = 0.0;
        bool complete = true;
        std::vector<const LineLP::LdfStatus*> statuses;
        for (const auto& ce : cycle) {
          const auto& e = loop_edges[ce.line_index];
          // A loop through the DC zone needs the angle form.
          const auto* ang =
              e.dc ? nullptr : e.line->ldf_angle(scenario, stage, buid);
          if (ang == nullptr) {
            complete = false;
            break;
          }
          for (const auto& [col, coef] : ang->terms) {
            row[col] += ce.sign * coef;
          }
          // Σ ε (θ_a − θ_b) = 0 with θ_a − θ_b = drop + φ.
          rhs -= ce.sign * ang->phi_rad;
          big_m += ang->bound + std::abs(ang->phi_rad);
          if (!e.fixed) {
            statuses.push_back(&e.status);
          }
        }
        if (!complete || !normalise(row, rhs, big_m)) {
          continue;
        }
        added += add_maybe_disjunctive(
            lp,
            std::move(row),
            rhs,
            big_m,
            statuses,
            make_block_context(scenario.uid(),
                               suid,
                               buid,
                               static_cast<int>(k + cycles.size())));
      }
    }
    return added;
  }

  // ── angle form ──────────────────────────────────────────────────────
  // Meshed lines: those of some fundamental cycle; meshed buses: their
  // ends.  One bus per meshed component is pinned (its reference_theta,
  // else 0): only angle differences matter.
  std::vector<bool> meshed_line(loop_edges.size(), false);
  for (const auto& cycle : cycles) {
    for (const auto& ce : cycle) {
      meshed_line[ce.line_index] = !loop_edges[ce.line_index].dc;
    }
  }
  std::vector<std::size_t> parent(bus_of.size());
  for (std::size_t i = 0; i < parent.size(); ++i) {
    parent[i] = i;
  }
  const auto find = [&](std::size_t u)
  {
    while (parent[u] != u) {
      parent[u] = parent[parent[u]];
      u = parent[u];
    }
    return u;
  };
  std::vector<bool> meshed_bus(bus_of.size(), false);
  for (const auto& [i, e] : enumerate(loop_edges)) {
    if (!meshed_line[i]) {
      continue;
    }
    meshed_bus[e.bus_a] = meshed_bus[e.bus_b] = true;
    parent[find(e.bus_a)] = find(e.bus_b);
  }
  // pinned bus of each component: a reference bus if any, else the
  // first; none for a component touching the DC zone (its angles are
  // the DC ones).
  std::set<std::size_t> dc_root;
  for (std::size_t i = 0; i < bus_of.size(); ++i) {
    if (meshed_bus[i] && dc_bus[i]) {
      dc_root.insert(find(i));
    }
  }
  std::map<std::size_t, std::size_t> pin;  // root → bus
  for (std::size_t i = 0; i < bus_of.size(); ++i) {
    if (!meshed_bus[i] || dc_root.contains(find(i))) {
      continue;
    }
    const auto root = find(i);
    const bool is_ref = bus_of[i]->bus().reference_theta.has_value();
    auto [it, inserted] = pin.try_emplace(root, i);
    if (!inserted && is_ref
        && !bus_of[it->second]->bus().reference_theta.has_value())
    {
      it->second = i;
    }
  }

  constexpr double theta_bound = std::numbers::pi;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    std::vector<std::optional<ColIndex>> theta(bus_of.size());
    for (std::size_t i = 0; i < bus_of.size(); ++i) {
      if (!meshed_bus[i]) {
        continue;
      }
      if (dc_bus[i]) {  // the DC angle column (physical coefficients)
        const auto& tcols =
            bus_of[i]->theta_cols_at(sc, scenario, stage, lp, stage.blocks());
        if (const auto it = tcols.find(buid); it != tcols.end()) {
          theta[i] = it->second;
        }
        continue;
      }
      const auto pit = pin.find(find(i));
      const bool pinned = pit != pin.end() && pit->second == i;
      const double ref =
          pinned ? bus_of[i]->bus().reference_theta.value_or(0.0) : 0.0;
      theta[i] = lp.add_col({
          .lowb = pinned ? ref : -theta_bound,
          .uppb = pinned ? ref : theta_bound,
          .class_name = bus_cname,
          .variable_name = LdfThetaName,
          .variable_uid = bus_of[i]->uid(),
          .context = make_block_context(scenario.uid(), suid, buid),
      });
    }
    for (const auto& [i, e] : enumerate(loop_edges)) {
      if (!meshed_line[i]) {
        continue;
      }
      const auto* ang = e.line->ldf_angle(scenario, stage, buid);
      const auto theta_a = theta[e.bus_a];
      const auto theta_b = theta[e.bus_b];
      if (ang == nullptr || !theta_a || !theta_b) {
        continue;  // no flow this block: the angles stay decoupled
      }
      // θ_a − θ_b − drop = φ
      SparseRow row {
          .class_name = line_cname,
          .constraint_name = LdfAngleName,
          .variable_uid = e.line->uid(),
          .context = make_block_context(scenario.uid(), suid, buid, 0),
      };
      row[*theta_a] += 1.0;
      row[*theta_b] -= 1.0;
      for (const auto& [col, coef] : ang->terms) {
        row[col] -= coef;
      }
      std::vector<const LineLP::LdfStatus*> statuses;
      if (!e.fixed) {
        statuses.push_back(&e.status);
      }
      const double span = (dc_bus[e.bus_a] || dc_bus[e.bus_b])
          ? std::max(theta_bound, sc.options().theta_max())
          : theta_bound;
      const double big_m = (2.0 * span) + ang->bound + std::abs(ang->phi_rad);
      added += add_maybe_disjunctive(
          lp,
          std::move(row),
          ang->phi_rad,
          big_m,
          statuses,
          make_block_context(scenario.uid(), suid, buid, 1));
    }
  }
  return added;
}

}  // namespace gtopt
