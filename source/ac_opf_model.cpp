/**
 * @file      ac_opf_model.cpp
 * @brief     AC-OPF model, derivatives, starts (see ac_opf_model.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <numbers>
#include <numeric>
#include <utility>

#include <gtopt/ac_opf_model.hpp>

namespace gtopt::acopf
{

std::string_view to_string(Status s) noexcept
{
  switch (s) {
    case Status::optimal:
      return "optimal";
    case Status::infeasible:
      return "infeasible";
    case Status::not_converged:
      return "not_converged";
    case Status::solver_error:
      return "solver_error";
    case Status::unavailable:
      return "unavailable";
  }
  return "?";
}

std::string_view to_string(Method m) noexcept
{
  return m == Method::ipopt ? "ipopt" : "slp";
}

std::string_view to_string(Binding::Kind k) noexcept
{
  using enum Binding::Kind;
  switch (k) {
    case vmin:
      return "vmin";
    case vmax:
      return "vmax";
    case pmin:
      return "pmin";
    case pmax:
      return "pmax";
    case qmin:
      return "qmin";
    case qmax:
      return "qmax";
    case s_from:
      return "s_from";
    case s_to:
      return "s_to";
    case angle_min:
      return "angle_min";
    case angle_max:
      return "angle_max";
  }
  return "?";
}

namespace detail
{

EndEval end_eval(double gaa,
                 double baa,
                 double gab,
                 double bab,
                 double va,
                 double vb,
                 double tha,
                 double thb,
                 bool hessian) noexcept
{
  const double th = tha - thb;
  const double c = std::cos(th);
  const double s = std::sin(th);
  const double a = (gab * c) + (bab * s);  // A
  const double bq = (gab * s) - (bab * c);  // dA/dθ = −bq, dbq/dθ = A
  EndEval e;
  e.p = (gaa * va * va) + (va * vb * a);
  e.q = (-baa * va * va) + (va * vb * bq);
  // (V_own, V_other, θ_own, θ_other)
  const double p_th = -va * vb * bq;
  const double q_th = va * vb * a;
  e.dp = {(2.0 * gaa * va) + (vb * a), va * a, p_th, -p_th};
  e.dq = {(-2.0 * baa * va) + (vb * bq), va * bq, q_th, -q_th};
  if (!hessian) {
    return e;
  }
  // in (va, vb, θ)
  const double p_aa = 2.0 * gaa;
  const double p_ab = a;
  const double p_at = -vb * bq;
  const double p_bt = -va * bq;
  const double p_tt = -va * vb * a;
  const double q_aa = -2.0 * baa;
  const double q_ab = bq;
  const double q_at = vb * a;
  const double q_bt = va * a;
  const double q_tt = -va * vb * bq;
  const auto fill = [](std::array<double, 10>& h,
                       double aa,
                       double ab,
                       double at,
                       double bt,
                       double tt)
  {
    h[static_cast<std::size_t>(packed(0, 0))] = aa;
    h[static_cast<std::size_t>(packed(1, 0))] = ab;
    h[static_cast<std::size_t>(packed(1, 1))] = 0.0;
    h[static_cast<std::size_t>(packed(2, 0))] = at;
    h[static_cast<std::size_t>(packed(2, 1))] = bt;
    h[static_cast<std::size_t>(packed(2, 2))] = tt;
    h[static_cast<std::size_t>(packed(3, 0))] = -at;
    h[static_cast<std::size_t>(packed(3, 1))] = -bt;
    h[static_cast<std::size_t>(packed(3, 2))] = -tt;
    h[static_cast<std::size_t>(packed(3, 3))] = tt;
  };
  fill(e.hp, p_aa, p_ab, p_at, p_bt, p_tt);
  fill(e.hq, q_aa, q_ab, q_at, q_bt, q_tt);
  return e;
}

EndEval Model::end(int l,
                   bool from,
                   const std::vector<double>& x,
                   bool hessian) const noexcept
{
  const auto& b = br[static_cast<std::size_t>(l)];
  const auto v = [&](int i) { return x[static_cast<std::size_t>(i)]; };
  if (from) {
    return end_eval(b.gff,
                    b.bff,
                    b.gft,
                    b.bft,
                    v(ivm(b.f)),
                    v(ivm(b.t)),
                    v(iva(b.f)),
                    v(iva(b.t)),
                    hessian);
  }
  return end_eval(b.gtt,
                  b.btt,
                  b.gtf,
                  b.btf,
                  v(ivm(b.t)),
                  v(ivm(b.f)),
                  v(iva(b.t)),
                  v(iva(b.f)),
                  hessian);
}

std::array<int, 4> Model::end_vars(int l, bool from) const noexcept
{
  const auto& b = br[static_cast<std::size_t>(l)];
  const int own = from ? b.f : b.t;
  const int oth = from ? b.t : b.f;
  return {ivm(own), ivm(oth), iva(own), iva(oth)};
}

void Model::mismatch(const std::vector<double>& x,
                     std::vector<double>& gp,
                     std::vector<double>& gq) const
{
  const auto un = static_cast<std::size_t>(nb);
  gp.assign(un, 0.0);
  gq.assign(un, 0.0);
  for (int i = 0; i < nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const double vm = x[static_cast<std::size_t>(ivm(i))];
    double p = -pd[ui] - (gs[ui] * vm * vm);
    double q = -qd[ui] + (bs[ui] * vm * vm);
    for (const int k : bus_units[ui]) {
      p += x[static_cast<std::size_t>(ipg(k))];
      q += x[static_cast<std::size_t>(iqg(k))];
    }
    gp[ui] = p;
    gq[ui] = q;
  }
  for (int l = 0; l < std::ssize(br); ++l) {
    for (const bool from : {true, false}) {
      const auto e = end(l, from, x, /*hessian=*/false);
      const auto& b = br[static_cast<std::size_t>(l)];
      const auto bus = static_cast<std::size_t>(from ? b.f : b.t);
      gp[bus] -= e.p;
      gq[bus] -= e.q;
    }
  }
}

