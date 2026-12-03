/**
 * @file      nlp_backend.hpp
 * @brief     Generic nonlinear-programming (NLP) backend interface for
 *            runtime-loaded NLP plugins (`libgtopt_nlp_<name>.so`)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A smooth NLP
 *
 *     min f(x)   s.t.  g_l ≤ g(x) ≤ g_u,   x_l ≤ x ≤ x_u
 *
 * is described by an `NlpProblem` (sizes, bounds, fixed sparsity of the
 * constraint Jacobian and of the lower triangle of the Lagrangian Hessian
 * ∇²(σ f + Σ λ_j g_j), and the evaluation callbacks) and solved by an
 * `NlpBackend` (Ipopt is the first one: plugins/ipopt).  The interface is
 * deliberately small so another NLP code (Knitro, MadNLP, Uno, …) can
 * plug in.  The core never links an NLP library: plugins are dlopen'd by
 * `NlpRegistry` (nlp_registry.hpp) from the LP plugin search path.
 *
 * Thread safety contract: a backend instance serves one solve at a time;
 * separate instances may solve concurrently from different threads.  A
 * backend whose library serialises internally (Ipopt + MUMPS) says so in
 * `concurrency()`.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace gtopt
{

/// ABI version of the NLP plugin interface (bump on any layout change).
inline constexpr int k_nlp_abi_version = 1;

/// The NLP, evaluated by the backend through these callbacks.  Index
/// arrays are 0-based.  Every eval returns false on an evaluation error
/// (the backend then backtracks or stops).
class NlpProblem
{
public:
  virtual ~NlpProblem() = default;
  NlpProblem() = default;
  NlpProblem(const NlpProblem&) = delete;
  NlpProblem& operator=(const NlpProblem&) = delete;
  NlpProblem(NlpProblem&&) = delete;
  NlpProblem& operator=(NlpProblem&&) = delete;

  [[nodiscard]] virtual int num_vars() const = 0;
  [[nodiscard]] virtual int num_cons() const = 0;
  /// x_l, x_u (size n) and g_l, g_u (size m); ±1e20 or ±inf = free.
  virtual void bounds(std::span<double> x_l,
                      std::span<double> x_u,
                      std::span<double> g_l,
                      std::span<double> g_u) const = 0;
  /// Sparsity of J_g: (row, col) per nonzero, fixed for the solve.
  [[nodiscard]] virtual std::pair<std::span<const int>, std::span<const int>>
  jacobian_structure() const = 0;
  /// Sparsity of the LOWER triangle of ∇²L: (row ≥ col) per nonzero.
  [[nodiscard]] virtual std::pair<std::span<const int>, std::span<const int>>
  hessian_structure() const = 0;

  [[nodiscard]] virtual bool eval_f(std::span<const double> x,
                                    double& f) const = 0;
  [[nodiscard]] virtual bool eval_grad_f(std::span<const double> x,
                                         std::span<double> grad) const = 0;
  [[nodiscard]] virtual bool eval_g(std::span<const double> x,
                                    std::span<double> g) const = 0;
  /// Values of J_g in the order of `jacobian_structure()`.
  [[nodiscard]] virtual bool eval_jac_g(std::span<const double> x,
                                        std::span<double> values) const = 0;
  /// Values of the lower triangle of σ∇²f + Σ λ_j ∇²g_j in the order of
  /// `hessian_structure()`.
  [[nodiscard]] virtual bool eval_hessian(std::span<const double> x,
                                          double sigma,
                                          std::span<const double> lambda,
                                          std::span<double> values) const = 0;
};

/// Primal-dual point: the start (any part may be empty = not given) and
/// the solution.  Sign convention of the multipliers (Ipopt's): at a KKT
/// point ∇f + J_gᵀλ − z_l + z_u = 0 with z_l, z_u ≥ 0, so λ_j ≥ 0 on an
/// active upper bound g_u,j and λ_j ≤ 0 on an active lower bound
/// (λ_j = −∂f*/∂g_u,j for an equality row).
struct NlpPoint
{
  std::vector<double> x;
  std::vector<double> lambda;  ///< constraint multipliers (size m)
  std::vector<double> z_l;  ///< lower-bound multipliers (size n)
  std::vector<double> z_u;  ///< upper-bound multipliers (size n)
  [[nodiscard]] bool has_duals() const noexcept
  {
    return !lambda.empty() && !z_l.empty() && !z_u.empty();
  }
  /// True when the point is complete for a problem of @p n variables
  /// and @p m constraints: x, z_l, z_u of size n and lambda of size m.
  /// A failed / partial backend result may carry shorter vectors;
  /// callers indexing the multipliers must check this first.
  [[nodiscard]] bool complete_for(std::size_t n, std::size_t m) const noexcept
  {
    return x.size() == n && z_l.size() == n && z_u.size() == n
        && lambda.size() == m;
  }
};

