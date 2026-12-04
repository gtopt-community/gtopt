/**
 * @file      ac_power_flow.cpp
 * @brief     Balanced single-phase AC power flow (sweep, compensation,
 *            Newton–Raphson); see ac_power_flow.hpp
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <utility>

#include <gtopt/ac_power_flow.hpp>

namespace gtopt::acpf
{

namespace
{

constexpr double nan_v = std::numeric_limits<double>::quiet_NaN();
constexpr double min_z = 1e-9;  // |z| floor of a zero-impedance branch

[[nodiscard]] Complex impedance(const Branch& b) noexcept
{
  Complex z {b.r, b.x};
  if (std::abs(z) < min_z) {
    z = {0.0, min_z};
  }
  return z;
}

/// Complex off-nominal ratio `tap·e^{j·shift}` of a branch.
[[nodiscard]] Complex ratio(const Branch& b) noexcept
{
  return b.shift == 0.0 ? Complex {b.tap, 0.0} : std::polar(b.tap, b.shift);
}

/// Spanning tree from the slack: tree edges (parallel circuits of equal
/// tap merged) and the non-tree (loop) branches.
struct Tree
{
  std::vector<int> order;  ///< buses in BFS order (slack first)
  std::vector<int> parent;  ///< parent bus (−1: slack / unreached)
  std::vector<Complex> z_eq;  ///< merged impedance of the parent edge
  std::vector<double> tap;  ///< tap of the parent edge (at the parent)
  std::vector<std::vector<int>> members;  ///< branches of the parent edge
  std::vector<int> loops;  ///< non-tree branches
  std::vector<bool> reached;
};

[[nodiscard]] Tree build_tree(const Network& net)
{
  const int n = net.num_buses();
  std::vector<std::vector<int>> adj(static_cast<std::size_t>(n));
  for (int k = 0; std::cmp_less(k, net.branches.size()); ++k) {
    const auto& br = net.branches[static_cast<std::size_t>(k)];
    adj[static_cast<std::size_t>(br.from)].push_back(k);
    adj[static_cast<std::size_t>(br.to)].push_back(k);
  }
  Tree t;
  const auto sz = static_cast<std::size_t>(n);
  t.parent.assign(sz, -1);
  t.z_eq.assign(sz, Complex {});
  t.tap.assign(sz, 1.0);
  t.members.assign(sz, {});
  t.reached.assign(sz, false);
  std::vector<bool> used(net.branches.size(), false);
  t.reached[static_cast<std::size_t>(net.slack)] = true;
  t.order.push_back(net.slack);
  for (std::size_t head = 0; head < t.order.size(); ++head) {
    const int u = t.order[head];
    // parallel circuits u—v grouped by far bus
    std::map<int, std::vector<int>> by_far;
    for (const int k : adj[static_cast<std::size_t>(u)]) {
      if (used[static_cast<std::size_t>(k)]) {
        continue;
      }
      const auto& br = net.branches[static_cast<std::size_t>(k)];
      const int v = br.from == u ? br.to : br.from;
      if (v == u) {
        used[static_cast<std::size_t>(k)] = true;  // self loop: ignore
        continue;
      }
      by_far[v].push_back(k);
    }
    for (auto& [v, ks] : by_far) {
      const auto vi = static_cast<std::size_t>(v);
      if (t.reached[vi]) {
        for (const int k : ks) {
          used[static_cast<std::size_t>(k)] = true;
          t.loops.push_back(k);
        }
        continue;
      }
      // tree edge u → v: the circuits oriented from u with the tap of the
      // first one; others (reversed or another tap) become loop branches
      const auto& first = net.branches[static_cast<std::size_t>(ks.front())];
      const bool fwd = first.from == u;
      const double tap = fwd ? first.tap : 1.0;
      Complex y {};
      for (const int k : ks) {
        const auto& br = net.branches[static_cast<std::size_t>(k)];
        used[static_cast<std::size_t>(k)] = true;
        const bool same = (br.from == u) == fwd
            && std::abs((fwd ? br.tap : 1.0) - tap) < 1e-12
            && (fwd || std::abs(br.tap - 1.0) < 1e-12);
        if (same) {
          y += 1.0 / impedance(br);
          t.members[vi].push_back(k);
        } else {
          t.loops.push_back(k);
        }
      }
      if (t.members[vi].empty()) {
        // only a reversed tapped branch: keep it as the tree edge
        const int k = t.loops.back();
        t.loops.pop_back();
        t.members[vi].push_back(k);
        y = 1.0 / impedance(net.branches[static_cast<std::size_t>(k)]);
      }
      t.parent[vi] = u;
      t.z_eq[vi] = 1.0 / y;
      t.tap[vi] = tap;
      t.reached[vi] = true;
      t.order.push_back(v);
    }
  }
  return t;
}

/// A tree edge whose (single) branch is reversed: its tap sits at the
/// child.  Merged edges are always oriented parent → child.
[[nodiscard]] bool reversed_tap(const Network& net, const Tree& t, int v)
{
  const auto& ms = t.members[static_cast<std::size_t>(v)];
  if (ms.size() != 1) {
    return false;
  }
  const auto& br = net.branches[static_cast<std::size_t>(ms.front())];
  return br.from == v && std::abs(br.tap - 1.0) > 1e-12;
}

/// One backward/forward sweep with extra consumed currents `j_extra`.
/// `linear`: no loads / shunts and slack at 0 (Thévenin sensitivities).
/// Returns max |ΔV|; `edge_i` gets the series current of each parent
/// edge (parent → child direction).
double sweep_once(const Network& net,
                  const Tree& t,
                  std::vector<Complex>& v,
                  const std::vector<Complex>& j_extra,
                  std::vector<Complex>& edge_i,
                  bool linear)
{
  const auto n = static_cast<std::size_t>(net.num_buses());
  std::vector<Complex> j(n, Complex {});
  for (std::size_t q = t.order.size(); q-- > 1;) {
    const auto c = static_cast<std::size_t>(t.order[q]);
    Complex cur = j[c] + j_extra[c];
    if (!linear) {
      // load current + the shunt's current jb·V (b > 0 capacitive)
      cur += std::conj(net.s_load[c] / v[c])
          + Complex {0.0, net.b_shunt[c]} * v[c];
    }
    // current through the series impedance (child side) and the parent
    // side of the ideal transformer
    const int ci = static_cast<int>(c);
    if (reversed_tap(net, t, ci)) {
      // branch child → parent with tap at the child: the impedance is on
      // the parent side; the child injects through the transformer
      const double tp =
          net.branches[static_cast<std::size_t>(t.members[c].front())].tap;
      edge_i[c] = cur * tp;  // series current (parent → child sense)
    } else {
      edge_i[c] = cur;
    }
    const auto p = static_cast<std::size_t>(t.parent[c]);
    j[p] += reversed_tap(net, t, ci) ? edge_i[c] : cur / t.tap[c];
  }
  double dv = 0.0;
  if (linear) {
    v[static_cast<std::size_t>(net.slack)] = 0.0;
  }
  for (std::size_t q = 1; q < t.order.size(); ++q) {
    const auto c = static_cast<std::size_t>(t.order[q]);
    const auto p = static_cast<std::size_t>(t.parent[c]);
    Complex nv;
    if (reversed_tap(net, t, static_cast<int>(c))) {
      const double tp =
          net.branches[static_cast<std::size_t>(t.members[c].front())].tap;
      nv = (v[p] - t.z_eq[c] * edge_i[c]) * tp;
    } else {
      nv = (v[p] / t.tap[c]) - (t.z_eq[c] * edge_i[c]);
    }
    // NaN-propagating max: std::max drops a NaN step (NaN load), and the
    // sweep then reported convergence with NaN voltages
    if (const double a = std::abs(nv - v[c]); !std::isnan(dv) && !(a <= dv)) {
      dv = a;
    }
    v[c] = nv;
  }
  return dv;
}

/// Gaussian elimination with partial pivoting, in place (A x = b).
template<typename T>
bool lu_solve(std::vector<T>& a, std::vector<T>& b, std::size_t n)
{
  for (std::size_t k = 0; k < n; ++k) {
    std::size_t piv = k;
    double best = std::abs(a[(k * n) + k]);
    for (std::size_t r = k + 1; r < n; ++r) {
      if (std::abs(a[(r * n) + k]) > best) {
        best = std::abs(a[(r * n) + k]);
        piv = r;
      }
    }
    if (!(best > 1e-300)) {
      return false;
    }
    if (piv != k) {
      for (std::size_t c = 0; c < n; ++c) {
        std::swap(a[(k * n) + c], a[(piv * n) + c]);
      }
      std::swap(b[k], b[piv]);
    }
    const T inv = T {1.0} / a[(k * n) + k];
    for (std::size_t r = k + 1; r < n; ++r) {
      const T f = a[(r * n) + k] * inv;
      if (f == T {}) {
        continue;
      }
      for (std::size_t c = k; c < n; ++c) {
        a[(r * n) + c] -= f * a[(k * n) + c];
      }
      b[r] -= f * b[k];
    }
  }
  for (std::size_t k = n; k-- > 0;) {
    T s = b[k];
    for (std::size_t c = k + 1; c < n; ++c) {
      s -= a[(k * n) + c] * b[c];
    }
    b[k] = s / a[(k * n) + k];
  }
  return true;
}

void flat_start(const Network& net, const Tree& t, std::vector<Complex>& v)
{
  v[static_cast<std::size_t>(net.slack)] = net.v_slack;
  for (std::size_t q = 1; q < t.order.size(); ++q) {
    const auto c = static_cast<std::size_t>(t.order[q]);
    const auto p = static_cast<std::size_t>(t.parent[c]);
    v[c] = reversed_tap(net, t, static_cast<int>(c)) ? v[p]
            * net.branches[static_cast<std::size_t>(t.members[c].front())].tap
                                                     : v[p] / t.tap[c];
  }
}

[[nodiscard]] std::vector<int> min_degree_order(
    const std::vector<std::vector<int>>& adj);

/// DC angles on the slack island: B'·θ = P (lossless, |V| = 1, the
/// slack takes the imbalance; B' from 1 / (x·tap), phase shifts as
/// injections, MATPOWER's DC model), solved with the builtin sparse LU
/// in minimum-degree order.  `v` keeps its flat magnitudes (PV buses at
/// their setpoint) and gets e^{jθ}.  False (v untouched) when B' is
/// singular, e.g. a zero-reactance cut set.
bool dc_start(const Network& net, const Tree& t, std::vector<Complex>& v)
{
  const auto n = static_cast<std::size_t>(net.num_buses());
  // local index: slack 0, the other reached buses 1 .. m−1
  std::vector<int> loc(n, -1);
  std::vector<int> bus;
  bus.reserve(t.order.size());
  for (const int q : t.order) {
    loc[static_cast<std::size_t>(q)] = static_cast<int>(bus.size());
    bus.push_back(q);
  }
  const auto m = bus.size();
  if (m < 2 || loc[static_cast<std::size_t>(net.slack)] != 0) {
    return false;
  }
  struct Edge
  {
    int a;
    int b;
    double y;
  };
  std::vector<Edge> edges;
  std::vector<double> rhs(m, 0.0);
  std::vector<std::vector<int>> adj(m);
  for (std::size_t q = 0; q < m; ++q) {
    rhs[q] = -net.s_load[static_cast<std::size_t>(bus[q])].real();
  }
  for (const auto& br : net.branches) {
    const int a = loc[static_cast<std::size_t>(br.from)];
    const int b = loc[static_cast<std::size_t>(br.to)];
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    const double xt = br.x * (br.tap > 0.0 ? br.tap : 1.0);
    if (!(std::abs(xt) > 1e-9)) {
      continue;
    }
    const double y = 1.0 / xt;
    edges.push_back({
        .a = a,
        .b = b,
        .y = y,
    });
    adj[static_cast<std::size_t>(a)].push_back(b);
    adj[static_cast<std::size_t>(b)].push_back(a);
    // P_ab = y·(θa − θb − shift): the shift is a fixed injection pair
    rhs[static_cast<std::size_t>(a)] += y * br.shift;
    rhs[static_cast<std::size_t>(b)] -= y * br.shift;
  }
  // unknowns: the non-slack buses in minimum-degree order
  const auto order = min_degree_order(adj);
  std::vector<int> pos(m, -1);
  for (std::size_t k = 0; k < order.size(); ++k) {
    pos[static_cast<std::size_t>(order[k])] = static_cast<int>(k);
  }
  const auto nu = static_cast<int>(order.size());
  sparse_lu::RawPatternBuilder pb(nu);
  for (int k = 0; k < nu; ++k) {
    pb.add(k, k);
  }
  for (const auto& e : edges) {
    const int pa = pos[static_cast<std::size_t>(e.a)];
    const int pbb = pos[static_cast<std::size_t>(e.b)];
    if (pa >= 0 && pbb >= 0) {
      pb.add(pa, pbb);
      pb.add(pbb, pa);
    }
  }
  IndexVector<Index> slot;
  auto pattern = pb.finish(slot);
  std::vector<double> val(pattern.nnz(), 0.0);
  Index s = nu;  // the diagonal slots first
  for (const auto& e : edges) {
    const int pa = pos[static_cast<std::size_t>(e.a)];
    const int pbb = pos[static_cast<std::size_t>(e.b)];
    if (pa >= 0) {
      val[slot[pa]] += e.y;
    }
    if (pbb >= 0) {
      val[slot[pbb]] += e.y;
    }
    if (pa >= 0 && pbb >= 0) {
      val[slot[s++]] -= e.y;
      val[slot[s++]] -= e.y;
    }
  }
  auto sym =
      sparse_lu::analyze(sparse_lu::Backend::builtin, std::move(pattern));
  if (!sym) {
    return false;
  }
  sparse_lu::Numeric num(*sym);
  std::vector<double> x(static_cast<std::size_t>(nu), 0.0);
  for (std::size_t q = 1; q < m; ++q) {
    x[static_cast<std::size_t>(pos[q])] = rhs[q];
  }
  if (!num.factor(val) || !num.solve(x)) {
    return false;
  }
  for (std::size_t q = 1; q < m; ++q) {
    const double th = x[static_cast<std::size_t>(pos[q])];
    if (!std::isfinite(th)) {
      return false;
    }
  }
  const double th0 = std::arg(v[static_cast<std::size_t>(net.slack)]);
  for (std::size_t q = 1; q < m; ++q) {
    const auto i = static_cast<std::size_t>(bus[q]);
    const double mag = net.is_pv(bus[q]) ? net.v_set[i] : std::abs(v[i]);
    v[i] = std::polar(mag, th0 + x[static_cast<std::size_t>(pos[q])]);
  }
  return true;
}

/// Warm start from `opts.v_start` when usable, else the cold start
/// (`opts.cold_start`: flat, or DC angles on the flat magnitudes).
void start(const Network& net,
           const Tree& t,
           const Options& opts,
           std::vector<Complex>& v)
{
  if (opts.v_start.size() == v.size()) {
    bool ok = true;
    for (const int q : t.order) {
      const auto vq = opts.v_start[static_cast<std::size_t>(q)];
      ok = ok && std::isfinite(vq.real()) && std::isfinite(vq.imag())
          && std::abs(vq) > 0.3;
    }
    if (ok) {
      for (const int q : t.order) {
        v[static_cast<std::size_t>(q)] =
            opts.v_start[static_cast<std::size_t>(q)];
      }
      v[static_cast<std::size_t>(net.slack)] = net.v_slack;
      return;
    }
  }
  flat_start(net, t, v);
  if (opts.cold_start == ColdStart::dc) {
    (void)dc_start(net, t, v);
  }
}

/// Re-read the impedances and taps of a prebuilt tree from `net`;
/// false when the topology does not match (rebuild the tree).
[[nodiscard]] bool refresh(Tree& t, const Network& net)
{
  for (std::size_t q = 1; q < t.order.size(); ++q) {
    const auto c = static_cast<std::size_t>(t.order[q]);
    const auto& ms = t.members[c];
    const auto& first = net.branches[static_cast<std::size_t>(ms.front())];
    const bool fwd = first.from == t.parent[c];
    const double tap = fwd ? first.tap : 1.0;
    Complex y {};
    for (const int k : ms) {
      const auto& br = net.branches[static_cast<std::size_t>(k)];
      if (ms.size() > 1 && std::abs((fwd ? br.tap : 1.0) - tap) > 1e-12) {
        return false;
      }
      y += 1.0 / impedance(br);
    }
    if (ms.size() == 1 && !fwd && std::abs(first.tap - 1.0) <= 1e-12) {
      // a reversed untapped single branch: fine either way
    }
    t.z_eq[c] = 1.0 / y;
    t.tap[c] = tap;
  }
  return true;
}

/// Same buses, slack and branch end points.
[[nodiscard]] bool same_topology(const Network& a, const Network& b)
{
  if (a.num_buses() != b.num_buses() || a.slack != b.slack
      || a.branches.size() != b.branches.size())
  {
    return false;
  }
  for (std::size_t k = 0; k < a.branches.size(); ++k) {
    if (a.branches[k].from != b.branches[k].from
        || a.branches[k].to != b.branches[k].to)
    {
      return false;
    }
  }
  return true;
}

/// Series currents (unless the sweep set them), sending-end powers and
/// terminal powers (with the charging `b`, one per branch) of every
/// branch from the bus voltages.
void branch_flows(const Network& net,
                  const std::vector<double>& charging,
                  Result& res,
                  bool have_currents)
{
  const auto m = net.branches.size();
  if (!have_currents) {
    res.current.assign(m, Complex {});
  }
  res.s_from.assign(m, Complex {});
  res.loss.assign(m, Complex {});
  res.s_from_term.assign(m, Complex {});
  res.s_to_term.assign(m, Complex {});
  for (std::size_t k = 0; k < m; ++k) {
    const auto& br = net.branches[k];
    const auto vf = res.v[static_cast<std::size_t>(br.from)];
    const auto vt = res.v[static_cast<std::size_t>(br.to)];
    if (std::isnan(vf.real()) || std::isnan(vt.real())) {
      res.current[k] = {nan_v, nan_v};
      res.s_from[k] = {nan_v, nan_v};
      res.s_from_term[k] = {nan_v, nan_v};
      res.s_to_term[k] = {nan_v, nan_v};
      continue;
    }
    const Complex vs = vf / ratio(br);
    if (!have_currents) {
      res.current[k] = (vs - vt) / impedance(br);
    }
    const Complex i = res.current[k];
    res.s_from[k] = vs * std::conj(i);
    res.loss[k] = impedance(br) * std::norm(i);
    // charging j·b/2 at each end (series side of the tap) absorbs
    // −j·(b/2)·|V|²
    const double hb = k < charging.size() ? 0.5 * charging[k] : 0.0;
    res.s_from_term[k] = res.s_from[k] - Complex {0.0, hb * std::norm(vs)};
    res.s_to_term[k] =
        -(res.s_from[k] - res.loss[k]) - Complex {0.0, hb * std::norm(vt)};
  }
}

/// Sweep with loop compensation; false when it does not converge.
bool solve_sweep(const Network& net,
                 const Tree& t,
                 const Options& opts,
                 Result& res)
{
  const auto n = static_cast<std::size_t>(net.num_buses());
  const auto nl = t.loops.size();
  std::vector<Complex> edge_i(n, Complex {});
  std::vector<Complex> j_extra(n, Complex {});
  auto& v = res.v;
  start(net, t, opts, v);

  // Breakpoint matrix D[k][m] = ∂f_k/∂I_m (one linear sweep per loop).
  std::vector<Complex> dmat(nl * nl, Complex {});
  for (std::size_t m = 0; m < nl; ++m) {
    const auto& br = net.branches[static_cast<std::size_t>(t.loops[m])];
    std::vector<Complex> pat(n, Complex {});
    pat[static_cast<std::size_t>(br.from)] += 1.0 / br.tap;
    pat[static_cast<std::size_t>(br.to)] -= 1.0;
    std::vector<Complex> dv(n, Complex {});
    std::vector<Complex> ei(n, Complex {});
    std::ignore = sweep_once(net, t, dv, pat, ei, /*linear=*/true);
    for (std::size_t k = 0; k < nl; ++k) {
      const auto& bk = net.branches[static_cast<std::size_t>(t.loops[k])];
      dmat[(k * nl) + m] = (dv[static_cast<std::size_t>(bk.from)] / bk.tap)
          - dv[static_cast<std::size_t>(bk.to)];
    }
    dmat[(m * nl) + m] -= impedance(br);
  }
  std::vector<Complex> iloop(nl, Complex {});
  for (int it = 1; it <= opts.max_iterations; ++it) {
    std::ranges::fill(j_extra, Complex {});
    for (std::size_t k = 0; k < nl; ++k) {
      const auto& br = net.branches[static_cast<std::size_t>(t.loops[k])];
      j_extra[static_cast<std::size_t>(br.from)] += iloop[k] / br.tap;
      j_extra[static_cast<std::size_t>(br.to)] -= iloop[k];
    }
    const double dv = sweep_once(net, t, v, j_extra, edge_i, /*linear=*/false);
    double fmax = 0.0;
    if (nl > 0) {
      std::vector<Complex> f(nl);
      for (std::size_t k = 0; k < nl; ++k) {
        const auto& br = net.branches[static_cast<std::size_t>(t.loops[k])];
        f[k] = (v[static_cast<std::size_t>(br.from)] / br.tap)
            - v[static_cast<std::size_t>(br.to)] - (impedance(br) * iloop[k]);
        // NaN-propagating max: a NaN mismatch must not pass the test
        if (const double a = std::abs(f[k]); !std::isnan(fmax) && !(a <= fmax))
        {
          fmax = a;
        }
      }
      auto a = dmat;
      for (auto& x : f) {
        x = -x;
      }
      if (!lu_solve(a, f, nl)) {
        res.message = "singular breakpoint matrix";
        return false;
      }
      for (std::size_t k = 0; k < nl; ++k) {
        iloop[k] += f[k];
      }
    }
    res.iterations = it;
    if (!std::isfinite(dv) || dv > 1e6 || !std::isfinite(fmax)) {
      res.message = "sweep diverged";
      return false;
    }
    if (dv < opts.tolerance && fmax < opts.tolerance) {
      // series currents: tree edges split over their parallel circuits
      // by admittance, loop branches from the compensation currents
      res.current.assign(net.branches.size(), Complex {nan_v, nan_v});
      for (std::size_t q = 1; q < t.order.size(); ++q) {
        const auto c = static_cast<std::size_t>(t.order[q]);
        const Complex yeq = 1.0 / t.z_eq[c];
        for (const int k : t.members[c]) {
          const auto& br = net.branches[static_cast<std::size_t>(k)];
          const Complex share = (1.0 / impedance(br)) / yeq;
          // edge_i is parent → child; a member oriented child → parent
          // carries it with the opposite sign
          const double sgn = br.from == t.parent[c] ? 1.0 : -1.0;
          res.current[static_cast<std::size_t>(k)] = sgn * edge_i[c] * share;
        }
      }
      for (std::size_t k = 0; k < nl; ++k) {
        res.current[static_cast<std::size_t>(t.loops[k])] = iloop[k];
      }
      return true;
    }
  }
  res.message = std::format("sweep: no convergence in {} iterations",
                            opts.max_iterations);
  return false;
}

