/**
 * @file      reliability_radial.cpp
 * @brief     Reliability rows of a radial distribution network
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See `reliability_radial.hpp` and an internal design note §6.
 */

#include <algorithm>
#include <array>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/reliability_radial.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

namespace
{

constexpr std::string_view RelLoadName {"relload"};
constexpr std::string_view RelCustName {"relcust"};
constexpr std::string_view RelFeedLoadName {"relfeedload"};
constexpr std::string_view RelFeedCustName {"relfeedcust"};
constexpr std::string_view RelUpLoadName {"relupload"};
constexpr std::string_view RelUpCustName {"relupcust"};
constexpr std::string_view RelFirstName {"relfirst"};

using Terms = std::vector<std::pair<ColIndex, double>>;

/// One oriented arc `from → to` of an edge.
struct Arc
{
  Uid from {};
  Uid to {};
  ColIndex beta {};
  ColIndex d {};  ///< downstream load of the arc
  std::optional<ColIndex> h {};  ///< downstream customers
  int dir {0};
};

/// Edge-level quantities the per-line rows read.
struct EdgeTerms
{
  Terms load_down {};  ///< |d_e|
  Terms load_up {};  ///< δ_e
  Terms cust_down {};  ///< |h_e|
  Terms cust_up {};  ///< η_e
};

[[nodiscard]] bool replaces_line(const Line& alt, const Line& orig)
{
  if (!alt.replaces) {
    return false;
  }
  if (const auto* u = std::get_if<Uid>(&*alt.replaces)) {
    return *u == orig.uid;
  }
  return std::get<Name>(*alt.replaces) == orig.name;
}

/// The lines of one edge must never be in service together: one line,
/// or a line and its replacement alternatives (`Line.replaces`, Σα ≤ 1).
void check_exclusive(const LdfRadialEdge& edge,
                     const std::vector<const LineLP*>& elines)
{
  if (elines.size() <= 1) {
    return;
  }
  for (const auto* orig : elines) {
    const auto& o = orig->line();
    if (o.replaces) {
      continue;
    }
    const bool family = std::ranges::all_of(
        elines,
        [&](const LineLP* l)
        { return l == orig || replaces_line(l->line(), o); });
    if (family) {
      return;
    }
  }
  std::string names;
  for (const auto* l : elines) {
    names += std::format(
        "{}'{}' (uid {})", names.empty() ? "" : ", ", l->line().name, l->uid());
  }
  throw std::runtime_error(std::format(
      "reliability_mode = radial_flow: the edge between buses {} and {} has "
      "parallel circuits that can be in service together: {}.  The "
      "reliability rows model one circuit per section (a line and its "
      "`replaces` alternatives); merge the circuits into one line",
      edge.bus_a,
      edge.bus_b,
      names));
}

/// Every simple path from each end of a non-head edge to a head edge,
/// over non-root buses (`first_branch` form).  Returns, per non-head
/// edge index, the list of (head edge index, path edge indices).
using PathList = std::vector<std::pair<std::size_t, std::vector<std::size_t>>>;

[[nodiscard]] std::map<std::size_t, PathList> enumerate_paths(
    const LdfRadialTree& tree, const std::vector<bool>& usable)
{
  std::map<Uid, std::vector<std::pair<Uid, std::size_t>>> adj;
  for (std::size_t i = 0; i < tree.edges.size(); ++i) {
    if (!usable[i]) {
      continue;
    }
    const auto& e = tree.edges[i];
    adj[e.bus_a].emplace_back(e.bus_b, i);
    adj[e.bus_b].emplace_back(e.bus_a, i);
  }
  const auto is_root = [&](Uid b) { return tree.buses.at(b); };

  std::map<std::size_t, PathList> out;
  std::size_t total = 0;
  for (std::size_t l = 0; l < tree.edges.size(); ++l) {
    const auto& e = tree.edges[l];
    if (!usable[l] || is_root(e.bus_a) || is_root(e.bus_b)) {
      continue;  // head edges have no upstream
    }
    auto& paths = out[l];
    for (const auto& [start, other] :
         {std::pair {e.bus_a, e.bus_b}, std::pair {e.bus_b, e.bus_a}})
    {
      std::set<Uid> visited {start, other};
      std::vector<std::size_t> stack {l};
      const std::function<void(Uid)> dfs = [&](Uid x)
      {
        for (const auto& [y, ei] : adj[x]) {
          if (ei == l || std::ranges::contains(stack, ei)) {
            continue;
          }
          if (is_root(y)) {
            auto path = stack;
            path.push_back(ei);
            paths.emplace_back(ei, std::move(path));
            if (++total > reliability_max_paths) {
              throw std::runtime_error(std::format(
                  "reliability_upstream_form = first_branch: more than {} "
                  "paths from the sections to the head sections; use "
                  "\"feeder_label\" (the default) on this network",
                  reliability_max_paths));
            }
            continue;
          }
          if (visited.contains(y)) {
            continue;
          }
          visited.insert(y);
          stack.push_back(ei);
          dfs(y);
          stack.pop_back();
          visited.erase(y);
        }
      };
      dfs(start);
    }
  }
  return out;
}

}  // namespace

