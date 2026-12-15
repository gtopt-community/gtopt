/**
 * @file      ac_opf.cpp
 * @brief     AC-OPF of one block: route selection, result assembly
 *            (see ac_opf.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>

#include <gtopt/ac_opf_model.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/solver_registry.hpp>

namespace gtopt::acopf
{

std::expected<detail::LpHandle, std::string> detail::make_lp(
    const std::string& name)
{
  std::string resolved;
  auto lp = guarded_create(
      [&]
      {
        auto& reg = SolverRegistry::instance();
        resolved = name.empty() ? std::string(reg.default_solver()) : name;
        return reg.create(resolved);
      });
  if (!lp) {
    return std::unexpected(std::move(lp.error()));
  }
  return LpHandle {.lp = std::move(*lp), .name = std::move(resolved)};
}

std::expected<std::unique_ptr<NlpBackend>, std::string> detail::make_nlp(
    const std::string& name)
{
  return guarded_create([&] { return NlpRegistry::instance().create(name); });
}

namespace
{

void warn_once_missing_nlp(const std::string& name)
{
  static std::atomic<bool> warned {false};  // a log latch, not solve state
  if (!warned.exchange(true)) {
    const auto dirs = NlpRegistry::instance().searched_directories();
    std::string where;
    for (const auto& d : dirs) {
      where += "\n  " + d;
    }
    SPDLOG_WARN(
        "AC-OPF: NLP solver '{}' not available (no usable "
        "libgtopt_nlp_{}.so); falling back to ac_opf_solver = slp.  "
        "Searched:{}",
        name,
        name,
        where);
  }
}

/// Fill the physical result from the scaled route output.
void finish(const detail::Model& m,
            const acpf::Network& net,
            const OpfData& data,
            const Options& o,
            detail::RouteOut&& ro,
            Result& r)
{
  const double s = m.sigma;
  const auto un = static_cast<std::size_t>(m.nb);
  const auto ug = static_cast<std::size_t>(m.ng);
  const auto& x = ro.x;
  r.status = ro.status;
  r.solver = ro.solver;
  r.message = ro.message;
  r.iterations = ro.iterations;
  r.lp_iterations = ro.lp_iterations;
  r.rejected = ro.rejected;
  r.kkt_residual = ro.kkt;
  r.warm_duals = ro.warm_duals;
  r.fallback = r.fallback || ro.fallback;
  if (x.size() != static_cast<std::size_t>(m.ncanon())) {
    return;
  }
  r.vm.resize(un);
  r.va.resize(un);
  r.v.resize(un);
  for (int i = 0; i < m.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    r.va[ui] = x[static_cast<std::size_t>(m.iva(i))];
    r.vm[ui] = x[static_cast<std::size_t>(m.ivm(i))];
    r.v[ui] = std::polar(r.vm[ui], r.va[ui]);
  }
  r.pg.resize(ug);
  r.qg.resize(ug);
  r.redispatch_unit.assign(ug, 0.0);
  double cost = 0.0;
  double cost0 = 0.0;
  bool have_p0 = ug > 0;
  for (std::size_t k = 0; k < ug; ++k) {
    r.pg[k] = x[static_cast<std::size_t>(m.ipg(static_cast<int>(k)))] * s;
    r.qg[k] = x[static_cast<std::size_t>(m.iqg(static_cast<int>(k)))] * s;
    const auto& u = data.units[k];
    cost += u.c0 + (u.c1 * r.pg[k]) + (u.c2 * r.pg[k] * r.pg[k]);
    if (std::isfinite(u.p0)) {
      cost0 += u.c0 + (u.c1 * u.p0) + (u.c2 * u.p0 * u.p0);
      r.redispatch_unit[k] = r.pg[k] - u.p0;
      r.redispatch += std::abs(r.redispatch_unit[k]);
    } else {
      have_p0 = false;
    }
  }
  r.cost = cost;
  r.cost_p0 = have_p0 ? cost0 : k_nan;
  r.redispatch_cost = have_p0 ? cost - cost0 : 0.0;
  r.objective =
      o.objective == Objective::validate ? ro.objective * s : ro.objective;
  // branch flows (input units) on the network's branch index
  const auto nbr = net.branches.size();
  r.s_from.assign(nbr, Complex {k_nan, k_nan});
  r.s_to.assign(nbr, Complex {k_nan, k_nan});
  r.mu_s_from.assign(nbr, 0.0);
  r.mu_s_to.assign(nbr, 0.0);
  r.mu_angle.assign(nbr, 0.0);
  // model branches skip degenerate network branches: map back in order
  std::vector<int> net_of;
  for (std::size_t l = 0; l < nbr; ++l) {
    const auto& b = net.branches[l];
    if (b.from >= 0 && b.to >= 0 && b.from < m.nb && b.to < m.nb
        && b.from != b.to)
    {
      net_of.push_back(static_cast<int>(l));
    }
  }
  double maxv = 0.0;
  for (int l = 0; l < std::ssize(m.br); ++l) {
    const auto nl =
        static_cast<std::size_t>(net_of[static_cast<std::size_t>(l)]);
    const auto ef = m.end(l, /*from=*/true, x, /*hessian=*/false);
    const auto et = m.end(l, /*from=*/false, x, /*hessian=*/false);
    r.s_from[nl] = Complex {ef.p * s, ef.q * s};
    r.s_to[nl] = Complex {et.p * s, et.q * s};
    const auto& b = m.br[static_cast<std::size_t>(l)];
    if (b.rated()) {
      maxv = std::max({maxv,
                       (std::hypot(ef.p, ef.q) - b.rate) * s,
                       (std::hypot(et.p, et.q) - b.rate) * s});
    }
    const double dth =
        x[static_cast<std::size_t>(b.f)] - x[static_cast<std::size_t>(b.t)];
    if (std::isfinite(b.amax)) {
      maxv = std::max(maxv, dth - b.amax);
    }
    if (std::isfinite(b.amin)) {
      maxv = std::max(maxv, b.amin - dth);
    }
    if (!ro.duals.mu_sf.empty()) {
      const auto ul = static_cast<std::size_t>(l);
      r.mu_s_from[nl] = ro.duals.mu_sf[ul] / s;
      r.mu_s_to[nl] = ro.duals.mu_st[ul] / s;
      r.mu_angle[nl] = ro.duals.mu_ang[ul];
    }
  }
  r.max_violation = std::max(maxv, 0.0);
  r.max_mismatch = detail::max_mismatch(m, x) * s;
  r.slack_p.resize(un);
  r.slack_q.resize(un);
  r.shed.resize(un);
  for (std::size_t i = 0; i < un; ++i) {
    r.slack_p[i] = i < ro.slack_p.size() ? ro.slack_p[i] * s : 0.0;
    r.slack_q[i] = i < ro.slack_q.size() ? ro.slack_q[i] * s : 0.0;
    r.shed[i] = i < ro.shed.size() ? ro.shed[i] * s : 0.0;
  }
  // prices and multipliers, per input unit
  const auto& d = ro.duals;
  if (!d.lam_p.empty()) {
    r.lmp_p.resize(un);
    r.lmp_q.resize(un);
    r.mu_vmin = d.mu_vmin;
    r.mu_vmax = d.mu_vmax;
    for (std::size_t i = 0; i < un; ++i) {
      r.lmp_p[i] = d.lam_p[i] / s;
      r.lmp_q[i] = d.lam_q[i] / s;
    }
    r.mu_pmin.resize(ug);
    r.mu_pmax.resize(ug);
    r.mu_qmin.resize(ug);
    r.mu_qmax.resize(ug);
    for (std::size_t k = 0; k < ug; ++k) {
      r.mu_pmin[k] = d.mu_pmin[k] / s;
      r.mu_pmax[k] = d.mu_pmax[k] / s;
      r.mu_qmin[k] = d.mu_qmin[k] / s;
      r.mu_qmax[k] = d.mu_qmax[k] / s;
    }
    // energy = the reference bus price; the rest: loss + congestion
    r.lmp_energy.assign(un, r.lmp_p[static_cast<std::size_t>(m.ref)]);
  }
  // binding limits
  using K = Binding::Kind;
  const auto add = [&](K k, int idx, double val, double lim, double mu)
  {
    r.binding.push_back({.kind = k,
                         .index = idx,
                         .value = val,
                         .limit = lim,
                         .multiplier = mu});
  };
  const double vt = 1e-6;
  for (int i = 0; i < m.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const double mu_lo = r.mu_vmin.empty() ? 0.0 : r.mu_vmin[ui];
    const double mu_hi = r.mu_vmax.empty() ? 0.0 : r.mu_vmax[ui];
    if (r.vm[ui] <= m.vmin[ui] + vt) {
      add(K::vmin, i, r.vm[ui], m.vmin[ui], mu_lo);
    } else if (r.vm[ui] >= m.vmax[ui] - vt) {
      add(K::vmax, i, r.vm[ui], m.vmax[ui], mu_hi);
    }
  }
  for (std::size_t k = 0; k < ug; ++k) {
    const auto& u = data.units[k];
    const double pt = vt * std::max(1.0, std::abs(u.pmax));
    const auto mu = [&](const std::vector<double>& v)
    { return v.empty() ? 0.0 : v[k]; };
    if (u.pmax > u.pmin + pt) {
      if (r.pg[k] <= u.pmin + pt) {
        add(K::pmin, static_cast<int>(k), r.pg[k], u.pmin, mu(r.mu_pmin));
      } else if (r.pg[k] >= u.pmax - pt) {
        add(K::pmax, static_cast<int>(k), r.pg[k], u.pmax, mu(r.mu_pmax));
      }
    }
    const double qt = vt * std::max(1.0, std::abs(u.qmax));
    if (std::isfinite(u.qmin) && r.qg[k] <= u.qmin + qt) {
      add(K::qmin, static_cast<int>(k), r.qg[k], u.qmin, mu(r.mu_qmin));
    } else if (std::isfinite(u.qmax) && r.qg[k] >= u.qmax - qt) {
      add(K::qmax, static_cast<int>(k), r.qg[k], u.qmax, mu(r.mu_qmax));
    }
  }
  for (int l = 0; l < std::ssize(m.br); ++l) {
    const auto& b = m.br[static_cast<std::size_t>(l)];
    const int nl = net_of[static_cast<std::size_t>(l)];
    const auto unl = static_cast<std::size_t>(nl);
    if (b.rated()) {
      const double rate = b.rate * s;
      const double sf = std::abs(r.s_from[unl]);
      const double st = std::abs(r.s_to[unl]);
      if (sf >= rate * (1.0 - 1e-5)) {
        add(K::s_from, nl, sf, rate, r.mu_s_from[unl]);
      }
      if (st >= rate * (1.0 - 1e-5)) {
        add(K::s_to, nl, st, rate, r.mu_s_to[unl]);
      }
    }
    const double dth = r.va[static_cast<std::size_t>(b.f)]
        - r.va[static_cast<std::size_t>(b.t)];
    if (std::isfinite(b.amax) && dth >= b.amax - 1e-6) {
      add(K::angle_max, nl, dth, b.amax, r.mu_angle[unl]);
    } else if (std::isfinite(b.amin) && dth <= b.amin + 1e-6) {
      add(K::angle_min, nl, dth, b.amin, r.mu_angle[unl]);
    }
  }
  // state for the next solve of this block
  r.warm_out = std::move(ro).warm_out;
  r.warm_out.vm = r.vm;
  r.warm_out.va = r.va;
  r.warm_out.pg = r.pg;
  r.warm_out.qg = r.qg;
  r.warm_out.lam_p = r.lmp_p;
  r.warm_out.lam_q = r.lmp_q;
}

