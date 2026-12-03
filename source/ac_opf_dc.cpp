/**
 * @file      ac_opf_dc.cpp
 * @brief     DC-OPF start of the AC-OPF (docs/methods/ac-opf.md §2.3)
 * @date      2026-11-30
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Lossless DC-OPF on the LP plugin: columns [θ (nb) | P_g (ng) |
 * t_g (quadratic units) | s⁺ s⁻ (nb)], rows [P balance (nb) | MVA as
 * |b (θ_f − θ_t)| ≤ S̄ (rated branches) | angle difference (limited) |
 * cost tangents].  Its angles and P_g, with |V| = 1, start the AC-OPF.
 */

#include <algorithm>
#include <cmath>

#include <gtopt/ac_opf_model.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

namespace gtopt::acopf
{

namespace
{

/// Column-wise triplets → CSC.
struct Triplets
{
  std::vector<int> row;
  std::vector<int> col;
  std::vector<double> val;
  void add(int r, int c, double v)
  {
    if (v != 0.0) {
      row.push_back(r);
      col.push_back(c);
      val.push_back(v);
    }
  }
};

}  // namespace

WarmStart dc_opf_start(const acpf::Network& net,
                       const OpfData& data,
                       const Options& opts,
                       DcOpfInfo* info)
{
  if (validate(net, data)) {
    return {};
  }
  const auto m = detail::build_model(net, data, opts);
  const int nb = m.nb;
  const int ng = m.ng;
  std::vector<int> quad;
  for (int k = 0; k < ng; ++k) {
    if (m.units[static_cast<std::size_t>(k)].c2 > 0.0) {
      quad.push_back(k);
    }
  }
  const int c_p = nb;
  const int c_t = nb + ng;
  const int c_s = c_t + static_cast<int>(quad.size());
  const int ncols = c_s + (2 * nb);
  constexpr double inf = 1e30;
  std::vector<double> clb(static_cast<std::size_t>(ncols), 0.0);
  std::vector<double> cub(static_cast<std::size_t>(ncols), inf);
  std::vector<double> obj(static_cast<std::size_t>(ncols), 0.0);
  for (int i = 0; i < nb; ++i) {
    const bool ref = i == m.ref;
    clb[static_cast<std::size_t>(i)] = ref ? 0.0 : -inf;
    cub[static_cast<std::size_t>(i)] = ref ? 0.0 : inf;
  }
  for (int k = 0; k < ng; ++k) {
    const auto& u = m.units[static_cast<std::size_t>(k)];
    clb[static_cast<std::size_t>(c_p) + static_cast<std::size_t>(k)] = u.pmin;
    cub[static_cast<std::size_t>(c_p) + static_cast<std::size_t>(k)] = u.pmax;
    obj[static_cast<std::size_t>(c_p) + static_cast<std::size_t>(k)] =
        u.c2 > 0.0 ? 0.0 : u.c1;
  }
  for (std::size_t q = 0; q < quad.size(); ++q) {
    clb[static_cast<std::size_t>(c_t) + q] = -inf;
    obj[static_cast<std::size_t>(c_t) + q] = 1.0;
  }
  const double pen = detail::penalty(m, opts);
  for (int i = 0; i < 2 * nb; ++i) {
    obj[static_cast<std::size_t>(c_s) + static_cast<std::size_t>(i)] = pen;
  }
  Triplets T;
  std::vector<double> rlb;
  std::vector<double> rub;
  // P balance: Σ P_g − Σ_out b (θ_f − θ_t) + s⁺ − s⁻ = P_d + G_s
  for (int i = 0; i < nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const double d = m.pd[ui] + m.gs[ui];
    rlb.push_back(d);
    rub.push_back(d);
    T.add(i, c_s + i, 1.0);
    T.add(i, c_s + nb + i, -1.0);
  }
  for (int k = 0; k < ng; ++k) {
    T.add(m.units[static_cast<std::size_t>(k)].bus, c_p + k, 1.0);
  }
  for (const auto& b : m.br) {
    const double w = std::abs(b.bft);
    if (!(w > 0.0) || b.f == b.t) {
      continue;
    }
    T.add(b.f, b.f, -w);
    T.add(b.f, b.t, w);
    T.add(b.t, b.t, -w);
    T.add(b.t, b.f, w);
  }
  int row = nb;
  for (const auto& b : m.br) {
    const double w = std::abs(b.bft);
    if (b.rated() && w > 0.0 && b.f != b.t) {
      T.add(row, b.f, w);
      T.add(row, b.t, -w);
      rlb.push_back(-b.rate);
      rub.push_back(b.rate);
      ++row;
    }
    if (b.angle_limited() && b.f != b.t) {
      T.add(row, b.f, 1.0);
      T.add(row, b.t, -1.0);
      rlb.push_back(b.amin > -1e10 ? b.amin : -inf);
      rub.push_back(b.amax < 1e10 ? b.amax : inf);
      ++row;
    }
  }
  // outer approximation of c1 P + c2 P²: t ≥ c1 P + c2 (2 p_j P − p_j²)
  const int n_tan = std::max(opts.cost_tangents, 1) * 3;
  for (std::size_t q = 0; q < quad.size(); ++q) {
    const auto& u = m.units[static_cast<std::size_t>(quad[q])];
    for (int j = 0; j <= n_tan; ++j) {
      const double pj = u.pmin + ((u.pmax - u.pmin) * j / n_tan);
      T.add(row, c_t + static_cast<int>(q), 1.0);
      T.add(row, c_p + quad[q], -(u.c1 + (2.0 * u.c2 * pj)));
      rlb.push_back(-u.c2 * pj * pj);
      rub.push_back(inf);
      ++row;
    }
  }
  const int nrows = row;
  const auto a = detail::to_csc(ncols, T.row, T.col, T.val);

  // the fallback: the DC power flow of the mid-range dispatch
  auto fallback = dc_start(net, data);
  std::unique_ptr<SolverBackend> lp;
  try {
    auto& reg = SolverRegistry::instance();
    lp = reg.create(opts.lp_solver.empty() ? std::string(reg.default_solver())
                                           : opts.lp_solver);
  } catch (const std::exception&) {
    lp.reset();
  }
  if (!lp) {
    return fallback;
  }
  SolverOptions so;
  so.algorithm = LPAlgo::dual;
  so.threads = std::max(1, opts.lp_threads);
  so.log_level = 0;
  lp->apply_options(so);
  const double linf = lp->infinity();
  for (auto* v : {&clb, &cub, &rlb, &rub}) {
    for (auto& x : *v) {
      if (x >= inf) {
        x = linf;
      } else if (x <= -inf) {
        x = -linf;
      }
    }
  }
  lp->load_problem(ncols,
                   nrows,
                   a.beg.data(),
                   a.ind.data(),
                   a.val.data(),
                   clb.data(),
                   cub.data(),
                   obj.data(),
                   rlb.data(),
                   rub.data());
  lp->initial_solve();
  if (!lp->is_proven_optimal()) {
    return fallback;
  }
  const double* x = lp->col_solution();
  WarmStart w;
  const auto un = static_cast<std::size_t>(nb);
  w.vm.assign(un, 1.0);
  w.va.assign(x, x + nb);
  double slack = 0.0;
  for (int i = 0; i < 2 * nb; ++i) {
    slack += x[c_s + i];
  }
  for (int k = 0; k < ng; ++k) {
    w.pg.push_back(x[c_p + k] * m.sigma);
  }
  w.qg.assign(static_cast<std::size_t>(ng), 0.0);
  if (info != nullptr) {
    info->solved = true;
    // the exact cost of the DC dispatch [$/h]
    info->objective = 0.0;
    for (std::size_t k = 0; k < data.units.size(); ++k) {
      const auto& u = data.units[k];
      info->objective += u.c0 + (u.c1 * w.pg[k]) + (u.c2 * w.pg[k] * w.pg[k]);
    }
    info->slack = slack * m.sigma;
  }
  return w;
}

}  // namespace gtopt::acopf