double Model::gen_cost(const std::vector<double>& x) const noexcept
{
  double c = 0.0;
  for (int k = 0; k < ng; ++k) {
    const auto& u = units[static_cast<std::size_t>(k)];
    const double p = x[static_cast<std::size_t>(ipg(k))];
    c += u.c0 + (u.c1 * p) + (u.c2 * p * p);
  }
  return c;
}

namespace
{

[[nodiscard]] double at_or(const std::vector<double>& v,
                           std::size_t i,
                           double def) noexcept
{
  return i < v.size() && std::isfinite(v[i]) ? v[i] : def;
}

}  // namespace

Model build_model(const acpf::Network& net,
                  const OpfData& data,
                  const Options& opts)
{
  Model m;
  m.nb = net.num_buses();
  m.ng = static_cast<int>(data.units.size());
  m.ref = std::clamp(net.slack, 0, std::max(m.nb - 1, 0));
  const auto un = static_cast<std::size_t>(m.nb);
  double sigma = opts.power_scale;
  if (!(sigma > 0.0)) {
    double big = 0.0;
    for (const auto& s : net.s_load) {
      big = std::max({big, std::abs(s.real()), std::abs(s.imag())});
    }
    for (const auto& u : data.units) {
      if (std::isfinite(u.pmax)) {
        big = std::max(big, std::abs(u.pmax));
      }
    }
    sigma = big > 50.0 ? 100.0 : 1.0;
  }
  m.sigma = sigma;
  m.pd.resize(un);
  m.qd.resize(un);
  m.gs.resize(un);
  m.bs.resize(un);
  m.vmin.resize(un);
  m.vmax.resize(un);
  m.shed.assign(un, 0.0);
  m.bus_units.resize(un);
  m.ends.resize(un);
  for (std::size_t i = 0; i < un; ++i) {
    m.pd[i] = net.s_load[i].real() / sigma;
    m.qd[i] = net.s_load[i].imag() / sigma;
    // the OPF data's conductance, else the network's (one source each)
    m.gs[i] = (data.g_shunt.empty() ? at_or(net.g_shunt, i, 0.0)
                                    : at_or(data.g_shunt, i, 0.0))
        / sigma;
    m.bs[i] = at_or(net.b_shunt, i, 0.0) / sigma;
    m.vmin[i] = at_or(data.vmin, i, opts.vmin);
    m.vmax[i] = std::max(at_or(data.vmax, i, opts.vmax), m.vmin[i]);
    if (opts.load_shed) {
      const double c = at_or(data.shed_cost, i, 0.0);
      m.shed[i] = c > 0.0 ? c : 0.0;  // per input unit; × σ when used
    }
  }
  for (std::size_t l = 0; l < net.branches.size(); ++l) {
    const auto& b = net.branches[l];
    if (b.from < 0 || b.to < 0 || b.from >= m.nb || b.to >= m.nb
        || b.from == b.to)
    {
      continue;
    }
    // per unit on the network base → scaled: z·σ, y/σ, b/σ; the π
    // stamp shared with the power flow (a zero impedance stays an open
    // series element here, floored to a near short in the power flow)
    const auto bb = acpf::branch_blocks(
        acpf::Branch {
            .from = b.from,
            .to = b.to,
            .r = b.r * sigma,
            .x = b.x * sigma,
            .tap = b.tap,
            .b = b.b / sigma,
            .shift = b.shift,
        },
        acpf::ZeroImpedanceMode::open);
    const Complex yff = bb.yff;
    const Complex yft = bb.yft;
    const Complex ytf = bb.ytf;
    const Complex ytt = bb.ytt;
    Branch br {
        .f = b.from,
        .t = b.to,
        .gff = yff.real(),
        .bff = yff.imag(),
        .gft = yft.real(),
        .bft = yft.imag(),
        .gtf = ytf.real(),
        .btf = ytf.imag(),
        .gtt = ytt.real(),
        .btt = ytt.imag(),
        .rate = at_or(data.rate, l, 0.0) / sigma,
        .amin = at_or(data.angmin, l, -k_inf),
        .amax = at_or(data.angmax, l, k_inf),
    };
    // trivial angle limits (|lim| ≥ 2π, PGLib's "none") are dropped
    if (br.amin <= -2.0 * std::numbers::pi) {
      br.amin = -k_inf;
    }
    if (br.amax >= 2.0 * std::numbers::pi) {
      br.amax = k_inf;
    }
    const int idx = static_cast<int>(m.br.size());
    m.ends[static_cast<std::size_t>(br.f)].emplace_back(idx, true);
    m.ends[static_cast<std::size_t>(br.t)].emplace_back(idx, false);
    m.br.push_back(br);
  }
  switch (opts.objective) {
    case Objective::cost:
      m.w_cost = 1.0;
      m.w_dev = 0.0;
      break;
    case Objective::redispatch:
      m.w_cost = 1.0;
      m.w_dev = opts.redispatch_premium * sigma;
      break;
    case Objective::validate:
      m.w_cost = 0.0;
      m.w_dev = 1.0;  // [scaled power units]
      break;
  }
  m.units.reserve(data.units.size());
  m.dev.assign(data.units.size(), 0);
  for (std::size_t k = 0; k < data.units.size(); ++k) {
    auto u = data.units[k];
    u.pmin /= sigma;
    u.pmax /= sigma;
    u.qmin /= sigma;
    u.qmax /= sigma;
    u.p0 /= sigma;
    u.c1 *= sigma;
    u.c2 *= sigma * sigma;
    if (u.pmax < u.pmin) {
      std::swap(u.pmax, u.pmin);
    }
    if (u.qmax < u.qmin) {
      std::swap(u.qmax, u.qmin);
    }
    m.dev[k] = static_cast<char>(m.w_dev > 0.0 && std::isfinite(u.p0));
    if (u.bus >= 0 && u.bus < m.nb) {
      m.bus_units[static_cast<std::size_t>(u.bus)].push_back(
          static_cast<int>(k));
    }
    m.units.push_back(u);
  }
  return m;
}

