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
 * injected at 1 p.u., `g_shunt` = MW consumed at 1 p.u.).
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
#include <string_view>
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

/// The MATPOWER π model of one branch, the one stamp shared by the
/// power flow, the AC-OPF and gtopt-stability's network DAE:
///
///   [I_f]   [ (y_s + j b/2)/τ²   −y_s/conj(t) ] [V_f]
///   [I_t] = [ −y_s/t              y_s + j b/2  ] [V_t]
///
/// with t = τ·e^{jθ} (tap τ and shift θ at `from`), y_s = 1/(r + jx)
/// and the total charging b split half per end, on the series side of
/// the tap.  The series and charging parts are also given apart (the
/// power flow folds the charging into the end-bus shunts).
struct BranchBlocks
{
  Complex ys {};  ///< series admittance 1/z [p.u.]
  Complex t {1.0, 0.0};  ///< complex off-nominal ratio τ·e^{jθ}
  Complex yff_series {};  ///< y_s/|t|²
  Complex yft {};  ///< −y_s/conj(t)
  Complex ytf {};  ///< −y_s/t
  double b_from {0.0};  ///< charging at `from` (b/2)/τ² [p.u.]
  double b_to {0.0};  ///< charging at `to` b/2 [p.u.]
  Complex yff {};  ///< (y_s + j b/2)/τ²
  Complex ytt {};  ///< y_s + j b/2
};

/// What a closed zero-impedance branch (|z| < `k_min_branch_z`, or a
/// line the LP treats as a zero-impedance tie: `tiny_reactance_mode =
/// tie`, `PlanningOptionsLP::classify_line_reactance`) becomes — the ONE policy
/// enum of the power flow, the AC-OPF, `network_from_system` and
/// gtopt-stability.  The callers keep their own defaults: the power flow floors
/// |z| at 1e-9
/// (`floor`), the AC-OPF stamps no series admittance (`open`).
/// `merge` collapses each group of buses joined by such branches into
/// one bus (`network_from_system`; physically, a closed coupler is one
/// bus); a branch still stamped under `merge` is floored.
enum class ZeroImpedanceMode : std::uint8_t
{
  floor = 0,  ///< |z| floored at k_min_branch_z (a near short)
  open = 1,  ///< y_s = 0 (an open series element)
  merge = 2,  ///< the end buses are one bus
};

[[nodiscard]] constexpr std::string_view zero_impedance_mode_name(
    ZeroImpedanceMode m) noexcept
{
  switch (m) {
    case ZeroImpedanceMode::open:
      return "open";
    case ZeroImpedanceMode::merge:
      return "merge";
    case ZeroImpedanceMode::floor:
      break;
  }
  return "floor";
}

/// The mode named @p name (`floor`, `open`, `merge`); nullopt otherwise.
[[nodiscard]] constexpr std::optional<ZeroImpedanceMode>
parse_zero_impedance_mode(std::string_view name) noexcept
{
  for (const auto m : {ZeroImpedanceMode::floor,
                       ZeroImpedanceMode::open,
                       ZeroImpedanceMode::merge})
  {
    if (zero_impedance_mode_name(m) == name) {
      return m;
    }
  }
  return std::nullopt;
}

/// Smallest |z| [p.u.] of a branch under `ZeroImpedanceMode::floor`.
inline constexpr double k_min_branch_z = 1e-9;

/// The series impedance `br` is stamped with under @p zero: r + jx
/// itself, or, for |z| < k_min_branch_z, j·k_min_branch_z under `floor`
/// / `merge`; `open` stamps r + jx as is, and r = x = 0 as no series
/// admittance (the AC-OPF's historical rule).  Every tool that stamps a branch
/// (the power flow, gtopt-stability's DAE) takes its impedance from here.
[[nodiscard]] Complex stamped_impedance(const Branch& br,
                                        ZeroImpedanceMode zero) noexcept;

/// The π stamp of `br` (see `BranchBlocks`).  A non-positive tap is
/// taken as 1 (`validate` refuses one for the power flow).
[[nodiscard]] BranchBlocks branch_blocks(
    const Branch& br,
    ZeroImpedanceMode zero = ZeroImpedanceMode::floor) noexcept;

