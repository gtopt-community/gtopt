/**
 * @file      ac_opf.hpp
 * @brief     AC optimal power flow of one block: SLP on the LP plugins or
 *            Ipopt through the NLP plugin (docs/methods/ac-opf.md)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The reference of gtopt's linear AC approximations and the validator of
 * final plans.  Self-contained: the network is an `acpf::Network`
 * (ac_power_flow.hpp, the same units: powers in p.u. of the network's
 * base, 1 MVA in gtopt), plus `OpfData` (units, costs, limits).
 *
 *   min   w_c Σ c_g(P_g) + w_d Σ |P_g − P_g⁰| + Σ shed
 *   s.t.  P/Q balance at every bus (polar, π branches, taps, shifts),
 *         |S_from|, |S_to| ≤ rate,  angmin ≤ θ_f − θ_t ≤ angmax,
 *         vmin ≤ V ≤ vmax,  P/Q limits of the units,  θ_slack = 0.
 *
 * Every P/Q balance has an elastic ℓ1 slack (penalty `Options::penalty`):
 * a converged point with slack > tolerance is `Status::infeasible`, and
 * `Result::slack_p/q` say how much support is missing where.
 *
 * Thread safety: `solve` has no global or static mutable state; each
 * call owns its LP backend (SLP) or NLP backend (Ipopt).  Call it from
 * any number of threads, one call per thread.
 *
 * Network conventions (as acpf): `s_load` is the fixed consumption per
 * bus net of everything that is not an OPF unit; `b_shunt` the MVAr
 * injected at 1 p.u.; `branches` the in-service π branches (series
 * r + jx, total charging b, tap `tap·e^{j·shift}` at `from`); `slack`
 * the angle reference.  `v_set`, `participation`, `q_min`, `q_max` of
 * the Network are ignored (the OPF sets V and the slack itself).
 */

#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/ac_power_flow.hpp>
#include <gtopt/basis.hpp>