ColumnSets column_sets(const Model& m)
{
  ColumnSets s;
  for (int k = 0; k < m.ng; ++k) {
    if (m.dev[static_cast<std::size_t>(k)] != 0) {
      s.devu.push_back(k);
    }
    if (m.w_cost > 0.0 && m.units[static_cast<std::size_t>(k)].c2 > 0.0) {
      s.epi.push_back(k);
    }
  }
  for (int i = 0; i < m.nb; ++i) {
    if (m.shed[static_cast<std::size_t>(i)] > 0.0
        && std::abs(m.pd[static_cast<std::size_t>(i)]) > 0.0)
    {
      s.shedb.push_back(i);
    }
  }
  return s;
}

double penalty(const Model& m, const Options& opts) noexcept
{
  if (opts.penalty > 0.0) {
    return opts.penalty * m.sigma;
  }
  double mc = m.w_dev;
  for (const auto& u : m.units) {
    const double pm = std::isfinite(u.pmax) ? std::abs(u.pmax) : 0.0;
    mc =
        std::max(mc, m.w_cost * (std::abs(u.c1) + (2.0 * std::abs(u.c2) * pm)));
  }
  for (const double c : m.shed) {
    mc = std::max(mc, c * m.sigma);
  }
  return std::max(1e3 * mc, 1e4);
}

