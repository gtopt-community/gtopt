/**
 * @file      ac_opf_nlp.cpp
 * @brief     AC-OPF as an NLP (exact Hessian) solved through an NLP
 *            plugin (Ipopt; docs/methods/ac-opf.md §2.2)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Variables: [θ | V | P_g | Q_g | s_P⁺ s_P⁻ s_Q⁺ s_Q⁻ | d⁺ d⁻ | f].
 * Rows:      [P (= 0) | Q (= 0) | |S_f|², |S_t|² ≤ rate² | angle | dev].
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <unordered_map>

#include <gtopt/ac_opf_model.hpp>
#include <gtopt/nlp_backend.hpp>
#include <gtopt/nlp_registry.hpp>

namespace gtopt::acopf::detail
{

namespace
{

/// An int index (sum computed in int, checked non-negative by the
/// callers' layout) as a container subscript.
[[nodiscard]] constexpr std::size_t sidx(int i) noexcept
{
  return static_cast<std::size_t>(i);
}

constexpr double k_big = 1e20;

class AcOpfNlp final : public NlpProblem
{
public:
  AcOpfNlp(const Model& m, double penalty)
      : m_(m)
      , M_(penalty)
  {
    layout();
    structure();
  }

  [[nodiscard]] int num_vars() const override { return n_; }
  [[nodiscard]] int num_cons() const override { return mrow_; }

  void bounds(std::span<double> xl,
              std::span<double> xu,
              std::span<double> gl,
              std::span<double> gu) const override
  {
    std::ranges::fill(xl, -k_big);
    std::ranges::fill(xu, k_big);
    for (int i = 0; i < m_.nb; ++i) {
      const auto ui = static_cast<std::size_t>(i);
      if (i == m_.ref) {
        xl[ui] = xu[ui] = 0.0;
      }
      xl[static_cast<std::size_t>(m_.ivm(i))] = m_.vmin[ui];
      xu[static_cast<std::size_t>(m_.ivm(i))] = m_.vmax[ui];
    }
    for (int k = 0; k < m_.ng; ++k) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      xl[static_cast<std::size_t>(m_.ipg(k))] = u.pmin;
      xu[static_cast<std::size_t>(m_.ipg(k))] = u.pmax;
      xl[static_cast<std::size_t>(m_.iqg(k))] = std::max(u.qmin, -k_big);
      xu[static_cast<std::size_t>(m_.iqg(k))] = std::min(u.qmax, k_big);
    }
    for (int j = c_slack_; j < n_; ++j) {
      xl[static_cast<std::size_t>(j)] = 0.0;
    }
    for (int j = c_shed_; j < n_; ++j) {
      xu[static_cast<std::size_t>(j)] = 1.0;
    }
    std::ranges::fill(gl, 0.0);
    std::ranges::fill(gu, 0.0);
    for (std::size_t q = 0; q < rated_.size(); ++q) {
      const double r = m_.br[static_cast<std::size_t>(rated_[q])].rate;
      for (int s = 0; s < 2; ++s) {
        const auto row = sidx(r_s_ + (2 * static_cast<int>(q)) + s);
        gl[row] = -k_big;
        gu[row] = r * r;
      }
    }
    for (std::size_t q = 0; q < angl_.size(); ++q) {
      const auto& b = m_.br[static_cast<std::size_t>(angl_[q])];
      const auto row = static_cast<std::size_t>(r_ang_) + q;
      gl[row] = std::isfinite(b.amin) ? b.amin : -k_big;
      gu[row] = std::isfinite(b.amax) ? b.amax : k_big;
    }
    for (std::size_t q = 0; q < devu_.size(); ++q) {
      const auto row = static_cast<std::size_t>(r_dev_) + q;
      gl[row] = gu[row] = m_.units[static_cast<std::size_t>(devu_[q])].p0;
    }
  }

  [[nodiscard]] std::pair<std::span<const int>, std::span<const int>>
  jacobian_structure() const override
  {
    return {jr_, jc_};
  }
  [[nodiscard]] std::pair<std::span<const int>, std::span<const int>>
  hessian_structure() const override
  {
    return {hr_, hc_};
  }

  [[nodiscard]] bool eval_f(std::span<const double> x, double& f) const override
  {
    f = 0.0;
    for (int k = 0; k < m_.ng; ++k) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      const double p = x[static_cast<std::size_t>(m_.ipg(k))];
      f += m_.w_cost * (u.c0 + (u.c1 * p) + (u.c2 * p * p));
    }
    for (int j = c_slack_; j < c_dev_; ++j) {
      f += M_ * x[static_cast<std::size_t>(j)];
    }
    for (int j = c_dev_; j < c_shed_; ++j) {
      f += m_.w_dev * x[static_cast<std::size_t>(j)];
    }
    for (std::size_t s = 0; s < shedb_.size(); ++s) {
      f += shed_cost(s) * x[static_cast<std::size_t>(c_shed_) + s];
    }
    return std::isfinite(f);
  }

  [[nodiscard]] bool eval_grad_f(std::span<const double> x,
                                 std::span<double> g) const override
  {
    std::ranges::fill(g, 0.0);
    for (int k = 0; k < m_.ng; ++k) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      const double p = x[static_cast<std::size_t>(m_.ipg(k))];
      g[static_cast<std::size_t>(m_.ipg(k))] =
          m_.w_cost * (u.c1 + (2.0 * u.c2 * p));
    }
    for (int j = c_slack_; j < c_dev_; ++j) {
      g[static_cast<std::size_t>(j)] = M_;
    }
    for (int j = c_dev_; j < c_shed_; ++j) {
      g[static_cast<std::size_t>(j)] = m_.w_dev;
    }
    for (std::size_t s = 0; s < shedb_.size(); ++s) {
      g[static_cast<std::size_t>(c_shed_) + s] = shed_cost(s);
    }
    return true;
  }

  [[nodiscard]] bool eval_g(std::span<const double> xs,
                            std::span<double> g) const override
  {
    const std::vector<double> x(xs.begin(), xs.begin() + m_.ncanon());
    std::vector<double> gp;
    std::vector<double> gq;
    m_.mismatch(x, gp, gq);
    for (int i = 0; i < m_.nb; ++i) {
      const auto ui = static_cast<std::size_t>(i);
      const int sp = c_slack_ + i;
      gp[ui] += xs[static_cast<std::size_t>(sp)] - xs[sidx(sp + m_.nb)];
      gq[ui] += xs[sidx(sp + (2 * m_.nb))] - xs[sidx(sp + (3 * m_.nb))];
      g[ui] = gp[ui];
      g[ui + static_cast<std::size_t>(m_.nb)] = gq[ui];
    }
    for (std::size_t s = 0; s < shedb_.size(); ++s) {
      const auto i = static_cast<std::size_t>(shedb_[s]);
      const double f = xs[static_cast<std::size_t>(c_shed_) + s];
      g[i] += f * m_.pd[i];
      g[i + static_cast<std::size_t>(m_.nb)] += f * m_.qd[i];
    }
    for (std::size_t q = 0; q < rated_.size(); ++q) {
      for (int s = 0; s < 2; ++s) {
        const auto e = m_.end(rated_[q], s == 0, x, /*hessian=*/false);
        g[sidx(r_s_ + (2 * static_cast<int>(q)) + s)] =
            (e.p * e.p) + (e.q * e.q);
      }
    }
    for (std::size_t q = 0; q < angl_.size(); ++q) {
      const auto& b = m_.br[static_cast<std::size_t>(angl_[q])];
      g[static_cast<std::size_t>(r_ang_) + q] =
          x[static_cast<std::size_t>(b.f)] - x[static_cast<std::size_t>(b.t)];
    }
    for (std::size_t q = 0; q < devu_.size(); ++q) {
      const int c = c_dev_ + (2 * static_cast<int>(q));
      g[static_cast<std::size_t>(r_dev_) + q] =
          x[static_cast<std::size_t>(m_.ipg(devu_[q]))]
          - xs[static_cast<std::size_t>(c)] + xs[sidx(c + 1)];
    }
    return true;
  }

  [[nodiscard]] bool eval_jac_g(std::span<const double> xs,
                                std::span<double> v) const override
  {
    const std::vector<double> x(xs.begin(), xs.begin() + m_.ncanon());
    std::ranges::copy(jconst_, v.begin());
    for (int i = 0; i < m_.nb; ++i) {
      const auto ui = static_cast<std::size_t>(i);
      const double vm = x[static_cast<std::size_t>(m_.ivm(i))];
      v[static_cast<std::size_t>(j_pvm_[ui])] += -2.0 * m_.gs[ui] * vm;
      v[static_cast<std::size_t>(j_qvm_[ui])] += 2.0 * m_.bs[ui] * vm;
    }
    for (int l = 0; l < std::ssize(m_.br); ++l) {
      for (int s = 0; s < 2; ++s) {
        const auto e = m_.end(l, s == 0, x, /*hessian=*/false);
        const auto& sp = j_end_[(2 * static_cast<std::size_t>(l))
                                + static_cast<std::size_t>(s)];
        for (std::size_t a = 0; a < 4; ++a) {
          v[static_cast<std::size_t>(sp.p[a])] -= e.dp[a];
          v[static_cast<std::size_t>(sp.q[a])] -= e.dq[a];
          if (sp.s[a] >= 0) {
            v[static_cast<std::size_t>(sp.s[a])] =
                2.0 * ((e.p * e.dp[a]) + (e.q * e.dq[a]));
          }
        }
      }
    }
    return true;
  }

  [[nodiscard]] bool eval_hessian(std::span<const double> xs,
                                  double sigma,
                                  std::span<const double> lambda,
                                  std::span<double> v) const override
  {
    const std::vector<double> x(xs.begin(), xs.begin() + m_.ncanon());
    std::ranges::fill(v, 0.0);
    for (int k = 0; k < m_.ng; ++k) {
      const auto& u = m_.units[static_cast<std::size_t>(k)];
      v[static_cast<std::size_t>(h_pg_[static_cast<std::size_t>(k)])] +=
          sigma * m_.w_cost * 2.0 * u.c2;
    }
    for (int i = 0; i < m_.nb; ++i) {
      const auto ui = static_cast<std::size_t>(i);
      v[static_cast<std::size_t>(h_vm_[ui])] +=
          (lambda[ui] * (-2.0 * m_.gs[ui]))
          + (lambda[ui + static_cast<std::size_t>(m_.nb)] * (2.0 * m_.bs[ui]));
    }
    for (int l = 0; l < std::ssize(m_.br); ++l) {
      const auto& b = m_.br[static_cast<std::size_t>(l)];
      for (int s = 0; s < 2; ++s) {
        const bool from = s == 0;
        const auto e = m_.end(l, from, x, /*hessian=*/true);
        const int bus = from ? b.f : b.t;
        const double lp = lambda[static_cast<std::size_t>(bus)];
        const double lq = lambda[sidx(bus + m_.nb)];
        const auto qs = s_row_of_[static_cast<std::size_t>(l)];
        const double ls = qs >= 0 ? lambda[sidx(r_s_ + (2 * qs) + s)] : 0.0;
        const auto& slots = h_end_[(2 * static_cast<std::size_t>(l))
                                   + static_cast<std::size_t>(s)];
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c <= r; ++c) {
            const auto pk = static_cast<std::size_t>(packed(r, c));
            double h = (-lp * e.hp[pk]) - (lq * e.hq[pk]);
            if (ls != 0.0) {
              const auto ur = static_cast<std::size_t>(r);
              const auto uc = static_cast<std::size_t>(c);
              h += ls * 2.0
                  * ((e.dp[ur] * e.dp[uc]) + (e.p * e.hp[pk])
                     + (e.dq[ur] * e.dq[uc]) + (e.q * e.hq[pk]));
            }
            v[static_cast<std::size_t>(slots[pk])] += h;
          }
        }
      }
    }
    return true;
  }

  // layout accessors for the result mapping
  [[nodiscard]] int c_slack() const noexcept { return c_slack_; }
  [[nodiscard]] int c_shed() const noexcept { return c_shed_; }
  [[nodiscard]] const std::vector<int>& rated() const noexcept
  {
    return rated_;
  }
  [[nodiscard]] const std::vector<int>& angl() const noexcept { return angl_; }
  [[nodiscard]] const std::vector<int>& shedb() const noexcept
  {
    return shedb_;
  }
  [[nodiscard]] int r_s() const noexcept { return r_s_; }
  [[nodiscard]] int r_ang() const noexcept { return r_ang_; }