namespace gtopt::acopf
{

using acpf::Complex;

inline constexpr double k_nan = std::numeric_limits<double>::quiet_NaN();
inline constexpr double k_inf = std::numeric_limits<double>::infinity();

/// An OPF unit (a generator; any controllable P/Q injection).
struct Unit
{
  int bus {0};
  double pmin {0.0};  ///< [network power unit]
  double pmax {0.0};
  double qmin {-k_inf};
  double qmax {k_inf};
  /// cost c0 + c1 P + c2 P² [$/h, P in network power units]
  double c0 {0.0};
  double c1 {0.0};
  double c2 {0.0};
  double p0 {k_nan};  ///< reference dispatch (redispatch / validate)
};

/// What the acpf::Network does not carry.
struct OpfData
{
  std::vector<Unit> units;
  std::vector<double> vmin;  ///< per bus [p.u.] (empty: Options::vmin)
  std::vector<double> vmax;  ///< per bus (empty: Options::vmax)
  std::vector<double> g_shunt;  ///< per bus: P consumed at 1 p.u. (empty: 0)
  /// per bus: cost of shedding its load [$/h per power unit] (empty or
  /// ≤ 0 / NaN: no shedding at that bus); only with Options::load_shed
  std::vector<double> shed_cost;
  std::vector<double> rate;  ///< per branch MVA rating (empty / ≤ 0: none)
  std::vector<double> angmin;  ///< per branch [rad] (empty / NaN: none)
  std::vector<double> angmax;
};

enum class Objective : std::uint8_t
{
  cost = 0,  ///< Σ c(P): economic AC-OPF
  redispatch = 1,  ///< Σ c(P) + premium Σ |P − P⁰|
  validate = 2,  ///< Σ |P − P⁰|: minimal redispatch [power units]
};

enum class Method : std::uint8_t
{
  slp = 0,  ///< sequential LP + trust region on an LP plugin
  ipopt = 1,  ///< interior point via the NLP plugin (falls back to slp)
};

enum class Status : std::uint8_t
{
  optimal = 0,  ///< converged, AC-feasible (slack ≤ tolerance)
  infeasible = 1,  ///< converged with slack > tolerance: needs support
  not_converged = 2,  ///< iteration limit / stalled (point is the best)
  solver_error = 3,  ///< the LP / NLP solver failed
  unavailable = 4,  ///< no LP / NLP backend could be created
};

[[nodiscard]] std::string_view to_string(Status s) noexcept;
[[nodiscard]] std::string_view to_string(Method m) noexcept;

struct Options
{
  Method method {Method::slp};
  Objective objective {Objective::cost};
  /// LP plugin of the SLP ("" = the registry default: cplex > highs > …)
  std::string lp_solver {};
  std::string nlp_solver {"ipopt"};
  /// Ipopt linear solver ("" / "auto": spral if built in, else mumps)
  std::string nlp_linear_solver {};
  /// Ipopt missing → warn once and solve by SLP
  bool fallback_to_slp {true};
  double tolerance {1e-6};  ///< mismatch [p.u. of 100 MVA] and KKT
  int max_iterations {300};  ///< SLP iterations (Ipopt: nlp_max_iterations)
  double vmin {0.9};  ///< bus default when OpfData::vmin is empty
  double vmax {1.1};
  double redispatch_premium {1.0};  ///< [$/h per power unit] of |ΔP|
  bool load_shed {false};
  /// ℓ1 penalty of the balance slacks [$/h per power unit]; ≤ 0: auto
  /// (1e3 × the largest marginal cost, at least 1e4 / power scale).
  double penalty {0.0};
  /// Internal power scale: input powers are divided by it (0: auto = 100
  /// when the loads look like MW, else 1).  Results are in input units.
  double power_scale {0.0};
  // SLP
  double trust_v {0.05};  ///< base ΔV box [p.u.] at radius 1
  double trust_theta {0.3};  ///< base Δθ box [rad]
  double trust_p {0.5};  ///< base ΔP box [share of pmax − pmin]
  int cost_tangents {8};  ///< static tangents of a quadratic cost
  bool second_order_correction {true};
  /// SLP LP solves are single-threaded (the caller parallelises blocks)
  int lp_threads {1};
  // Ipopt
  /// Ipopt max_iter (its own option: `max_iterations` counts SLP steps)
  int nlp_max_iterations {3000};
  double nlp_mu_init_warm {1e-6};  ///< mu_init with a primal-dual start
  int nlp_print_level {0};
  /// split the P price (energy, loss, congestion+voltage)
  bool decompose_prices {true};
};

/// A start point / the point to keep for the next solve.  Per bus /
/// branch / unit vectors in the problem's order, so the caller can remap
/// them by uid when the topology changes; the SLP basis and the raw NLP
/// point are reused only when `signature` matches the new problem.
struct WarmStart
{
  std::vector<double> vm;  ///< per bus (empty: from `v`, else flat)
  std::vector<double> va;  ///< per bus [rad]
  std::vector<double> pg;  ///< per unit (empty: p0, else mid-range)
  std::vector<double> qg;
  /// Alternative primal: bus phasors (e.g. the NR power flow solution).
  std::span<const Complex> v {};
  // duals (optional; Ipopt `warm_start_init_point`)
  std::vector<double> lam_p;  ///< per bus, as Result::lmp_p
  std::vector<double> lam_q;
  // SLP state
  Basis lp_basis {};
  double radius {0.0};  ///< SLP trust radius (≤ 0: 1)
  // NLP state (exact layout)
  std::vector<double> nlp_x, nlp_lambda, nlp_zl, nlp_zu;
  std::uint64_t signature {0};  ///< problem structure of the state
  [[nodiscard]] bool has_primal() const noexcept
  {
    return !vm.empty() || !v.empty();
  }
};

/// A binding limit at the solution.
struct Binding
{
  enum class Kind : std::uint8_t
  {
    vmin,
    vmax,
    pmin,
    pmax,
    qmin,
    qmax,
    s_from,
    s_to,
    angle_min,
    angle_max,
  };
  Kind kind {Kind::vmin};
  int index {0};  ///< bus / unit / branch
  double value {0.0};
  double limit {0.0};
  double multiplier {0.0};  ///< ≥ 0: $/h per unit of limit relaxation
};

[[nodiscard]] std::string_view to_string(Binding::Kind k) noexcept;

struct Result
{
  Status status {Status::unavailable};
  Method method {Method::slp};  ///< the route actually used
  std::string solver {};  ///< e.g. "highs", "ipopt/mumps"
  std::string message {};
  double objective {k_nan};  ///< the solved objective [$/h or power units]
  double cost {k_nan};  ///< Σ c(P) [$/h]
  double cost_p0 {k_nan};  ///< Σ c(P⁰) (NaN when no P⁰)
  double redispatch {0.0};  ///< Σ |P − P⁰| [power units]
  double redispatch_cost {0.0};  ///< cost − cost_p0 [$/h]
  int iterations {0};  ///< SLP iterations / Ipopt iterations
  long lp_iterations {0};  ///< simplex iterations of every SLP LP
  int rejected {0};  ///< SLP rejected steps
  double seconds {0.0};
  bool warm {false};  ///< started from a WarmStart
  bool warm_duals {false};  ///< … with duals (Ipopt) / a basis (SLP)
  bool fallback {false};  ///< a warm start redone cold, or ipopt → slp
  double max_mismatch {k_nan};  ///< max |P|,|Q| balance error [power unit]
  double max_violation {k_nan};  ///< max MVA / V / angle excess
  double kkt_residual {k_nan};  ///< SLP: largest trust-box reduced cost
  // point (per bus / unit / branch)
  std::vector<double> vm;
  std::vector<double> va;  ///< [rad]
  std::vector<Complex> v;
  std::vector<double> pg;
  std::vector<double> qg;
  std::vector<Complex> s_from;  ///< terminal powers entering at from / to
  std::vector<Complex> s_to;
  // prices [$/h per power unit] (validate: per power unit of redispatch)
  std::vector<double> lmp_p;  ///< ∂objective/∂P_load at the bus
  std::vector<double> lmp_q;  ///< ∂objective/∂Q_load at the bus
  std::vector<double> lmp_energy;  ///< the reference bus' P price
  std::vector<double> lmp_loss;  ///< marginal-loss component
  std::vector<double> lmp_congestion;  ///< MVA, angle and voltage limits
  // multipliers ≥ 0 [$/h per unit of limit]
  std::vector<double> mu_vmin, mu_vmax;  ///< per bus
  std::vector<double> mu_pmin, mu_pmax, mu_qmin, mu_qmax;  ///< per unit
  std::vector<double> mu_s_from, mu_s_to, mu_angle;  ///< per branch
  // infeasibility: missing injection (> 0) / excess (< 0) per bus
  std::vector<double> slack_p, slack_q;
  std::vector<double> shed;  ///< shed load per bus [power units]
  std::vector<double> redispatch_unit;  ///< P − P⁰ per unit
  std::vector<Binding> binding;
  WarmStart warm_out;  ///< the start of the next solve of this block
  [[nodiscard]] bool ok() const noexcept { return status == Status::optimal; }
};

/// Input check of one AC-OPF block: `acpf::validate(net)` (branch end
/// points), every unit's `bus` in [0, num_buses()) and finite unit
/// `pmin` / `pmax` (they feed the start point and the DC tangents).
/// Returns the first problem found, nullopt when the input is usable.
/// `solve` returns `Status::solver_error` with this message, and
/// `dc_start` / `dc_opf_start` an empty start, on invalid input.
[[nodiscard]] std::optional<std::string> validate(const acpf::Network& net,
                                                  const OpfData& data);

/// Solve the AC-OPF of one block.
[[nodiscard]] Result solve(const acpf::Network& net,
                           const OpfData& data,
                           const Options& opts = {},
                           const WarmStart* start = nullptr);

/// The structure signature `WarmStart::signature` refers to.
[[nodiscard]] std::uint64_t signature(const acpf::Network& net,
                                      const OpfData& data,
                                      const Options& opts);

/// A DC-angle start (B θ = P with P from p0 / mid-range): the cold start.
[[nodiscard]] WarmStart dc_start(const acpf::Network& net, const OpfData& data);

/// What `dc_opf_start` solved.
struct DcOpfInfo
{
  bool solved {false};  ///< false: the LP failed, the start is `dc_start`
  double objective {k_nan};  ///< Σ c(P) of the DC dispatch [$/h]
  double slack {0.0};  ///< Σ |balance slack| [power units]
};

/// A DC-OPF start: the lossless DC-OPF (costs, MVA ratings as |b Δθ| ≤ S̄,
/// angle limits; quadratic costs by tangents) on the LP plugin of
/// `opts.lp_solver`, its angles and P_g with |V| = 1 and Q_g = 0.  Falls
/// back to `dc_start` when no LP solver is available or the LP fails.
[[nodiscard]] WarmStart dc_opf_start(const acpf::Network& net,
                                     const OpfData& data,
                                     const Options& opts = {},
                                     DcOpfInfo* info = nullptr);

}  // namespace gtopt::acopf
