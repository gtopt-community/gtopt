/**
 * @file      ac_power_flow.hpp
 * @brief     Balanced single-phase AC power flow of a distribution network
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The AC oracle of the LinDistFlow sequential LP (`model_options.
 * ldf_ac_check`): the same balanced single-phase equivalent gtopt2opendss
 * writes for OpenDSS, solved in process.
 *
 * Per unit on S_base = 1 MVA and each bus' nominal voltage.  A branch
 * i → j is an ideal transformer `t : 1` at bus i (V_i' = V_i / t)
 * followed by the series impedance z = (r + jx)/V² [Ω / kV²], V the
 * branch voltage — exactly the LinDistFlow row
 * `w_i/t² − w_j = 2(r P + x Q)/V² − |z|²·|I|²`.  Loads are constant PQ
 * (`s_load`, consumed), shunts constant admittance (`b_shunt` = MVAr
 * injected at 1 p.u.).
 *
 * Reusable core (no gtopt LP dependency): a `Network` (buses as
 * indices, branches, loads, shunts, optional PV setpoints) in, bus
 * voltages, branch currents / flows / losses and bus injections out.
 * The LinDistFlow AC check (`lindistflow_ac.cpp`) is one client;
 * transmission validation can be another (PV buses, line charging).
 *
 * Bus types: the slack (|V| = `v_slack`, angle 0); PV buses (finite
 * `v_set[i]`: |V| held, Q free, solved by Newton only — the computed
 * injection is in `Result::s_bus`, so a caller can apply Q limits by
 * switching a violating bus to PQ with `s_load` = −P − jQ_lim and
 * re-solving); every other bus PQ.  The slack mismatch is taken by the
 * slack bus, or distributed by participation factors (`participation`,
 * Newton): the slack bus then also holds its scheduled P.  Out-of-service
 * branches are simply left out of `branches`.
 *
 * Q limits (`Options::q_limits`): a PV bus whose reactive generation
 * leaves [`q_min`, `q_max`] is switched to PQ at the limit and the flow
 * re-solved (`Result::q_limited`).
 *
 * Methods:
 *  - `sweep`: backward/forward sweep (radial; parallel circuits of one
 *    bus pair are one edge);
 *  - compensation (weakly meshed, Shirmohammadi et al., IEEE TPWRS
 *    3(2), 1988): a spanning tree is swept, every non-tree branch is
 *    broken at its far bus and replaced by a pair of compensating
 *    injections, updated from the breakpoint Thévenin matrix until the
 *    break-point voltage mismatches vanish (used by `sweep` on a meshed
 *    network and by `automatic`);
 *  - `newton`: polar Newton–Raphson on the sparse bus admittance matrix
 *    (sparse LU in a minimum-degree bus order, dense LU with partial
 *    pivoting as the fallback; any topology), the fallback of
 *    `automatic` when the compensation sweep does not converge.
 */

#pragma once

#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/sparse_lu.hpp>

