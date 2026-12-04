/**
 * @file      ac_opf_slp.cpp
 * @brief     AC-OPF by sequential linear programming with a trust region
 *            on the LP solver plugins (docs/methods/ac-opf.md §2.1)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * LP columns: [θ (nb) | V (nb) | P_g | Q_g | s_P⁺ s_P⁻ s_Q⁺ s_Q⁻ (nb each)
 *              | s_S from/to (rated branches) | d⁺ d⁻ (dev units)
 *              | f (shed buses) | t (epigraph units)].
 * LP rows:    [P (nb) | Q (nb) | S_from S_to (rated) | angle (limited)
 *              | dev | cost tangents (appended, never removed)].
 * The structure is fixed except for appended tangents, so the basis of
 * one LP starts the next one (new rows basic).
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <numeric>
#include <stdexcept>
#include <utility>

#include <gtopt/ac_opf_model.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt::acopf::detail
{

SlpStep slp_step_verdict(
    double phi, double mval, double step, double viol, double tol) noexcept
{
  if (!std::isfinite(phi) || !std::isfinite(mval)) {
    return SlpStep::error;
  }
  const double pred = phi - mval;
  const double scale = std::max(1.0, std::abs(phi));
  if (pred < -tol * scale) {
    return SlpStep::error;
  }
  // KKT-type stop: no predicted decrease, feasible to tolerance
  if (pred <= 1e-9 * scale || (step <= 1e-9 && viol <= tol)) {
    return SlpStep::converged;
  }
  return SlpStep::proceed;
}

void Duals::resize(const Model& m)
{
  const auto un = static_cast<std::size_t>(m.nb);
  const auto ug = static_cast<std::size_t>(m.ng);
  const auto ul = m.br.size();
  lam_p.assign(un, 0.0);
  lam_q.assign(un, 0.0);
  mu_vmin.assign(un, 0.0);
  mu_vmax.assign(un, 0.0);
  mu_pmin.assign(ug, 0.0);
  mu_pmax.assign(ug, 0.0);
  mu_qmin.assign(ug, 0.0);
  mu_qmax.assign(ug, 0.0);
  mu_sf.assign(ul, 0.0);
  mu_st.assign(ul, 0.0);
  mu_ang.assign(ul, 0.0);
}

Csc to_csc(int ncols,
           const std::vector<int>& row,
           const std::vector<int>& col,
           const std::vector<double>& val)
{
  const auto nc = static_cast<std::size_t>(ncols);
  std::vector<int> cnt(nc + 1, 0);
  for (const int c : col) {
    ++cnt[static_cast<std::size_t>(c) + 1];
  }
  std::partial_sum(cnt.begin(), cnt.end(), cnt.begin());
  std::vector<std::pair<int, double>> tmp(row.size());
  std::vector<int> pos(cnt.begin(), cnt.end() - 1);
  for (std::size_t e = 0; e < row.size(); ++e) {
    const auto p =
        static_cast<std::size_t>(pos[static_cast<std::size_t>(col[e])]++);
    tmp[p] = {row[e], val[e]};
  }
  Csc out;
  out.beg.assign(nc + 1, 0);
  out.ind.reserve(row.size());
  out.val.reserve(row.size());
  for (std::size_t c = 0; c < nc; ++c) {
    const auto first = tmp.begin() + cnt[c];
    const auto last = tmp.begin() + cnt[c + 1];
    std::sort(first,
              last,
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto it = first; it != last;) {
      const int r = it->first;
      double v = 0.0;
      for (; it != last && it->first == r; ++it) {
        v += it->second;
      }
      if (v != 0.0) {
        out.ind.push_back(r);
        out.val.push_back(v);
      }
    }
    out.beg[c + 1] = static_cast<int>(out.ind.size());
  }
  return out;
}

double max_mismatch(const Model& m, const std::vector<double>& x)
{
  std::vector<double> gp;
  std::vector<double> gq;
  m.mismatch(x, gp, gq);
  double v = 0.0;
  for (int i = 0; i < m.nb; ++i) {
    v = std::max({v,
                  std::abs(gp[static_cast<std::size_t>(i)]),
                  std::abs(gq[static_cast<std::size_t>(i)])});
  }
  return v;
}

namespace
{

constexpr double k_lp_inf = 1e30;

struct Layout
{
  int nb {0};
  int ncanon {0};
  int c_slack {0};  ///< first of 4·nb slack columns
  std::vector<int> rated;  ///< rated branch indices
  int c_ss {0};  ///< 2 per rated branch
  std::vector<int> devu;  ///< dev unit indices
  int c_dev {0};  ///< 2 per dev unit
  std::vector<int> shedb;  ///< shed bus indices
  int c_shed {0};
  std::vector<int> epi;  ///< epigraph unit indices
  std::vector<int> epi_of;  ///< per unit: position in epi (−1)
  int c_t {0};
  int ncols {0};
  // rows
  int r_s {0};  ///< 2 per rated
  std::vector<int> angl;  ///< angle-limited branches
  int r_ang {0};
  int r_dev {0};
  int r_tan {0};  ///< first tangent row
};

[[nodiscard]] Layout make_layout(const Model& m)
{
  Layout L;
  L.nb = m.nb;
  L.ncanon = m.ncanon();
  L.c_slack = L.ncanon;
  int c = L.c_slack + (4 * m.nb);
  for (int l = 0; l < std::ssize(m.br); ++l) {
    if (m.br[static_cast<std::size_t>(l)].rated()) {
      L.rated.push_back(l);
    }
    if (m.br[static_cast<std::size_t>(l)].angle_limited()) {
      L.angl.push_back(l);
    }
  }
  L.c_ss = c;
  c += 2 * static_cast<int>(L.rated.size());
  // the optional column sets, as `signature` sees them
  auto sets = column_sets(m);
  L.devu = std::move(sets.devu);
  L.shedb = std::move(sets.shedb);
  L.epi = std::move(sets.epi);
  L.epi_of.assign(static_cast<std::size_t>(m.ng), -1);
  for (std::size_t e = 0; e < L.epi.size(); ++e) {
    L.epi_of[static_cast<std::size_t>(L.epi[e])] = static_cast<int>(e);
  }
  L.c_dev = c;
  c += 2 * static_cast<int>(L.devu.size());
  L.c_shed = c;
  c += static_cast<int>(L.shedb.size());
  L.c_t = c;
  c += static_cast<int>(L.epi.size());
  L.ncols = c;
  L.r_s = 2 * m.nb;
  L.r_ang = L.r_s + (2 * static_cast<int>(L.rated.size()));
  L.r_dev = L.r_ang + static_cast<int>(L.angl.size());
  L.r_tan = L.r_dev + static_cast<int>(L.devu.size());
  return L;
}

struct Tangent
{
  int unit {0};
  double p {0.0};
};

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

/// The full point: canonical x plus the shed fractions (the other extra
/// columns are slack / auxiliary and recomputed).
struct Point
{
  std::vector<double> x;
  std::vector<double> f;  ///< per shed bus (layout order)
};

class Slp
{
public:
  Slp(const Model& m, const Options& o, std::uint64_t sig)
      : m_(m)
      , o_(o)
      , L_(make_layout(m))
      , M_(penalty(m, o))
      , nu_(M_)
      , sig_(sig)
  {
  }

  RouteOut run(std::vector<double> x0, const WarmStart* start);

private:
  /// shed-aware mismatch (g_nl + f·pd)
  void full_mismatch(const Point& p,
                     std::vector<double>& gp,
                     std::vector<double>& gq) const
  {
    m_.mismatch(p.x, gp, gq);
    for (std::size_t s = 0; s < L_.shedb.size(); ++s) {
      const auto i = static_cast<std::size_t>(L_.shedb[s]);
      gp[i] += p.f[s] * m_.pd[i];
      gq[i] += p.f[s] * m_.qd[i];
    }
  }

  [[nodiscard]] double true_obj(const Point& p) const
  {
    double f = m_.w_cost * m_.gen_cost(p.x);
    for (const int k : L_.devu) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      f += m_.w_dev * std::abs(p.x[static_cast<std::size_t>(m_.ipg(k))] - u.p0);
    }
    for (std::size_t s = 0; s < L_.shedb.size(); ++s) {
      const auto i = static_cast<std::size_t>(L_.shedb[s]);
      f += m_.shed[i] * m_.sigma * m_.pd[i] * p.f[s];
    }
    return f;
  }

  [[nodiscard]] double violation(const Point& p) const
  {
    std::vector<double> gp;
    std::vector<double> gq;
    full_mismatch(p, gp, gq);
    double v = 0.0;
    for (int i = 0; i < m_.nb; ++i) {
      v += std::abs(gp[static_cast<std::size_t>(i)])
          + std::abs(gq[static_cast<std::size_t>(i)]);
    }
    for (const int l : L_.rated) {
      const auto& b = m_.br[static_cast<std::size_t>(l)];
      for (const bool from : {true, false}) {
        const auto e = m_.end(l, from, p.x, /*hessian=*/false);
        v += std::max(0.0, std::hypot(e.p, e.q) - b.rate);
      }
    }
    return v;
  }

  [[nodiscard]] double merit(const Point& p) const
  {
    return true_obj(p) + (nu_ * violation(p));
  }

  /// Build the LP: boxes centred at `c`, values at `vp`, Jacobian at `jp`.
  void build(SolverBackend& lp,
             const Point& c,
             const Point& vp,
             const Point& jp,
             double r) const;

  /// The step size of `p` from `c` in box units.
  [[nodiscard]] double step_norm(const Point& c, const Point& p) const
  {
    double s = 0.0;
    for (int i = 0; i < m_.nb; ++i) {
      s = std::max({s,
                    std::abs(p.x[static_cast<std::size_t>(m_.iva(i))]
                             - c.x[static_cast<std::size_t>(m_.iva(i))])
                        / o_.trust_theta,
                    std::abs(p.x[static_cast<std::size_t>(m_.ivm(i))]
                             - c.x[static_cast<std::size_t>(m_.ivm(i))])
                        / o_.trust_v});
    }
    for (int k = 0; k < m_.ng; ++k) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      const double range = u.pmax - u.pmin;
      if (range > 1e-12) {
        s = std::max(s,
                     std::abs(p.x[static_cast<std::size_t>(m_.ipg(k))]
                              - c.x[static_cast<std::size_t>(m_.ipg(k))])
                         / (o_.trust_p * range));
      }
    }
    return s;
  }

  void add_tangent(int k, double p)
  {
    const auto& u = m_.units[static_cast<std::size_t>(k)];
    const double tol = 1e-9 * std::max(1.0, u.pmax - u.pmin);
    for (const auto& t : tangents_) {
      if (t.unit == k && std::abs(t.p - p) <= tol) {
        return;
      }
    }
    tangents_.push_back({.unit = k, .p = p});
  }

  [[nodiscard]] Point read_point(const SolverBackend& lp) const
  {
    Point p;
    const double* s = lp.col_solution();
    p.x.assign(s, s + L_.ncanon);
    p.f.resize(L_.shedb.size());
    for (std::size_t j = 0; j < L_.shedb.size(); ++j) {
      p.f[j] = std::clamp(s[L_.c_shed + static_cast<int>(j)], 0.0, 1.0);
    }
    return p;
  }

  /// LP model value at the LP solution (objective + penalised slacks,
  /// excluding the constant c0 terms, which `true_obj` includes).
  [[nodiscard]] double model_value(const SolverBackend& lp) const
  {
    double c0 = 0.0;
    for (const auto& u : m_.units) {
      c0 += u.c0;
    }
    // the LP prices its slacks at M; the model of the merit at ν
    const double* x = lp.col_solution();
    double slack = 0.0;
    for (int j = L_.c_slack; j < L_.c_slack + (4 * m_.nb); ++j) {
      slack += x[j];
    }
    for (int j = L_.c_ss; j < L_.c_ss + (2 * std::ssize(L_.rated)); ++j) {
      slack += x[j];
    }
    return lp.obj_value() + (m_.w_cost * c0) - ((M_ - nu_) * slack);
  }

  /// The merit penalty ν: twice the largest multiplier of the balance and
  /// MVA rows (an exact ℓ1 penalty needs ν > |λ|; rows on their
  /// elastic slack, priced at M, are left out), never above M.  With
  /// ν = M (the LP's elastic price, 1e3 × the largest marginal cost) the
  /// O(step²) linearisation error times M swamps the O(step) cost
  /// decrease near the optimum and the trust region collapses; ν set
  /// from the duals keeps the ratio test meaningful.  Set from the first
  /// duals, then only raised.  Returns true when ν changed.
  bool update_nu(const Duals& d)
  {
    double dmax = 0.0;
    for (const auto* v : {&d.lam_p, &d.lam_q, &d.mu_sf, &d.mu_st}) {
      for (const double y : *v) {
        // a row on its elastic slack prices at M: not a multiplier
        if (std::abs(y) < 0.5 * M_) {
          dmax = std::max(dmax, std::abs(y));
        }
      }
    }
    const double target = std::min(M_, (2.0 * dmax) + (1e-6 * M_));
    const double nu = nu_set_ ? std::max(nu_, target) : target;
    nu_set_ = true;
    if (nu == nu_) {
      return false;
    }
    nu_ = nu;
    return true;
  }

  void read_duals(const SolverBackend& lp,
                  const Point& c,
                  double r,
                  RouteOut& out) const;

  // A short-lived solver object of one `solve_slp` call; it never
  // outlives the model and the options it reads.
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  const Model& m_;
  const Options& o_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
  Layout L_;
  double M_;
  double nu_ {0.0};  ///< merit penalty (`update_nu`)
  bool nu_set_ {false};
  std::uint64_t sig_;
  std::vector<Tangent> tangents_;
};