private:
  [[nodiscard]] double shed_cost(std::size_t s) const noexcept
  {
    const auto i = static_cast<std::size_t>(shedb_[s]);
    return m_.shed[i] * m_.sigma * m_.pd[i];
  }

  void layout()
  {
    c_slack_ = m_.ncanon();
    c_dev_ = c_slack_ + (4 * m_.nb);
    for (int k = 0; k < m_.ng; ++k) {
      if (m_.dev[static_cast<std::size_t>(k)] != 0) {
        devu_.push_back(k);
      }
    }
    c_shed_ = c_dev_ + (2 * static_cast<int>(devu_.size()));
    for (int i = 0; i < m_.nb; ++i) {
      if (m_.shed[static_cast<std::size_t>(i)] > 0.0
          && std::abs(m_.pd[static_cast<std::size_t>(i)]) > 0.0)
      {
        shedb_.push_back(i);
      }
    }
    n_ = c_shed_ + static_cast<int>(shedb_.size());
    s_row_of_.assign(m_.br.size(), -1);
    for (int l = 0; l < std::ssize(m_.br); ++l) {
      if (m_.br[static_cast<std::size_t>(l)].rated()) {
        s_row_of_[static_cast<std::size_t>(l)] =
            static_cast<int>(rated_.size());
        rated_.push_back(l);
      }
      if (m_.br[static_cast<std::size_t>(l)].angle_limited()) {
        angl_.push_back(l);
      }
    }
    r_s_ = 2 * m_.nb;
    r_ang_ = r_s_ + (2 * static_cast<int>(rated_.size()));
    r_dev_ = r_ang_ + static_cast<int>(angl_.size());
    mrow_ = r_dev_ + static_cast<int>(devu_.size());
  }

  struct EndSlots
  {
    std::array<int, 4> p {};
    std::array<int, 4> q {};
    std::array<int, 4> s {-1, -1, -1, -1};
  };

  void structure()
  {
    std::unordered_map<std::int64_t, int> jmap;
    const auto jslot = [&](int row, int col, double constant = 0.0)
    {
      const auto key = (static_cast<std::int64_t>(row) * n_) + col;
      auto [it, fresh] = jmap.try_emplace(key, static_cast<int>(jr_.size()));
      if (fresh) {
        jr_.push_back(row);
        jc_.push_back(col);
        jconst_.push_back(0.0);
      }
      jconst_[static_cast<std::size_t>(it->second)] += constant;
      return it->second;
    };
    const auto un = static_cast<std::size_t>(m_.nb);
    j_pvm_.resize(un);
    j_qvm_.resize(un);
    for (int i = 0; i < m_.nb; ++i) {
      const auto ui = static_cast<std::size_t>(i);
      j_pvm_[ui] = jslot(i, m_.ivm(i));
      j_qvm_[ui] = jslot(m_.nb + i, m_.ivm(i));
      for (const int k : m_.bus_units[ui]) {
        jslot(i, m_.ipg(k), 1.0);
        jslot(m_.nb + i, m_.iqg(k), 1.0);
      }
      const int sp = c_slack_ + i;
      jslot(i, sp, 1.0);
      jslot(i, sp + m_.nb, -1.0);
      jslot(m_.nb + i, sp + (2 * m_.nb), 1.0);
      jslot(m_.nb + i, sp + (3 * m_.nb), -1.0);
    }
    for (std::size_t s = 0; s < shedb_.size(); ++s) {
      const int i = shedb_[s];
      const auto ui = static_cast<std::size_t>(i);
      jslot(i, c_shed_ + static_cast<int>(s), m_.pd[ui]);
      jslot(m_.nb + i, c_shed_ + static_cast<int>(s), m_.qd[ui]);
    }
    j_end_.resize(2 * m_.br.size());
    for (int l = 0; l < std::ssize(m_.br); ++l) {
      const auto& b = m_.br[static_cast<std::size_t>(l)];
      for (int s = 0; s < 2; ++s) {
        const bool from = s == 0;
        const auto vars = m_.end_vars(l, from);
        const int bus = from ? b.f : b.t;
        auto& es = j_end_[(2 * static_cast<std::size_t>(l))
                          + static_cast<std::size_t>(s)];
        for (std::size_t a = 0; a < 4; ++a) {
          es.p[a] = jslot(bus, vars[a]);
          es.q[a] = jslot(m_.nb + bus, vars[a]);
          if (const int q = s_row_of_[static_cast<std::size_t>(l)]; q >= 0) {
            es.s[a] = jslot(r_s_ + (2 * q) + s, vars[a]);
          }
        }
      }
    }
    for (std::size_t q = 0; q < angl_.size(); ++q) {
      const auto& b = m_.br[static_cast<std::size_t>(angl_[q])];
      jslot(r_ang_ + static_cast<int>(q), m_.iva(b.f), 1.0);
      jslot(r_ang_ + static_cast<int>(q), m_.iva(b.t), -1.0);
    }
    for (std::size_t q = 0; q < devu_.size(); ++q) {
      const int row = r_dev_ + static_cast<int>(q);
      const int c = c_dev_ + (2 * static_cast<int>(q));
      jslot(row, m_.ipg(devu_[q]), 1.0);
      jslot(row, c, -1.0);
      jslot(row, c + 1, 1.0);
    }
    // Hessian (lower triangle)
    std::unordered_map<std::int64_t, int> hmap;
    const auto hslot = [&](int a, int b)
    {
      const int r = std::max(a, b);
      const int c = std::min(a, b);
      const auto key = (static_cast<std::int64_t>(r) * n_) + c;
      auto [it, fresh] = hmap.try_emplace(key, static_cast<int>(hr_.size()));
      if (fresh) {
        hr_.push_back(r);
        hc_.push_back(c);
      }
      return it->second;
    };
    h_pg_.resize(static_cast<std::size_t>(m_.ng));
    for (int k = 0; k < m_.ng; ++k) {
      h_pg_[static_cast<std::size_t>(k)] = hslot(m_.ipg(k), m_.ipg(k));
    }
    h_vm_.resize(un);
    for (int i = 0; i < m_.nb; ++i) {
      h_vm_[static_cast<std::size_t>(i)] = hslot(m_.ivm(i), m_.ivm(i));
    }
    h_end_.resize(2 * m_.br.size());
    for (int l = 0; l < std::ssize(m_.br); ++l) {
      for (int s = 0; s < 2; ++s) {
        const auto vars = m_.end_vars(l, s == 0);
        auto& sl = h_end_[(2 * static_cast<std::size_t>(l))
                          + static_cast<std::size_t>(s)];
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c <= r; ++c) {
            sl[static_cast<std::size_t>(packed(r, c))] =
                hslot(vars[static_cast<std::size_t>(r)],
                      vars[static_cast<std::size_t>(c)]);
          }
        }
      }
    }
  }

  const Model& m_;
  double M_;
  int n_ {0};
  int mrow_ {0};
  int c_slack_ {0};
  int c_dev_ {0};
  int c_shed_ {0};
  int r_s_ {0};
  int r_ang_ {0};
  int r_dev_ {0};
  std::vector<int> devu_, shedb_, rated_, angl_, s_row_of_;
  std::vector<int> jr_, jc_;
  std::vector<double> jconst_;
  std::vector<int> j_pvm_, j_qvm_;
  std::vector<EndSlots> j_end_;
  std::vector<int> hr_, hc_;
  std::vector<int> h_pg_, h_vm_;
  std::vector<std::array<int, 10>> h_end_;
};

}  // namespace