namespace
{

/// Lossless DC angles: B' θ = P (θ_ref = 0) by Jacobi-preconditioned CG
/// on the reduced Laplacian of every island holding the reference.
[[nodiscard]] std::vector<double> dc_angles(const Model& m,
                                            const std::vector<double>& pinj)
{
  const auto un = static_cast<std::size_t>(m.nb);
  std::vector<std::vector<std::pair<int, double>>> adj(un);
  std::vector<double> diag(un, 0.0);
  for (const auto& b : m.br) {
    // susceptance of the series branch ≈ −Im(y_ft)
    const double w = std::abs(b.bft) > 0.0 ? std::abs(b.bft) : 0.0;
    if (!(w > 0.0)) {
      continue;
    }
    adj[static_cast<std::size_t>(b.f)].emplace_back(b.t, w);
    adj[static_cast<std::size_t>(b.t)].emplace_back(b.f, w);
    diag[static_cast<std::size_t>(b.f)] += w;
    diag[static_cast<std::size_t>(b.t)] += w;
  }
  std::vector<double> th(un, 0.0);
  const auto mul = [&](const std::vector<double>& v, std::vector<double>& out)
  {
    for (std::size_t i = 0; i < un; ++i) {
      if (std::cmp_equal(i, m.ref) || !(diag[i] > 0.0)) {
        out[i] = v[i];
        continue;
      }
      double s = diag[i] * v[i];
      for (const auto& [j, w] : adj[i]) {
        if (j != m.ref) {
          s -= w * v[static_cast<std::size_t>(j)];
        }
      }
      out[i] = s;
    }
  };
  std::vector<double> b(un);
  for (std::size_t i = 0; i < un; ++i) {
    b[i] = std::cmp_equal(i, m.ref) || !(diag[i] > 0.0) ? 0.0 : pinj[i];
  }
  std::vector<double> r = b;
  std::vector<double> z(un);
  std::vector<double> p(un);
  std::vector<double> ap(un);
  const auto prec = [&](const std::vector<double>& v, std::vector<double>& o)
  {
    for (std::size_t i = 0; i < un; ++i) {
      o[i] = diag[i] > 0.0 && !std::cmp_equal(i, m.ref) ? v[i] / diag[i] : v[i];
    }
  };
  prec(r, z);
  p = z;
  double rz = std::inner_product(r.begin(), r.end(), z.begin(), 0.0);
  const double bn =
      std::sqrt(std::inner_product(b.begin(), b.end(), b.begin(), 0.0));
  for (int it = 0; it < (4 * m.nb) + 10 && bn > 0.0; ++it) {
    mul(p, ap);
    const double pap = std::inner_product(p.begin(), p.end(), ap.begin(), 0.0);
    if (!(std::abs(pap) > 0.0)) {
      break;
    }
    const double alpha = rz / pap;
    for (std::size_t i = 0; i < un; ++i) {
      th[i] += alpha * p[i];
      r[i] -= alpha * ap[i];
    }
    const double rn =
        std::sqrt(std::inner_product(r.begin(), r.end(), r.begin(), 0.0));
    if (rn < 1e-10 * bn) {
      break;
    }
    prec(r, z);
    const double rz2 = std::inner_product(r.begin(), r.end(), z.begin(), 0.0);
    const double beta = rz2 / rz;
    rz = rz2;
    for (std::size_t i = 0; i < un; ++i) {
      p[i] = z[i] + (beta * p[i]);
    }
  }
  // shifts move the DC angles by the phase shift (ignored here: a start)
  for (auto& t : th) {
    if (!std::isfinite(t) || std::abs(t) > 1.5) {
      t = std::clamp(std::isfinite(t) ? t : 0.0, -1.5, 1.5);
    }
  }
  return th;
}

[[nodiscard]] double unit_start(const Unit& u) noexcept
{
  if (std::isfinite(u.p0)) {
    return std::clamp(u.p0, u.pmin, u.pmax);
  }
  return 0.5 * (u.pmin + u.pmax);
}

}  // namespace

