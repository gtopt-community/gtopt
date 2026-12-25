/**
 * @file      lindistflow_radiality.cpp
 * @brief     Radiality rows of the LinDistFlow model (reconfiguration)
 * @date      Fri Nov 28 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/lindistflow_radiality.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

namespace
{

constexpr std::string_view RadEdgeName {"radedge"};
constexpr std::string_view RadFlowName {"radflow"};
constexpr std::string_view RadCapName {"radcap"};
constexpr std::string_view RadNodeName {"radnode"};
constexpr std::string_view RadCountName {"radcount"};
constexpr std::string_view RadParentName {"radparent"};
constexpr std::string_view RadTreeName {"radtree"};
constexpr std::string_view RadCommName {"radcomm"};

struct Edge
{
  Uid bus_a {};
  Uid bus_b {};
  Uid uid {};  ///< first line of the bus pair (row labels)
  std::vector<LineLP::LdfStatus> lines {};
  std::vector<Uid> line_uids {};
  double f_lo {0.0};  ///< SCF flow bounds a → b
  double f_hi {0.0};
};

/// SCF flow bounds per edge (`ldf_big_m = circuit`).  On a bridge
/// with sides C and O the flow into C is the count of C's non-root
/// buses when C has no root, minus O's count when O has none, and
/// within [−nr_O, nr_C] otherwise; other edges keep ±(non-root count).
void bridge_flow_bounds(const std::map<Uid, bool>& active,
                        std::map<std::pair<Uid, Uid>, Edge>& edges)
{
  std::map<Uid, std::vector<std::pair<Uid, Edge*>>> adj;
  for (auto& [key, e] : edges) {
    adj[e.bus_a].emplace_back(e.bus_b, &e);
    adj[e.bus_b].emplace_back(e.bus_a, &e);
  }
  struct Info
  {
    int disc {-1};
    int low {0};
    int sub_nr {0};  ///< non-root buses in the DFS subtree
    int sub_r {0};  ///< roots in the DFS subtree
  };
  struct Frame
  {
    Uid v {};
    Uid parent {};
    Edge* via {};
    std::size_t next {0};
  };
  struct TreeEdge
  {
    Uid child {};
    Uid parent {};
    Edge* edge {};
  };
  std::map<Uid, Info> info;
  int clock = 0;
  for (const auto& kv : active) {
    const auto start = kv.first;
    if (info[start].disc >= 0) {
      continue;
    }
    std::vector<TreeEdge> tree;
    std::vector<Frame> stack {{.v = start}};
    info[start] = {.disc = clock, .low = clock};
    ++clock;
    while (!stack.empty()) {
      auto& fr = stack.back();
      const auto& nb = adj[fr.v];
      if (fr.next < nb.size()) {
        const auto [w, e] = nb[fr.next++];
        if (e == fr.via) {
          continue;
        }
        auto& iw = info[w];
        if (iw.disc < 0) {
          iw = {.disc = clock, .low = clock};
          ++clock;
          stack.push_back({.v = w, .parent = fr.v, .via = e});
        } else {
          info[fr.v].low = std::min(info[fr.v].low, iw.disc);
        }
        continue;
      }
      const Frame done = fr;
      stack.pop_back();
      auto& iv = info[done.v];
      const bool is_root = active.at(done.v);
      iv.sub_nr += is_root ? 0 : 1;
      iv.sub_r += is_root ? 1 : 0;
      if (!stack.empty()) {
        auto& ip = info[done.parent];
        ip.low = std::min(ip.low, iv.low);
        ip.sub_nr += iv.sub_nr;
        ip.sub_r += iv.sub_r;
        tree.push_back(
            {.child = done.v, .parent = done.parent, .edge = done.via});
      }
    }
    const int tot_nr = info[start].sub_nr;
    const int tot_r = info[start].sub_r;
    for (const auto& t : tree) {
      const auto& ic = info[t.child];
      if (ic.low <= info[t.parent].disc) {
        continue;  // on a cycle: keep ±(non-root count)
      }
      const int nr_c = ic.sub_nr;
      const int nr_o = tot_nr - nr_c;
      const bool root_c = ic.sub_r > 0;
      const bool root_o = tot_r - ic.sub_r > 0;
      if (!root_c && !root_o) {
        continue;  // no source at all: infeasible elsewhere
      }
      double lo = -nr_o;  // flow into C
      double hi = nr_c;
      if (!root_c) {
        lo = nr_c;
      } else if (!root_o) {
        hi = -nr_o;
      }
      if (t.child == t.edge->bus_b) {
        t.edge->f_lo = lo;
        t.edge->f_hi = hi;
      } else {
        t.edge->f_lo = -hi;
        t.edge->f_hi = -lo;
      }
    }
  }
}

}  // namespace

LdfRadialTree add_ldf_radiality(const SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp,
                                const Collection<BusLP>& buses,
                                const Collection<LineLP>& lines)
{
  LdfRadialTree tree;
  const auto suid = stage.uid();
  const auto ctx = make_stage_context(scenario.uid(), suid);
  const auto bus_cname = BusLP::Element::class_name.full_name();
  const auto line_cname = LineLP::Element::class_name.full_name();

  // Buses with LinDistFlow rows, and the roots among them: the source
  // buses and the buses of a meshed sector (`Bus.ldf_radial = false`),
  // which feed the radial feeders hanging from them.
  std::map<Uid, bool> active;  // uid → is root
  std::set<Uid> meshed;
  for (const auto& bus : buses.elements()) {
    if (bus.vsq_cols_at(scenario, stage).empty()) {
      continue;
    }
    const auto& b = bus.bus();
    const bool radial = b.ldf_radial.value_or(true);
    if (!radial) {
      meshed.insert(bus.uid());
    }
    // Roots: meshed-sector buses, source buses and, in the mixed
    // per-zone model, the DC-zone ends of the boundary branches.
    active[bus.uid()] = !radial || b.reference_voltage.has_value()
        || b.reference_theta.has_value() || bus.ldf_dc_zone(sc);
  }
  if (active.empty()) {
    return tree;
  }
  tree.buses = active;
  const auto n_bus = static_cast<double>(active.size());
  const auto n_src = static_cast<double>(
      std::ranges::count_if(active, [](const auto& kv) { return kv.second; }));

  // Edges: the lines of one (unordered) bus pair.
  std::map<std::pair<Uid, Uid>, Edge> edges;
  for (const auto& line : lines.elements()) {
    auto st = line.ldf_status(scenario, stage, lp);
    if (!st) {
      continue;
    }
    const auto ua = sc.element<BusLP>(line.bus_a_sid()).uid();
    const auto ub = sc.element<BusLP>(line.bus_b_sid()).uid();
    if (ua == ub || !active.contains(ua) || !active.contains(ub)
        || (meshed.contains(ua) && meshed.contains(ub)))
    {
      continue;  // a line inside a meshed sector is free to close loops
    }
    const std::pair<Uid, Uid> key = std::minmax(ua, ub);
    auto [it, inserted] = edges.try_emplace(
        key, Edge {.bus_a = ua, .bus_b = ub, .uid = line.uid()});
    it->second.lines.push_back(std::move(*st));
    it->second.line_uids.push_back(line.uid());
  }

  SparseRow count {
      .class_name = line_cname,
      .constraint_name = RadCountName,
      .variable_uid = Uid {0},
      .context = ctx,
  };
  double count_rhs = n_bus - n_src;
  std::map<Uid, SparseRow> node_rows;
  for (const auto& [uid, is_src] : active) {
    if (!is_src) {
      node_rows.emplace(uid,
                        SparseRow {
                            .class_name = bus_cname,
                            .constraint_name = RadNodeName,
                            .variable_uid = uid,
                            .context = ctx,
                        }
                            .equal(1.0));
    }
  }

  const auto& opts = sc.options();
  const auto form = opts.ldf_radiality_form();
  const bool st = form != LdfRadialityForm::scf;
  const bool scf = form != LdfRadialityForm::mcf_st;
  // SCF flow bounds: ±N (default) or per edge (`ldf_big_m = circuit`).
  const double n_nonroot = n_bus - n_src;
  const bool per_edge = opts.ldf_big_m() == LdfBigM::circuit;
  for (auto& [key, e] : edges) {
    e.f_lo = per_edge ? -n_nonroot : -n_bus;
    e.f_hi = per_edge ? n_nonroot : n_bus;
  }
  if (per_edge) {
    bridge_flow_bounds(active, edges);
  }
  std::map<Uid, SparseRow> tree_rows;
  if (st) {
    for (const auto& [uid, is_src] : active) {
      if (!is_src) {
        tree_rows.emplace(uid,
                          SparseRow {
                              .class_name = bus_cname,
                              .constraint_name = RadTreeName,
                              .variable_uid = uid,
                              .context = ctx,
                          }
                              .equal(1.0));
      }
    }
  }
  struct Arc
  {
    Uid from {};
    Uid to {};
    Uid uid {};
    int dir {0};
    ColIndex beta {};
  };
  std::vector<Arc> arcs;
  if (!scf) {
    node_rows.clear();
  }

  for (auto& [key, e] : edges) {
    // Edge status y = constant + Σ coef·col.
    LineLP::LdfStatus y;
    if (e.lines.size() == 1) {
      y = std::move(e.lines.front());
    } else {
      const auto ycol = lp.add_col({
          .lowb = 0.0,
          .uppb = 1.0,
          // `continuous_phases`: relaxed edge status in an LP phase.
          .is_integer = !sc.simulation().phase_is_continuous(stage),
          .class_name = line_cname,
          .variable_name = RadEdgeName,
          .variable_uid = e.uid,
          .context = ctx,
      });
      SparseRow upper {
          .class_name = line_cname,
          .constraint_name = RadEdgeName,
          .variable_uid = e.uid,
          .context = make_stage_context(scenario.uid(), suid),
      };
      upper[ycol] = 1.0;
      double upper_const = 0.0;
      int k = 0;
      for (const auto& s : e.lines) {
        // y ≥ s_l
        SparseRow lower {
            .class_name = line_cname,
            .constraint_name = RadEdgeName,
            .variable_uid = e.uid,
            .context = make_block_context(
                scenario.uid(), suid, make_uid<Block>(0), ++k),
        };
        lower[ycol] = 1.0;
        for (const auto& [col, coef] : s.terms) {
          lower[col] -= coef;
          upper[col] -= coef;
        }
        lower.greater_equal(s.constant);
        upper_const += s.constant;
        std::ignore = lp.add_row(std::move(lower));
      }
      upper.less_equal(upper_const);  // y ≤ Σ s_l
      std::ignore = lp.add_row(std::move(upper));
      y.terms = {{ycol, 1.0}};
    }

    for (const auto& [col, coef] : y.terms) {
      count[col] += coef;
    }
    count_rhs -= y.constant;

    // Spanning tree: directed parents β_ab + β_ba = y, none into a root.
    std::optional<ColIndex> b_ab;
    std::optional<ColIndex> b_ba;
    if (st) {
      const auto beta = [&](Uid to, int dir)
      {
        return lp.add_col({
            .lowb = 0.0,
            .uppb = active.at(to) ? 0.0 : 1.0,
            .class_name = line_cname,
            .variable_name = RadParentName,
            .variable_uid = e.uid,
            .context = make_block_context(
                scenario.uid(), suid, make_uid<Block>(0), dir),
        });
      };
      b_ab = beta(e.bus_b, 0);
      b_ba = beta(e.bus_a, 1);
      SparseRow link {
          .class_name = line_cname,
          .constraint_name = RadParentName,
          .variable_uid = e.uid,
          .context = ctx,
      };
      link[*b_ab] = 1.0;
      link[*b_ba] = 1.0;
      for (const auto& [col, coef] : y.terms) {
        link[col] -= coef;
      }
      link.equal(y.constant);
      std::ignore = lp.add_row(std::move(link));
      if (const auto it = tree_rows.find(e.bus_b); it != tree_rows.end()) {
        it->second[*b_ab] = 1.0;
      }
      if (const auto it = tree_rows.find(e.bus_a); it != tree_rows.end()) {
        it->second[*b_ba] = 1.0;
      }
      arcs.push_back({.from = e.bus_a,
                      .to = e.bus_b,
                      .uid = e.uid,
                      .dir = 0,
                      .beta = *b_ab});
      arcs.push_back({.from = e.bus_b,
                      .to = e.bus_a,
                      .uid = e.uid,
                      .dir = 1,
                      .beta = *b_ba});
    }
    tree.edges.push_back({
        .bus_a = e.bus_a,
        .bus_b = e.bus_b,
        .lines = e.line_uids,
        .beta_ab = b_ab,
        .beta_ba = b_ba,
    });
    if (!scf) {
      continue;
    }

    // Fictitious flow a → b within [f_lo, f_hi]: f ≤ U·y, −f ≤ L·y
    // (U = N = L by default), or by direction under the spanning tree.
    const double u_cap = std::max(e.f_hi, 0.0);
    const double l_cap = std::max(-e.f_lo, 0.0);
    const auto fcol = lp.add_col({
        .lowb = e.f_lo,
        .uppb = e.f_hi,
        .class_name = line_cname,
        .variable_name = RadFlowName,
        .variable_uid = e.uid,
        .context = ctx,
    });
    for (const double sgn : {1.0, -1.0}) {
      SparseRow cap {
          .class_name = line_cname,
          .constraint_name = RadCapName,
          .variable_uid = e.uid,
          .context = make_block_context(
              scenario.uid(), suid, make_uid<Block>(0), sgn > 0 ? 0 : 1),
      };
      cap[fcol] = sgn;
      const double m = sgn > 0 ? u_cap : l_cap;
      if (st) {
        cap[sgn > 0 ? *b_ab : *b_ba] = -m;
        cap.less_equal(0.0);
      } else {
        for (const auto& [col, coef] : y.terms) {
          cap[col] = -m * coef;
        }
        cap.less_equal(m * y.constant);
      }
      std::ignore = lp.add_row(std::move(cap));
    }
    if (const auto it = node_rows.find(e.bus_b); it != node_rows.end()) {
      it->second[fcol] += 1.0;
    }
    if (const auto it = node_rows.find(e.bus_a); it != node_rows.end()) {
      it->second[fcol] -= 1.0;
    }
  }

  // Multi-commodity flow: one unit of commodity k from the roots to
  // each non-root bus k, on the oriented arcs (g ≤ β).
  if (form == LdfRadialityForm::mcf_st) {
    int kidx = 0;
    for (const auto& [k, k_root] : active) {
      if (k_root) {
        continue;
      }
      const auto kuid = make_uid<Block>(kidx++);
      std::map<Uid, SparseRow> comm_rows;
      for (const auto& [i, i_root] : active) {
        if (!i_root) {
          comm_rows.emplace(
              i,
              SparseRow {
                  .class_name = bus_cname,
                  .constraint_name = RadCommName,
                  .variable_uid = i,
                  .context = make_block_context(scenario.uid(), suid, kuid, 0),
              }
                  .equal(i == k ? 1.0 : 0.0));
        }
      }
      for (const auto& arc : arcs) {
        if (active.at(arc.to)) {
          continue;  // nothing flows into a root
        }
        const auto g = lp.add_col({
            .lowb = 0.0,
            .uppb = 1.0,
            .class_name = line_cname,
            .variable_name = RadCommName,
            .variable_uid = arc.uid,
            .context = make_block_context(scenario.uid(), suid, kuid, arc.dir),
        });
        SparseRow cap {
            .class_name = line_cname,
            .constraint_name = RadCommName,
            .variable_uid = arc.uid,
            .context = make_block_context(scenario.uid(), suid, kuid, arc.dir),
        };
        cap[g] = 1.0;
        cap[arc.beta] = -1.0;
        cap.less_equal(0.0);
        std::ignore = lp.add_row(std::move(cap));
        comm_rows.at(arc.to)[g] += 1.0;
        if (const auto it = comm_rows.find(arc.from); it != comm_rows.end()) {
          it->second[g] -= 1.0;
        }
      }
      for (auto& [i, row] : comm_rows) {
        std::ignore = lp.add_row(std::move(row));
      }
    }
  }

  for (auto& [uid, row] : tree_rows) {
    std::ignore = lp.add_row(std::move(row));
  }
  for (auto& [uid, row] : node_rows) {
    std::ignore = lp.add_row(std::move(row));
  }
  count.equal(count_rhs);
  std::ignore = lp.add_row(std::move(count));
  return tree;
}

}  // namespace gtopt