/// Minimum-degree elimination order (Tinney scheme 2) of the nodes
/// `1 .. n−1` of an undirected graph given by adjacency lists.
[[nodiscard]] std::vector<int> min_degree_order(
    const std::vector<std::vector<int>>& adj)
{
  const auto n = adj.size();
  std::vector<std::set<int>> g(n);
  for (std::size_t i = 1; i < n; ++i) {
    for (const int k : adj[i]) {
      if (k != 0 && std::cmp_not_equal(k, i)) {
        g[i].insert(k);
      }
    }
  }
  std::set<std::pair<std::size_t, int>> by_deg;
  for (std::size_t i = 1; i < n; ++i) {
    by_deg.emplace(g[i].size(), static_cast<int>(i));
  }
  std::vector<int> order;
  order.reserve(n);
  while (!by_deg.empty()) {
    const int v = by_deg.begin()->second;
    by_deg.erase(by_deg.begin());
    order.push_back(v);
    const auto uv = static_cast<std::size_t>(v);
    const std::vector<int> nb(g[uv].begin(), g[uv].end());
    for (const int a : nb) {
      const auto ua = static_cast<std::size_t>(a);
      by_deg.erase({g[ua].size(), a});
      g[ua].erase(v);
      for (const int b : nb) {
        if (b != a) {
          g[ua].insert(b);
        }
      }
      by_deg.emplace(g[ua].size(), a);
    }
    g[uv].clear();
  }
  return order;
}