void Slp::build(SolverBackend& lp,
                const Point& c,
                const Point& vp,
                const Point& jp,
                double r) const
{
  const int nrows = L_.r_tan + static_cast<int>(tangents_.size());
  const auto un = static_cast<std::size_t>(L_.ncols);
  std::vector<double> clb(un, 0.0);
  std::vector<double> cub(un, k_lp_inf);
  std::vector<double> obj(un, 0.0);
  std::vector<double> rlb(static_cast<std::size_t>(nrows), 0.0);
  std::vector<double> rub(static_cast<std::size_t>(nrows), 0.0);
  Triplets T;
  // ---- column bounds and costs ----
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const auto ia = static_cast<std::size_t>(m_.iva(i));
    const auto iv = static_cast<std::size_t>(m_.ivm(i));
    if (i == m_.ref) {
      clb[ia] = cub[ia] = 0.0;
    } else {
      clb[ia] = c.x[ia] - (r * o_.trust_theta);
      cub[ia] = c.x[ia] + (r * o_.trust_theta);
    }
    clb[iv] = std::max(m_.vmin[ui], c.x[iv] - (r * o_.trust_v));
    cub[iv] = std::min(m_.vmax[ui], c.x[iv] + (r * o_.trust_v));
    if (clb[iv] > cub[iv]) {
      clb[iv] = cub[iv] = std::clamp(c.x[iv], m_.vmin[ui], m_.vmax[ui]);
    }
  }
  for (int k = 0; k < m_.ng; ++k) {
    const auto& u = m_.units[static_cast<std::size_t>(k)];
    const auto ip = static_cast<std::size_t>(m_.ipg(k));
    const auto iq = static_cast<std::size_t>(m_.iqg(k));
    const double dp = r * o_.trust_p * (u.pmax - u.pmin);
    clb[ip] = std::max(u.pmin, c.x[ip] - dp);
    cub[ip] = std::min(u.pmax, c.x[ip] + dp);
    if (clb[ip] > cub[ip]) {
      clb[ip] = cub[ip] = std::clamp(c.x[ip], u.pmin, u.pmax);
    }
    // an unbounded Q gets a wide box (it has no cost; keeps the LP
    // bounded and the vertex local)
    const double dq = r * 10.0;
    clb[iq] = std::isfinite(u.qmin) ? u.qmin : c.x[iq] - dq;
    cub[iq] = std::isfinite(u.qmax) ? u.qmax : c.x[iq] + dq;
    if (m_.w_cost > 0.0 && L_.epi_of[static_cast<std::size_t>(k)] < 0) {
      obj[ip] = m_.w_cost * u.c1;
    }
  }
  for (int j = L_.c_slack; j < L_.c_slack + (4 * m_.nb); ++j) {
    obj[static_cast<std::size_t>(j)] = M_;
  }
  for (std::size_t j = 0; j < 2 * L_.rated.size(); ++j) {
    obj[static_cast<std::size_t>(L_.c_ss) + j] = M_;
  }
  for (std::size_t j = 0; j < 2 * L_.devu.size(); ++j) {
    obj[static_cast<std::size_t>(L_.c_dev) + j] = m_.w_dev;
  }
  for (std::size_t s = 0; s < L_.shedb.size(); ++s) {
    const auto i = static_cast<std::size_t>(L_.shedb[s]);
    const auto col = static_cast<std::size_t>(L_.c_shed) + s;
    cub[col] = 1.0;
    obj[col] = m_.shed[i] * m_.sigma * m_.pd[i];
  }
  for (std::size_t e = 0; e < L_.epi.size(); ++e) {
    const auto col = static_cast<std::size_t>(L_.c_t) + e;
    clb[col] = -k_lp_inf;
    obj[col] = m_.w_cost;
  }
  // ---- P / Q rows: J·x + lin = J·x_j − g_nl(x_v) + J·(x_v − x_j) ----
  std::vector<double> gp;
  std::vector<double> gq;
  m_.mismatch(vp.x, gp, gq);
  // J (at jp) per row as a dense-ish accumulation: rows × canonical
  // entries collected per branch end; rhs uses J·(x_v) − g(x_v)
  std::vector<double> jx_p(static_cast<std::size_t>(m_.nb), 0.0);
  std::vector<double> jx_q(static_cast<std::size_t>(m_.nb), 0.0);
  const auto addj = [&](int row, bool qrow, int col, double v)
  {
    T.add(row, col, v);
    const double xv = vp.x[static_cast<std::size_t>(col)];
    (qrow ? jx_q : jx_p)[static_cast<std::size_t>(row - (qrow ? m_.nb : 0))] +=
        v * xv;
  };
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const double vm = jp.x[static_cast<std::size_t>(m_.ivm(i))];
    addj(i, false, m_.ivm(i), -2.0 * m_.gs[ui] * vm);
    addj(m_.nb + i, true, m_.ivm(i), 2.0 * m_.bs[ui] * vm);
    for (const int k : m_.bus_units[ui]) {
      addj(i, false, m_.ipg(k), 1.0);
      addj(m_.nb + i, true, m_.iqg(k), 1.0);
    }
    const int sp = L_.c_slack + i;
    T.add(i, sp, 1.0);  // s_P⁺
    T.add(i, sp + m_.nb, -1.0);  // s_P⁻
    T.add(m_.nb + i, sp + (2 * m_.nb), 1.0);  // s_Q⁺
    T.add(m_.nb + i, sp + (3 * m_.nb), -1.0);  // s_Q⁻
  }
  for (std::size_t s = 0; s < L_.shedb.size(); ++s) {
    const int i = L_.shedb[s];
    const auto ui = static_cast<std::size_t>(i);
    T.add(i, L_.c_shed + static_cast<int>(s), m_.pd[ui]);
    T.add(m_.nb + i, L_.c_shed + static_cast<int>(s), m_.qd[ui]);
  }
  for (int l = 0; l < std::ssize(m_.br); ++l) {
    const auto& b = m_.br[static_cast<std::size_t>(l)];
    for (const bool from : {true, false}) {
      const auto e = m_.end(l, from, jp.x, /*hessian=*/false);
      const auto vars = m_.end_vars(l, from);
      const int bus = from ? b.f : b.t;
      for (std::size_t a = 0; a < 4; ++a) {
        addj(bus, false, vars[a], -e.dp[a]);
        addj(m_.nb + bus, true, vars[a], -e.dq[a]);
      }
    }
  }
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    rlb[ui] = rub[ui] = jx_p[ui] - gp[ui];
    rlb[ui + static_cast<std::size_t>(m_.nb)] =
        rub[ui + static_cast<std::size_t>(m_.nb)] = jx_q[ui] - gq[ui];
  }
  // ---- MVA rows: |S|(x_v) + ∇|S|(x_j)·(x − x_v) − s ≤ rate ----
  for (std::size_t q = 0; q < L_.rated.size(); ++q) {
    const int l = L_.rated[q];
    const auto& b = m_.br[static_cast<std::size_t>(l)];
    for (int side = 0; side < 2; ++side) {
      const bool from = side == 0;
      const int row = L_.r_s + (2 * static_cast<int>(q)) + side;
      const auto ej = m_.end(l, from, jp.x, /*hessian=*/false);
      const auto ev = m_.end(l, from, vp.x, /*hessian=*/false);
      const double sj = std::max(std::hypot(ej.p, ej.q), 1e-6 * b.rate);
      const double sv = std::hypot(ev.p, ev.q);
      const auto vars = m_.end_vars(l, from);
      double gx = 0.0;
      for (std::size_t a = 0; a < 4; ++a) {
        const double g = ((ej.p * ej.dp[a]) + (ej.q * ej.dq[a])) / sj;
        T.add(row, vars[a], g);
        gx += g * vp.x[static_cast<std::size_t>(vars[a])];
      }
      T.add(row, L_.c_ss + (2 * static_cast<int>(q)) + side, -1.0);
      rlb[static_cast<std::size_t>(row)] = -k_lp_inf;
      rub[static_cast<std::size_t>(row)] = b.rate - sv + gx;
    }
  }
  // ---- angle rows ----
  for (std::size_t q = 0; q < L_.angl.size(); ++q) {
    const auto& b = m_.br[static_cast<std::size_t>(L_.angl[q])];
    const int row = L_.r_ang + static_cast<int>(q);
    T.add(row, m_.iva(b.f), 1.0);
    T.add(row, m_.iva(b.t), -1.0);
    rlb[static_cast<std::size_t>(row)] =
        std::isfinite(b.amin) ? b.amin : -k_lp_inf;
    rub[static_cast<std::size_t>(row)] =
        std::isfinite(b.amax) ? b.amax : k_lp_inf;
  }
  // ---- dev rows: P − d⁺ + d⁻ = P⁰ ----
  for (std::size_t q = 0; q < L_.devu.size(); ++q) {
    const int k = L_.devu[q];
    const int row = L_.r_dev + static_cast<int>(q);
    T.add(row, m_.ipg(k), 1.0);
    T.add(row, L_.c_dev + (2 * static_cast<int>(q)), -1.0);
    T.add(row, L_.c_dev + (2 * static_cast<int>(q)) + 1, 1.0);
    rlb[static_cast<std::size_t>(row)] = rub[static_cast<std::size_t>(row)] =
        m_.units[static_cast<std::size_t>(k)].p0;
  }
  // ---- cost tangents: t − (c1 + 2 c2 p_j) P ≥ −c2 p_j² ----
  for (std::size_t q = 0; q < tangents_.size(); ++q) {
    const auto& tg = tangents_[q];
    const auto& u = m_.units[static_cast<std::size_t>(tg.unit)];
    const int row = L_.r_tan + static_cast<int>(q);
    T.add(row, L_.c_t + L_.epi_of[static_cast<std::size_t>(tg.unit)], 1.0);
    T.add(row, m_.ipg(tg.unit), -(u.c1 + (2.0 * u.c2 * tg.p)));
    rlb[static_cast<std::size_t>(row)] = -u.c2 * tg.p * tg.p;
    rub[static_cast<std::size_t>(row)] = k_lp_inf;
  }
  // ---- CSC (the Jacobian sums several branch ends per entry) ----
  const auto a = to_csc(L_.ncols, T.row, T.col, T.val);
  const double inf = lp.infinity();
  for (auto* v : {&clb, &cub, &rlb, &rub}) {
    for (auto& x : *v) {
      if (x >= k_lp_inf) {
        x = inf;
      } else if (x <= -k_lp_inf) {
        x = -inf;
      }
    }
  }
  lp.load_problem(L_.ncols,
                  nrows,
                  a.beg.data(),
                  a.ind.data(),
                  a.val.data(),
                  clb.data(),
                  cub.data(),
                  obj.data(),
                  rlb.data(),
                  rub.data());
}