namespace gtopt::acpf
{

using Complex = std::complex<double>;

struct Branch
{
  int from {0};  ///< bus index (tap side)
  int to {0};  ///< bus index
  double r {0.0};  ///< series resistance [p.u.]
  double x {0.0};  ///< series reactance [p.u.]
  double tap {1.0};  ///< off-nominal ratio at `from`
  /// Total line charging [p.u.] of the π model, half at each end on the
  /// series side of the tap (MATPOWER convention); folded into the end
  /// buses' shunts, so `Result::current` stays the series current.
  double b {0.0};
  /// Phase shift [rad] of the transformer at `from`: the complex ratio
  /// is `tap·e^{j·shift}` (MATPOWER `SHIFT`).  Non-zero → Newton.
  double shift {0.0};
};

struct Network
{
  int slack {0};  ///< bus index of the slack (|V| fixed, angle 0)
  double v_slack {1.0};  ///< slack |V| [p.u.]
  std::vector<Complex> s_load;  ///< consumed P + jQ per bus [p.u.]
  std::vector<double> b_shunt;  ///< shunt Q at 1 p.u. per bus [p.u.]
  std::vector<Branch> branches;
  /// PV setpoints: empty, or one entry per bus — finite = PV bus with
  /// that |V| [p.u.], NaN = PQ bus.  A PV network is solved by Newton.
  std::vector<double> v_set {};
  /// Distributed slack: empty = the slack bus takes every mismatch
  /// (radial feeder, substation); else one non-negative participation
  /// factor per bus (normalised internally): the slack bus keeps only
  /// the angle reference, every bus i injects k_i·λ extra, and λ (the
  /// AC-minus-scheduled mismatch, i.e. the extra losses) is solved for.
  /// Newton only.
  std::vector<double> participation {};
  /// Reactive generation limits of the PV buses [p.u.]: empty, or one
  /// entry per bus (±inf / NaN = no limit).  The generation of a PV bus
  /// is its net injection plus its load, `Q_g = Im(s_bus) + Im(s_load)`.
  /// Enforced only with `Options::q_limits` (PV → PQ switching).
  std::vector<double> q_min {};
  std::vector<double> q_max {};
  [[nodiscard]] bool distributed() const noexcept
  {
    double sum = 0.0;
    for (const double k : participation) {
      sum += k > 0.0 ? k : 0.0;
    }
    return sum > 0.0 && std::cmp_equal(participation.size(), num_buses());
  }
  [[nodiscard]] bool is_pv(int i) const noexcept
  {
    return i != slack && i >= 0 && std::cmp_less(i, v_set.size())
        && std::isfinite(v_set[static_cast<std::size_t>(i)]);
  }
  [[nodiscard]] int num_buses() const noexcept
  {
    return static_cast<int>(s_load.size());
  }
};

enum class Method : std::uint8_t
{
  automatic = 0,  ///< sweep / compensation, Newton fallback
  sweep = 1,  ///< sweep (compensation when meshed), no fallback
  newton = 2,  ///< Newton–Raphson only
};

/// Per-thread cache of the Newton linear algebra, reused while the
/// Jacobian structure stays (same reached buses, adjacency, PV set and
/// slack mode — the blocks of a stage): the minimum-degree unknown order,
/// the Jacobian's CSC pattern and assembly scatter map, the sparse LU
/// `Symbolic` (shareable) and this thread's `Numeric`, which is
/// refactored with its pivot sequence (re-pivoted when that fails).
/// Owned by one thread / pool task at a time; pass it through
/// `Options::workspace`.  Holds no reference to any network.
struct NewtonWorkspace
{
  explicit NewtonWorkspace(sparse_lu::Backend b = sparse_lu::Backend::builtin,
                           sparse_lu::Options o = {})
      : backend(b)
      , lu_options(o)
  {
  }
  sparse_lu::Backend backend;
  sparse_lu::Options lu_options;
  /// Shared analyses across workspaces (pool tasks), or nullptr: each
  /// workspace analyses its own patterns.
  sparse_lu::SymbolicCache* symbolic_cache {nullptr};

  // the cached structure (internal to the solver)
  std::vector<int> key {};
  std::vector<int> ct {}, cv {};
  int cl {-1};
  std::size_t nu {0};
  IndexVector<Index> slot {};
  sparse_lu::SymbolicPtr symbolic {};
  std::optional<sparse_lu::Numeric> numeric {};
  sparse_lu::Pattern fallback_pattern {};  ///< when `analyze` failed
  std::vector<double> values {};
  /// The last sparse LU failure (analyze / factor / solve), "" if none.
  std::string lu_error {};