/// One Newton linear solve J Δx = f in place (f becomes Δx): the
/// workspace's sparse LU (refactor, re-pivot when that fails), else a
/// dense LU with partial pivoting up to `max_dense` unknowns.  False
/// when J is singular or the dense LU is refused; `why` then says so,
/// with the sparse LU's error (`ws.lu_error`).
bool newton_step(NewtonWorkspace& ws,
                 std::vector<double>& f,
                 int max_dense,
                 std::string& why)
{
  if (ws.numeric) {
    auto& num = *ws.numeric;
    const bool had = num.factored();
    auto r = num.refactor(ws.values);
    ++(had ? ws.refactors : ws.factors);
    if (!r && had && ws.backend != sparse_lu::Backend::builtin
        && r.error().status != sparse_lu::Status::invalid)
    {
      ++ws.repivots;
      ++ws.factors;
      r = num.factor(ws.values);
    }
    if (r) {
      ws.fill_nnz = num.fill_nnz();
      ws.peak_bytes = std::max(
          ws.peak_bytes, ws.symbolic->memory_bytes() + num.memory_bytes());
      auto s = num.solve(f);
      if (s) {
        ++ws.solves;
        return true;
      }
      ws.lu_error = std::move(s.error().message);
    } else {
      ws.lu_error = std::move(r.error().message);
    }
  }
  // a vanishing pivot (or no sparse backend): dense partial pivoting
  const auto& p = ws.symbolic ? ws.symbolic->pattern() : ws.fallback_pattern;
  const auto nu = static_cast<std::size_t>(p.n);
  const auto sparse_why =
      ws.lu_error.empty() ? std::string {"no sparse LU"} : ws.lu_error;
  // O(nu³) time and nu² doubles: refused above the cap (an
  // out_of_memory sparse LU must not turn into a larger dense one)
  if (max_dense >= 0 && std::cmp_greater(nu, max_dense)) {
    why = std::format(
        "{}; dense LU fallback refused ({} unknowns > max_dense_unknowns "
        "{})",
        sparse_why,
        nu,
        max_dense);
    return false;
  }
  ++ws.dense_fallbacks;
  std::vector<double> dense(nu * nu, 0.0);
  for (Index c = 0; c < p.n; ++c) {
    for (Index q = p.col_ptr[c]; q < p.col_ptr[c + 1]; ++q) {
      const auto r = static_cast<std::size_t>(p.row_idx[q]);
      dense[(r * nu) + static_cast<std::size_t>(c)] += ws.values[q];
    }
  }
  if (!lu_solve(dense, f, nu)) {
    why = std::format("{}; dense LU: singular", sparse_why);
    return false;
  }
  return true;
}