void Slp::read_duals(const SolverBackend& lp,
                     const Point& c,
                     double r,
                     RouteOut& out) const
{
  auto& d = out.duals;
  d.resize(m_);
  const double* y = lp.row_price();
  const double* rc = lp.reduced_cost();
  const double* lo = lp.col_lower();
  const double* up = lp.col_upper();
  const double* xs = lp.col_solution();
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    d.lam_p[ui] = y[i];  // rhs carries +P_d: ∂obj/∂P_d
    d.lam_q[ui] = y[m_.nb + i];
  }
  const auto bound_mu = [&](int col,
                            double phys_lo,
                            double phys_hi,
                            double& mlo,
                            double& mhi,
                            double& kkt)
  {
    const double dj = rc[col];
    const double x = xs[col];
    const double tol = 1e-9 * std::max(1.0, std::abs(x));
    const bool at_lo = std::abs(x - lo[col]) <= tol;
    const bool at_hi = std::abs(x - up[col]) <= tol;
    const bool phys_l = std::abs(lo[col] - phys_lo) <= tol;
    const bool phys_h = std::abs(up[col] - phys_hi) <= tol;
    if (at_lo && dj > 0.0) {
      if (phys_l) {
        mlo = dj;
      } else {
        kkt = std::max(kkt, std::abs(dj));
      }
    } else if (at_hi && dj < 0.0) {
      if (phys_h) {
        mhi = -dj;
      } else {
        kkt = std::max(kkt, std::abs(dj));
      }
    }
  };
  double kkt = 0.0;
  double dummy_lo = 0.0;
  double dummy_hi = 0.0;
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    bound_mu(
        m_.ivm(i), m_.vmin[ui], m_.vmax[ui], d.mu_vmin[ui], d.mu_vmax[ui], kkt);
    if (i != m_.ref) {
      bound_mu(m_.iva(i), -k_inf, k_inf, dummy_lo, dummy_hi, kkt);
    }
  }
  for (int k = 0; k < m_.ng; ++k) {
    const auto uk = static_cast<std::size_t>(k);
    const auto& u = m_.units[uk];
    bound_mu(m_.ipg(k), u.pmin, u.pmax, d.mu_pmin[uk], d.mu_pmax[uk], kkt);
    bound_mu(m_.iqg(k), u.qmin, u.qmax, d.mu_qmin[uk], d.mu_qmax[uk], kkt);
  }
  for (std::size_t q = 0; q < L_.rated.size(); ++q) {
    const auto ul = static_cast<std::size_t>(L_.rated[q]);
    d.mu_sf[ul] = std::max(0.0, -y[L_.r_s + (2 * static_cast<int>(q))]);
    d.mu_st[ul] = std::max(0.0, -y[L_.r_s + (2 * static_cast<int>(q)) + 1]);
  }
  for (std::size_t q = 0; q < L_.angl.size(); ++q) {
    d.mu_ang[static_cast<std::size_t>(L_.angl[q])] =
        std::abs(y[L_.r_ang + static_cast<int>(q)]);
  }
  out.kkt = kkt;
  std::ignore = c;
  std::ignore = r;
}