enum class NlpStatus : std::uint8_t
{
  optimal = 0,  ///< converged to the tolerance (local optimum)
  acceptable = 1,  ///< converged to the acceptable tolerance
  infeasible = 2,  ///< locally infeasible
  max_iterations = 3,
  error = 4,  ///< evaluation / numerical / internal error
};

struct NlpOptions
{
  double tolerance {1e-8};  ///< KKT tolerance (Ipopt `tol`)
  int max_iterations {3000};
  int print_level {0};
  /// Use the duals of the start (Ipopt `warm_start_init_point`).
  bool warm_start {false};
  double mu_init {-1.0};  ///< barrier start (< 0: backend default)
  /// Backend-specific: the sparse linear solver ("" = backend default).
  std::string linear_solver {};
  /// Free-form backend options, applied last (name, value as text).
  std::vector<std::pair<std::string, std::string>> extra {};
};

struct NlpResult
{
  NlpStatus status {NlpStatus::error};
  double objective {0.0};
  int iterations {0};
  double seconds {0.0};
  NlpPoint point {};
  std::string message {};
};

/// How a backend behaves under concurrent instances.
enum class NlpConcurrency : std::uint8_t
{
  parallel = 0,  ///< instances run fully in parallel
  serialized = 1,  ///< correct, but an internal lock serialises a phase
};

class NlpBackend
{
public:
  virtual ~NlpBackend() = default;
  NlpBackend() = default;
  NlpBackend(const NlpBackend&) = delete;
  NlpBackend& operator=(const NlpBackend&) = delete;
  NlpBackend(NlpBackend&&) = delete;
  NlpBackend& operator=(NlpBackend&&) = delete;

  [[nodiscard]] virtual std::string name() const = 0;
  [[nodiscard]] virtual std::string version() const = 0;
  /// Linear solvers this build offers (e.g. {"mumps", "spral"}).
  [[nodiscard]] virtual std::vector<std::string> linear_solvers() const = 0;
  /// Concurrency of instances using `linear_solver` ("" = default).
  [[nodiscard]] virtual NlpConcurrency concurrency(
      const std::string& linear_solver) const = 0;
  /// Solve `problem` from `start` (`start.x` empty = the problem must
  /// still be solvable: the backend starts at the projection of 0).
  [[nodiscard]] virtual NlpResult solve(const NlpProblem& problem,
                                        const NlpPoint& start,
                                        const NlpOptions& options) = 0;
};

}  // namespace gtopt

// ---- plugin C entry points (libgtopt_nlp_<name>.so) ----
//
//   int  gtopt_nlp_abi_version();                 // == k_nlp_abi_version
//   const char* gtopt_plugin_name();              // e.g. "ipopt"
//   const char* gtopt_plugin_build_tag();         // GTOPT_BUILD_TAG
//   const char* const* gtopt_nlp_names();         // null-terminated list
//   gtopt::NlpBackend* gtopt_create_nlp_backend(const char* name);
