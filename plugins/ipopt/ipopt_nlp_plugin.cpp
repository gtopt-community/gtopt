/**
 * @file      ipopt_nlp_plugin.cpp
 * @brief     Ipopt backend of the gtopt NLP plugin interface
 *            (libgtopt_nlp_ipopt.so)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Ipopt is EPL-2.0 and is linked dynamically into this plugin only.
 *
 * One `IpoptApplication` per solve, so instances share nothing but the
 * process-wide state of the linear solver.  Ipopt 3.14 holds a static
 * mutex around MUMPS initialisation and termination only (job = −1/−2:
 * the fake-MPI setup of sequential MUMPS); analysis, factorisation and
 * solves of separate instances run concurrently.  SPRAL is re-entrant.
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <IpIpoptApplication.hpp>
#include <IpLinearSolvers.h>
#include <IpSolveStatistics.hpp>
#include <IpTNLP.hpp>
#include <IpoptConfig.h>
#include <gtopt/nlp_backend.hpp>

namespace
{

using Ipopt::Index;
using Ipopt::Number;

constexpr double k_inf = 1e20;

[[nodiscard]] double clamp_inf(double v)
{
  if (!std::isfinite(v)) {
    return v > 0 ? k_inf : -k_inf;
  }
  return std::clamp(v, -k_inf, k_inf);
}

class Adapter final : public Ipopt::TNLP
{
public:
  Adapter(const gtopt::NlpProblem& p,
          const gtopt::NlpPoint& start,
          gtopt::NlpResult& out)
      : m_p_(p)
      , m_start_(start)
      , m_out_(out)
      , m_n_(p.num_vars())
      , m_m_(p.num_cons())
  {
  }

  bool get_nlp_info(Index& n,
                    Index& m,
                    Index& nnz_jac_g,
                    Index& nnz_h_lag,
                    IndexStyleEnum& index_style) override
  {
    n = m_n_;
    m = m_m_;
    nnz_jac_g = static_cast<Index>(m_p_.jacobian_structure().first.size());
    nnz_h_lag = static_cast<Index>(m_p_.hessian_structure().first.size());
    index_style = C_STYLE;
    return true;
  }

  bool get_bounds_info(Index n,
                       Number* x_l,
                       Number* x_u,
                       Index m,
                       Number* g_l,
                       Number* g_u) override
  {
    const auto nn = static_cast<std::size_t>(n);
    const auto mm = static_cast<std::size_t>(m);
    std::span xl(x_l, nn);
    std::span xu(x_u, nn);
    std::span gl(g_l, mm);
    std::span gu(g_u, mm);
    m_p_.bounds(xl, xu, gl, gu);
    for (auto* s : {&xl, &xu, &gl, &gu}) {
      for (auto& v : *s) {
        v = clamp_inf(v);
      }
    }
    return true;
  }

  bool get_starting_point(Index n,
                          bool init_x,
                          Number* x,
                          bool init_z,
                          Number* z_l,
                          Number* z_u,
                          Index m,
                          bool init_lambda,
                          Number* lambda) override
  {
    const auto nn = static_cast<std::size_t>(n);
    const auto mm = static_cast<std::size_t>(m);
    if (init_x) {
      if (m_start_.x.size() == nn) {
        std::ranges::copy(m_start_.x, x);
      } else {
        std::fill_n(x, nn, 0.0);
      }
    }
    if (init_z) {
      if (m_start_.z_l.size() != nn || m_start_.z_u.size() != nn) {
        return false;
      }
      std::ranges::copy(m_start_.z_l, z_l);
      std::ranges::copy(m_start_.z_u, z_u);
    }
    if (init_lambda) {
      if (m_start_.lambda.size() != mm) {
        return false;
      }
      std::ranges::copy(m_start_.lambda, lambda);
    }
    return true;
  }

  bool eval_f(Index n, const Number* x, bool /*new_x*/, Number& f) override
  {
    return m_p_.eval_f({x, static_cast<std::size_t>(n)}, f);
  }
  bool eval_grad_f(Index n, const Number* x, bool /*new_x*/, Number* g) override
  {
    const auto nn = static_cast<std::size_t>(n);
    return m_p_.eval_grad_f({x, nn}, {g, nn});
  }
  bool eval_g(
      Index n, const Number* x, bool /*new_x*/, Index m, Number* g) override
  {
    return m_p_.eval_g({x, static_cast<std::size_t>(n)},
                       {g, static_cast<std::size_t>(m)});
  }
  bool eval_jac_g(Index n,
                  const Number* x,
                  bool /*new_x*/,
                  Index /*m*/,
                  Index nele,
                  Index* i_row,
                  Index* j_col,
                  Number* values) override
  {
    const auto ne = static_cast<std::size_t>(nele);
    if (values == nullptr) {
      const auto [r, c] = m_p_.jacobian_structure();
      std::ranges::copy(r, i_row);
      std::ranges::copy(c, j_col);
      return true;
    }
    return m_p_.eval_jac_g({x, static_cast<std::size_t>(n)}, {values, ne});
  }
  bool eval_h(Index n,
              const Number* x,
              bool /*new_x*/,
              Number obj_factor,
              Index m,
              const Number* lambda,
              bool /*new_lambda*/,
              Index nele,
              Index* i_row,
              Index* j_col,
              Number* values) override
  {
    const auto ne = static_cast<std::size_t>(nele);
    if (values == nullptr) {
      const auto [r, c] = m_p_.hessian_structure();
      std::ranges::copy(r, i_row);
      std::ranges::copy(c, j_col);
      return true;
    }
    return m_p_.eval_hessian({x, static_cast<std::size_t>(n)},
                             obj_factor,
                             {lambda, static_cast<std::size_t>(m)},
                             {values, ne});
  }

  void finalize_solution(Ipopt::SolverReturn status,
                         Index n,
                         const Number* x,
                         const Number* z_l,
                         const Number* z_u,
                         Index m,
                         const Number* /*g*/,
                         const Number* lambda,
                         Number obj_value,
                         const Ipopt::IpoptData* /*ip_data*/,
                         Ipopt::IpoptCalculatedQuantities* /*ip_cq*/) override
  {
    const auto nn = static_cast<std::size_t>(n);
    const auto mm = static_cast<std::size_t>(m);
    m_out_.objective = obj_value;
    m_out_.point.x.assign(x, x + nn);
    m_out_.point.z_l.assign(z_l, z_l + nn);
    m_out_.point.z_u.assign(z_u, z_u + nn);
    m_out_.point.lambda.assign(lambda, lambda + mm);
    using enum Ipopt::SolverReturn;
    switch (status) {
      case SUCCESS:
        m_out_.status = gtopt::NlpStatus::optimal;
        break;
      case STOP_AT_ACCEPTABLE_POINT:
        m_out_.status = gtopt::NlpStatus::acceptable;
        break;
      case LOCAL_INFEASIBILITY:
        m_out_.status = gtopt::NlpStatus::infeasible;
        break;
      case MAXITER_EXCEEDED:
      case CPUTIME_EXCEEDED:
      case WALLTIME_EXCEEDED:
        m_out_.status = gtopt::NlpStatus::max_iterations;
        break;
      default:
        m_out_.status = gtopt::NlpStatus::error;
        break;
    }
  }

