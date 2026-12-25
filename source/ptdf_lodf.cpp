/**
 * @file      ptdf_lodf.cpp
 * @brief     DC power transfer and (generalised) line outage factors
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <utility>

#include <gtopt/ptdf_lodf.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_dump.hpp>
#include <gtopt/std_compat.hpp>

namespace gtopt::ptdf
{

namespace
{

/// Union-find islands of `n` buses joined by `branches`: island id per
/// bus (numbered by lowest bus) and the island count.
[[nodiscard]] std::pair<std::vector<int>, int> find_islands(
    int n, std::span<const Branch> branches)
{
  std::vector<int> parent(static_cast<std::size_t>(n));
  std::ranges::iota(parent, 0);
  const auto root = [&](int x)
  {
    while (parent[static_cast<std::size_t>(x)] != x) {
      auto& p = parent[static_cast<std::size_t>(x)];
      p = parent[static_cast<std::size_t>(p)];
      x = p;
    }
    return x;
  };
  for (const auto& br : branches) {
    const int ra = root(br.from);
    const int rb = root(br.to);
    if (ra != rb) {
      parent[static_cast<std::size_t>(std::max(ra, rb))] = std::min(ra, rb);
    }
  }
  std::vector<int> island(static_cast<std::size_t>(n), -1);
  std::vector<int> id_of_root(static_cast<std::size_t>(n), -1);
  int count = 0;
  for (int i = 0; i < n; ++i) {
    auto& id = id_of_root[static_cast<std::size_t>(root(i))];
    if (id < 0) {
      id = count++;
    }
    island[static_cast<std::size_t>(i)] = id;
  }
  return {std::move(island), count};
}

/// Reference bus per island: the first preferred bus of the island, else
/// its lowest bus.
[[nodiscard]] std::vector<int> pick_references(std::span<const int> island,
                                               int num_islands,
                                               std::span<const int> pref)
{
  std::vector<int> ref(static_cast<std::size_t>(num_islands), -1);
  for (const int r : pref) {
    if (r >= 0 && std::cmp_less(r, island.size())) {
      auto& slot =
          ref[static_cast<std::size_t>(island[static_cast<std::size_t>(r)])];
      if (slot < 0) {
        slot = r;
      }
    }
  }
  for (std::size_t i = 0; i < island.size(); ++i) {
    auto& slot = ref[static_cast<std::size_t>(island[i])];
    if (slot < 0) {
      slot = static_cast<int>(i);
    }
  }
  return ref;
}

[[nodiscard]] std::expected<void, std::string> check_branches(
    int n, std::span<const Branch> branches)
{
  if (n < 0) {
    return std::unexpected(std::format("negative bus count {}", n));
  }
  for (const auto& [i, br] : gtopt::compat::enumerate(branches)) {
    if (br.from < 0 || br.from >= n || br.to < 0 || br.to >= n) {
      return std::unexpected(
          std::format("branch {}: terminal out of range ({} -> {}, {} buses)",
                      i,
                      br.from,
                      br.to,
                      n));
    }
    if (br.from == br.to) {
      return std::unexpected(std::format("branch {}: self loop", i));
    }
    if (!std::isfinite(br.b) || !(br.b > 0.0)) {
      return std::unexpected(std::format(
          "branch {}: susceptance must be finite and > 0 (got {})", i, br.b));
    }
  }
  return {};
}

/// Minimum-degree elimination order of the nodes of `adj` (Tinney 2).
[[nodiscard]] std::vector<int> min_degree(const std::vector<std::set<int>>& adj)
{
  auto g = adj;
  const auto n = g.size();
  std::set<std::pair<std::size_t, int>> by_deg;
  for (std::size_t i = 0; i < n; ++i) {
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

/// In-place inverse of the dense n x n row-major `a` by Gauss-Jordan with
/// partial pivoting; false when a pivot is below `tol` in magnitude.
[[nodiscard]] bool invert_dense(std::vector<double>& a,
                                std::size_t n,
                                double tol)
{
  std::vector<double> inv(n * n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    inv[(i * n) + i] = 1.0;
  }
  for (std::size_t c = 0; c < n; ++c) {
    std::size_t piv = c;
    for (std::size_t r = c + 1; r < n; ++r) {
      if (std::abs(a[(r * n) + c]) > std::abs(a[(piv * n) + c])) {
        piv = r;
      }
    }
    if (!(std::abs(a[(piv * n) + c]) > tol)) {
      return false;
    }
    if (piv != c) {
      for (std::size_t j = 0; j < n; ++j) {
        std::swap(a[(piv * n) + j], a[(c * n) + j]);
        std::swap(inv[(piv * n) + j], inv[(c * n) + j]);
      }
    }
    const double d = a[(c * n) + c];
    for (std::size_t j = 0; j < n; ++j) {
      a[(c * n) + j] /= d;
      inv[(c * n) + j] /= d;
    }
    for (std::size_t r = 0; r < n; ++r) {
      if (r == c) {
        continue;
      }
      const double f = a[(r * n) + c];
      if (f == 0.0) {
        continue;
      }
      for (std::size_t j = 0; j < n; ++j) {
        a[(r * n) + j] -= f * a[(c * n) + j];
        inv[(r * n) + j] -= f * inv[(c * n) + j];
      }
    }
  }
  a = std::move(inv);
  return true;
}

}  // namespace

struct PtdfNetwork::Impl
{
  std::vector<int> pos {};  ///< bus -> unknown index (-1: reference bus)
  int unknowns {0};
  std::optional<sparse_lu::Numeric> numeric {};
};

PtdfNetwork::PtdfNetwork() noexcept = default;
PtdfNetwork::PtdfNetwork(PtdfNetwork&&) noexcept = default;
PtdfNetwork& PtdfNetwork::operator=(PtdfNetwork&&) noexcept = default;
PtdfNetwork::~PtdfNetwork() = default;

std::expected<PtdfNetwork, std::string> PtdfNetwork::build(
    int num_buses,
    std::vector<Branch> branches,
    std::span<const int> preferred_refs)
{
  if (auto ok = check_branches(num_buses, branches); !ok) {
    return std::unexpected(std::move(ok.error()));
  }
  PtdfNetwork net;
  net.m_num_buses_ = num_buses;
  auto [island, count] = find_islands(num_buses, branches);
  net.m_island_ = std::move(island);
  net.m_num_islands_ = count;
  net.m_ref_of_island_ = pick_references(net.m_island_, count, preferred_refs);
  net.m_branches_ = std::move(branches);
  net.m_impl_ = std::make_unique<Impl>();
  auto& im = *net.m_impl_;

  // unknowns: the non-reference buses, in minimum-degree order
  const auto n = static_cast<std::size_t>(num_buses);
  std::vector<int> local(n, -1);
  std::vector<int> bus_of;
  for (std::size_t i = 0; i < n; ++i) {
    if (net.reference_of(static_cast<int>(i)) != static_cast<int>(i)) {
      local[i] = static_cast<int>(bus_of.size());
      bus_of.push_back(static_cast<int>(i));
    }
  }
  std::vector<std::set<int>> adj(bus_of.size());
  for (const auto& br : net.m_branches_) {
    const int la = local[static_cast<std::size_t>(br.from)];
    const int lb = local[static_cast<std::size_t>(br.to)];
    if (la >= 0 && lb >= 0) {
      adj[static_cast<std::size_t>(la)].insert(lb);
      adj[static_cast<std::size_t>(lb)].insert(la);
    }
  }
  const auto order = min_degree(adj);
  im.pos.assign(n, -1);
  for (std::size_t k = 0; k < order.size(); ++k) {
    im.pos[static_cast<std::size_t>(
        bus_of[static_cast<std::size_t>(order[k])])] = static_cast<int>(k);
  }
  im.unknowns = static_cast<int>(order.size());
  if (im.unknowns == 0) {
    return net;
  }

  sparse_lu::RawPatternBuilder pb(im.unknowns);
  for (int k = 0; k < im.unknowns; ++k) {
    pb.add(k, k);
  }
  for (const auto& br : net.m_branches_) {
    const int pa = im.pos[static_cast<std::size_t>(br.from)];
    const int pbb = im.pos[static_cast<std::size_t>(br.to)];
    if (pa >= 0 && pbb >= 0) {
      pb.add(pa, pbb);
      pb.add(pbb, pa);
    }
  }
  IndexVector<Index> slot;
  auto pattern = pb.finish(slot);
  std::vector<double> val(pattern.nnz(), 0.0);
  Index s = im.unknowns;  // the diagonal first
  for (const auto& br : net.m_branches_) {
    const int pa = im.pos[static_cast<std::size_t>(br.from)];
    const int pbb = im.pos[static_cast<std::size_t>(br.to)];
    if (pa >= 0) {
      val[slot[pa]] += br.b;
    }
    if (pbb >= 0) {
      val[slot[pbb]] += br.b;
    }
    if (pa >= 0 && pbb >= 0) {
      val[slot[s++]] -= br.b;
      val[slot[s++]] -= br.b;
    }
  }
  auto sym =
      sparse_lu::analyze(sparse_lu::Backend::builtin, std::move(pattern));
  if (!sym) {
    return std::unexpected(std::format("PTDF: sparse LU analysis failed: {}",
                                       sym.error().message));
  }
  im.numeric.emplace(*sym);
  if (sparse_lu::dump_enabled()) {
    sparse_lu::dump_matrix((*sym)->pattern(), val, "ptdf_reduced_b");
  }
  if (auto f = im.numeric->factor(val); !f) {
    return std::unexpected(
        std::format("PTDF: the reduced susceptance matrix is singular ({})",
                    f.error().message));
  }
  return net;
}

std::expected<void, std::string> PtdfNetwork::solve(std::vector<double>& x)
{
  auto& im = *m_impl_;
  ++m_solves_;
  if (im.unknowns == 0) {
    std::ranges::fill(x, 0.0);
    return {};
  }
  std::vector<double> y(static_cast<std::size_t>(im.unknowns), 0.0);
  for (std::size_t i = 0; i < x.size(); ++i) {
    if (const int p = im.pos[i]; p >= 0) {
      y[static_cast<std::size_t>(p)] = x[i];
    }
  }
  if (!im.numeric) {
    return std::unexpected(std::string {"PTDF: no numeric factor"});
  }
  if (auto r = im.numeric->solve(y); !r) {
    return std::unexpected(
        std::format("PTDF: sparse solve failed: {}", r.error().message));
  }
  for (std::size_t i = 0; i < x.size(); ++i) {
    const int p = im.pos[i];
    x[i] = p >= 0 ? y[static_cast<std::size_t>(p)] : 0.0;
  }
  return {};
}

std::expected<std::vector<double>, std::string> PtdfNetwork::angles(
    std::span<const double> p)
{
  if (std::cmp_not_equal(p.size(), m_num_buses_)) {
    return std::unexpected(std::format(
        "PTDF: {} injections for {} buses", p.size(), m_num_buses_));
  }
  std::vector<double> x(p.begin(), p.end());
  if (auto r = solve(x); !r) {
    return std::unexpected(std::move(r.error()));
  }
  return x;
}

std::expected<std::vector<double>, std::string> PtdfNetwork::phi_column(int k)
{
  if (k < 0 || k >= num_branches()) {
    return std::unexpected(std::format("PTDF: branch {} out of range", k));
  }
  if (const auto it = m_phi_.find(k); it != m_phi_.end()) {
    return it->second;
  }
  const auto& bk = m_branches_[static_cast<std::size_t>(k)];
  std::vector<double> y(static_cast<std::size_t>(m_num_buses_), 0.0);
  y[static_cast<std::size_t>(bk.from)] = 1.0;
  y[static_cast<std::size_t>(bk.to)] = -1.0;
  if (auto r = solve(y); !r) {
    return std::unexpected(std::move(r.error()));
  }
  std::vector<double> phi(m_branches_.size(), 0.0);
  for (std::size_t m = 0; m < m_branches_.size(); ++m) {
    const auto& bm = m_branches_[m];
    phi[m] = bm.b
        * (y[static_cast<std::size_t>(bm.from)]
           - y[static_cast<std::size_t>(bm.to)]);
  }
  return m_phi_.emplace(k, std::move(phi)).first->second;
}

std::expected<std::shared_ptr<const Glodf>, std::string> PtdfNetwork::glodf(
    std::span<const int> outaged, double island_tol)
{
  std::vector<int> key(outaged.begin(), outaged.end());
  std::ranges::sort(key);
  const auto duplicates = std::ranges::unique(key);
  key.erase(duplicates.begin(), duplicates.end());
  if (key.empty()) {
    return std::unexpected(std::string {"GLODF: empty outage set"});
  }
  if (const auto it = m_glodf_.find(key); it != m_glodf_.end()) {
    return it->second;
  }
  const auto nk = key.size();
  std::vector<std::vector<double>> cols;
  cols.reserve(nk);
  for (const int k : key) {
    auto c = phi_column(k);
    if (!c) {
      return std::unexpected(std::move(c.error()));
    }
    cols.push_back(std::move(*c));
  }
  // M = I − Φ_KK: M[i][j] = δ_ij − Φ_{k_i, k_j}
  std::vector<double> m(nk * nk, 0.0);
  for (std::size_t i = 0; i < nk; ++i) {
    for (std::size_t j = 0; j < nk; ++j) {
      m[(i * nk) + j] =
          (i == j ? 1.0 : 0.0) - cols[j][static_cast<std::size_t>(key[i])];
    }
  }
  auto g = std::make_shared<Glodf>();
  g->outaged = key;
  if (!invert_dense(m, nk, island_tol)) {
    g->islanding = true;
  } else {
    const auto nb = m_branches_.size();
    g->gamma.assign(nb * nk, 0.0);
    for (std::size_t br = 0; br < nb; ++br) {
      for (std::size_t j = 0; j < nk; ++j) {
        double v = 0.0;
        for (std::size_t i = 0; i < nk; ++i) {
          v += cols[i][br] * m[(i * nk) + j];
        }
        g->gamma[(br * nk) + j] = v;
      }
    }
  }
  std::shared_ptr<const Glodf> out = std::move(g);
  m_glodf_.emplace(std::move(key), out);
  return out;
}

std::expected<std::vector<double>, std::string> dense_ptdf(
    int num_buses,
    std::span<const Branch> branches,
    std::span<const int> preferred_refs)
{
  if (auto ok = check_branches(num_buses, branches); !ok) {
    return std::unexpected(std::move(ok.error()));
  }
  const auto [island, count] = find_islands(num_buses, branches);
  const auto ref = pick_references(island, count, preferred_refs);
  const auto n = static_cast<std::size_t>(num_buses);
  // full B with the reference rows / columns replaced by the identity
  std::vector<double> b(n * n, 0.0);
  for (const auto& br : branches) {
    const auto a = static_cast<std::size_t>(br.from);
    const auto c = static_cast<std::size_t>(br.to);
    b[(a * n) + a] += br.b;
    b[(c * n) + c] += br.b;
    b[(a * n) + c] -= br.b;
    b[(c * n) + a] -= br.b;
  }
  std::vector<bool> is_ref(n, false);
  for (const int r : ref) {
    is_ref[static_cast<std::size_t>(r)] = true;
  }
  for (std::size_t r = 0; r < n; ++r) {
    if (!is_ref[r]) {
      continue;
    }
    for (std::size_t j = 0; j < n; ++j) {
      b[(r * n) + j] = 0.0;
      b[(j * n) + r] = 0.0;
    }
    b[(r * n) + r] = 1.0;
  }
  if (!invert_dense(b, n, 1e-14)) {
    return std::unexpected(std::string {"dense PTDF: singular B"});
  }
  std::vector<double> h(branches.size() * n, 0.0);
  for (std::size_t m = 0; m < branches.size(); ++m) {
    const auto& bm = branches[m];
    for (std::size_t q = 0; q < n; ++q) {
      if (is_ref[q]) {
        continue;
      }
      h[(m * n) + q] = bm.b
          * (b[(static_cast<std::size_t>(bm.from) * n) + q]
             - b[(static_cast<std::size_t>(bm.to) * n) + q]);
    }
  }
  // B^-1 has e_r as the row of a reference bus r: H is 0 there (θ_r = 0)
  return h;
}

}  // namespace gtopt::ptdf