std::vector<double> start_point(const Model& m,
                                const acpf::Network& /*net*/,
                                const WarmStart* start)
{
  std::vector<double> x(static_cast<std::size_t>(m.ncanon()), 0.0);
  const auto un = static_cast<std::size_t>(m.nb);
  const auto ug = static_cast<std::size_t>(m.ng);
  const bool polar =
      start != nullptr && start->vm.size() == un && start->va.size() == un;
  const bool phasor = !polar && start != nullptr && start->v.size() == un;
  for (std::size_t k = 0; k < ug; ++k) {
    const auto& u = m.units[k];
    double p = unit_start(u);
    double q = 0.0;
    if (start != nullptr && start->pg.size() == ug
        && std::isfinite(start->pg[k]))
    {
      p = start->pg[k] / m.sigma;
    }
    if (start != nullptr && start->qg.size() == ug
        && std::isfinite(start->qg[k]))
    {
      q = start->qg[k] / m.sigma;
    }
    x[static_cast<std::size_t>(m.ipg(static_cast<int>(k)))] =
        std::clamp(p, u.pmin, u.pmax);
    x[static_cast<std::size_t>(m.iqg(static_cast<int>(k)))] =
        std::clamp(q,
                   std::isfinite(u.qmin) ? u.qmin : -1e3,
                   std::isfinite(u.qmax) ? u.qmax : 1e3);
  }
  std::vector<double> va(un, 0.0);
  std::vector<double> vm(un, 1.0);
  if (polar) {
    va = start->va;
    vm = start->vm;
  } else if (phasor) {
    for (std::size_t i = 0; i < un; ++i) {
      vm[i] = std::abs(start->v[i]);
      va[i] = std::arg(start->v[i]);
    }
  } else {
    std::vector<double> pinj(un, 0.0);
    for (std::size_t i = 0; i < un; ++i) {
      pinj[i] = -m.pd[i];
      for (const int k : m.bus_units[i]) {
        pinj[i] += x[static_cast<std::size_t>(m.ipg(k))];
      }
    }
    // balance the DC injections on the reference (losses ignored)
    va = dc_angles(m, pinj);
  }
  const double ref_angle = std::isfinite(va[static_cast<std::size_t>(m.ref)])
      ? va[static_cast<std::size_t>(m.ref)]
      : 0.0;
  for (std::size_t i = 0; i < un; ++i) {
    const double a = std::isfinite(va[i]) ? va[i] - ref_angle : 0.0;
    const double v = std::isfinite(vm[i]) && vm[i] > 0.0 ? vm[i] : 1.0;
    x[static_cast<std::size_t>(m.iva(static_cast<int>(i)))] = a;
    x[static_cast<std::size_t>(m.ivm(static_cast<int>(i)))] =
        std::clamp(v, m.vmin[i], m.vmax[i]);
  }
  return x;
}

}  // namespace detail