private:
  const gtopt::NlpProblem& m_p_;
  const gtopt::NlpPoint& m_start_;
  gtopt::NlpResult& m_out_;
  Index m_n_;
  Index m_m_;
};

class IpoptBackend final : public gtopt::NlpBackend
{
public:
  [[nodiscard]] std::string name() const override { return "ipopt"; }
  [[nodiscard]] std::string version() const override { return IPOPT_VERSION; }
  [[nodiscard]] std::vector<std::string> linear_solvers() const override
  {
    const auto f = IpoptGetAvailableLinearSolvers(0);
    std::vector<std::string> out;
    using Entry = std::pair<unsigned, const char*>;
    const std::array all {
        Entry {IPOPTLINEARSOLVER_MA27, "ma27"},
        Entry {IPOPTLINEARSOLVER_MA57, "ma57"},
        Entry {IPOPTLINEARSOLVER_MA77, "ma77"},
        Entry {IPOPTLINEARSOLVER_MA86, "ma86"},
        Entry {IPOPTLINEARSOLVER_MA97, "ma97"},
        Entry {IPOPTLINEARSOLVER_PARDISO, "pardiso"},
        Entry {IPOPTLINEARSOLVER_PARDISOMKL, "pardisomkl"},
        Entry {IPOPTLINEARSOLVER_SPRAL, "spral"},
        Entry {IPOPTLINEARSOLVER_WSMP, "wsmp"},
        Entry {IPOPTLINEARSOLVER_MUMPS, "mumps"},
    };
    for (const auto& [bit, nm] : all) {
      if ((f & bit) != 0U) {
        out.emplace_back(nm);
      }
    }
    return out;
  }
  [[nodiscard]] gtopt::NlpConcurrency concurrency(
      const std::string& linear_solver) const override
  {
    // MUMPS: init / terminate under Ipopt's static mutex (short); the
    // factorisations of separate instances run in parallel.  Reported as
    // `serialized` so callers know a lock exists.
    const auto ls =
        linear_solver.empty() ? default_linear_solver() : linear_solver;
    return ls == "mumps" ? gtopt::NlpConcurrency::serialized
                         : gtopt::NlpConcurrency::parallel;
  }

