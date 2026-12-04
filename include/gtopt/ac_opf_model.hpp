/**
 * @file      ac_opf_model.hpp
 * @brief     AC-OPF internals: the scaled polar model and its exact
 *            first and second derivatives (shared by the SLP and the NLP
 *            routes of ac_opf.hpp; public for the derivative tests)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Canonical variable order x = [θ (nb), V (nb), P_g (ng), Q_g (ng)].
 * Branch end (own bus a, other bus b), π model admittances Y_aa, Y_ab:
 *
 *   P_a = G_aa V_a² + V_a V_b (G_ab cos θ_ab + B_ab sin θ_ab)
 *   Q_a = −B_aa V_a² + V_a V_b (G_ab sin θ_ab − B_ab cos θ_ab)
 *
 * Bus mismatches (= 0 at a power flow solution):
 *
 *   g_P,i = Σ P_g − P_d − G_s V_i² − Σ_ends P_a
 *   g_Q,i = Σ Q_g − Q_d + B_s V_i² − Σ_ends Q_a
 */

#pragma once

#include <array>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include <gtopt/ac_opf.hpp>
#include <gtopt/nlp_backend.hpp>
#include <gtopt/solver_backend.hpp>

namespace gtopt::acopf::detail
{

/// Value, gradient and Hessian (lower triangle, packed row-wise:
/// (0,0) (1,0) (1,1) (2,0) (2,1) (2,2) (3,0) (3,1) (3,2) (3,3)) of the
/// P and Q entering a branch end, in local variables
/// (V_own, V_other, θ_own, θ_other).
struct EndEval
{
  double p {0.0};
  double q {0.0};
  std::array<double, 4> dp {};
  std::array<double, 4> dq {};
  std::array<double, 10> hp {};
  std::array<double, 10> hq {};
};

[[nodiscard]] constexpr int packed(int r, int c) noexcept
{
  return r >= c ? (r * (r + 1) / 2) + c : (c * (c + 1) / 2) + r;
}

[[nodiscard]] EndEval end_eval(double gaa,
                               double baa,
                               double gab,
                               double bab,
                               double va,
                               double vb,
                               double tha,
                               double thb,
                               bool hessian) noexcept;

struct Branch
{
  int f {0};
  int t {0};
  double gff {0.0}, bff {0.0}, gft {0.0}, bft {0.0};
  double gtf {0.0}, btf {0.0}, gtt {0.0}, btt {0.0};
  double rate {0.0};  ///< scaled; ≤ 0: none
  double amin {-k_inf};
  double amax {k_inf};
  [[nodiscard]] bool rated() const noexcept { return rate > 0.0; }
  [[nodiscard]] bool angle_limited() const noexcept
  {
    return amin > -1e10 || amax < 1e10;
  }
};

/// The scaled model (powers / σ, costs per scaled unit).
struct Model
{
  int nb {0};
  int ng {0};
  int ref {0};
  double sigma {1.0};
  std::vector<double> pd, qd, gs, bs, vmin, vmax, shed;  ///< per bus
  std::vector<Branch> br;
  std::vector<std::vector<int>> bus_units;
  /// per bus: (branch, is_from) of every end at the bus
  std::vector<std::vector<std::pair<int, bool>>> ends;
  std::vector<Unit> units;  ///< scaled
  double w_cost {1.0};
  double w_dev {0.0};
  std::vector<char> dev;  ///< per unit: has a |P − P⁰| term

  [[nodiscard]] int iva(int i) const noexcept { return i; }
  [[nodiscard]] int ivm(int i) const noexcept { return nb + i; }
  [[nodiscard]] int ipg(int k) const noexcept { return (2 * nb) + k; }
  [[nodiscard]] int iqg(int k) const noexcept { return (2 * nb) + ng + k; }
  [[nodiscard]] int ncanon() const noexcept { return 2 * (nb + ng); }

  /// End evaluation of branch `l` at its from (true) / to end.
  [[nodiscard]] EndEval end(int l,
                            bool from,
                            const std::vector<double>& x,
                            bool hessian) const noexcept;
  /// The canonical indices of (V_own, V_other, θ_own, θ_other).
  [[nodiscard]] std::array<int, 4> end_vars(int l, bool from) const noexcept;

  /// g_P, g_Q per bus at canonical x (no slack / shed terms).
  void mismatch(const std::vector<double>& x,
                std::vector<double>& gp,
                std::vector<double>& gq) const;
  /// Σ c(P) of the units at canonical x (scaled $/h; w_cost not applied).
  [[nodiscard]] double gen_cost(const std::vector<double>& x) const noexcept;
};

[[nodiscard]] Model build_model(const acpf::Network& net,
                                const OpfData& data,
                                const Options& opts);

/// The optional column blocks of a route's layout, in column order:
/// the units with a |P − P⁰| term (`dev`), the buses that may shed
/// (a shed cost and a nonzero P load: it changes per block) and the
/// units with a cost epigraph (SLP, quadratic cost).  Both routes and
/// `signature` read them here, so a warm start is reused only when the
/// same columns exist.
struct ColumnSets
{
  std::vector<int> devu;  ///< dev unit indices
  std::vector<int> shedb;  ///< shed bus indices
  std::vector<int> epi;  ///< epigraph unit indices (SLP)
};
[[nodiscard]] ColumnSets column_sets(const Model& m);

/// Scaled-unit penalty of the balance slacks.
[[nodiscard]] double penalty(const Model& m, const Options& opts) noexcept;

/// Canonical x of a start (projected into the bounds).
[[nodiscard]] std::vector<double> start_point(const Model& m,
                                              const acpf::Network& net,
                                              const WarmStart* start);

}  // namespace gtopt::acopf::detail