std::optional<std::string> validate(const acpf::Network& net,
                                    const OpfData& data)
{
  if (auto err = acpf::validate(net)) {
    return err;
  }
  const int nb = net.num_buses();
  for (std::size_t k = 0; k < data.units.size(); ++k) {
    const auto& u = data.units[k];
    if (u.bus < 0 || u.bus >= nb) {
      return std::format("unit {}: bus {} out of range [0, {})", k, u.bus, nb);
    }
    if (!std::isfinite(u.pmin) || !std::isfinite(u.pmax)) {
      return std::format(
          "unit {}: pmin / pmax ({}, {}) must be finite", k, u.pmin, u.pmax);
    }
  }
  return std::nullopt;
}

std::uint64_t signature(const acpf::Network& net,
                        const OpfData& data,
                        const Options& opts)
{
  // FNV-1a over the structure: sizes, end buses, rated / angle-limited
  // branches, unit buses, objective, method, and the optional column
  // sets of the routes (dev units, shed buses, epigraph units): a shed
  // bus also needs a nonzero load, which changes per block, so the cost
  // flags alone let a warm point land on another bus's columns
  std::uint64_t h = 1469598103934665603ULL;
  const auto mix = [&](std::uint64_t v)
  {
    h ^= v;
    h *= 1099511628211ULL;
  };
  mix(static_cast<std::uint64_t>(net.num_buses()));
  mix(static_cast<std::uint64_t>(net.slack));
  mix(static_cast<std::uint64_t>(opts.objective));
  mix(static_cast<std::uint64_t>(opts.method));
  mix(static_cast<std::uint64_t>(opts.load_shed));
  for (std::size_t l = 0; l < net.branches.size(); ++l) {
    const auto& b = net.branches[l];
    mix(static_cast<std::uint64_t>(b.from) << 32U
        | static_cast<std::uint32_t>(b.to));
    mix(static_cast<std::uint64_t>(l < data.rate.size() && data.rate[l] > 0.0));
    mix(static_cast<std::uint64_t>(
        (l < data.angmin.size() && std::isfinite(data.angmin[l]))
        || (l < data.angmax.size() && std::isfinite(data.angmax[l]))));
  }
  for (const auto& u : data.units) {
    mix(static_cast<std::uint64_t>(u.bus));
    mix(static_cast<std::uint64_t>(u.c2 != 0.0));
    mix(static_cast<std::uint64_t>(std::isfinite(u.p0)));
  }
  const auto sets = detail::column_sets(detail::build_model(net, data, opts));
  for (const auto* set : {&sets.devu, &sets.shedb, &sets.epi}) {
    mix(set->size());
    for (const int v : *set) {
      mix(static_cast<std::uint64_t>(v));
    }
  }
  return h;
}

WarmStart dc_start(const acpf::Network& net, const OpfData& data)
{
  if (validate(net, data)) {
    return {};
  }
  const auto m = detail::build_model(net, data, {});
  const auto x = detail::start_point(m, net, nullptr);
  WarmStart w;
  const auto un = static_cast<std::size_t>(m.nb);
  w.vm.resize(un);
  w.va.resize(un);
  for (std::size_t i = 0; i < un; ++i) {
    w.va[i] = x[static_cast<std::size_t>(m.iva(static_cast<int>(i)))];
    w.vm[i] = x[static_cast<std::size_t>(m.ivm(static_cast<int>(i)))];
  }
  for (int k = 0; k < m.ng; ++k) {
    w.pg.push_back(x[static_cast<std::size_t>(m.ipg(k))] * m.sigma);
    w.qg.push_back(x[static_cast<std::size_t>(m.iqg(k))] * m.sigma);
  }
  return w;
}

}  // namespace gtopt::acopf