  [[nodiscard]] gtopt::NlpResult solve(const gtopt::NlpProblem& problem,
                                       const gtopt::NlpPoint& start,
                                       const gtopt::NlpOptions& o) override
  {
    gtopt::NlpResult out;
    const auto t0 = std::chrono::steady_clock::now();
    const Ipopt::SmartPtr<Ipopt::IpoptApplication> app =
        IpoptApplicationFactory();
    const auto opts = app->Options();
    opts->SetIntegerValue("print_level", o.print_level);
    opts->SetStringValue("sb", "yes");  // no banner
    opts->SetNumericValue("tol", o.tolerance);
    opts->SetIntegerValue("max_iter", o.max_iterations);
    const std::string ls = o.linear_solver.empty() || o.linear_solver == "auto"
        ? std::string {default_linear_solver()}
        : o.linear_solver;
    if (!opts->SetStringValue("linear_solver", ls)) {
      out.message = "unknown linear_solver '" + ls + "'";
      return out;
    }
    const bool duals = o.warm_start && start.has_duals()
        && std::cmp_equal(start.lambda.size(), problem.num_cons())
        && std::cmp_equal(start.z_l.size(), problem.num_vars());
    if (duals) {
      opts->SetStringValue("warm_start_init_point", "yes");
      opts->SetNumericValue("warm_start_bound_push", 1e-9);
      opts->SetNumericValue("warm_start_bound_frac", 1e-9);
      opts->SetNumericValue("warm_start_slack_bound_frac", 1e-9);
      opts->SetNumericValue("warm_start_slack_bound_push", 1e-9);
      opts->SetNumericValue("warm_start_mult_bound_push", 1e-9);
    }
    if (o.mu_init > 0.0) {
      opts->SetNumericValue("mu_init", o.mu_init);
    }
    for (const auto& [k, v] : o.extra) {
      // numeric, then integer, then string
      char* end = nullptr;
      const double d = std::strtod(v.c_str(), &end);
      const bool numeric = end != nullptr && *end == '\0' && !v.empty();
      // An integer only when `d` is a whole number inside Index's range:
      // the cast of "99999999999", "nan" or "inf" was undefined.
      const bool integral = numeric
          && v.find_first_of(".eE") == std::string::npos && std::isfinite(d)
          && std::trunc(d) == d
          && d >= static_cast<double>(std::numeric_limits<Index>::min())
          && d <= static_cast<double>(std::numeric_limits<Index>::max());
      if (integral && opts->SetIntegerValue(k, static_cast<Index>(d))) {
        continue;
      }
      if (numeric && opts->SetNumericValue(k, d)) {
        continue;
      }
      std::ignore = opts->SetStringValue(k, v);
    }
    if (app->Initialize() != Ipopt::Solve_Succeeded) {
      out.message = "Ipopt initialisation failed";
      return out;
    }
    const Ipopt::SmartPtr<Ipopt::TNLP> tnlp = new Adapter(problem, start, out);
    const auto rc = app->OptimizeTNLP(tnlp);
    const auto stats = app->Statistics();
    out.iterations = Ipopt::IsValid(stats) ? stats->IterationCount() : 0;
    out.message = std::string("Ipopt status ") + std::to_string(rc)
        + " (linear_solver " + ls + (duals ? ", warm duals" : "") + ")";
    out.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
            .count();
    return out;
  }

private:
  [[nodiscard]] static std::string_view default_linear_solver()
  {
    // SPRAL (re-entrant, BSD) when built in and the OpenMP runtime is
    // set up for it, else MUMPS.  SPRAL needs OMP_CANCELLATION=TRUE (read
    // once, at OpenMP start-up, so it cannot be set from here); without
    // it every factorisation fails (Ipopt status -3).
    const auto f = IpoptGetAvailableLinearSolvers(1);
    if ((f & IPOPTLINEARSOLVER_SPRAL) != 0U && omp_cancellation()) {
      return "spral";
    }
    return "mumps";
  }

  [[nodiscard]] static bool omp_cancellation() noexcept
  {
    const char* v = std::getenv("OMP_CANCELLATION");
    if (v == nullptr) {
      return false;
    }
    std::string s(v);
    for (auto& ch : s) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s == "true";
  }
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)
const char* const k_names[] = {
    "ipopt",
    nullptr,
};

}  // namespace

extern "C"
{
int gtopt_nlp_abi_version()  // NOLINT
{
  return gtopt::k_nlp_abi_version;
}

const char* gtopt_plugin_name()  // NOLINT
{
  return "ipopt";
}

const char* const* gtopt_nlp_names()  // NOLINT
{
  return k_names;  // NOLINT
}

gtopt::NlpBackend* gtopt_create_nlp_backend(const char* name)  // NOLINT
{
  if (std::strcmp(name, "ipopt") == 0) {
    return new IpoptBackend();  // NOLINT
  }
  return nullptr;
}
}