RouteOut Slp::run(std::vector<double> x0, const WarmStart* start)
{
  RouteOut out;
  auto made = make_lp(o_.lp_solver);
  if (!made) {
    out.status = Status::unavailable;
    out.message =
        std::format("no LP solver for the AC-OPF SLP: {}", made.error());
    return out;
  }
  std::unique_ptr<SolverBackend> lp = std::move(made->lp);
  out.solver = std::move(made->name);
  SolverOptions so;
  so.algorithm = LPAlgo::dual;
  so.threads = std::max(1, o_.lp_threads);
  so.presolve = false;
  so.log_level = 0;
  so.advanced_basis = true;
  lp->apply_options(so);

  Point c {.x = std::move(x0), .f = std::vector<double>(L_.shedb.size(), 0.0)};
  double r = 1.0;
  Basis basis;
  bool use_basis = false;
  if (start != nullptr && start->signature == sig_) {
    if (start->radius > 0.0) {
      r = start->radius;
    }
    if (!start->lp_basis.empty()) {
      basis = start->lp_basis;
      use_basis = true;
      out.warm_duals = true;
    }
  }
  // static tangents + one at the start
  for (const int k : L_.epi) {
    const auto& u = m_.units[static_cast<std::size_t>(k)];
    const int n = std::max(o_.cost_tangents, 1);
    for (int j = 0; j <= n; ++j) {
      add_tangent(k, u.pmin + ((u.pmax - u.pmin) * j / n));
    }
    add_tangent(k, c.x[static_cast<std::size_t>(m_.ipg(k))]);
  }
  double phi = merit(c);
  const auto solve_lp = [&](const Point& vp) -> bool
  {
    build(*lp, c, vp, c, r);
    if (use_basis) {
      // rows appended since the basis was taken are basic
      Basis b = basis;
      b.row_status.resize(static_cast<std::size_t>(lp->get_num_rows()),
                          BasisStatus::basic);
      if (b.col_status.size() == static_cast<std::size_t>(lp->get_num_cols())) {
        std::ignore = lp->set_basis(b);
      }
    }
    lp->initial_solve();
    out.lp_iterations += lp->last_solve_effort().iterations;
    if (!lp->is_proven_optimal()) {
      // a stale basis: retry cold
      lp->clear_basis();
      build(*lp, c, vp, c, r);
      lp->initial_solve();
      out.lp_iterations += lp->last_solve_effort().iterations;
    }
    if (!lp->is_proven_optimal()) {
      return false;
    }
    if (auto b = lp->get_basis()) {
      basis = std::move(*b);
      use_basis = true;
    }
    return true;
  };
  const double tol = o_.tolerance;
  bool converged = false;
  bool stalled = false;
  int stall = 0;
  bool have_duals = false;
  for (int it = 0; it < o_.max_iterations; ++it) {
    out.iterations = it + 1;
    if (!solve_lp(c)) {
      out.status = Status::solver_error;
      out.message = std::format("SLP LP not optimal at iteration {} ({})",
                                it,
                                lp->raw_status().second);
      out.x = c.x;
      return out;
    }
    read_duals(*lp, c, r, out);
    have_duals = true;
    if (update_nu(out.duals)) {
      phi = merit(c);
    }
    const double mval = model_value(*lp);
    const double pred = phi - mval;
    Point cand = read_point(*lp);
    const double s = step_norm(c, cand);
    const double viol_c = violation(c);
    const auto verdict = slp_step_verdict(phi, mval, s, viol_c, tol);
    if (verdict == SlpStep::error) {
      out.status = Status::solver_error;
      out.message = std::isfinite(phi) && std::isfinite(mval)
          ? std::format(
                "SLP LP model {} above the merit {} at iteration {} "
                "(negative predicted decrease)",
                mval,
                phi,
                it)
          : std::format("SLP merit {} / LP model {} not finite at iteration {}",
                        phi,
                        mval,
                        it);
      out.x = c.x;
      return out;
    }
    if (verdict == SlpStep::converged) {
      converged = true;
      break;
    }
    double phi_n = merit(cand);
    if (!std::isfinite(phi_n)) {
      out.status = Status::solver_error;
      out.message = std::format(
          "SLP merit {} at the candidate not finite at iteration {}",
          phi_n,
          it);
      out.x = c.x;
      return out;
    }
    double rho = (phi - phi_n) / pred;
    if (rho < 0.1 && o_.second_order_correction) {
      // second-order correction: values at the candidate, Jacobian at c
      if (solve_lp(cand)) {
        Point soc = read_point(*lp);
        const double phi_s = merit(soc);
        const double rho_s = (phi - phi_s) / pred;
        if (rho_s >= 0.1) {
          cand = std::move(soc);
          phi_n = phi_s;
          rho = rho_s;
        }
      }
    }
    if (rho >= 0.1) {
      // stall: the merit no longer moves (relative 1e-9) over 5 accepted
      // feasible steps.  SLP converges linearly where the optimum is not
      // a vertex of the linearisation; this ends the tail (the remaining
      // KKT error is reported as kkt_residual).
      const double rel = (phi - phi_n) / std::max(1.0, std::abs(phi));
      stall = rel < 1e-9 && violation(cand) <= tol ? stall + 1 : 0;
      c = std::move(cand);
      phi = phi_n;
      if (stall >= 5) {
        converged = true;
        stalled = true;
        break;
      }
      for (const int k : L_.epi) {
        add_tangent(k, c.x[static_cast<std::size_t>(m_.ipg(k))]);
      }
      if (rho > 0.75 && s >= 0.9 * r) {
        r = std::min(2.0 * r, 4.0);
      } else if (rho < 0.25) {
        r = std::max(0.25 * s, 1e-12);
      }
    } else {
      ++out.rejected;
      r = std::max(0.25 * s, 1e-12);
    }
    // a trust box below 1e-6 of its base size around a feasible point
    // (|ΔV| < 5e-8 p.u.): nothing left to gain
    if (r < 1e-6 && violation(c) <= tol) {
      converged = true;
      stalled = true;
      break;
    }
    if (r < 1e-10) {
      converged = violation(c) <= tol;
      break;
    }
  }
  if (!have_duals || out.iterations >= o_.max_iterations) {
    // the duals of the final centre
    if (solve_lp(c)) {
      read_duals(*lp, c, r, out);
    }
  }
  out.x = c.x;
  // slack / shed at the AC point itself
  std::vector<double> gp;
  std::vector<double> gq;
  full_mismatch(c, gp, gq);
  out.slack_p.assign(static_cast<std::size_t>(m_.nb), 0.0);
  out.slack_q.assign(static_cast<std::size_t>(m_.nb), 0.0);
  out.shed.assign(static_cast<std::size_t>(m_.nb), 0.0);
  double maxg = 0.0;
  for (int i = 0; i < m_.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    // g = injection − demand: a negative g is a missing injection
    out.slack_p[ui] = -gp[ui];
    out.slack_q[ui] = -gq[ui];
    maxg = std::max({maxg, std::abs(gp[ui]), std::abs(gq[ui])});
  }
  for (std::size_t s = 0; s < L_.shedb.size(); ++s) {
    const auto i = static_cast<std::size_t>(L_.shedb[s]);
    out.shed[i] = c.f[s] * m_.pd[i];
  }
  out.objective = true_obj(c);
  if (converged) {
    out.status = maxg <= tol ? Status::optimal : Status::infeasible;
  } else {
    out.status = Status::not_converged;
  }
  out.message = std::format("SLP {} iterations ({} rejected), radius {:.3g}{}",
                            out.iterations,
                            out.rejected,
                            r,
                            stalled ? ", stalled" : "");
  out.warm_out.lp_basis = basis;
  out.warm_out.radius = std::max(r, 1e-3);
  out.warm_out.signature = sig_;
  return out;
}

}  // namespace

RouteOut solve_slp(const Model& m,
                   const Options& o,
                   std::vector<double> x0,
                   const WarmStart* start,
                   std::uint64_t sig)
{
  Slp slp(m, o, sig);
  return slp.run(std::move(x0), start);
}

}  // namespace gtopt::acopf::detail