/// Loss / congestion split of the P price at the AC optimum: with the
/// reference bus as the energy price, λ_i = λ_E + λ_L,i + λ_C,i where
/// λ_C solves the adjoint system of the congestion multipliers.  Not
/// computed here (needs a sparse transpose solve); `lmp_loss` holds
/// λ_i − λ_E (loss + congestion) and `lmp_congestion` stays empty.
void split_prices(Result& r)
{
  if (r.lmp_p.empty()) {
    return;
  }
  r.lmp_loss.resize(r.lmp_p.size());
  for (std::size_t i = 0; i < r.lmp_p.size(); ++i) {
    r.lmp_loss[i] = r.lmp_p[i] - r.lmp_energy[i];
  }
}

}  // namespace

Result solve(const acpf::Network& net,
             const OpfData& data,
             const Options& opts,
             const WarmStart* start)
{
  const auto t0 = std::chrono::steady_clock::now();
  Result r;
  if (net.num_buses() == 0) {
    r.status = Status::solver_error;
    r.message = "empty network";
    return r;
  }
  if (auto err = validate(net, data)) {
    r.status = Status::solver_error;
    r.message = std::move(*err);
    return r;
  }
  const auto m = detail::build_model(net, data, opts);
  const auto sig = signature(net, data, opts);
  const bool warm = start != nullptr && start->has_primal();
  auto x0 = detail::start_point(m, net, warm ? start : nullptr);
  if (start != nullptr && !warm && (!start->pg.empty() || !start->qg.empty())) {
    x0 = detail::start_point(m, net, start);
  }
  r.warm = warm;
  Method method = opts.method;
  detail::RouteOut ro;
  if (method == Method::ipopt) {
    ro = detail::solve_nlp(m, opts, x0, start, sig);
    if (ro.status == Status::unavailable && opts.fallback_to_slp) {
      warn_once_missing_nlp(opts.nlp_solver);
      method = Method::slp;
      r.fallback = true;
    }
  }
  if (method == Method::slp) {
    ro = detail::solve_slp(m, opts, x0, start, sig);
    if (warm && ro.status != Status::optimal && ro.status != Status::infeasible
        && ro.status != Status::unavailable)
    {
      // a warm start that did not converge is redone from the DC start
      auto cold = detail::start_point(m, net, nullptr);
      auto rc = detail::solve_slp(m, opts, std::move(cold), nullptr, sig);
      rc.iterations += ro.iterations;
      rc.lp_iterations += ro.lp_iterations;
      rc.fallback = true;
      ro = std::move(rc);
    }
  }
  r.method = method;
  finish(m, net, data, opts, std::move(ro), r);
  if (opts.decompose_prices) {
    split_prices(r);
  }
  r.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  return r;
}

}  // namespace gtopt::acopf