RouteOut solve_nlp(const Model& m,
                   const Options& o,
                   std::vector<double> x0,
                   const WarmStart* start,
                   std::uint64_t sig)
{
  RouteOut out;
  auto backend = NlpRegistry::instance().create(o.nlp_solver);
  if (!backend) {
    out.status = Status::unavailable;
    out.message = std::format("NLP solver '{}' unavailable", o.nlp_solver);
    return out;
  }
  const AcOpfNlp nlp(m, penalty(m, o));
  NlpOptions no;
  no.tolerance = std::min(o.tolerance, 1e-6) * 1e-2;
  no.max_iterations = std::max(o.max_iterations, 3000);
  no.print_level = o.nlp_print_level;
  no.linear_solver = o.nlp_linear_solver;
  NlpPoint pt;
  pt.x.assign(static_cast<std::size_t>(nlp.num_vars()), 0.0);
  std::ranges::copy(x0, pt.x.begin());
  const bool warm_state = start != nullptr && start->signature == sig
      && std::cmp_equal(start->nlp_x.size(), nlp.num_vars())
      && std::cmp_equal(start->nlp_lambda.size(), nlp.num_cons());
  if (warm_state) {
    pt.x = start->nlp_x;
    // the caller's primal (e.g. remapped by uid) wins over the raw x
    std::ranges::copy(x0, pt.x.begin());
    pt.lambda = start->nlp_lambda;
    pt.z_l = start->nlp_zl;
    pt.z_u = start->nlp_zu;
    no.warm_start = true;
    no.mu_init = o.nlp_mu_init_warm;
  }
  auto r = backend->solve(nlp, pt, no);
  const auto good = [](const NlpResult& x)
  {
    return x.status == NlpStatus::optimal || x.status == NlpStatus::acceptable;
  };
  out.warm_duals = warm_state;
  int iters = r.iterations;
  if (warm_state && !good(r)) {
    // a failed warm start is redone cold from the same primal
    NlpPoint cold;
    cold.x = pt.x;
    NlpOptions nc = no;
    nc.warm_start = false;
    nc.mu_init = -1.0;
    r = backend->solve(nlp, cold, nc);
    iters += r.iterations;
    out.fallback = true;
  }
  out.iterations = iters;
  out.solver =
      std::format("{}/{}",
                  backend->name(),
                  o.nlp_linear_solver.empty() ? "auto" : o.nlp_linear_solver);
  out.message = r.message;
  // x, the bound multipliers z_l / z_u and the row multipliers lambda
  // are all indexed below: a partial / failed backend result is an
  // error, never an out-of-range read.
  if (!r.point.complete_for(static_cast<std::size_t>(nlp.num_vars()),
                            static_cast<std::size_t>(nlp.num_cons())))
  {
    out.status = Status::solver_error;
    if (out.message.empty()) {
      out.message = "NLP backend returned an incomplete point";
    }
    out.x = std::move(x0);
    return out;
  }
  const auto& x = r.point.x;
  out.x.assign(x.begin(), x.begin() + m.ncanon());
  out.duals.resize(m);
  auto& d = out.duals;
  const auto& lam = r.point.lambda;
  for (int i = 0; i < m.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    d.lam_p[ui] = -lam[ui];
    d.lam_q[ui] = -lam[ui + static_cast<std::size_t>(m.nb)];
    d.mu_vmin[ui] = r.point.z_l[static_cast<std::size_t>(m.ivm(i))];
    d.mu_vmax[ui] = r.point.z_u[static_cast<std::size_t>(m.ivm(i))];
  }
  for (int k = 0; k < m.ng; ++k) {
    const auto uk = static_cast<std::size_t>(k);
    d.mu_pmin[uk] = r.point.z_l[static_cast<std::size_t>(m.ipg(k))];
    d.mu_pmax[uk] = r.point.z_u[static_cast<std::size_t>(m.ipg(k))];
    d.mu_qmin[uk] = r.point.z_l[static_cast<std::size_t>(m.iqg(k))];
    d.mu_qmax[uk] = r.point.z_u[static_cast<std::size_t>(m.iqg(k))];
  }
  for (std::size_t q = 0; q < nlp.rated().size(); ++q) {
    const auto l = static_cast<std::size_t>(nlp.rated()[q]);
    const double rate = m.br[l].rate;
    d.mu_sf[l] =
        std::max(0.0, lam[static_cast<std::size_t>(nlp.r_s()) + (2 * q)]) * 2.0
        * rate;
    d.mu_st[l] =
        std::max(0.0, lam[static_cast<std::size_t>(nlp.r_s()) + (2 * q) + 1])
        * 2.0 * rate;
  }
  for (std::size_t q = 0; q < nlp.angl().size(); ++q) {
    d.mu_ang[static_cast<std::size_t>(nlp.angl()[q])] =
        std::abs(lam[static_cast<std::size_t>(nlp.r_ang()) + q]);
  }
  std::vector<double> gp;
  std::vector<double> gq;
  m.mismatch(out.x, gp, gq);
  out.slack_p.assign(static_cast<std::size_t>(m.nb), 0.0);
  out.slack_q.assign(static_cast<std::size_t>(m.nb), 0.0);
  out.shed.assign(static_cast<std::size_t>(m.nb), 0.0);
  for (std::size_t s = 0; s < nlp.shedb().size(); ++s) {
    const auto i = static_cast<std::size_t>(nlp.shedb()[s]);
    const double f =
        std::clamp(x[static_cast<std::size_t>(nlp.c_shed()) + s], 0.0, 1.0);
    out.shed[i] = f * m.pd[i];
    gp[i] += f * m.pd[i];
    gq[i] += f * m.qd[i];
  }
  double maxg = 0.0;
  for (int i = 0; i < m.nb; ++i) {
    const auto ui = static_cast<std::size_t>(i);
    out.slack_p[ui] = -gp[ui];
    out.slack_q[ui] = -gq[ui];
    maxg = std::max({maxg, std::abs(gp[ui]), std::abs(gq[ui])});
  }
  // objective without the slack penalty
  double f = 0.0;
  std::ignore = nlp.eval_f(x, f);
  for (int j = nlp.c_slack(); j < nlp.c_slack() + (4 * m.nb); ++j) {
    f -= penalty(m, o) * x[static_cast<std::size_t>(j)];
  }
  out.objective = f;
  if (good(r)) {
    out.status = maxg <= o.tolerance ? Status::optimal : Status::infeasible;
  } else if (r.status == NlpStatus::max_iterations) {
    out.status = Status::not_converged;
  } else if (r.status == NlpStatus::infeasible) {
    out.status = Status::infeasible;
  } else {
    out.status = Status::solver_error;
  }
  out.warm_out.nlp_x = r.point.x;
  out.warm_out.nlp_lambda = r.point.lambda;
  out.warm_out.nlp_zl = r.point.z_l;
  out.warm_out.nlp_zu = r.point.z_u;
  out.warm_out.signature = sig;
  return out;
}

}  // namespace gtopt::acopf::detail