/// Polar Newton–Raphson on the reached buses; `res.v` is the start.
/// Unknowns: θ of every non-slack bus, |V| of every PQ bus (and λ of a
/// distributed slack); equations: P of every non-slack bus (and of the
/// slack bus when distributed), Q of every PQ bus.  Each unknown is
/// paired with one equation (θ_i ↔ P_i, |V|_i ↔ Q_i, λ ↔ P_slack), the
/// buses taken in minimum-degree order (λ last), so the Jacobian is
/// factored by a sparse LU on its diagonal; a dense LU with partial
/// pivoting takes over when a pivot vanishes.
bool solve_newton(const Network& net,
                  const Tree& t,
                  const Options& opts,
                  Result& res)
{
  res.max_mismatch = std::numeric_limits<double>::infinity();
  res.mismatch_bus = -1;
  res.best_v.clear();
  // reached buses → compact index; slack first
  const auto& order = t.order;
  const auto nb = order.size();
  std::vector<int> pos(static_cast<std::size_t>(net.num_buses()), -1);
  for (std::size_t q = 0; q < nb; ++q) {
    pos[static_cast<std::size_t>(order[q])] = static_cast<int>(q);
  }
  // sparse bus admittance matrix: diagonal + merged off-diagonals
  std::vector<Complex> ydiag(nb, Complex {});
  std::vector<std::map<int, Complex>> yoff_map(nb);
  for (const auto& br : net.branches) {
    const int a = pos[static_cast<std::size_t>(br.from)];
    const int b = pos[static_cast<std::size_t>(br.to)];
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    const Complex ys = 1.0 / impedance(br);
    const Complex r = ratio(br);
    const auto ua = static_cast<std::size_t>(a);
    const auto ub = static_cast<std::size_t>(b);
    ydiag[ua] += ys / std::norm(r);
    ydiag[ub] += ys;
    yoff_map[ua][b] -= ys / std::conj(r);
    yoff_map[ub][a] -= ys / r;
  }
  for (std::size_t q = 0; q < nb; ++q) {
    ydiag[q] += Complex {0.0, net.b_shunt[static_cast<std::size_t>(order[q])]};
  }
  std::vector<std::vector<std::pair<int, Complex>>> yoff(nb);
  std::vector<std::vector<int>> adj(nb);
  for (std::size_t q = 0; q < nb; ++q) {
    for (const auto& [k, y] : yoff_map[q]) {
      yoff[q].emplace_back(k, y);
      adj[q].push_back(k);
    }
  }
  yoff_map.clear();
  // distributed slack: normalised factors over the reached buses
  const bool dist = net.distributed();
  std::vector<double> kf(nb, 0.0);
  if (dist) {
    auto k = detail::normalised_participation(net, order);
    if (!k) {
      res.message = "no participation factor on the slack island";
      return false;
    }
    kf = std::move(*k);
  }
  // the Newton linear algebra: cached per structure in the workspace
  NewtonWorkspace local_ws {opts.linear_solver};
  NewtonWorkspace& ws = opts.workspace != nullptr ? *opts.workspace : local_ws;
  std::vector<int> key;
  key.reserve(3 + (2 * nb));
  key.push_back(static_cast<int>(nb));
  key.push_back(dist ? 1 : 0);
  for (std::size_t q = 0; q < nb; ++q) {
    key.push_back(net.is_pv(order[q]) ? 1 : 0);
  }
  for (std::size_t q = 0; q < nb; ++q) {
    key.push_back(-1 - static_cast<int>(adj[q].size()));
    key.insert(key.end(), adj[q].begin(), adj[q].end());
  }
  const bool rebuild = key != ws.key;
  if (rebuild) {
    // unknown / equation slots: θ_i ↔ P_i (ct = rp), |V|_i ↔ Q_i
    // (cv = rq) in minimum-degree bus order, λ ↔ P_slack last
    ws.key = std::move(key);
    ws.ct.assign(nb, -1);
    ws.cv.assign(nb, -1);
    ws.nu = 0;
    for (const int q : min_degree_order(adj)) {
      const auto uq = static_cast<std::size_t>(q);
      ws.ct[uq] = static_cast<int>(ws.nu++);
      if (!net.is_pv(order[uq])) {
        ws.cv[uq] = static_cast<int>(ws.nu++);
      }
    }
    ws.cl = dist ? static_cast<int>(ws.nu++) : -1;
  }
  const auto& ct = ws.ct;
  const auto& cv = ws.cv;
  const int cl = ws.cl;
  const std::size_t nu = ws.nu;
  const auto& rp = ct;
  const auto& rq = cv;
  const auto rp_of = [&](std::size_t i) { return i == 0 ? cl : rp[i]; };
  std::vector<double> vm(nb);
  std::vector<double> th(nb);
  for (std::size_t q = 0; q < nb; ++q) {
    auto vq = res.v[static_cast<std::size_t>(order[q])];
    if (!std::isfinite(vq.real()) || std::abs(vq) < 0.5) {
      vq = net.v_slack;
    }
    vm[q] = std::abs(vq);
    th[q] = std::arg(vq);
    if (net.is_pv(order[q])) {
      vm[q] = net.v_set[static_cast<std::size_t>(order[q])];
    }
  }
  vm[0] = net.v_slack;
  th[0] = 0.0;
  double lambda = 0.0;
  std::vector<Complex> vv(nb);
  std::vector<Complex> s(nb);
  std::vector<double> f(nu);
  // jac = ∂(s − k λ)/∂x, so that jac·Δx = f; `put` sees the entries in
  // an order fixed by the structure (the CSC scatter map relies on it)
  const auto assemble = [&](auto&& put)
  {
    for (std::size_t i = 0; i < nb; ++i) {
      const int pr = rp_of(i);
      const int qr = i > 0 ? rq[i] : -1;
      if (pr < 0 && qr < 0) {
        continue;
      }
      put(pr, cl, -kf[i]);
      if (i > 0) {
        const double g = ydiag[i].real();
        const double b = ydiag[i].imag();
        const double pi = s[i].real();
        const double qi = s[i].imag();
        put(pr, ct[i], -qi - (b * vm[i] * vm[i]));
        put(pr, cv[i], (pi / vm[i]) + (g * vm[i]));
        put(qr, ct[i], pi - (g * vm[i] * vm[i]));
        put(qr, cv[i], (qi / vm[i]) - (b * vm[i]));
      }
      for (const auto& [kk, y] : yoff[i]) {
        const auto k = static_cast<std::size_t>(kk);
        if (k == 0) {
          continue;
        }
        const double g = y.real();
        const double b = y.imag();
        const double tij = th[i] - th[k];
        const double cs = std::cos(tij);
        const double sn = std::sin(tij);
        put(pr, ct[k], vm[i] * vm[k] * ((g * sn) - (b * cs)));
        put(pr, cv[k], vm[i] * ((g * cs) + (b * sn)));
        put(qr, ct[k], -vm[i] * vm[k] * ((g * cs) + (b * sn)));
        put(qr, cv[k], vm[i] * ((g * sn) - (b * cs)));
      }
    }
  };
  if (rebuild) {
    sparse_lu::RawPatternBuilder pb(static_cast<int>(nu));
    assemble(
        [&](int row, int col, double /*v*/)
        {
          if (row >= 0 && col >= 0) {
            pb.add(row, col);
          }
        });
    auto pattern = pb.finish(ws.slot);
    ws.jac_nnz = pattern.nnz();
    ws.values.assign(pattern.nnz(), 0.0);
    if (ws.numeric) {
      ws.factor_seconds += ws.numeric->stats().factor_seconds;
      ws.solve_seconds += ws.numeric->stats().solve_seconds;
    }
    ws.numeric.reset();
    ws.symbolic.reset();
    ++ws.analyses;
    ws.fallback_pattern = {};
    auto sym = ws.symbolic_cache != nullptr
        ? ws.symbolic_cache->get(ws.backend, pattern, ws.lu_options)
        : sparse_lu::analyze(ws.backend, pattern, ws.lu_options);
    ws.lu_error.clear();
    if (sym) {
      ws.symbolic = *sym;
      ws.numeric.emplace(ws.symbolic);
    } else {
      ws.lu_error = std::move(sym.error().message);
      ws.fallback_pattern = std::move(pattern);  // the dense LU only
    }
  }
  for (int it = 1; it <= opts.max_iterations; ++it) {
    for (std::size_t q = 0; q < nb; ++q) {
      vv[q] = std::polar(vm[q], th[q]);
    }
    for (std::size_t i = 0; i < nb; ++i) {
      Complex acc = ydiag[i] * vv[i];
      for (const auto& [k, y] : yoff[i]) {
        acc += y * vv[static_cast<std::size_t>(k)];
      }
      s[i] = vv[i] * std::conj(acc);
    }
    double fmax = 0.0;
    std::size_t fmax_at = 0;
    // NaN-propagating max: `|f| > fmax` is false for a NaN mismatch,
    // which then passed the convergence test; the first NaN sticks
    const auto track = [&](double a, std::size_t i)
    {
      if (!std::isnan(fmax) && !(a <= fmax)) {
        fmax = a;
        fmax_at = i;
      }
    };
    for (std::size_t i = 0; i < nb; ++i) {
      const auto sl = net.s_load[static_cast<std::size_t>(order[i])];
      if (const int r = rp_of(i); r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        f[ur] = -sl.real() + (kf[i] * lambda) - s[i].real();
        track(std::abs(f[ur]), i);
      }
      if (i > 0 && rq[i] >= 0) {
        const auto ur = static_cast<std::size_t>(rq[i]);
        f[ur] = -sl.imag() - s[i].imag();
        track(std::abs(f[ur]), i);
      }
    }
    res.iterations = it;
    // diagnostics: the best iterate so far (kept when Newton fails)
    if (std::isfinite(fmax) && fmax < res.max_mismatch) {
      res.max_mismatch = fmax;
      res.mismatch_bus = order[fmax_at];
      // indexed by bus: one entry per bus (NaN off the slack island),
      // not per reached bus
      res.best_v.assign(res.v.size(), Complex {nan_v, nan_v});
      for (std::size_t q = 0; q < nb; ++q) {
        res.best_v[static_cast<std::size_t>(order[q])] = vv[q];
      }
    }
    if (fmax < opts.tolerance) {
      for (std::size_t q = 0; q < nb; ++q) {
        res.v[static_cast<std::size_t>(order[q])] = vv[q];
      }
      res.slack_p = lambda;
      return true;
    }
    if (!std::isfinite(fmax)) {
      res.message = std::format("Newton diverged at iteration {}", it);
      return false;
    }
    // the Jacobian, written straight into the LU's CSC values
    std::ranges::fill(ws.values, 0.0);
    Index at = 0;
    assemble(
        [&](int row, int col, double v)
        {
          if (row >= 0 && col >= 0) {
            ws.values[ws.slot[at++]] += v;
          }
        });
    if (std::string why; !newton_step(ws, f, opts.max_dense_unknowns, why)) {
      res.message = std::format("singular Newton Jacobian ({})", why);
      return false;
    }
    for (std::size_t i = 1; i < nb; ++i) {
      th[i] += f[static_cast<std::size_t>(ct[i])];
      if (cv[i] >= 0) {
        vm[i] += f[static_cast<std::size_t>(cv[i])];
      }
    }
    if (cl >= 0) {
      lambda += f[static_cast<std::size_t>(cl)];
    }
    for (std::size_t i = 1; i < nb; ++i) {
      if (!(vm[i] > 1e-6) || !std::isfinite(th[i])) {
        res.message = std::format(
            "Newton diverged at iteration {} (|V| <= 0 or not finite)", it);
        return false;
      }
    }
  }
  res.message = std::format("Newton: no convergence in {} iterations",
                            opts.max_iterations);
  return false;
}