struct Network
{
  int slack {0};  ///< bus index of the slack (|V| fixed, angle 0)
  double v_slack {1.0};  ///< slack |V| [p.u.]
  /// Per-unit bases, metadata only (the solve is in p.u.): the opt-in
  /// LU dump (<gtopt/sparse_lu_dump.hpp>) writes the Jacobian also in
  /// physical units from them.  0 / empty: unknown (scales of 1).
  double base_mva {0.0};
  std::vector<double> v_base_kv {};  ///< per bus [kV] (0: unknown)
  std::vector<Complex> s_load;  ///< consumed P + jQ per bus [p.u.]
  std::vector<double> b_shunt;  ///< shunt Q at 1 p.u. per bus [p.u.]
  /// Shunt conductance per bus [p.u.]: the P consumed at 1 p.u.
  /// (constant admittance, `g_shunt·|V|²`).  Empty = none; else one
  /// entry per bus.
  std::vector<double> g_shunt {};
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
      , lu_options(std::move(o))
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
  /// The right-hand side of the last sparse solve, kept for the dense
  /// LU fallback (a sparse solve that fails may leave its x in f).
  std::vector<double> step_rhs {};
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
  /// Jacobian structures seen before, kept with their analysis and LU
  /// storage (Q-limit switching alternates the PV set from solve to
  /// solve): a structure found here is swapped back in instead of being
  /// re-ordered and re-analysed.  At most `k_saved_structures`, oldest
  /// dropped first.
  struct SavedStructure
  {
    std::vector<int> key {};
    std::vector<int> ct {}, cv {};
    int cl {-1};
    std::size_t nu {0};
    IndexVector<Index> slot {};
    sparse_lu::SymbolicPtr symbolic {};
    std::optional<sparse_lu::Numeric> numeric {};
    sparse_lu::Pattern fallback_pattern {};
    std::vector<double> values {};
    std::string lu_error {};
    std::size_t jac_nnz {0};
  };
  static constexpr std::size_t k_saved_structures = 4;
  std::vector<SavedStructure> saved {};
  long structure_hits {0};  ///< structures restored from `saved`
  /// `Options::fixed_jacobian` solves: accepted / fell back to Newton.
  long fixed_jacobian_accepted {0};
  long fixed_jacobian_rejected {0};

  /// Reused buffers of the Newton solve (internal to the solver): the
  /// bus admittance matrix — its CSR structure (`y_*`, cached while the
  /// reached buses and the branch end points stay) and values — and
  /// the iterate, mismatch and per-entry sin/cos of the angle
  /// differences.  After the first solve of a structure a re-solve
  /// allocates nothing here.
  struct Buffers
  {
    // structure: valid while `y_order` / `y_ends` / `y_n` match
    bool y_valid {false};
    int y_n {0};
    std::vector<int> y_order {};  ///< the reached buses (Newton order)
    std::vector<int> y_ends {};  ///< from, to of every branch
    std::vector<int> pos {};  ///< bus → index in `y_order` (−1)
    std::vector<int> y_ptr {};  ///< CSR row starts (off-diagonals)
    std::vector<int> y_col {};  ///< CSR columns, ascending per row
    std::vector<int> y_mirror {};  ///< the entry (k, i) of entry (i, k)
    std::vector<int> y_slot {};  ///< per branch: entries (a, b), (b, a)
    // values
    std::vector<Complex> y_diag {};
    std::vector<Complex> y_val {};
    std::vector<int> key {};  ///< the Jacobian structure key (scratch)
    std::vector<double> kf {}, vm {}, th {}, f {}, cs {}, sn {};
    std::vector<double> vm0 {}, th0 {};  ///< fixed-Jacobian restart point
    std::vector<Complex> vv {}, s {};
  };
  Buffers buf {};
};