void add_reliability_radial(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            const LdfRadialTree& tree,
                            const Collection<LineLP>& lines,
                            const Collection<DemandLP>& demands,
                            Collection<ReliabilityZoneLP>& zones)
{
  ReliabilityZoneLP* zone = nullptr;
  std::optional<ReliabilityZoneLP::IndexCols> icols;
  for (auto& z : zones.elements()) {
    if (const auto c = z.index_cols(scenario, stage)) {
      zone = &z;
      icols = c;
      break;
    }
  }
  if (zone == nullptr) {
    return;  // no active zone: nothing to define (validation)
  }

  const auto suid = stage.uid();
  const auto ctx = make_stage_context(scenario.uid(), suid);
  const auto blk_ctx = [&](int k)
  { return make_block_context(scenario.uid(), suid, make_uid<Block>(0), k); };
  const auto bus_cname = BusLP::Element::class_name.full_name();
  const auto line_cname = LineLP::Element::class_name.full_name();
  const auto zone_cname = ReliabilityZoneLP::Element::class_name.full_name();
  const auto is_root = [&](Uid b) { return tree.buses.at(b); };

  // Stage-average load [MW] and customers per bus.
  std::map<Uid, double> bus_load;
  std::map<Uid, double> bus_cust;
  double total_cust = 0.0;
  for (const auto& dem : demands.elements()) {
    if (!dem.is_active(stage)) {
      continue;
    }
    const auto bu = sc.element<BusLP>(dem.bus_sid()).uid();
    if (!tree.buses.contains(bu)) {
      continue;  // not on the radial network
    }
    double energy = 0.0;
    double hours = 0.0;
    for (const auto& block : stage.blocks()) {
      energy +=
          block.duration() * dem.param_lmax(suid, block.uid()).value_or(0.0);
      hours += block.duration();
    }
    const double cust = dem.param_customers(suid);
    total_cust += cust;
    if (is_root(bu)) {
      continue;  // a source bus is never interrupted
    }
    bus_load[bu] += hours > 0.0 ? energy / hours : 0.0;
    bus_cust[bu] += cust;
  }
  double m_load = 0.0;
  double m_cust = 0.0;
  for (const auto& [b, v] : bus_load) {
    m_load += v;
  }
  for (const auto& [b, v] : bus_cust) {
    m_cust += v;
  }
  const bool with_cust = total_cust > 0.0;

  // Edges in use: both parent binaries exist and the edge joins at
  // least one non-root bus (root–root edges are forced open).
  std::vector<bool> usable(tree.edges.size(), false);
  for (std::size_t i = 0; i < tree.edges.size(); ++i) {
    const auto& e = tree.edges[i];
    if (!e.beta_ab || !e.beta_ba) {
      throw std::runtime_error(
          "reliability_mode = radial_flow needs the spanning-tree parent "
          "binaries: set model_options.ldf_radiality_form to \"st_scf\" or "
          "\"mcf_st\" (or leave it unset)");
    }
    usable[i] = !(is_root(e.bus_a) && is_root(e.bus_b));
  }

  // KCL rows of the fictitious networks (non-root buses).
  std::map<Uid, SparseRow> kcl_load;
  std::map<Uid, SparseRow> kcl_cust;
  for (const auto& [b, root] : tree.buses) {
    if (root) {
      continue;
    }
    kcl_load.emplace(b,
                     SparseRow {
                         .class_name = bus_cname,
                         .constraint_name = RelLoadName,
                         .variable_uid = b,
                         .context = ctx,
                     }
                         .equal(bus_load.contains(b) ? bus_load.at(b) : 0.0));
    if (with_cust) {
      kcl_cust.emplace(b,
                       SparseRow {
                           .class_name = bus_cname,
                           .constraint_name = RelCustName,
                           .variable_uid = b,
                           .context = ctx,
                       }
                           .equal(bus_cust.contains(b) ? bus_cust.at(b) : 0.0));
    }
  }

  // Directed downstream flows, gated by the parent binaries.
  std::vector<std::array<Arc, 2>> arcs(tree.edges.size());
  std::vector<EdgeTerms> eterms(tree.edges.size());
  const auto add_flow =
      [&](std::string_view name, Uid euid, int dir, ColIndex beta, double big_m)
  {
    const auto col = lp.add_col({
        .lowb = 0.0,
        .uppb = big_m,
        .class_name = line_cname,
        .variable_name = name,
        .variable_uid = euid,
        .context = blk_ctx(dir),
    });
    SparseRow cap {
        .class_name = line_cname,
        .constraint_name = name,
        .variable_uid = euid,
        .context = blk_ctx(dir),
    };
    cap[col] = 1.0;
    cap[beta] = -big_m;
    std::ignore = lp.add_row(std::move(cap).less_equal(0.0));
    return col;
  };
  for (std::size_t i = 0; i < tree.edges.size(); ++i) {
    if (!usable[i]) {
      continue;
    }
    const auto& e = tree.edges[i];
    const auto euid = e.lines.front();
    for (const int dir : {0, 1}) {
      const auto from = dir == 0 ? e.bus_a : e.bus_b;
      const auto to = dir == 0 ? e.bus_b : e.bus_a;
      const auto beta = dir == 0 ? *e.beta_ab : *e.beta_ba;
      Arc arc {.from = from, .to = to, .beta = beta, .dir = dir};
      arc.d = add_flow(RelLoadName, euid, dir, beta, m_load);
      if (with_cust) {
        arc.h = add_flow(RelCustName, euid, dir, beta, m_cust);
      }
      // Into `to`, out of `from`.
      if (const auto it = kcl_load.find(to); it != kcl_load.end()) {
        it->second[arc.d] += 1.0;
      }
      if (const auto it = kcl_load.find(from); it != kcl_load.end()) {
        it->second[arc.d] -= 1.0;
      }
      if (arc.h) {
        if (const auto it = kcl_cust.find(to); it != kcl_cust.end()) {
          it->second[*arc.h] += 1.0;
        }
        if (const auto it = kcl_cust.find(from); it != kcl_cust.end()) {
          it->second[*arc.h] -= 1.0;
        }
      }
      eterms[i].load_down.emplace_back(arc.d, 1.0);
      if (arc.h) {
        eterms[i].cust_down.emplace_back(*arc.h, 1.0);
      }
      arcs[i][static_cast<std::size_t>(dir)] = arc;
    }
  }
  for (auto& [b, row] : kcl_load) {
    std::ignore = lp.add_row(std::move(row));
  }
  for (auto& [b, row] : kcl_cust) {
    std::ignore = lp.add_row(std::move(row));
  }

  // `lhs ≥ rhs` / `lhs ≤ rhs` rows over a term list.
  const auto add_row = [&](std::string_view cname,
                           std::string_view name,
                           Uid ruid,
                           int k,
                           const Terms& terms,
                           double rhs,
                           bool ge)
  {
    SparseRow row {
        .class_name = cname,
        .constraint_name = name,
        .variable_uid = ruid,
        .context = blk_ctx(k),
    };
    for (const auto& [col, coef] : terms) {
      row[col] += coef;
    }
    std::ignore = lp.add_row(ge ? std::move(row).greater_equal(rhs)
                                : std::move(row).less_equal(rhs));
  };

  const auto form = sc.options().reliability_upstream_form();
  if (form == ReliabilityUpstreamForm::feeder_label) {
    // Feeder totals F (load) and G (customers) per non-root bus.
    std::map<Uid, ColIndex> feed_load;
    std::map<Uid, ColIndex> feed_cust;
    for (const auto& [b, root] : tree.buses) {
      if (root) {
        continue;
      }
      feed_load[b] = lp.add_col({
          .lowb = 0.0,
          .uppb = m_load,
          .class_name = bus_cname,
          .variable_name = RelFeedLoadName,
          .variable_uid = b,
          .context = ctx,
      });
      if (with_cust) {
        feed_cust[b] = lp.add_col({
            .lowb = 0.0,
            .uppb = m_cust,
            .class_name = bus_cname,
            .variable_name = RelFeedCustName,
            .variable_uid = b,
            .context = ctx,
        });
      }
    }
    const auto propagate = [&](const std::map<Uid, ColIndex>& feed,
                               std::string_view name,
                               const Arc& arc,
                               ColIndex flow,
                               Uid euid,
                               double big_m)
    {
      // |F_to − X| ≤ M (1 − β): X = the arc flow on a head arc, else F_from.
      const auto f_to = feed.at(arc.to);
      const auto x = is_root(arc.from) ? flow : feed.at(arc.from);
      add_row(line_cname,
              name,
              euid,
              (arc.dir * 2),
              {{f_to, 1.0}, {x, -1.0}, {arc.beta, big_m}},
              big_m,
              false);
      add_row(line_cname,
              name,
              euid,
              (arc.dir * 2) + 1,
              {{x, 1.0}, {f_to, -1.0}, {arc.beta, big_m}},
              big_m,
              false);
    };
    const auto upstream = [&](std::string_view name,
                              const Arc& arc,
                              ColIndex feed_to,
                              ColIndex flow,
                              Uid euid,
                              double big_m)
    {
      // u ≥ F_to − d − M (1 − β),  u ≥ 0
      const auto u = lp.add_col({
          .lowb = 0.0,
          .uppb = big_m,
          .class_name = line_cname,
          .variable_name = name,
          .variable_uid = euid,
          .context = blk_ctx(arc.dir),
      });
      add_row(line_cname,
              name,
              euid,
              arc.dir,
              {{u, 1.0}, {feed_to, -1.0}, {flow, 1.0}, {arc.beta, -big_m}},
              -big_m,
              true);
      return u;
    };
    for (std::size_t i = 0; i < tree.edges.size(); ++i) {
      if (!usable[i]) {
        continue;
      }
      const auto euid = tree.edges[i].lines.front();
      for (const auto& arc : arcs[i]) {
        if (is_root(arc.to)) {
          continue;  // never used (β = 0)
        }
        propagate(feed_load, RelFeedLoadName, arc, arc.d, euid, m_load);
        if (arc.h) {
          propagate(feed_cust, RelFeedCustName, arc, *arc.h, euid, m_cust);
        }
        if (is_root(arc.from)) {
          continue;  // head section: breaker, no upstream customers
        }
        eterms[i].load_up.emplace_back(
            upstream(
                RelUpLoadName, arc, feed_load.at(arc.to), arc.d, euid, m_load),
            1.0);
        if (arc.h) {
          eterms[i].cust_up.emplace_back(upstream(RelUpCustName,
                                                  arc,
                                                  feed_cust.at(arc.to),
                                                  *arc.h,
                                                  euid,
                                                  m_cust),
                                         1.0);
        }
      }
    }
  } else {
    // first_branch (Jooshaki et al., IEEE TSG 2020, (17)-(21), (31), (41)).
    const auto paths = enumerate_paths(tree, usable);
    const auto status_terms = [&](std::size_t ei)
    {
      return Terms {{*tree.edges[ei].beta_ab, 1.0},
                    {*tree.edges[ei].beta_ba, 1.0}};
    };
    for (const auto& [l, plist] : paths) {
      const auto euid = tree.edges[l].lines.front();
      const auto up_load = lp.add_col({
          .lowb = 0.0,
          .uppb = m_load,
          .class_name = line_cname,
          .variable_name = RelUpLoadName,
          .variable_uid = euid,
          .context = ctx,
      });
      eterms[l].load_up.emplace_back(up_load, 1.0);
      std::optional<ColIndex> up_cust;
      if (with_cust) {
        up_cust = lp.add_col({
            .lowb = 0.0,
            .uppb = m_cust,
            .class_name = line_cname,
            .variable_name = RelUpCustName,
            .variable_uid = euid,
            .context = ctx,
        });
        eterms[l].cust_up.emplace_back(*up_cust, 1.0);
      }
      // Σ_h z_{l,h} = y_l
      std::map<std::size_t, ColIndex> z;
      Terms sum_z;
      for (const auto& [h, path] : plist) {
        if (z.contains(h)) {
          continue;
        }
        z[h] = lp.add_col({
            .lowb = 0.0,
            .uppb = 1.0,
            .class_name = line_cname,
            .variable_name = RelFirstName,
            .variable_uid = euid,
            .context = blk_ctx(static_cast<int>(h)),
        });
        sum_z.emplace_back(z[h], 1.0);
      }
      for (const auto& [col, coef] : status_terms(l)) {
        sum_z.emplace_back(col, -coef);
      }
      SparseRow srow {
          .class_name = line_cname,
          .constraint_name = RelFirstName,
          .variable_uid = euid,
          .context = ctx,
      };
      for (const auto& [col, coef] : sum_z) {
        srow[col] += coef;
      }
      std::ignore = lp.add_row(std::move(srow).equal(0.0));
      // z_{l,h} ≥ 1 + Σ_{l' ∈ m} (y_{l'} − 1)
      int k = 0;
      for (const auto& [h, path] : plist) {
        Terms t {{z.at(h), 1.0}};
        for (const auto ei : path) {
          for (const auto& [col, coef] : status_terms(ei)) {
            t.emplace_back(col, -coef);
          }
        }
        add_row(line_cname,
                RelFirstName,
                euid,
                ++k,
                t,
                1.0 - static_cast<double>(path.size()),
                true);
      }
      // UP_l ≥ |d_h| − |d_l| − M (1 − z_{l,h}); same for customers.
      for (const auto& [h, zc] : z) {
        Terms tl {{up_load, 1.0}, {zc, -m_load}};
        for (const auto& [col, coef] : eterms[h].load_down) {
          tl.emplace_back(col, -coef);
        }
        for (const auto& [col, coef] : eterms[l].load_down) {
          tl.emplace_back(col, coef);
        }
        add_row(line_cname,
                RelUpLoadName,
                euid,
                static_cast<int>(h),
                tl,
                -m_load,
                true);
        if (up_cust) {
          Terms tc {{*up_cust, 1.0}, {zc, -m_cust}};
          for (const auto& [col, coef] : eterms[h].cust_down) {
            tc.emplace_back(col, -coef);
          }
          for (const auto& [col, coef] : eterms[l].cust_down) {
            tc.emplace_back(col, coef);
          }
          add_row(line_cname,
                  RelUpCustName,
                  euid,
                  static_cast<int>(h),
                  tc,
                  -m_cust,
                  true);
        }
      }
    }
  }

  // Per-line contributions and the index rows.
  std::map<Uid, const LineLP*> line_by_uid;
  for (const auto& line : lines.elements()) {
    line_by_uid.emplace(line.uid(), &line);
  }
  SparseRow eens_row {
      .class_name = zone_cname,
      .constraint_name = ReliabilityZoneLP::EensName,
      .variable_uid = zone->uid(),
      .context = ctx,
  };
  SparseRow saidi_row {
      .class_name = zone_cname,
      .constraint_name = ReliabilityZoneLP::SaidiName,
      .variable_uid = zone->uid(),
      .context = ctx,
  };
  SparseRow saifi_row {
      .class_name = zone_cname,
      .constraint_name = ReliabilityZoneLP::SaifiName,
      .variable_uid = zone->uid(),
      .context = ctx,
  };
  eens_row[icols->eens] = 1.0;
  saidi_row[icols->saidi] = 1.0;
  saifi_row[icols->saifi] = 1.0;
  const double inv_n = with_cust ? 1.0 / total_cust : 0.0;

  for (std::size_t i = 0; i < tree.edges.size(); ++i) {
    if (!usable[i]) {
      continue;
    }
    const auto& e = tree.edges[i];
    std::vector<const LineLP*> elines;
    elines.reserve(e.lines.size());
    for (const auto luid : e.lines) {
      elines.push_back(line_by_uid.at(luid));
    }
    check_exclusive(e, elines);

    for (const auto* line : elines) {
      const auto lam = line->param_failure_rate_yr(suid);
      if (!lam || *lam <= 0.0) {
        continue;  // perfectly reliable
      }
      const auto st = line->ldf_status(scenario, stage, lp);
      if (!st || (st->terms.empty() && st->constant <= 0.0)) {
        continue;  // never in service
      }
      const double t_r = line->param_repair_time(suid);
      const double t_sw = line->param_switching_time(suid);
      const auto luid = line->uid();

      const auto contribution = [&](std::string_view name,
                                    const Terms& down,
                                    double w_down,
                                    const Terms& up,
                                    double w_up,
                                    double big_m)
      {
        const auto col = lp.add_col({
            .lowb = 0.0,
            .class_name = line_cname,
            .variable_name = name,
            .variable_uid = luid,
            .context = ctx,
        });
        // col − w_down·|·| − w_up·(·) ≥ −M (1 − s)
        Terms t {{col, 1.0}};
        for (const auto& [c, coef] : down) {
          t.emplace_back(c, -w_down * coef);
        }
        for (const auto& [c, coef] : up) {
          t.emplace_back(c, -w_up * coef);
        }
        double rhs = 0.0;
        if (!st->terms.empty() || st->constant < 1.0) {
          for (const auto& [c, coef] : st->terms) {
            t.emplace_back(c, -big_m * coef);
          }
          rhs = -big_m * (1.0 - st->constant);
        }
        add_row(line_cname, name, luid, 0, t, rhs, true);
        return col;
      };
      const auto ens = contribution(ReliabilityZoneLP::LineEnsName,
                                    eterms[i].load_down,
                                    *lam * t_r,
                                    eterms[i].load_up,
                                    *lam * t_sw,
                                    *lam * (t_r + t_sw) * m_load);
      const auto cid = contribution(ReliabilityZoneLP::LineCidName,
                                    eterms[i].cust_down,
                                    *lam * t_r,
                                    eterms[i].cust_up,
                                    *lam * t_sw,
                                    *lam * (t_r + t_sw) * m_cust);
      const auto ci = contribution(ReliabilityZoneLP::LineCiName,
                                   eterms[i].cust_down,
                                   *lam,
                                   eterms[i].cust_up,
                                   *lam,
                                   *lam * m_cust);
      eens_row[ens] = -1.0;
      saidi_row[cid] = -inv_n;
      saifi_row[ci] = -inv_n;
      zone->set_line_cols(line->id(), scenario, stage, ens, cid, ci);
    }
  }

  const auto r_eens = lp.add_row(std::move(eens_row).equal(0.0));
  const auto r_saidi = lp.add_row(std::move(saidi_row).equal(0.0));
  const auto r_saifi = lp.add_row(std::move(saifi_row).equal(0.0));
  zone->set_index_rows(scenario, stage, r_eens, r_saidi, r_saifi);
}

}  // namespace gtopt