  // counters
  long analyses {0};  ///< structure (re)builds
  long factors {0};  ///< LU factors with pivoting
  long refactors {0};  ///< LU refactors (pivot sequence reused)
  long repivots {0};  ///< refactors that failed and were re-factored
  long solves {0};
  long dense_fallbacks {0};  ///< systems solved by the dense LU
  std::size_t jac_nnz {0};  ///< nnz(J) of the last structure
  std::size_t fill_nnz {0};  ///< nnz(L + U) of the last factor
  std::size_t peak_bytes {0};  ///< max symbolic + numeric bytes
  /// LU time of the numerics already dropped (`lu_options.profile`)
  double factor_seconds {0.0};
  double solve_seconds {0.0};
};

/// Newton start when there is no usable warm start.
enum class ColdStart : std::uint8_t
{
  flat = 0,  ///< |V| = 1 (through the taps; PV at v_set), θ = 0
  dc = 1,  ///< the flat magnitudes with the DC power-flow angles
};

/// Default of `Options::max_dense_unknowns`: a 2000-unknown dense LU is
/// 32 MB and a few seconds; beyond it the fallback is refused.
inline constexpr int k_max_dense_unknowns = 2000;

struct Options
{
  Method method {Method::automatic};
  double tolerance {1e-10};  ///< max |ΔV| / mismatch [p.u.]
  int max_iterations {100};
  /// Warm start (e.g. the previous block's voltages): used when it has
  /// one finite entry per bus; otherwise a flat start through the taps.
  std::span<const Complex> v_start {};
  /// Start without a usable `v_start`.  `dc` solves B'·θ = P on the
  /// slack island first (one sparse LU): on large meshed networks with
  /// wide angle spreads (e.g. ACTIVSg10k) the flat start diverges.
  ColdStart cold_start {ColdStart::flat};
  /// Enforce `Network::q_min` / `q_max`: after a converged solve, every
  /// PV bus whose reactive generation is outside its range becomes a
  /// PQ bus with Q_g at the violated limit (all violators at once, as
  /// MATPOWER `ENFORCE_Q_LIMS = 1` and pandapower `enforce_q_lims`),
  /// and the flow is re-solved from the current point, until no PV bus
  /// violates (a switched bus never returns to PV).
  bool q_limits {false};
  /// Max PV → PQ switching rounds of `q_limits`.
  int max_q_switches {50};
  /// Newton linear algebra: the reusable per-thread cache (nullptr: a
  /// fresh one per solve, with `linear_solver`).
  NewtonWorkspace* workspace {nullptr};
  sparse_lu::Backend linear_solver {sparse_lu::Backend::builtin};
  /// Largest Newton system (unknowns) the dense LU fallback may take
  /// when the sparse LU fails: it is O(n³) time and n² doubles, so a
  /// larger system fails with the sparse LU's error instead (< 0: no cap).
  int max_dense_unknowns {k_max_dense_unknowns};
};

struct Result
{
  bool converged {false};
  int iterations {0};
  Method used {Method::sweep};
  int loops {0};  ///< independent loops (non-tree branches)
  std::vector<Complex> v;  ///< bus voltage [p.u.] (NaN off the slack island)
  std::vector<Complex> current;  ///< series current from → to [p.u.]
  std::vector<Complex> s_from;  ///< power entering at `from` [p.u.]
  std::vector<Complex> loss;  ///< series loss z·|I|² per branch [p.u.]
  /// Net injection V·conj(Y V) per bus [p.u.] (= −s_load at PQ buses;
  /// the slack's and the PV buses' generation incl. their loads).
  std::vector<Complex> s_bus;
  /// Distributed-slack mismatch λ [p.u.]: bus i took k_i·λ (Σk = 1)
  /// on top of its scheduled injection (0 with a single slack).
  double slack_p {0.0};
  /// PV → PQ switching (`Options::q_limits`): per bus, +1 held at its
  /// `q_max`, −1 at its `q_min`, 0 otherwise (empty without limits).
  std::vector<std::int8_t> q_limited;
  int q_switch_rounds {0};  ///< re-solves after switching
  /// Terminal powers entering the branch at `from` / at `to` [p.u.],
  /// including the line-charging shunts (series-only flows are
  /// `s_from` and `−(s_from − loss)`).
  std::vector<Complex> s_from_term;
  std::vector<Complex> s_to_term;
  std::string message;  ///< why it did not converge / what was skipped
  /// Newton diagnostics: the largest |P| or |Q| mismatch [p.u.] of the
  /// best iterate, its bus, and that iterate's voltages (kept when
  /// Newton fails; `v` stays NaN then).
  double max_mismatch {std::numeric_limits<double>::infinity()};
  int mismatch_bus {-1};
  std::vector<Complex> best_v;  ///< per bus (NaN off the slack island)
  [[nodiscard]] double isq(int k) const
  {
    return std::norm(current[static_cast<std::size_t>(k)]);
  }
  /// Σ series losses [p.u.].
  [[nodiscard]] Complex total_loss() const;
};

/// Structural check of `net`: every branch end point (`from`, `to`) is
/// a bus index in [0, num_buses()).  Returns the first problem found,
/// nullopt when the network is consistent.  `solve`,
/// `voltage_sensitivities` and `Solver` run it and refuse (a
/// non-converged `Result` carrying the message) instead of indexing out
/// of range.
[[nodiscard]] std::optional<std::string> validate(const Network& net);

namespace detail
{
/// The distributed-slack factors of the buses `order` (the reached buses,
/// in Newton order): max(0, `net.participation[i]`) / their sum, one per
/// entry of `order`.  nullopt when the sum is not positive and finite
/// (no participation on the slack island): never a division by zero.
[[nodiscard]] std::optional<std::vector<double>> normalised_participation(
    const Network& net, std::span<const int> order);
}  // namespace detail

/// Solve the AC power flow of `net`.
[[nodiscard]] Result solve(const Network& net, const Options& opts = {});

/// Sensitivities of one bus magnitude to the bus injections at a solved
/// point: `terms` lists (bus j, ∂|V_i|/∂P_j, ∂|V_i|/∂Q_j) [p.u. per
/// p.u. of injected power, i.e. per MW / MVAr on 1 MVA], larger than
/// `prune` × the row's largest entry.
struct VoltageSensitivity
{
  int bus {-1};
  std::vector<std::tuple<int, double, double>> terms {};
};

/// ∂|V|/∂(P, Q) of the PQ buses `buses` at the converged point `res` of
/// `net_in`: one row of the inverse Newton Jacobian each (one transposed
/// sparse LU, one solve per bus), with the final bus types (PV buses
/// that `q_limits` held at a limit count as PQ) and the slack mode of
/// `net_in`.  A PV, slack or unreached bus gets no terms.  The linear
/// voltage row of Yang et al. (TPWRS 33(2), 2018) is |V_i| ≈ |V_i⁰| +
/// Σ_j (∂|V_i|/∂P_j ΔP_j + ∂|V_i|/∂Q_j ΔQ_j).
[[nodiscard]] std::vector<VoltageSensitivity> voltage_sensitivities(
    const Network& net_in,
    const Result& res,
    std::span<const int> buses,
    double prune = 1e-6);

/// A power-flow solver bound to one topology: the spanning tree / loop
/// set (and the Newton bus ordering) is built once from `structure` and
/// reused by every `solve` whose network has the same buses, slack and
/// branch end points — the blocks of a stage, where only loads,
/// impedances (built fractions) and taps change.  A network with another
/// topology, or whose merged parallel circuits now have different taps,
/// rebuilds the tree for that call.  `solve` is const and thread safe:
/// one `Solver` can serve several threads.
class Solver
{
public:
  explicit Solver(const Network& structure);
  [[nodiscard]] Result solve(const Network& net,
                             const Options& opts = {}) const;
  [[nodiscard]] int loops() const noexcept;

private:
  struct Impl;
  std::shared_ptr<const Impl> m_impl_;
};

}  // namespace gtopt::acpf
