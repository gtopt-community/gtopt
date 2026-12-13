// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      ac_network.cpp
 * @brief     The one planning → AC network conversion (Ω/kV → p.u.)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <ranges>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/ac_network.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::acpf
{

BusIndex::BusIndex(const SystemLP& system)
{
  const auto& buses = system.elements<BusLP>();
  m_uids_.reserve(buses.size());
  for (const auto& bus : buses) {
    const int i = static_cast<int>(m_uids_.size());
    m_by_uid_[bus.uid()] = i;
    m_by_name_[bus.bus().name] = i;
    m_uids_.push_back(bus.uid());
  }
}

int BusIndex::operator()(const SingleId& id) const
{
  if (const auto* u = std::get_if<Uid>(&id)) {
    const auto it = m_by_uid_.find(*u);
    return it == m_by_uid_.end() ? -1 : it->second;
  }
  const auto it = m_by_name_.find(std::get<Name>(id));
  return it == m_by_name_.end() ? -1 : it->second;
}

std::optional<Branch> line_branch(const LineLP& line,
                                  const StageLP& stage,
                                  const PlanningOptionsLP& opts,
                                  int from,
                                  int to,
                                  const NetworkBase& base)
{
  const auto suid = stage.uid();
  const auto xs = line.param_reactance(suid);
  const auto vopt = line.param_voltage(suid);
  if (line.kvl_kind(suid, opts) == LineKvlKind::dc) {
    return std::nullopt;  // a DC link: its flow is an injection
  }
  const double zbase = impedance_base(vopt, base);
  return Branch {
      .from = from,
      .to = to,
      .r = line.param_resistance(suid).value_or(0.0) / zbase,
      .x = xs.value_or(0.0) / zbase,
      .tap = line.param_tap_ratio(suid).value_or(1.0),
      .b = line.line().shunt_q.value_or(0.0) / base.s_base_mva,
      // A controllable PST ignores `phase_shift_deg`: its solved angle is
      // set per block by the caller (AC check `block_data`, AC-OPF).
      .shift = line.is_controllable_pst()
          ? 0.0
          : line.param_phase_shift_deg(suid).value_or(0.0) * std::numbers::pi
              / 180.0,
  };
}

bool is_zero_impedance(const Branch& br) noexcept
{
  return std::hypot(br.r, br.x) < k_min_branch_z;
}

bool is_lp_tie(const LineLP& line,
               const StageLP& stage,
               const PlanningOptionsLP& opts)
{
  return line.kvl_kind(stage.uid(), opts) == LineKvlKind::tie;
}

bool is_lp_tie(const LineLP& line,
               const StageLP& stage,
               const PlanningOptionsLP& opts,
               const Bus& bus_a,
               const Bus& bus_b)
{
  if (opts.ldf_branch(bus_a, bus_b)) {
    return line.ldf_tie(stage.uid(), opts, bus_a, bus_b);
  }
  return is_lp_tie(line, stage, opts);
}

namespace
{

/// `merge`: collapse the buses joined by zero-impedance branches.
void acnet_merge_zero_impedance(SystemNetwork& net)
{
  const auto n = net.b_shunt.size();
  std::vector<int> parent(n);
  for (std::size_t i = 0; i < n; ++i) {
    parent[i] = static_cast<int>(i);
  }
  const auto find = [&](int u)
  {
    while (parent[static_cast<std::size_t>(u)] != u) {
      auto& p = parent[static_cast<std::size_t>(u)];
      p = parent[static_cast<std::size_t>(p)];
      u = p;
    }
    return u;
  };
  const auto merges = [](const LineBranch& lb)
  { return lb.tie || is_zero_impedance(lb.br); };
  for (const auto& lb : net.branches) {
    if (merges(lb)) {
      const int a = find(lb.br.from);
      const int b = find(lb.br.to);
      if (a != b) {
        parent[static_cast<std::size_t>(std::max(a, b))] = std::min(a, b);
      }
    }
  }
  net.bus_map.resize(n);
  for (std::size_t i = 0; i < n; ++i) {
    const int r = find(static_cast<int>(i));
    net.bus_map[i] = r;
    if (std::cmp_not_equal(r, i)) {
      const auto ur = static_cast<std::size_t>(r);
      net.b_shunt[ur] += net.b_shunt[i];
      net.g_shunt[ur] += net.g_shunt[i];
      net.b_shunt[i] = 0.0;
      net.g_shunt[i] = 0.0;
    }
  }
  std::vector<LineBranch> kept;
  kept.reserve(net.branches.size());
  for (auto lb : net.branches) {
    if (merges(lb)) {
      net.merged.push_back(lb);
      continue;
    }
    lb.br.from = net.bus_map[static_cast<std::size_t>(lb.br.from)];
    lb.br.to = net.bus_map[static_cast<std::size_t>(lb.br.to)];
    if (lb.br.from != lb.br.to) {
      kept.push_back(lb);
    } else {
      net.merged.push_back(lb);  // a branch inside a merged group
    }
  }
  net.branches = std::move(kept);
}

}  // namespace

SystemNetwork network_from_system(const SystemLP& system,
                                  const StageLP& stage,
                                  const NetworkBase& base)
{
  SystemNetwork net {
      .buses = BusIndex {system},
      .base = base,
  };
  const auto& buses = system.elements<BusLP>();
  net.g_shunt.reserve(buses.size());
  for (const auto& bus : buses) {
    net.b_shunt.push_back(bus.bus().shunt_q.value_or(0.0) / base.s_base_mva);
    net.g_shunt.push_back(bus.bus().shunt_p.value_or(0.0) / base.s_base_mva);
  }
  const auto& lines = system.elements<LineLP>();
  const auto& opts = system.options();
  for (std::size_t k = 0; k < lines.size(); ++k) {
    const auto& line = lines[k];
    if (!line.is_active(stage)) {
      continue;
    }
    const int a = net.buses(line.line().bus_a);
    const int b = net.buses(line.line().bus_b);
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    auto br = line_branch(line, stage, opts, a, b, base);
    if (!br) {
      continue;
    }
    net.branches.push_back({
        .line = k,
        .br = *br,
        .vkv = line.param_voltage(stage.uid()).value_or(1.0),
        .tie = is_lp_tie(line,
                         stage,
                         opts,
                         buses[static_cast<std::size_t>(a)].bus(),
                         buses[static_cast<std::size_t>(b)].bus()),
        .orig_from = a,
        .orig_to = b,
    });
    net.zero_impedance_branches += is_zero_impedance(*br) ? 1 : 0;
  }
  if (base.zero_impedance == ZeroImpedanceMode::merge) {
    acnet_merge_zero_impedance(net);
  }
  return net;
}

namespace
{

/// Solve the dense system @p a · x = @p b in place (Gaussian elimination
/// with partial pivoting; @p a is symmetric positive definite here).
/// False when a pivot vanishes.
[[nodiscard]] bool solve_dense(std::vector<std::vector<double>>& a,
                               std::vector<double>& b)
{
  const auto n = b.size();
  for (std::size_t k = 0; k < n; ++k) {
    std::size_t piv = k;
    for (std::size_t i = k + 1; i < n; ++i) {
      if (std::abs(a[i][k]) > std::abs(a[piv][k])) {
        piv = i;
      }
    }
    if (!(std::abs(a[piv][k]) > 0.0)) {
      return false;
    }
    std::swap(a[k], a[piv]);
    std::swap(b[k], b[piv]);
    for (std::size_t i = k + 1; i < n; ++i) {
      const double f = a[i][k] / a[k][k];
      for (std::size_t j = k; j < n; ++j) {
        a[i][j] -= f * a[k][j];
      }
      b[i] -= f * b[k];
    }
  }
  for (std::size_t k = n; k-- > 0;) {
    double s = b[k];
    for (std::size_t j = k + 1; j < n; ++j) {
      s -= a[k][j] * b[j];
    }
    b[k] = s / a[k][k];
  }
  return true;
}

/// The planning end buses of a merged branch, as bus positions.
struct BranchEnds
{
  std::size_t from {};
  std::size_t to {};
};

/// The tree link of a bus in the spanning forest of the merged
/// branches: its parent bus and the merged branch to it.  Empty for the
/// root of a group (see `kirchhoff_cycle_basis.cpp`, `parent_bus`).
struct TreeLink
{
  std::size_t bus {};
  std::size_t branch {};
};

/// `merged_tie_flows` with weights: add to the tree flows @p flow the
/// circulation of every loop of merged branches (one loop per branch
/// out of the tree) so that `Σ_{e ∈ C} ε_e f_e / w_e = 0` on each loop.
/// Solved per group of merged buses (the loops of one group couple).
void split_loop_flows(std::span<const BranchEnds> ends,
                      std::span<const double> weight,
                      std::span<const std::optional<TreeLink>> up,
                      std::span<const std::size_t> order,
                      std::span<const char> in_tree,
                      std::vector<double>& flow)
{
  const auto n = up.size();
  std::vector<std::size_t> depth(n, 0);
  std::vector<std::optional<std::size_t>> root(n);
  for (const auto u : order) {
    if (const auto& link = up[u]) {
      depth[u] = depth[link->bus] + 1;
      root[u] = root[link->bus];
    } else {
      root[u] = u;
    }
  }
  // loops (one per merged branch out of the tree), grouped by root
  std::map<std::size_t, std::vector<std::vector<std::pair<std::size_t, int>>>>
      groups;
  for (const auto& [m, lb] : enumerate(ends)) {
    if (in_tree[m] != 0 || lb.from == lb.to) {
      continue;
    }
    // walk from → to over m, then back to from in the tree
    std::vector<std::pair<std::size_t, int>> cyc {{m, +1}};
    auto u = lb.to;
    auto v = lb.from;
    const auto group = root[u];
    if (!group || group != root[v]) {
      continue;
    }
    std::vector<std::pair<std::size_t, int>> down;  // LCA → from
    while (u != v) {
      // the deeper end climbs; it is never a root (u, v share one tree)
      const bool u_climbs = depth[u] >= depth[v];
      const auto& link = up[u_climbs ? u : v];
      if (!link) {
        break;
      }
      const auto& e = ends[link->branch];
      if (u_climbs) {  // u climbs: edge traversed u → parent
        cyc.emplace_back(link->branch, e.from == u ? +1 : -1);
        u = link->bus;
      } else {  // v climbs; the walk goes parent → v
        down.emplace_back(link->branch, e.to == v ? +1 : -1);
        v = link->bus;
      }
    }
    if (u != v) {
      continue;
    }
    cyc.insert(cyc.end(), down.rbegin(), down.rend());
    groups[*group].push_back(std::move(cyc));
  }
  for (auto& [r, loops] : groups) {
    std::ignore = r;
    // weights of the group: equal when one is unbounded, the 0 rule
    // when one is not positive (the LP has no split row there)
    bool finite = true;
    bool positive = true;
    for (const auto& cyc : loops) {
      for (const auto& [e, s] : cyc) {
        finite = finite && std::isfinite(weight[e]);
        positive = positive && weight[e] > 0.0;
      }
    }
    if (!positive) {
      continue;
    }
    const auto inv_w = [&](std::size_t e)
    { return finite ? 1.0 / weight[e] : 1.0; };
    const auto k = loops.size();
    std::vector<std::map<std::size_t, int>> chi(k);
    for (std::size_t c = 0; c < k; ++c) {
      for (const auto& [e, s] : loops[c]) {
        chi[c][e] += s;
      }
    }
    std::vector<std::vector<double>> a(k, std::vector<double>(k, 0.0));
    std::vector<double> b(k, 0.0);
    for (std::size_t c = 0; c < k; ++c) {
      for (const auto& [e, s] : chi[c]) {
        b[c] -= s * flow[e] * inv_w(e);
        for (std::size_t d = 0; d < k; ++d) {
          if (const auto it = chi[d].find(e); it != chi[d].end()) {
            a[c][d] += s * it->second * inv_w(e);
          }
        }
      }
    }
    if (!solve_dense(a, b)) {
      continue;
    }
    for (std::size_t c = 0; c < k; ++c) {
      for (const auto& [e, s] : chi[c]) {
        flow[e] += s * b[c];
      }
    }
  }
}

}  // namespace

std::vector<double> merged_tie_flows(std::span<const int> bus_map,
                                     std::span<const LineBranch> merged,
                                     std::span<const double> net_out,
                                     std::vector<char>* loop,
                                     std::span<const double> weight)
{
  const auto nm = merged.size();
  std::vector<double> flow(nm, 0.0);
  if (loop != nullptr) {
    loop->assign(nm, 0);
  }
  const auto n = bus_map.size();
  if (nm == 0 || n == 0 || net_out.size() < n) {
    return flow;
  }
  // the planning end buses as positions (non-negative: merged branches
  // join planning buses)
  const auto ends = merged
      | std::views::transform(
                        [](const LineBranch& lb)
                        {
                          return BranchEnds {
                              .from = static_cast<std::size_t>(lb.orig_from),
                              .to = static_cast<std::size_t>(lb.orig_to),
                          };
                        })
      | std::ranges::to<std::vector>();
  // spanning forest of the merged branches, rooted at each group's
  // representative bus (BFS); adj[u] = (neighbour bus, merged branch)
  std::vector<std::vector<std::pair<std::size_t, std::size_t>>> adj(n);
  for (const auto& [m, e] : enumerate(ends)) {
    adj[e.from].emplace_back(e.to, m);
    adj[e.to].emplace_back(e.from, m);
  }
  std::vector<std::optional<TreeLink>> up(n);
  std::vector<char> seen(n, 0);
  std::vector<char> in_tree(nm, 0);
  std::vector<std::size_t> order;
  order.reserve(n);
  for (std::size_t r = 0; r < n; ++r) {
    if (std::cmp_not_equal(bus_map[r], r) || seen[r] != 0) {
      continue;
    }
    seen[r] = 1;
    std::size_t head = order.size();
    order.push_back(r);
    while (head < order.size()) {
      const auto u = order[head++];
      for (const auto& [v, m] : adj[u]) {
        if (seen[v] != 0) {
          continue;
        }
        seen[v] = 1;
        up[v] = TreeLink {
            .bus = u,
            .branch = m,
        };
        in_tree[m] = 1;
        order.push_back(v);
      }
    }
  }
  // subtree sums, leaves first
  std::vector<double> sub(n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    sub[i] = net_out[i];
  }
  for (const auto u : std::views::reverse(order)) {
    const auto& link = up[u];
    if (!link) {
      continue;
    }
    sub[link->bus] += sub[u];
    // the subtree of u sends sub[u] towards its parent
    flow[link->branch] = ends[link->branch].from == u ? sub[u] : -sub[u];
  }
  if (loop != nullptr) {
    for (std::size_t m = 0; m < nm; ++m) {
      (*loop)[m] = in_tree[m] == 0 ? 1 : 0;
    }
  }
  if (weight.size() == nm) {
    split_loop_flows(ends, weight, up, order, in_tree, flow);
  }
  return flow;
}

bool split_bus_q(double q_bus,
                 std::span<const std::pair<double, double>> ranges,
                 std::span<double> q_out) noexcept
{
  if (q_out.size() != ranges.size()) {
    std::ranges::fill(q_out, std::numeric_limits<double>::quiet_NaN());
    return true;
  }
  std::ranges::fill(q_out, 0.0);
  if (ranges.empty()) {
    return q_bus != 0.0;
  }
  double width = 0.0;
  double low = 0.0;
  bool unbounded = false;
  for (const auto& [lo, hi] : ranges) {
    if (std::isfinite(hi - lo)) {
      width += std::max(hi - lo, 0.0);
      low += lo;
    } else {
      unbounded = true;
    }
  }
  if (!unbounded && width > 0.0) {
    const double f = (q_bus - low) / width;
    for (std::size_t k = 0; k < ranges.size(); ++k) {
      const auto [lo, hi] = ranges[k];
      q_out[k] = lo + (f * std::max(hi - lo, 0.0));
    }
    return f < 0.0 || f > 1.0;
  }
  const double share = q_bus / static_cast<double>(ranges.size());
  bool beyond = false;
  for (std::size_t k = 0; k < ranges.size(); ++k) {
    const auto [lo, hi] = ranges[k];
    q_out[k] = share;
    beyond = beyond || share < lo || share > hi;
  }
  return beyond;
}

BusQSplit split_bus_q(double q_bus,
                      std::span<const std::pair<double, double>> ranges)
{
  BusQSplit out;
  out.q.assign(ranges.size(), 0.0);
  out.beyond_limits = split_bus_q(q_bus, ranges, out.q);
  return out;
}

NetworkRow branch_row_per_unit(
    Uid uid, Uid bus_a, Uid bus_b, const Branch& br, double s_base_mva)
{
  return {
      .kind = "ac",
      .uid = uid,
      .bus_a = bus_a,
      .bus_b = bus_b,
      .r = br.r / s_base_mva,
      .x = br.x / s_base_mva,
      .b = br.b * s_base_mva,
      .tap = br.tap,
      .shift_deg = br.shift * 180.0 / std::numbers::pi,
  };
}

NetworkRow bus_row_per_unit(Uid uid,
                            double b_shunt_pu,
                            double kv,
                            double s_base_mva)
{
  return {
      .kind = "bus",
      .uid = uid,
      .b = b_shunt_pu * s_base_mva,
      .kv = kv,
  };
}

NetworkRow dc_row(Uid uid, Uid bus_a, Uid bus_b)
{
  return {
      .kind = "dc",
      .uid = uid,
      .bus_a = bus_a,
      .bus_b = bus_b,
  };
}

std::vector<NetworkRow> network_rows(const SystemLP& system,
                                     const StageLP& stage,
                                     double pu_base_mva)
{
  const NetworkBase base {.s_base_mva = 1.0, .pu_base_mva = pu_base_mva};
  const auto net = network_from_system(system, stage, base);
  const auto& buses = system.elements<BusLP>();
  const auto& uids = net.buses.uids();
  std::vector<NetworkRow> bus_rows;
  bus_rows.reserve(buses.size());
  for (std::size_t i = 0; i < buses.size(); ++i) {
    bus_rows.push_back(bus_row_per_unit(
        uids[i], net.b_shunt[i], buses[i].bus().voltage.value_or(0.0), 1.0));
  }
  std::ranges::sort(bus_rows, {}, &NetworkRow::uid);
  std::vector<NetworkRow> line_rows;
  const auto& lines = system.elements<LineLP>();
  std::vector<bool> ac(lines.size(), false);
  for (const auto& lb : net.branches) {
    ac[lb.line] = true;
    line_rows.push_back(
        branch_row_per_unit(lines[lb.line].uid(),
                            uids[static_cast<std::size_t>(lb.br.from)],
                            uids[static_cast<std::size_t>(lb.br.to)],
                            lb.br,
                            1.0));
  }
  for (std::size_t k = 0; k < lines.size(); ++k) {
    const auto& line = lines[k];
    if (ac[k] || !line.is_active(stage)) {
      continue;
    }
    const int a = net.buses(line.line().bus_a);
    const int b = net.buses(line.line().bus_b);
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    line_rows.push_back(dc_row(line.uid(),
                               uids[static_cast<std::size_t>(a)],
                               uids[static_cast<std::size_t>(b)]));
  }
  std::ranges::sort(line_rows, {}, &NetworkRow::uid);
  bus_rows.insert(bus_rows.end(), line_rows.begin(), line_rows.end());
  return bus_rows;
}

std::string canonical_row(const NetworkRow& row)
{
  const auto num = [](double v)
  {
    // −0 and 0 hash alike
    static_assert(k_network_row_digits == 7);
    return std::format("{:.6e}", v == 0.0 ? 0.0 : v);
  };
  return std::format("{} {} {} {} {} {} {} {} {} {}",
                     row.kind,
                     row.uid,
                     row.bus_a,
                     row.bus_b,
                     num(row.r),
                     num(row.x),
                     num(row.b),
                     num(row.tap),
                     num(row.shift_deg),
                     num(row.kv));
}

NetworkFingerprint network_fingerprint(const SystemLP& system,
                                       const StageLP& stage,
                                       double pu_base_mva)
{
  NetworkFingerprint fp;
  std::string text {k_network_fingerprint_header};
  text += '\n';
  for (const auto& row : network_rows(system, stage, pu_base_mva)) {
    text += canonical_row(row);
    text += '\n';
    if (row.kind == "bus") {
      ++fp.buses;
    } else if (row.kind == "ac") {
      ++fp.ac_lines;
      fp.zero_impedance_branches +=
          std::hypot(row.r, row.x) < k_min_branch_z ? 1 : 0;
    } else {
      ++fp.dc_lines;
    }
  }
  fp.sha256 = sha256_hex(std::string_view {text});
  return fp;
}

}  // namespace gtopt::acpf