/// Newton start when there is no usable warm start.
enum class ColdStart : std::uint8_t
{
  flat = 0,  ///< |V| = 1 (through the taps; PV at v_set), θ = 0
  dc = 1,  ///< the flat magnitudes with the DC power-flow angles
  /// The flat magnitudes with the branch phase shifts summed along the
  /// spanning tree from the slack (θ_to = θ_from − shift, MATPOWER):
  /// vector-group shifts (Yd 30°, 150°) put whole subnetworks at a
  /// fixed angle offset a flat start does not see; this start is the
  /// no-load point of such a network (gtopt-stability: the CEN SEN
  /// diverges from flat and converges in 6 iterations from here).
  shifted = 2,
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
  /// Magnitudes of the cold start [p.u.]: empty, or one entry per bus;
  /// a finite entry above 0.3 replaces the flat |V| of that PQ bus,
  /// keeping the cold start's angle (e.g. the LP's LinDistFlow √w of
  /// `ac_check_cold_start = ldf`).  The slack and the PV buses keep
  /// their set points; unused with a usable `v_start`.
  std::span<const double> vm_start {};
  /// Enforce `Network::q_min` / `q_max`: after a converged solve, every
  /// PV bus whose reactive generation is outside its range becomes a
  /// PQ bus with Q_g at the violated limit (all violators at once, as
  /// MATPOWER `ENFORCE_Q_LIMS = 1` and pandapower `enforce_q_lims`),
  /// and the flow is re-solved from the current point, until no PV bus
  /// violates (a switched bus never returns to PV).
  bool q_limits {false};
  /// With `q_limits`: when the Newton with every PV bus at its set
  /// point fails, switch from its best iterate (every PV bus whose
  /// reactive generation there is outside its range is held at that
  /// limit as a PQ bus) and re-solve from the cold start, round after
  /// round.  A PV bus at the receiving end of a resistive line cannot
  /// hold its |V| and import its P whatever Q it injects, so that flow
  /// has no solution until the bus is released; MATPOWER / pandapower
  /// switch only after convergence (`false`, the default here).
  bool q_limits_retry {false};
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
  /// TRIAL (default off): a re-solve on a `NewtonWorkspace` that holds
  /// the factored Jacobian of the same structure first iterates with
  /// that FIXED Jacobian (no refactor: a chord / "dishonest" Newton),
  /// for small injection changes.  Accepted only when its mismatch falls
  /// below min(`tolerance`, `fixed_jacobian_tolerance`) within
  /// `max_fixed_jacobian_iterations`; otherwise the solve restarts from
  /// the same start point with the full Newton method.
  bool fixed_jacobian {false};
  /// Newton mismatch in polar form, P_i = |V_i| Σ_k |V_k| (G_ik cos θ_ik
  /// + B_ik sin θ_ik) (Q alike), from the same per-branch cos / sin the
  /// Jacobian of that iteration uses: one sin/cos pair per branch and
  /// iteration instead of one per bus (V = |V|e^{jθ}) plus one per
  /// branch.  Default off: the rectangular mismatch V·conj(Y V) stays
  /// the reference, bit for bit; on, results agree to round-off.
  bool polar_mismatch {false};
  double fixed_jacobian_tolerance {1e-12};
  int max_fixed_jacobian_iterations {10};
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
/// a bus index in [0, num_buses()), every tap is positive and finite,
/// and `g_shunt` is empty or has one entry per bus.  Returns the first problem
/// found, nullopt when the network is consistent.  `solve`,
/// `voltage_sensitivities` and `Solver` run it and refuse (a
/// non-converged `Result` carrying the message) instead of indexing out
/// of range.
[[nodiscard]] std::optional<std::string> validate(const Network& net);

/// Whether `newton_step` re-factors (with pivoting) a refactor that
/// failed: the pivoting backends, and the builtin with threshold
/// pivoting (its refactor keeps the last pivots).  The builtin static
/// order does not: alone it has nothing else to try (the dense LU
/// follows), and with `Options::threshold_fallback` its own refactor
/// re-pivots inside gtopt-lu (counted in `NumericStats::
/// threshold_fallbacks`, not in `NewtonWorkspace::repivots`).
[[nodiscard]] constexpr bool refactor_repivots(
    sparse_lu::Backend backend, const sparse_lu::Options& opts) noexcept
{
  return backend != sparse_lu::Backend::builtin
      || opts.pivoting == sparse_lu::Pivoting::threshold;
}

namespace detail
{
/// The distributed-slack factors of the buses `order` (the reached buses,
/// in Newton order): max(0, `net.participation[i]`) / their sum, one per
/// entry of `order`.  nullopt when the sum is not positive and finite
/// (no participation on the slack island): never a division by zero.
[[nodiscard]] std::optional<std::vector<double>> normalised_participation(
    const Network& net, std::span<const int> order);

/// The dense LU of the Newton fallback: A x = b in place (row-major
/// n x n `a`, `b` becomes x) with partial pivoting.  False when A holds
/// a NaN / Inf, a pivot is relatively singular (|pivot| <= n * eps *
/// max|a_ij|), or x is not finite.
[[nodiscard]] bool dense_lu_solve(std::vector<double>& a,
                                  std::vector<double>& b,
                                  std::size_t n);

/// One Newton linear solve J Δx = f in place on the workspace's
/// Jacobian (`ws.values` on its sparse pattern): the sparse LU, else the
/// dense LU on the original f, up to `max_dense` unknowns (< 0: no cap).
/// False with `why` when both fail.  Exposed for the tests.
[[nodiscard]] bool newton_linear_solve(NewtonWorkspace& ws,
                                       std::vector<double>& f,
                                       int max_dense,
                                       std::string& why);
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

/// A reusable power-flow solver: `solve` caches everything that only
/// depends on the structure — the spanning tree (reused while the
/// buses, slack, branch end points and taps stay), the bus admittance
/// structure, the Newton unknown order, the Jacobian pattern, the
/// sparse LU symbolic analysis and numeric storage — plus the solver's
/// network copy and the result.  After the first solve of a structure
/// (the warm-up), a re-solve with new loads / injections / voltage
/// setpoints / impedance values makes NO heap allocation on the Newton
/// path and the sweep path (`ColdStart::dc` without a `v_start` and the
/// failure messages still allocate).  Results are bit-identical to
/// `acpf::solve` (the one-shot API runs the same code on fresh
/// buffers).  One thread at a time; one workspace per thread.
class Workspace
{
public:
  explicit Workspace(
      sparse_lu::Backend linear_solver = sparse_lu::Backend::builtin);
  ~Workspace();
  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;
  Workspace(Workspace&&) noexcept;
  Workspace& operator=(Workspace&&) noexcept;

  /// Solve `net`.  The result lives in the workspace: valid until the
  /// next `solve` (copy it to keep it).  `opts.workspace`, when set, is
  /// used for the Newton linear algebra instead of the own one.
  [[nodiscard]] const Result& solve(const Network& net,
                                    const Options& opts = {});

  /// The own Newton cache (counters: analyses, factors, ...).
  [[nodiscard]] NewtonWorkspace& newton() noexcept;
  [[nodiscard]] const NewtonWorkspace& newton() const noexcept;

  /// Drop every cached structure (the next solve is a warm-up).
  void clear();

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl_;
};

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