/// Net injection V·conj(I) per bus from the branch list and shunts.
void bus_injections(const Network& net, Result& res)
{
  const auto n = res.v.size();
  std::vector<Complex> cur(n, Complex {});
  for (const auto& br : net.branches) {
    const auto f = static_cast<std::size_t>(br.from);
    const auto to = static_cast<std::size_t>(br.to);
    const Complex ys = 1.0 / impedance(br);
    const Complex a = ratio(br);
    cur[f] += (ys / std::norm(a) * res.v[f]) - (ys / std::conj(a) * res.v[to]);
    cur[to] += (ys * res.v[to]) - (ys / a * res.v[f]);
  }
  res.s_bus.assign(n, Complex {});
  for (std::size_t i = 0; i < n; ++i) {
    cur[i] += Complex {0.0, net.b_shunt[i]} * res.v[i];
    res.s_bus[i] = res.v[i] * std::conj(cur[i]);
  }
}

}  // namespace

Complex Result::total_loss() const
{
  Complex sum {};
  for (const auto& l : loss) {
    if (std::isfinite(l.real())) {
      sum += l;
    }
  }
  return sum;
}

namespace
{

/// PV → PQ switching of `Options::q_limits` on a converged Newton
/// point: every PV bus whose reactive generation leaves its range is
/// held at the violated limit as a PQ bus (`net` is the solver's own
/// copy) and the flow re-solved, until no PV bus violates.
bool enforce_q_limits(Network& net,
                      const Tree& t,
                      const Options& opts,
                      Result& res)
{
  const auto n = static_cast<std::size_t>(net.num_buses());
  const auto limit = [](const std::vector<double>& v, std::size_t i, double d)
  { return i < v.size() && !std::isnan(v[i]) ? v[i] : d; };
  constexpr double inf = std::numeric_limits<double>::infinity();
  res.q_limited.assign(n, 0);
  int total = res.iterations;
  for (int round = 1; round <= opts.max_q_switches; ++round) {
    bus_injections(net, res);
    bool any = false;
    for (std::size_t i = 0; i < n; ++i) {
      if (!net.is_pv(static_cast<int>(i)) || !t.reached[i]) {
        continue;
      }
      const double qg = res.s_bus[i].imag() + net.s_load[i].imag();
      const double qmax = limit(net.q_max, i, inf);
      const double qmin = limit(net.q_min, i, -inf);
      const double tol = 10.0 * opts.tolerance;
      double held = 0.0;
      if (qg > qmax + tol) {
        held = qmax;
        res.q_limited[i] = 1;
      } else if (qg < qmin - tol) {
        held = qmin;
        res.q_limited[i] = -1;
      } else {
        continue;
      }
      any = true;
      net.v_set[i] = nan_v;
      net.s_load[i] -= Complex {0.0, held};
    }
    if (!any) {
      res.iterations = total;
      return true;
    }
    res.q_switch_rounds = round;
    if (!solve_newton(net, t, opts, res)) {
      res.message = std::format(
          "after PV -> PQ switching round {}: {}", round, res.message);
      return false;
    }
    total += res.iterations;
  }
  res.iterations = total;
  res.message = std::format("Q limits: still switching after {} rounds",
                            opts.max_q_switches);
  return false;
}

Result solve_with(const Network& input,
                  const Tree* pre,
                  const Network* pre_net,
                  const Options& opts)
{
  Result res;
  const auto n = static_cast<std::size_t>(input.num_buses());
  res.v.assign(n, Complex {nan_v, nan_v});
  if (n == 0 || input.slack < 0 || std::cmp_greater_equal(input.slack, n)) {
    res.message = "no slack bus";
    return res;
  }
  if (auto err = validate(input)) {
    res.message = std::move(*err);
    return res;
  }
  // line charging → end-bus shunts (series side of the tap)
  Network net = input;
  net.b_shunt.resize(n, 0.0);
  std::vector<double> charging;
  charging.reserve(net.branches.size());
  bool shifted = false;
  for (auto& br : net.branches) {
    charging.push_back(br.b);
    shifted = shifted || br.shift != 0.0;
    if (br.b != 0.0) {
      net.b_shunt[static_cast<std::size_t>(br.from)] +=
          0.5 * br.b / (br.tap * br.tap);
      net.b_shunt[static_cast<std::size_t>(br.to)] += 0.5 * br.b;
      br.b = 0.0;
    }
  }
  bool has_pv = net.distributed();
  for (int i = 0; std::cmp_less(i, n); ++i) {
    has_pv = has_pv || net.is_pv(i);
  }
  if (has_pv && opts.method == Method::sweep) {
    res.message = "PV buses / a distributed slack need the Newton method";
    return res;
  }
  if (shifted && opts.method == Method::sweep) {
    res.message = "phase-shifting branches need the Newton method";
    return res;
  }
  has_pv = has_pv || shifted;
  Tree t;
  if (pre != nullptr && pre_net != nullptr && same_topology(net, *pre_net)) {
    t = *pre;
    if (!refresh(t, net)) {
      t = build_tree(net);
    }
  } else {
    t = build_tree(net);
  }
  res.loops = static_cast<int>(t.loops.size());
  const auto unreached = std::ranges::count(t.reached, false);
  if (unreached > 0) {
    res.message =
        std::format("{} bus(es) not connected to the slack", unreached);
  }
  for (std::size_t q = 0; q < n; ++q) {
    if (t.reached[q]) {
      res.v[q] = Complex {};
    }
  }
  bool ok = false;
  if (opts.method != Method::newton && !has_pv) {
    res.used = Method::sweep;
    ok = solve_sweep(net, t, opts, res);
  }
  if (!ok && opts.method != Method::sweep) {
    if (opts.method == Method::newton || has_pv) {
      start(net, t, opts, res.v);
    }
    res.used = Method::newton;
    const auto why = res.message;
    ok = solve_newton(net, t, opts, res);
    if (ok && !why.empty() && unreached == 0) {
      res.message = std::format("{} (Newton fallback)", why);
    } else if (!ok && !why.empty()) {
      res.message = std::format("{}; then {}", why, res.message);
    }
  }
  if (ok && opts.q_limits && res.used == Method::newton) {
    ok = enforce_q_limits(net, t, opts, res);
  }
  res.converged = ok;
  if (!ok) {
    return res;
  }
  for (std::size_t q = 0; q < n; ++q) {
    if (!t.reached[q]) {
      res.v[q] = Complex {nan_v, nan_v};
    }
  }
  branch_flows(net, charging, res, res.used == Method::sweep);
  bus_injections(net, res);
  for (std::size_t q = 0; q < n; ++q) {
    if (!t.reached[q]) {
      res.s_bus[q] = Complex {nan_v, nan_v};
    }
  }
  return res;
}

}  // namespace