namespace gtopt::acopf::detail
{

/// Multipliers in scaled units, `∂objective/∂(…)` sign conventions of
/// Result (prices ∂obj/∂load; limit multipliers ≥ 0).
struct Duals
{
  std::vector<double> lam_p, lam_q;  ///< per bus
  std::vector<double> mu_vmin, mu_vmax;  ///< per bus
  std::vector<double> mu_pmin, mu_pmax, mu_qmin, mu_qmax;  ///< per unit
  std::vector<double> mu_sf, mu_st, mu_ang;  ///< per branch
  void resize(const Model& m);
};

/// What a route returns, in scaled units.
struct RouteOut
{
  Status status {Status::solver_error};
  std::string solver;
  std::string message;
  std::vector<double> x;  ///< canonical
  Duals duals;
  std::vector<double> slack_p, slack_q, shed;  ///< per bus, scaled
  double objective {k_nan};  ///< scaled objective
  int iterations {0};
  long lp_iterations {0};
  int rejected {0};
  double kkt {k_nan};
  bool warm_duals {false};
  bool fallback {false};
  WarmStart warm_out;  ///< solver state only (filled by the route)
};

[[nodiscard]] RouteOut solve_slp(const Model& m,
                                 const Options& o,
                                 std::vector<double> x0,
                                 const WarmStart* start,
                                 std::uint64_t sig);
[[nodiscard]] RouteOut solve_nlp(const Model& m,
                                 const Options& o,
                                 std::vector<double> x0,
                                 const WarmStart* start,
                                 std::uint64_t sig);

/// Run a backend factory and catch what it throws: the created backend,
/// or the reason there is none ("no backend created" for a null result,
/// the exception's message for a throw).  Registries throw on unknown
/// names and third-party plugins may throw from their factories; an
/// AC-OPF route maps the error to `Status::unavailable`, never lets it
/// escape `solve()`.
template<typename Make>
[[nodiscard]] auto guarded_create(Make&& make)
    -> std::expected<std::remove_cvref_t<std::invoke_result_t<Make&>>,
                     std::string>
{
  try {
    auto p = std::invoke(make);
    if (!p) {
      return std::unexpected(std::string {"no backend created"});
    }
    return p;
  } catch (const std::exception& e) {
    return std::unexpected(std::string {e.what()});
  } catch (...) {
    return std::unexpected(std::string {"non-standard exception"});
  }
}

/// An LP backend and the name of the plugin it came from.
struct LpHandle
{
  std::unique_ptr<SolverBackend> lp;
  std::string name;
};

/// The LP backend `name` of the SolverRegistry ("" = its default), for
/// the SLP and the DC-OPF start.  Never throws.
[[nodiscard]] std::expected<LpHandle, std::string> make_lp(
    const std::string& name);

/// The NLP backend `name` of the NlpRegistry.  Never throws.
[[nodiscard]] std::expected<std::unique_ptr<NlpBackend>, std::string> make_nlp(
    const std::string& name);

/// What the SLP does with one LP step (`slp_step_verdict`).
enum class SlpStep : std::uint8_t
{
  proceed = 0,  ///< ratio test on the candidate
  converged = 1,  ///< no predicted decrease / a null feasible step
  error = 2,  ///< non-finite merit or model, or the model above the merit
};

/// The SLP's test of one LP step from the centre: merit `phi`, LP model
/// value `mval` (predicted decrease `phi − mval`), step size `step` [box
/// units], violation `viol` of the centre, tolerance `tol`.  A NaN or
/// Inf `phi` / `mval` is an error (a NaN merit used to look like a
/// rejected step); so is `phi − mval < −tol·max(1, |phi|)`: the model
/// equals the merit at the centre, which the trust box contains, so a
/// model value above the merit is a broken LP, never convergence.
[[nodiscard]] SlpStep slp_step_verdict(
    double phi, double mval, double step, double viol, double tol) noexcept;

/// A compressed-sparse-column matrix.
struct Csc
{
  std::vector<int> beg;  ///< ncols + 1
  std::vector<int> ind;
  std::vector<double> val;
};

/// CSC of (row, col, val) triplets, duplicates summed (the LP plugins
/// reject or mis-handle repeated (row, col) entries: HiGHS fails the
/// load, CPLEX may crash) and exact zeros dropped, rows ascending.
[[nodiscard]] Csc to_csc(int ncols,
                         const std::vector<int>& row,
                         const std::vector<int>& col,
                         const std::vector<double>& val);

/// Largest |g| (scaled) and the MVA excess at x.
[[nodiscard]] double max_mismatch(const Model& m, const std::vector<double>& x);

}  // namespace gtopt::acopf::detail