std::optional<std::vector<double>> detail::normalised_participation(
    const Network& net, std::span<const int> order)
{
  std::vector<double> kf(order.size(), 0.0);
  double sum = 0.0;
  for (std::size_t q = 0; q < order.size(); ++q) {
    const auto i = static_cast<std::size_t>(order[q]);
    kf[q] = i < net.participation.size() ? std::max(0.0, net.participation[i])
                                         : 0.0;
    sum += kf[q];
  }
  // NaN factors give a NaN sum: refused as well
  if (!(sum > 0.0) || !std::isfinite(sum)) {
    return std::nullopt;
  }
  for (auto& k : kf) {
    k /= sum;
  }
  return kf;
}

std::optional<std::string> validate(const Network& net)
{
  const int n = net.num_buses();
  for (std::size_t k = 0; k < net.branches.size(); ++k) {
    const auto& br = net.branches[k];
    if (br.from < 0 || br.from >= n || br.to < 0 || br.to >= n) {
      return std::format("branch {}: end bus ({} -> {}) out of range [0, {})",
                         k,
                         br.from,
                         br.to,
                         n);
    }
  }
  return std::nullopt;
}

Result solve(const Network& net, const Options& opts)
{
  return solve_with(net, nullptr, nullptr, opts);
}

std::vector<VoltageSensitivity> voltage_sensitivities(
    const Network& net_in,
    const Result& res,
    std::span<const int> buses,
    double prune)
{
  std::vector<VoltageSensitivity> out;
  out.reserve(buses.size());
  for (const int b : buses) {
    out.push_back({.bus = b});
  }
  const auto n = static_cast<std::size_t>(net_in.num_buses());
  if (!res.converged || res.v.size() != n || net_in.slack < 0
      || std::cmp_greater_equal(net_in.slack, n) || validate(net_in))
  {
    return out;
  }
  // the solver's network: charging folded into the end-bus shunts
  Network net = net_in;
  net.b_shunt.resize(n, 0.0);
  for (auto& br : net.branches) {
    if (br.b != 0.0) {
      net.b_shunt[static_cast<std::size_t>(br.from)] +=
          0.5 * br.b / (br.tap * br.tap);
      net.b_shunt[static_cast<std::size_t>(br.to)] += 0.5 * br.b;
      br.b = 0.0;
    }
  }
  const auto t = build_tree(net);
  const auto& order = t.order;
  const auto nb = order.size();
  std::vector<int> pos(n, -1);
  for (std::size_t q = 0; q < nb; ++q) {
    pos[static_cast<std::size_t>(order[q])] = static_cast<int>(q);
  }
  std::vector<Complex> ydiag(nb, Complex {});
  std::vector<std::map<int, Complex>> yoff(nb);
  for (const auto& br : net.branches) {
    const int a = pos[static_cast<std::size_t>(br.from)];
    const int b = pos[static_cast<std::size_t>(br.to)];
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    const Complex ys = 1.0 / impedance(br);
    const Complex r = ratio(br);
    const auto ua = static_cast<std::size_t>(a);
    const auto ub = static_cast<std::size_t>(b);
    ydiag[ua] += ys / std::norm(r);
    ydiag[ub] += ys;
    yoff[ua][b] -= ys / std::conj(r);
    yoff[ub][a] -= ys / r;
  }
  for (std::size_t q = 0; q < nb; ++q) {
    ydiag[q] += Complex {0.0, net.b_shunt[static_cast<std::size_t>(order[q])]};
  }
  // final bus types: a PV bus held at a Q limit is PQ
  const auto pv = [&](std::size_t q)
  {
    const auto i = static_cast<std::size_t>(order[q]);
    return net.is_pv(order[q])
        && (i >= res.q_limited.size() || res.q_limited[i] == 0);
  };
  const bool dist = net.distributed();
  std::vector<double> kf(nb, 0.0);
  if (dist) {
    // no participation on the slack island: the Newton solve refuses
    // such a point, so there is no Jacobian to invert either
    auto k = detail::normalised_participation(net, order);
    if (!k) {
      return out;
    }
    kf = std::move(*k);
  }
  std::vector<int> ct(nb, -1);
  std::vector<int> cv(nb, -1);
  int nu = 0;
  for (std::size_t q = 1; q < nb; ++q) {
    ct[q] = nu++;
    if (!pv(q)) {
      cv[q] = nu++;
    }
  }
  const int cl = dist ? nu++ : -1;
  const auto rp_of = [&](std::size_t q) { return q == 0 ? cl : ct[q]; };
  std::vector<double> vm(nb);
  std::vector<double> th(nb);
  std::vector<Complex> vv(nb);
  for (std::size_t q = 0; q < nb; ++q) {
    vv[q] = res.v[static_cast<std::size_t>(order[q])];
    vm[q] = std::abs(vv[q]);
    th[q] = std::arg(vv[q]);
  }
  std::vector<Complex> s(nb);
  for (std::size_t i = 0; i < nb; ++i) {
    Complex acc = ydiag[i] * vv[i];
    for (const auto& [k, y] : yoff[i]) {
      acc += y * vv[static_cast<std::size_t>(k)];
    }
    s[i] = vv[i] * std::conj(acc);
  }
  // J = ∂(s − k λ)/∂x as in the Newton solve, assembled transposed
  std::vector<std::tuple<int, int, double>> trip;
  const auto put = [&](int row, int col, double v)
  {
    if (row >= 0 && col >= 0) {
      trip.emplace_back(col, row, v);
    }
  };
  for (std::size_t i = 0; i < nb; ++i) {
    const int pr = rp_of(i);
    const int qr = i > 0 ? cv[i] : -1;
    put(pr, cl, -kf[i]);
    if (i > 0) {
      const double g = ydiag[i].real();
      const double b = ydiag[i].imag();
      const double pi = s[i].real();
      const double qi = s[i].imag();
      put(pr, ct[i], -qi - (b * vm[i] * vm[i]));
      put(pr, cv[i], (pi / vm[i]) + (g * vm[i]));
      put(qr, ct[i], pi - (g * vm[i] * vm[i]));
      put(qr, cv[i], (qi / vm[i]) - (b * vm[i]));
    }
    for (const auto& [kk, y] : yoff[i]) {
      const auto k = static_cast<std::size_t>(kk);
      if (k == 0) {
        continue;
      }
      const double g = y.real();
      const double b = y.imag();
      const double tij = th[i] - th[k];
      const double cs = std::cos(tij);
      const double sn = std::sin(tij);
      put(pr, ct[k], vm[i] * vm[k] * ((g * sn) - (b * cs)));
      put(pr, cv[k], vm[i] * ((g * cs) + (b * sn)));
      put(qr, ct[k], -vm[i] * vm[k] * ((g * cs) + (b * sn)));
      put(qr, cv[k], vm[i] * ((g * sn) - (b * cs)));
    }
  }
  sparse_lu::RawPatternBuilder pb(nu);
  for (const auto& [r, c, v] : trip) {
    pb.add(r, c);
  }
  IndexVector<Index> slot;
  const auto pattern = pb.finish(slot);
  std::vector<double> values(pattern.nnz(), 0.0);
  for (const Index e : indices(slot)) {  // one slot per trip entry
    values[slot[e]] += std::get<2>(trip[e]);
  }
  auto sym = sparse_lu::analyze(sparse_lu::Backend::builtin, pattern);
  if (!sym) {
    return out;
  }
  sparse_lu::Numeric num(*sym);
  if (!num.factor(values)) {
    return out;
  }
  std::vector<double> y(static_cast<std::size_t>(nu));
  for (auto& vs : out) {
    if (vs.bus < 0 || std::cmp_greater_equal(vs.bus, n)) {
      continue;
    }
    const int q = pos[static_cast<std::size_t>(vs.bus)];
    if (q <= 0 || cv[static_cast<std::size_t>(q)] < 0) {
      continue;  // slack, PV or unreached
    }
    std::ranges::fill(y, 0.0);
    y[static_cast<std::size_t>(cv[static_cast<std::size_t>(q)])] = 1.0;
    if (!num.solve(y)) {
      continue;
    }
    double big = 0.0;
    for (const double e : y) {
      big = std::max(big, std::abs(e));
    }
    for (std::size_t j = 1; j < nb; ++j) {
      const double dp = y[static_cast<std::size_t>(ct[j])];
      const double dq = cv[j] >= 0 ? y[static_cast<std::size_t>(cv[j])] : 0.0;
      if (std::max(std::abs(dp), std::abs(dq)) > prune * big) {
        vs.terms.emplace_back(order[j], dp, dq);
      }
    }
  }
  return out;
}

struct Solver::Impl
{
  Network structure;
  Tree tree;
};

Solver::Solver(const Network& structure)
{
  auto impl = std::make_shared<Impl>();
  impl->structure = structure;
  impl->structure.s_load.clear();  // only the topology is kept
  impl->structure.s_load.resize(structure.s_load.size());
  if (structure.slack >= 0 && structure.slack < structure.num_buses()
      && !validate(structure))
  {
    impl->tree = build_tree(structure);
  } else {
    impl->structure.slack = -1;
  }
  m_impl_ = std::move(impl);
}

Result Solver::solve(const Network& net, const Options& opts) const
{
  if (m_impl_->structure.slack < 0) {
    return acpf::solve(net, opts);
  }
  return solve_with(net, &m_impl_->tree, &m_impl_->structure, opts);
}

int Solver::loops() const noexcept
{
  return static_cast<int>(m_impl_->tree.loops.size());
}

}  // namespace gtopt::acpf
