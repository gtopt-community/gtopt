// SPDX-License-Identifier: Apache-2.0
/**
 * @file      solver_backend.hpp
 * @brief     Abstract solver backend interface for LP/MIP solvers
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Licensed under the
 *            Apache License 2.0 (GTOpt Extension SDK), see LICENSING.md
 *
 * Defines the pure virtual interface that all solver plugins must implement.
 * This header has zero dependencies on any solver library (COIN-OR, HiGHS,
 * CPLEX, etc.) — concrete implementations live in dynamically loaded plugins.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/basis.hpp>
#include <gtopt/lp_file_format.hpp>
#include <gtopt/solver_bound.hpp>
#include <gtopt/solver_build_info.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_resource.hpp>

namespace gtopt
{

/**
 * @brief ABI version for the SolverBackend plugin interface.
 *
 * Bump this integer every time the SolverBackend vtable changes
 * (new virtual methods, reordered methods, changed signatures, etc.).
 * SolverRegistry checks the plugin's reported ABI version at load time
 * and rejects incompatible plugins with a clear error instead of crashing.
 *
 * 24: `gtopt_solver_build_info` / `gtopt_solver_version_pin` grew a
 *     bounded-write `int out_size` parameter (the host's POD size) so a
 *     plugin with newer headers can never overflow the host's buffer
 *     (audit 2026-12, P1).  The symbol signatures changed, so plugins
 *     exporting the old 2-argument forms must not load.
 * 25: `native_lp_algo` (the algorithm a backend really runs for a gtopt
 *     LPAlgo), so the fallback cycle skips steps that repeat the failed
 *     method (cuOpt: default / dual / primal are all dual simplex;
 *     #1214).
 * 26: `SolverBackend::skip_scaling_when_equilibrated` (new virtual) and
 *     `SolverScaling::auto_equilibrated` (new enum value; resolved by the
 *     core, a backend only maps it defensively to `automatic`).
 * 27: `LPAlgo::automatic` (= 4, `last_algo` = 5) crosses into the plugins
 *     through `SolverOptions`; an older plugin would misread algorithm 4.
 * 28: `SolverScaling::auto_equilibrated_with_cuts` (new enum value 4;
 *     resolved by the core like `auto_equilibrated`, mapped defensively
 *     to `automatic` by the backends) and `SolverOptions::fallback_attempt`
 *     (new int field at the end of the struct: 0 = first attempt, k = the
 *     k-th algorithm-fallback retry).
 * 29: `SolverOptions::hipo_engine` (new field after `barrier_solver`,
 *     which moves every later field).
 * 30: new virtual `SolverBackend::solution_quality` (moves the vtable
 *     entries after it).
 * 31: `SolverOptions::mip_root_diving` and `SolverOptions::basis_lu` (new
 *     fields after `mip_heuristic_effort`, which move every later field).
 * 32: new virtuals `SolverBackend::best_bound` and
 *     `SolverBackend::accepted_relaxed_tolerance` (after
 *     `has_mip_incumbent`; they move the vtable entries after them).
 */
inline constexpr int k_solver_abi_version = 32;

/// TEST-ONLY hook: true when the environment variable
/// `GTOPT_TEST_FORCE_SOS_BAIL=1` is set.  Forces the dual-recovery pass
/// (`fix_mip_and_resolve_duals`) to take its BAIL branch — both the
/// portable default below and the CPLEX override's SOS-support
/// verification block check it — so tests can exercise the full
/// production bail contract (MIP incumbent restored + republished,
/// `duals_unavailable` latched, dual-dependent outputs skipped at
/// write-out) without needing a case where CPLEX actually un-pins the
/// SOS support.  Read fresh on every call (no static latch) so a test
/// can scope it with setenv/unsetenv around a single fix pass.  Never
/// set this in production.  Defined in source/solver_backend.cpp.
[[nodiscard]] bool test_force_fix_duals_bail() noexcept;

/// Smallest value a backend may report as kappa that is NOT a condition
/// number but a solver "infinity": CPLEX fills
/// `CPXgetdblquality(CPX_KAPPA)` with its huge-value sentinel 1e75 (the
/// value of e.g. its default TiLim) and returns status 0 when it cannot
/// bound the basis condition; other solvers use +inf.  Huge FINITE
/// estimates are kept: on the CEN PCP 2025-10-19 relaxed LP CPLEX
/// reports a real CPX_KAPPA of 2.3e16 (CPX_EXACT_KAPPA 2.5e16) and, after
/// a primal re-solve from that basis, 2.6e26 - numerically singular
/// bases that the high-kappa warning must still flag.
inline constexpr double k_kappa_infinite = 1e75;

/// True when a backend kappa value is the solver's "infinite / cannot
/// estimate" answer rather than a finite condition number.
[[nodiscard]] constexpr bool is_infinite_kappa(double kappa) noexcept
{
  return !(kappa < k_kappa_infinite);  // also NaN
}

/// A backend kappa value as a real condition number: nullopt for a
/// solver infinity sentinel, +/-inf, NaN or a negative value.
[[nodiscard]] constexpr std::optional<double> finite_kappa(
    double kappa) noexcept
{
  if (is_infinite_kappa(kappa) || kappa < 0.0) {
    return std::nullopt;
  }
  return kappa;
}

/// Per-solve effort reported by a backend: wall `seconds` plus deterministic
/// `ticks` (a load-independent work unit).  Conventions for backends lacking
/// one or both (see `SolverBackend::last_solve_effort`):
///   - no native ticks → set `ticks == seconds` (repeat the time);
///   - no native time  → the plugin measures wall time itself.
/// Any backend returning the default `{0,0}` is handled generically by the
/// LinearInterface solve layer, which substitutes its own wall measurement.
struct SolutionQuality
{
  /// Native status code / name of the last solve (`raw_status`).
  int status_code {-1};
  std::string status_name {"n/a"};
  /// Largest primal violation of the returned point (bounds + rows), in the
  /// UNSCALED model units, and in the solver's scaled model.
  double primal_infeas {0.0};
  double scaled_primal_infeas {0.0};
  /// Largest dual violation (reduced-cost sign errors), unscaled / scaled.
  double dual_infeas {0.0};
  double scaled_dual_infeas {0.0};
  /// Largest complementarity product |x_j * d_j| / |s_i * y_i| (unscaled);
  /// nullopt when the solver does not report it.
  std::optional<double> comp_slack {};
  /// Largest absolute primal value, for relative measures.
  double max_x {0.0};
  /// Largest absolute row-dual value (nullopt when not reported).
  std::optional<double> max_pi {};
  /// Objective value of the returned point.
  double obj {0.0};
};

struct SolveEffort
{
  double seconds {0.0};
  double ticks {0.0};
  /// Simplex (or barrier) iteration count of the solve; 0 when the
  /// backend does not report one.
  long iterations {0};
};

/// Process-global accumulator of solve effort across every backend solve
/// routed through LinearInterface.  Thread-safe; queryable any time and
/// dumped once at program exit.  Generic across all plugins.
class SolveEffortTotals
{
public:
  static SolveEffortTotals& instance()
  {
    static SolveEffortTotals totals;
    return totals;
  }
  void add(double seconds, double ticks, long iterations = 0) noexcept
  {
    m_seconds_.fetch_add(seconds, std::memory_order_relaxed);
    m_ticks_.fetch_add(ticks, std::memory_order_relaxed);
    m_iterations_.fetch_add(iterations, std::memory_order_relaxed);
    m_count_.fetch_add(1, std::memory_order_relaxed);
  }
  /// Snapshot of all counters (for per-pass deltas in progress logs).
  struct Snapshot
  {
    double seconds {0.0};
    double ticks {0.0};
    long iterations {0};
    long count {0};

    [[nodiscard]] constexpr Snapshot operator-(const Snapshot& o) const noexcept
    {
      return {
          .seconds = seconds - o.seconds,
          .ticks = ticks - o.ticks,
          .iterations = iterations - o.iterations,
          .count = count - o.count,
      };
    }
  };
  [[nodiscard]] Snapshot snapshot() const noexcept
  {
    return {
        .seconds = seconds(),
        .ticks = ticks(),
        .iterations = iterations(),
        .count = count(),
    };
  }
  [[nodiscard]] long iterations() const noexcept
  {
    return m_iterations_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] double seconds() const noexcept
  {
    return m_seconds_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] double ticks() const noexcept
  {
    return m_ticks_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] long count() const noexcept
  {
    return m_count_.load(std::memory_order_relaxed);
  }

private:
  SolveEffortTotals() = default;
  ~SolveEffortTotals()
  {
    std::fprintf(stderr,
                 "GTOPT_SOLVE_EFFORT solver_time=%.3f s ticks=%.1f solves=%ld "
                 "iterations=%ld\n",
                 seconds(),
                 ticks(),
                 count(),
                 iterations());
  }
  std::atomic<double> m_seconds_ {0.0};
  std::atomic<double> m_ticks_ {0.0};
  std::atomic<long> m_iterations_ {0};
  std::atomic<long> m_count_ {0};
};

/**
 * @brief Abstract interface for LP/MIP solver backends.
 *
 * Each solver plugin (CLP, CBC, CPLEX, HiGHS, …) provides a concrete
 * implementation of this class.  LinearInterface delegates all solver
 * operations through this interface, enabling runtime solver selection
 * via dlopen-loaded plugins.
 */
class SolverBackend
{
public:
  virtual ~SolverBackend() = default;

  SolverBackend() = default;
  SolverBackend(const SolverBackend&) = delete;
  SolverBackend& operator=(const SolverBackend&) = delete;
  SolverBackend(SolverBackend&&) = default;
  SolverBackend& operator=(SolverBackend&&) = default;

  // ---- identity ----

  /** @brief Human-readable solver name (e.g. "clp", "highs") */
  [[nodiscard]] virtual std::string_view solver_name() const noexcept = 0;

  /** @brief Solver library version string (e.g. "1.17.3", "22.1.1") */
  [[nodiscard]] virtual std::string solver_version() const = 0;

  /** @brief Solver's representation of +infinity */
  [[nodiscard]] virtual double infinity() const noexcept = 0;

  /** @brief True if this backend can solve mixed-integer problems.
   *
   * Returns true when the backend supports integer variables (set_integer)
   * and a branch-and-bound / branch-and-cut solver capable of resolving
   * them to optimality.  Pure LP backends such as CLP return false; CBC,
   * CPLEX, HiGHS, and MindOpt return true.
   *
   * Tests that exercise integer variables should skip when this query
   * returns false on every loaded plugin (see SolverRegistry::has_mip_solver).
   */
  [[nodiscard]] virtual bool supports_mip() const noexcept = 0;

  // ---- problem name ----

  virtual void set_prob_name(const std::string& name) = 0;
  [[nodiscard]] virtual std::string get_prob_name() const = 0;

  // ---- bulk load (CSC format from FlatLinearProblem) ----

  virtual void load_problem(int ncols,
                            int nrows,
                            const int* matbeg,
                            const int* matind,
                            const double* matval,
                            const double* collb,
                            const double* colub,
                            const double* obj,
                            const double* rowlb,
                            const double* rowub) = 0;

  // ---- dimensions ----

  [[nodiscard]] virtual int get_num_cols() const = 0;
  [[nodiscard]] virtual int get_num_rows() const = 0;

  // ---- column operations ----

  virtual void add_col(double lb, double ub, double obj) = 0;

  /// Bulk column addition in CSC (Compressed Sparse Column) format.
  ///
  /// Mirrors `add_rows` for columns: a single solver call replaces what
  /// would otherwise be `num_cols` per-column `add_col` invocations,
  /// avoiding repeated reallocation of the backend's internal column
  /// metadata.  Columns added by this path are continuous LP variables;
  /// callers needing integer columns should follow up with
  /// `set_integer(idx)`.
  ///
  /// @param num_cols  Number of columns to add
  /// @param colbeg    Column-start offsets into colind/colval
  ///                  (size num_cols+1, colbeg[num_cols] == nnz)
  /// @param colind    Row indices for non-zeros (size colbeg[num_cols])
  /// @param colval    Non-zero coefficient values (size colbeg[num_cols])
  /// @param collb     Column lower bounds (size num_cols)
  /// @param colub     Column upper bounds (size num_cols)
  /// @param colobj    Column objective coefficients (size num_cols)
  virtual void add_cols(int num_cols,
                        const int* colbeg,
                        const int* colind,
                        const double* colval,
                        const double* collb,
                        const double* colub,
                        const double* colobj) = 0;
  virtual void set_col_lower(int index, double value) = 0;
  virtual void set_col_upper(int index, double value) = 0;
  virtual void set_obj_coeff(int index, double value) = 0;

  /// Bulk column-bound mutation: parallel arrays of length `num`.
  /// `lu[i]` ∈ {'L','U','B'} per CPLEX convention (lower / upper / both).
  /// Default fallback is a per-element loop over `set_col_lower` /
  /// `set_col_upper`, matching `set_obj_coeffs` shape.  Plugins SHOULD
  /// override when the native API is genuinely batched (CPXchgbds with
  /// `cnt > 1`, HighsLp::col_{lower,upper}, etc.) — those drop the per-
  /// call dispatch overhead and often skip per-element bookkeeping.
  ///
  /// Hot in `LinearInterface::apply_post_load_replay`'s `pending_col_bounds`
  /// loop and the SDDP forward-pass `propagate_trial_values` step.
  virtual void set_col_bounds_bulk(int num,
                                   const int* indices,
                                   const char* lu,
                                   const double* values)
  {
    for (int i = 0; i < num; ++i) {
      switch (lu[i]) {
        case 'L':
          set_col_lower(indices[i], values[i]);
          break;
        case 'U':
          set_col_upper(indices[i], values[i]);
          break;
        case 'B':
          set_col_lower(indices[i], values[i]);
          set_col_upper(indices[i], values[i]);
          break;
        default:
          break;
      }
    }
  }

  /// Bulk update of all objective coefficients.  `values` MUST have size
  /// equal to the current number of columns; the implementation overwrites
  /// every coefficient.  Default fallback is a per-column loop over
  /// `set_obj_coeff(i, values[i])` so plugins that don't ship a native
  /// bulk API (or where the native bulk call has the same per-element
  /// cost) can opt out with one virtual.  Plugins SHOULD override when
  /// the native API is genuinely batched (CPXchgobj, HighsLp::col_cost,
  /// CoinPackedVector) — those drop the per-call dispatch overhead and
  /// often skip per-element bookkeeping.
  virtual void set_obj_coeffs(const double* values, int num_cols)
  {
    for (int i = 0; i < num_cols; ++i) {
      set_obj_coeff(i, values[i]);
    }
  }

  /// Install a constant additive term on the objective — the solver's
  /// NATIVE objective offset.  Reported objective value becomes
  /// `Σ cⱼ xⱼ + raw_offset` (all backends normalise sign internally so the
  /// term is *added*; CLP, which subtracts its stored offset, negates).
  ///
  /// Semantics: **ABSOLUTE set** in the RAW (scaled) objective units the
  /// backend solves in — the caller pushes the running total, NOT a delta.
  /// `LinearInterface::add_obj_constant` accumulates the total in
  /// `m_scaling_.obj_constant_raw` and calls this with the new absolute value,
  /// so two successive `add_obj_constant` calls end with a single
  /// `set_obj_offset` carrying their sum.
  ///
  /// Why native (not folded post-solve): CPLEX / Gurobi / HiGHS compute the
  /// MIP **relative** optimality gap against the reported objective.  Folding
  /// a large boundary-cut / α-rebase constant only after the solve leaves the
  /// solver's objective near zero, inflating the relative gap into a phantom
  /// 100-170 % that stalls UC MIPs.  Handing the constant to the native offset
  /// makes the solver's gap reflect the true objective.
  ///
  /// Backends store the value so `clone()` preserves it and re-apply it at
  /// load/build (several backends reset the native problem on `load_problem`).
  /// Default is a no-op for ABI/future compatibility, but every shipped plugin
  /// overrides it: `LinearInterface::get_obj_value_raw()` reads the objective
  /// straight from the backend (it no longer re-adds
  /// `m_scaling_.obj_constant_raw`), so a backend that leaves this
  /// unimplemented would silently drop the constant.
  virtual void set_obj_offset(double /*raw_offset*/) noexcept {}

  // ---- row operations ----

  virtual void add_row(int num_elements,
                       const int* columns,
                       const double* elements,
                       double rowlb,
                       double rowub) = 0;

  /// Bulk row addition in CSR (Compressed Sparse Row) format.
  ///
  /// @param num_rows  Number of rows to add
  /// @param rowbeg    Row-start offsets into rowind/rowval (size num_rows+1)
  /// @param rowind    Column indices for non-zeros
  /// @param rowval    Non-zero coefficient values
  /// @param rowlb     Row lower bounds (size num_rows)
  /// @param rowub     Row upper bounds (size num_rows)
  virtual void add_rows(int num_rows,
                        const int* rowbeg,
                        const int* rowind,
                        const double* rowval,
                        const double* rowlb,
                        const double* rowub) = 0;

  virtual void set_row_lower(int index, double value) = 0;
  virtual void set_row_upper(int index, double value) = 0;
  virtual void set_row_bounds(int index, double lb, double ub) = 0;
  virtual void delete_rows(int num, const int* indices) = 0;

  /// Bulk row-bound mutation: parallel arrays of length `num`.
  /// `lu[i]` ∈ {'L','U','B'} per CPLEX convention (lower / upper / both).
  /// Default fallback is a per-element loop over `set_row_lower` /
  /// `set_row_upper` / `set_row_bounds`.  Plugins SHOULD override when
  /// the native API is genuinely batched (CPXchgrhs/CPXchgrngval for
  /// equality and ranged RHS, HighsLp::row_{lower,upper}, etc.).
  ///
  /// Hot in `LinearInterface::update_lp_for_phase` row-RHS recomputation
  /// across many constraints in one phase.
  virtual void set_row_bounds_bulk(int num,
                                   const int* indices,
                                   const char* lu,
                                   const double* lo,
                                   const double* up)
  {
    for (int i = 0; i < num; ++i) {
      switch (lu[i]) {
        case 'L':
          set_row_lower(indices[i], lo[i]);
          break;
        case 'U':
          set_row_upper(indices[i], up[i]);
          break;
        case 'B':
          set_row_bounds(indices[i], lo[i], up[i]);
          break;
        default:
          break;
      }
    }
  }

  // ---- coefficient access ----

  [[nodiscard]] virtual double get_coeff(int row, int col) const = 0;

  /// Nonzeros of one row: @p cols / @p vals are overwritten with the
  /// column indices and values (any order).  One native call where the
  /// solver has one (CPLEX `CPXgetrows`, HiGHS `getRows`, OSI row-major
  /// matrix); the default walks `get_coeff` over every column, which is
  /// O(ncols) solver calls — plugins SHOULD override.
  virtual void get_row_coeffs(int row,
                              std::vector<int>& cols,
                              std::vector<double>& vals) const
  {
    cols.clear();
    vals.clear();
    const int ncols = get_num_cols();
    for (int c = 0; c < ncols; ++c) {
      if (const double v = get_coeff(row, c); v != 0.0) {
        cols.push_back(c);
        vals.push_back(v);
      }
    }
  }
  virtual void set_coeff(int row, int col, double value) = 0;
  [[nodiscard]] virtual bool supports_set_coeff() const noexcept = 0;

  // ---- variable types ----

  virtual void set_continuous(int index) = 0;
  virtual void set_integer(int index) = 0;
  [[nodiscard]] virtual bool is_continuous(int index) const = 0;
  [[nodiscard]] virtual bool is_integer(int index) const = 0;

  /// Relax every integer column to continuous in a single backend call.
  /// Hot path: invoked once per aperture clone in
  /// `LinearInterface::relax_integers()`, called immediately before the
  /// per-clone backward-pass resolve in
  /// `source/sddp_aperture.cpp` (above `clone.resolve(aperture_opts)`).
  ///
  /// Default fallback enumerates `get_numcols()` and calls
  /// `set_continuous(i)` only on columns where `is_integer(i)` is true,
  /// returning the number of columns flipped.  Plugins SHOULD override
  /// when the native API offers a real one-call path — those overrides
  /// drop both per-call dispatch overhead and any internal per-element
  /// MIP→LP bookkeeping the solver may do.
  ///
  /// @return Number of columns flipped to continuous, or -1 if the
  ///         backend cannot determine the count cheaply (caller logs
  ///         informationally; correctness does not depend on the value).
  virtual int relax_all_integers()
  {
    const int n = get_num_cols();
    int relaxed = 0;
    for (int i = 0; i < n; ++i) {
      if (is_integer(i)) {
        set_continuous(i);
        ++relaxed;
      }
    }
    return relaxed;
  }

  /// Re-mark the given columns as integer, undoing a prior
  /// `relax_all_integers()`.  The inverse operation: callers that relaxed
  /// every integer to solve an LP relaxation in place (MIP-start pipeline)
  /// use this to restore integrality before the real MIP solve.
  ///
  /// `integer_cols` is the snapshot of column indices that were integer
  /// BEFORE relaxation (relaxation hides integrality, so the snapshot must be
  /// taken first).  Default fallback re-calls `set_integer` per column.
  /// Plugins SHOULD override when the native API offers a one-call restore —
  /// CPLEX flips the problem type back to MILP/MIQP, which restores every
  /// column's saved ctype in a single call (the ~10⁵-column per-call loop is
  /// otherwise a real cost on PLEXOS-scale UC MIPs).
  ///
  /// @return Number of columns restored to integer.
  virtual int restore_integers(std::span<const int> integer_cols)
  {
    for (const int c : integer_cols) {
      set_integer(c);
    }
    return static_cast<int>(integer_cols.size());
  }

  /// Fix every discrete decision to its incumbent (MIP-optimal) value and
  /// re-solve as an LP to recover row duals / reduced costs, warm-started
  /// where the backend supports it.  Called right after a MIP `resolve()`
  /// on the live backend; the fixed LP is a throwaway whose only product
  /// is the committed-solution duals.
  ///
  /// "Discrete decision" covers BOTH integer/binary columns AND the
  /// support of every SOS set: SOS-member columns are CONTINUOUS and an
  /// SOS declaration is inert in a pure LP re-solve, so leaving the
  /// members free would let the fixed LP re-optimize them WITHOUT the
  /// adjacency constraint.  Concretely, for the SOS2 λ-form line-loss
  /// ladder under a negative bus-dual pair-sum, λ mass migrates to
  /// NON-ADJACENT breakpoints (SOS2-infeasible) and the loss column
  /// re-inflates to its envelope ceiling — silently replacing the
  /// SOS2-feasible MIP incumbent in the published solution.  Pinning the
  /// SOS members to the incumbent keeps the documented dual semantic:
  /// duals are conditional on the incumbent's discrete choices — SOS
  /// segment choices included.
  ///
  /// Output is the COMMITTED-solution duals (integers and SOS members
  /// pinned to the incumbent), identical to the portable default path —
  /// only wall-clock differs.
  ///
  /// Also the post-MIP POLISH: `LinearInterface::polish_mip` calls it
  /// after ANY MIP stop that holds an incumbent (`has_mip_incumbent`),
  /// not only after a proven-optimal one, so a MIP stopped by its time
  /// limit reports the best dispatch for its incumbent's integer
  /// decisions (the fixed-LP primal + objective) together with duals.
  ///
  /// Default (portable) path: gather integer columns via `is_integer`,
  /// read the current column solution (`col_solution`), pin each integer
  /// column to `std::round(value)` on both bounds, pin each SOS-member
  /// column to its (continuous) incumbent value, `relax_all_integers`,
  /// `apply_options(opts)`, then `resolve()`.  This default is already
  /// warm on Clp/OSI (its `resolve()` retains the basis) and correct
  /// everywhere.  CPLEX overrides with the single-call `CPXPROB_FIXEDMILP`
  /// fast path (fixes integers AND the SOS support AND installs the
  /// incumbent-node basis, then a warm dual-simplex re-solve — no
  /// barrier, no crossover).
  ///
  /// **Bail contract (`return -1`)**: the implementation must leave the
  /// live problem holding the MIP incumbent — original bounds and
  /// integrality restored, `col_solution()` returning the incumbent
  /// primal — because under `LowMemoryMode::off` the live backend is the
  /// single source of truth for every downstream read (invariant I6).
  /// Duals are UNAVAILABLE after a bail; the caller must not publish
  /// them.  The portable path below implements this by restoring the
  /// pinned bounds + integrality and re-installing the incumbent via
  /// `set_col_solution`; the CPLEX override flips the problem type back
  /// from `CPXPROB_FIXEDMILP` (which restores bounds, ctypes AND the
  /// retained incumbent natively).
  ///
  /// @param opts Solver options for the follow-up LP solve (the caller
  ///             typically enables `crossover` so a barrier backend
  ///             produces clean vertex duals).
  /// @param sos_member_cols Flattened member-column indices of every SOS
  ///             set previously declared via `add_sos2` (the caller —
  ///             `LinearInterface` — records them at `load_flat`; the
  ///             backend does not track SOS membership itself).  Empty
  ///             for the vast majority of MIPs.
  /// @return Number of pinned columns (integers + SOS members): `0` =
  ///         pure LP / nothing to do (caller's existing duals already
  ///         valid); `> 0` = fixed and re-solved (caller must refresh its
  ///         solution cache from the backend); `< 0` = no incumbent /
  ///         failed fixed-LP solve (state restored per the bail
  ///         contract: MIP primal preserved, duals unavailable).
  virtual int fix_mip_and_resolve_duals(const SolverOptions& opts,
                                        std::span<const int> sos_member_cols)
  {
    if (fixed_mip_live()) {
      // Already the frozen-plan LP of a previous pass (see the post-fix
      // contract on `unfix_mip`): nothing discrete is left to pin.
      return 0;
    }
    const int n = get_num_cols();
    // Read the current (MIP-optimal) primal BEFORE any bound mutation —
    // the first `set_col_lower/upper` may invalidate the solution view.
    // Copy it: the returned pointer typically aliases backend scratch
    // that the pin loop / re-solve below overwrites, and the bail path
    // needs the pristine incumbent to restore.
    const double* sol_ptr = col_solution();
    if (sol_ptr == nullptr) {
      return -1;  // no incumbent solution available
    }
    const std::vector<double> sol(sol_ptr, sol_ptr + n);
    return fix_at_values_and_resolve(sol, opts, sos_member_cols, nullptr);
  }

  /// `fix_mip_and_resolve_duals` with the discrete decisions taken from
  /// @p values (dense, one entry per column) instead of the backend's MIP
  /// incumbent: integer columns are pinned to `round(values[j])`, SOS
  /// members to `values[j]`.  Usable without a MIP solve (a verified MIP
  /// start whose MIP is skipped) and after one whose incumbent has the same
  /// integers.  When @p warm_basis is non-null and the backend installs it
  /// (`set_basis`, after integrality is relaxed), the LP is re-solved by
  /// dual simplex from it (`advanced_basis`, no forced barrier); otherwise
  /// with @p opts through `cold_fixed_lp_options`.  Same return / bail /
  /// post-fix contracts as `fix_mip_and_resolve_duals` (the bail re-installs @p
  /// values as the primal).  Portable on every backend (CPLEX included: no
  /// `CPXPROB_FIXEDMILP`, which needs an incumbent).
  virtual int fix_mip_at_and_resolve_duals(std::span<const double> values,
                                           const SolverOptions& opts,
                                           std::span<const int> sos_member_cols,
                                           const Basis* warm_basis)
  {
    if (fixed_mip_live()) {
      return 0;
    }
    if (std::cmp_not_equal(values.size(), get_num_cols())) {
      return -1;
    }
    return fix_at_values_and_resolve(values, opts, sos_member_cols, warm_basis);
  }

  /// Undo a successful `fix_mip_and_resolve_duals`: give every pinned
  /// column (integers + SOS members) back its pre-fix bounds and restore
  /// integrality (and SOS sets), so the next `resolve()` re-optimizes the
  /// full MIP.  Returns the number of columns released; `0` when no fixed
  /// pass is active (pure LP, never fixed, already released, or the pass
  /// bailed — a bail restores the MIP itself).
  ///
  /// **Post-fix contract (every backend identical)**: after a successful
  /// fix pass the live problem is the FROZEN-PLAN LP — integrality
  /// relaxed, every integer column pinned to its rounded incumbent value
  /// and every SOS member to its incumbent value.  Row / column / bound /
  /// objective edits and `resolve()` then act on that LP: the discrete
  /// plan stays fixed and only the continuous part is re-optimized.  A
  /// second fix pass is a no-op (`0`).  Re-optimizing the discrete
  /// decisions happens only when the caller asks for it with this call.
  /// Edits made in between are kept, except bound edits on the pinned
  /// columns themselves, which the release overwrites with the pre-fix
  /// bounds.
  virtual int unfix_mip()
  {
    if (!fixed_mip_live()) {
      return 0;
    }
    auto rec = std::move(*m_fixed_mip_);
    m_fixed_mip_.reset();
    for (std::size_t k = 0; k < rec.pinned_cols.size(); ++k) {
      set_col_lower(rec.pinned_cols[k], rec.lb0[k]);
      set_col_upper(rec.pinned_cols[k], rec.ub0[k]);
    }
    restore_integers(rec.integer_cols);
    return static_cast<int>(rec.pinned_cols.size());
  }

  /// True while a successful fix pass is active (the frozen-plan LP).
  [[nodiscard]] virtual bool mip_fixed() { return fixed_mip_live(); }

  // ---- SOS (special-ordered set) constraints ----

  /// True iff this backend enforces SOS2 natively (overrides
  /// `add_sos2`).  Queried at LP-build time (via
  /// `SolverRegistry::supports_sos2`) to decide whether the
  /// `sos2_fallback = "binary"` encoding is needed.  Default `false`.
  [[nodiscard]] virtual bool supports_sos2() const noexcept { return false; }

  /// Declare a Type-2 Special-Ordered-Set (SOS2) over the given column
  /// indices.  SOS2 enforces that at most TWO of the listed columns
  /// can be non-zero in any feasible MIP solution, and that the two
  /// non-zero columns must be adjacent in the listed order.  This is
  /// the canonical MIP encoding of piecewise-linear functions over a
  /// convex partition (Beale & Tomlin 1970; Vielma 2015 §3).
  ///
  /// In gtopt this is consumed by the ``tangent_signed_flow``
  /// L-secant upper bound (issue #504): with ``L > 1`` segment
  /// columns ``v_l`` and ``Σ v_l ≥ |f|``, the SOS2 enforces
  /// fill-order (v_1 saturates before v_2 starts) so the piecewise
  /// chord becomes tight at every breakpoint.
  ///
  /// Index ordering in ``columns`` MUST match the geometric order of
  /// the underlying breakpoints.  Weights default to ``1, 2, 3, …, N``
  /// in the backend implementation — gtopt does NOT expose custom
  /// SOS2 weights since the segment widths are already encoded in
  /// the column upper bounds.
  ///
  /// Backend support matrix (keep in sync with ``supports_sos2()`` and
  /// the table in docs/solvers.md):
  ///   * CPLEX    — overrides with ``CPXaddsos`` (sostype 2)
  ///   * Gurobi   — overrides with ``GRBaddsos`` (GRB_SOS_TYPE2)
  ///   * SCIP     — overrides with ``SCIPcreateConsBasicSOS2``
  ///   * HiGHS    — NO native SOS constraints (no ``Highs_addSos`` in
  ///                any HiGHS release); default throw fires
  ///   * CBC/OSI  — no SOS2 entry point on the OSI bridge gtopt
  ///                uses; default throw fires
  ///   * MindOpt  — deliberately NOT overridden (2.3.0 mis-handles
  ///                SOS2, see mindopt_solver_backend.hpp); default
  ///                throw fires
  ///
  /// Backends without native SOS2 can still run the SOS2 λ-form loss
  /// model through ``model_options.sos2_fallback = "binary"``: the LP
  /// build then emits the equivalent binary segment-selector encoding
  /// (no ``add_sos2`` call at all).
  ///
  /// Default implementation throws ``std::runtime_error`` so a
  /// misconfigured LP (``loss_use_sos2 = true`` against an
  /// unsupporting plugin, ``sos2_fallback = "error"``) surfaces at
  /// LP-load time rather than silently dropping the SOS2 declaration.
  /// Backends that DO support SOS2 override this method AND
  /// ``supports_sos2()``.
  ///
  /// @param columns Column indices, ordered to match the geometric
  ///                breakpoint sequence (`v_1, v_2, …, v_L`).
  ///                Must be non-empty; size < 2 is a no-op
  ///                (SOS2 over a single column is vacuous).
  virtual void add_sos2(std::span<const int> columns)
  {
    if (columns.size() < 2) {
      return;
    }
    throw std::runtime_error(
        std::format("SolverBackend '{}': no native SOS2 support; "
                    "cannot enforce an SOS2 set over {} columns "
                    "(loss_use_sos2).  Native SOS2: cplex, "
                    "gurobi, scip.  Either switch solver via --solver, "
                    "set model_options.sos2_fallback = \"binary\" "
                    "(binary segment-selector encoding), or disable "
                    "loss_use_sos2 on the affected line(s).",
                    solver_name(),
                    columns.size()));
  }

  // ---- solution access (raw pointers, caller wraps in std::span) ----

  [[nodiscard]] virtual const double* col_lower() const = 0;
  [[nodiscard]] virtual const double* col_upper() const = 0;
  [[nodiscard]] virtual const double* obj_coefficients() const = 0;
  [[nodiscard]] virtual const double* row_lower() const = 0;
  [[nodiscard]] virtual const double* row_upper() const = 0;
  [[nodiscard]] virtual const double* col_solution() const = 0;
  [[nodiscard]] virtual const double* reduced_cost() const = 0;
  [[nodiscard]] virtual const double* row_price() const = 0;
  [[nodiscard]] virtual double obj_value() const = 0;

  /// Free the scratch storage behind the pointer-getters above.
  ///
  /// Backends whose C API writes into a caller-owned buffer (CPLEX,
  /// Gurobi, MindOpt) keep one `numcols` / `numrows` vector per getter so
  /// the returned pointer outlives the call.  Those vectors are refilled on
  /// every call and carry no state, but they stayed allocated for the
  /// backend's lifetime: on the CEN 2y SDDP case (936 live cells under
  /// `low_memory = off`) they held ~0.8 GiB.  `LinearInterface` calls this
  /// once a pass has finished reading a cell; every pointer previously
  /// returned by a getter is invalidated.  Default: no-op (OSI and HiGHS
  /// return pointers into solver-owned memory and keep no scratch).
  virtual void release_scratch() const noexcept {}

  /// Bytes currently held by the getter scratch buffers (diagnostics and
  /// tests).  Default 0 for backends without scratch.
  [[nodiscard]] virtual std::size_t scratch_bytes() const noexcept { return 0; }

  // ---- solution access (span-out: write into caller-owned buffer) ----
  //
  // Span-out variants used by `LinearInterface::populate_solution_cache_`
  // `post_solve` in compress mode so the LI's `m_cached_*` is the
  // sole destination — no plugin scratch buffer is touched.
  // The off-mode read path keeps using the pointer-getters above.
  //
  // Naming mirrors the LI side:
  //   fill_col_sol  → m_cached_col_sol_   (primal solution)
  //   fill_col_cost → m_cached_col_cost_  (reduced cost / col dual)
  //   fill_row_dual → m_cached_row_dual_  (row price / row dual)
  //
  // Contract:
  //   * Caller sizes `out` to exactly `get_num_cols()` (resp.
  //     `get_num_rows()` for `fill_row_dual`); the plugin writes
  //     `out.size()` elements without bounds-checking.
  //   * Empty span → no-op (plugin must tolerate `out.size() == 0`).
  //   * No caching: every call re-queries the solver.  The plugin
  //     does not retain the buffer beyond the call.
  //
  // Default implementation (in this header) memcpy's from the
  // matching pointer-getter, so OSI and HiGHS — whose pointer-
  // getters return into solver-internal memory directly — need no
  // override.  CPLEX / MindOpt / Gurobi override to call the
  // C-API write-into-buffer entry points (CPXgetx/CPXgetdj/CPXgetpi,
  // MDOgetdblattrarray, GRBgetdblattrarray) directly with `out.data()`.
  virtual void fill_col_sol(std::span<double> out) const
  {
    if (const auto* p = col_solution(); p != nullptr) {
      std::copy_n(p, out.size(), out.data());
    }
  }
  virtual void fill_col_cost(std::span<double> out) const
  {
    if (const auto* p = reduced_cost(); p != nullptr) {
      std::copy_n(p, out.size(), out.data());
    }
  }
  virtual void fill_row_dual(std::span<double> out) const
  {
    if (const auto* p = row_price(); p != nullptr) {
      std::copy_n(p, out.size(), out.data());
    }
  }
  // Span-out variants for column-bound vectors.  Mirrors fill_col_sol /
  // fill_col_cost / fill_row_dual but for the construction-time bounds
  // that `LinearInterface::populate_solution_cache_post_solve` snapshots
  // into `m_cache_.col_low()` / `m_cache_.col_upp()` post-solve under
  // compress mode.  Without these, the LI's
  // `get_col_low_raw` / `get_col_upp_raw` always called
  // `backend().col_lower() / col_upper()` directly — forcing every
  // CPLEX/MindOpt/Gurobi backend to allocate a `numcols`-sized
  // `m_collb_` / `m_colub_` scratch on every read.  Default impl
  // memcpy's from the matching pointer-getter (OSI/HiGHS); CPLEX
  // overrides with `CPXgetlb` / `CPXgetub` directly into the caller's
  // buffer for the same memory invariant the solution fillers already
  // satisfy.
  virtual void fill_col_lower(std::span<double> out) const
  {
    if (const auto* p = col_lower(); p != nullptr) {
      std::copy_n(p, out.size(), out.data());
    }
  }
  virtual void fill_col_upper(std::span<double> out) const
  {
    if (const auto* p = col_upper(); p != nullptr) {
      std::copy_n(p, out.size(), out.data());
    }
  }

  // ---- solution hints (warm start) ----

  virtual void set_col_solution(const double* sol) = 0;
  virtual void set_row_price(const double* price) = 0;

  /// Inject a starting integer (MIP-start / warm incumbent) solution.
  ///
  /// Unlike `set_col_solution` (an LP-basis/primal warm start that branch-and-
  /// cut discards), this installs a *named MIP start* the solver seeds B&C
  /// with — the mechanism that lets a good external commitment bypass a
  /// solver's costly node-0 heuristic incumbent.
  ///
  /// `col_values` is a DENSE vector in RAW LP column space (length ==
  /// `get_num_cols()`), the inverse of `col_solution()` — callers building it
  /// from a LinearInterface MUST use the raw (un-descaled) solution accessor.
  /// `effort` selects how hard the backend validates / completes / repairs the
  /// start (see `MipStartEffort`).
  ///
  /// Backend support:
  ///   * CPLEX   — `CPXaddmipstarts` with the matching `CPX_MIPSTART_*` level.
  ///   * Gurobi / MindOpt / HiGHS — their native dense `Start` / `col_value`
  ///     attribute (effort is best-effort or ignored).
  ///   * OSI/CBC, cuOpt — not wired; default below.
  ///
  /// Default implementation is a benign no-op returning `false` (LP-only or
  /// unsupporting backends): a missing MIP start is a skipped optimisation,
  /// not an error (contrast `add_sos2`, which is load-time-fatal).
  ///
  /// @param col_values Dense raw-space column values (size == num cols).
  /// @param effort     Backend validation/completion effort for the start.
  /// @return `true` if the backend accepted/installed the start, else `false`.
  virtual bool set_mip_start(std::span<const double> /*col_values*/,
                             MipStartEffort /*effort*/)
  {
    return false;
  }

  // ---- simplex basis (advanced warm start) ----

  /// Capture the current simplex basis (column + row statuses).
  ///
  /// Returns `std::nullopt` when no basis is available — the LP was not
  /// solved by simplex/crossover (a bare interior point has no basis), or
  /// the backend is basis-less (cuOpt PDLP).  On success the result has
  /// `col_status.size() == get_num_cols()` and
  /// `row_status.size() == get_num_rows()`.
  ///
  /// Default: unsupported (`nullopt`).  A basis is an `(n+m)` status vector
  /// — no matrix data, no solution values.
  [[nodiscard]] virtual std::optional<Basis> get_basis() const
  {
    return std::nullopt;
  }

  /// Install a simplex basis as an advanced start for the next solve.
  ///
  /// PRECONDITION: `basis` is sized to the CURRENT problem
  /// (`col_status.size() == get_num_cols()`,
  /// `row_status.size() == get_num_rows()`).  `LinearInterface::set_basis`
  /// reconciles a basis captured from a related LP (cuts appended rows)
  /// to these dimensions via `reconcile_basis` before calling here, so the
  /// backend only maps statuses to native and installs them; a size
  /// mismatch is rejected (returns `false`) rather than guessed.
  ///
  /// Pairs with `SolverOptions::advanced_basis` (→ CPLEX `ADVIND=1`) and
  /// `LPAlgo::dual` so dual simplex resumes from the seed.
  ///
  /// Default: unsupported (`false`) — a benign skip, like `set_mip_start`.
  virtual bool set_basis(const Basis& /*basis*/) { return false; }

  /// Discard any basis / solver state resident from earlier solves so the
  /// next solve starts cold.  Needed after an abandoned solve: a backend
  /// that warm-starts implicitly from its resident basis (HiGHS reuses it
  /// and skips presolve) would otherwise restart from the same, possibly
  /// corrupted, basis; also the cold branch of the fixed-integer LP
  /// (`fix_at_values_and_resolve`).  A later `set_basis` installs a basis
  /// that is used again.  CPLEX: no call drops its resident start, and its
  /// default `ADVIND = 1` reuses it on every solve (after a barrier without
  /// crossover: a crossover from that point, unpresolved), so the next solve
  /// runs with `ADVIND = 0`.  Default: no-op (backends that warm-start only
  /// on request have nothing to drop).
  virtual void clear_basis() {}

  // ---- infeasibility diagnosis ----

  /// Diagnose why the current problem is infeasible, returning a human-readable
  /// list of the conflicting constraints (a minimal infeasible subsystem).
  /// Used by the MIP-start relaxation pre-pass when the LP relaxation comes
  /// back infeasible and the user requested `feasopt` diagnosis.
  ///
  /// Backends: CPLEX overrides via the conflict refiner (`CPXrefineconflict` +
  /// `CPXgetconflict`).  Others return `std::nullopt` (diagnosis unsupported);
  /// the caller then reports only that the relaxation is infeasible.
  ///
  /// @param max_items Cap on the number of constraint labels returned.
  /// @return Conflicting constraint labels, or `std::nullopt` if unsupported.
  virtual std::optional<std::vector<std::string>> diagnose_infeasibility(
      int /*max_items*/)
  {
    return std::nullopt;
  }

  // ---- solve ----

  virtual void initial_solve() = 0;
  virtual void resolve() = 0;

  /// Report the most recent solve's effort (wall seconds + deterministic
  /// ticks).  Default `{0,0}` means "not provided" — the LinearInterface
  /// solve layer then substitutes its own measured wall time (and
  /// `ticks = seconds`).  Backends with native instrumentation override:
  /// CPLEX uses `CPXgettime` + `CPXgetdettime`; backends without ticks set
  /// `ticks == seconds`; backends without native time measure it themselves.
  [[nodiscard]] virtual SolveEffort last_solve_effort() const { return {}; }

  // ---- robust-solve mode ----

  /// Switch the solver into a high-effort, numerically-conservative
  /// mode for the next solve.  Each backend internally:
  ///
  /// * Saves whichever native parameters it modifies.
  /// * Loosens the optimality / feasibility / barrier tolerances
  ///   (typical: × 10).
  /// * Enables solver-specific robustness knobs (CPLEX:
  ///   NUMERICALEMPHASIS=1, PERIND=1, REPEATPRESOLVE=3; HiGHS: enable
  ///   the high-accuracy IPM + scaling; CBC/CLP: tightened pivot
  ///   tolerances).
  ///
  /// May be called repeatedly — implementations should treat
  /// successive engages as additional "× 10" loosenings (or no-op,
  /// at the implementer's discretion) so the fallback chain can
  /// escalate.  Always paired with disengage_robust_solve() via the
  /// RobustSolveGuard RAII helper.
  virtual void engage_robust_solve() = 0;

  /// Restore parameters captured by engage_robust_solve.  No-op when
  /// engage was never called.  Safe to call from a destructor.
  virtual void disengage_robust_solve() noexcept = 0;

  // ---- status ----

  [[nodiscard]] virtual bool is_proven_optimal() const = 0;
  [[nodiscard]] virtual bool is_abandoned() const = 0;
  [[nodiscard]] virtual bool is_proven_primal_infeasible() const = 0;
  [[nodiscard]] virtual bool is_proven_dual_infeasible() const = 0;

  /// Solver-native termination status of the last solve, code and name
  /// (CPLEX `CPXgetstat` / `CPXgetstatstring`, HiGHS model status), for
  /// logs: e.g. {5, "optimal with unscaled infeasibilities"}.  Default
  /// {-1, "n/a"} for backends that do not report one.
  [[nodiscard]] virtual std::pair<int, std::string> raw_status() const
  {
    return {-1, "n/a"};
  }

  /// Measured quality of the point the last LP solve returned (residuals,
  /// complementarity, magnitudes): lets a caller judge a barrier solve
  /// WITHOUT crossover that ended neither optimal nor proven infeasible
  /// (CPLEX `CPX_STAT_NUM_BEST`, `CPX_STAT_OPTIMAL_INFEAS`, ...) by what it
  /// returned instead of by the status alone.  nullopt when the backend
  /// does not report it or no point is available.
  [[nodiscard]] virtual std::optional<SolutionQuality> solution_quality() const
  {
    return std::nullopt;
  }

  /// True when the last solve was a MIP that stopped holding an
  /// integer-feasible incumbent that `col_solution()` returns — whatever
  /// the termination status: optimal, or stopped early by a time / node /
  /// memory / solution limit or an abort with an incumbent in hand
  /// (CPLEX `CPXMIP_TIME_LIM_FEAS`, HiGHS `primal_solution_status ==
  /// feasible`, Gurobi / MindOpt `SolCount > 0`, SCIP best solution,
  /// CBC best solution, cuOpt `FEASIBLE_FOUND`).
  ///
  /// Gates the post-MIP polish (`LinearInterface::polish_mip`): when a
  /// MIP is NOT proven optimal its incumbent's continuous part can be far
  /// from the best dispatch for the incumbent's integer decisions, so
  /// gtopt fixes the integers and re-solves the LP.  Without an
  /// incumbent there is nothing to fix.
  ///
  /// Default `false`: a backend that cannot tell keeps the legacy
  /// behaviour (no polish after a non-optimal stop).  Pure-LP backends
  /// never override it.
  [[nodiscard]] virtual bool has_mip_incumbent() const { return false; }

  /// Lower bound of the optimum the last solve gave, in the units of
  /// `obj_value()` (raw LP units, objective constant included): the best
  /// bound of a MIP, or the dual objective of an LP solved to optimality.
  /// Never the primal objective of a point that is not a vertex.  Proven,
  /// unless `SolverBound::approximate`.
  ///
  /// Empty whenever the solver proved nothing: not solved, infeasible or
  /// unbounded, a failed solve, an LP stopped early, a solution accepted
  /// at a relaxed tolerance (`accepted_relaxed_tolerance`; cuOpt gives an
  /// approximate bound from its duals instead), a MIP stopped before its
  /// first bound.  A MIP stopped later keeps its bound.
  ///
  /// It describes the problem of the LAST solve: after
  /// `fix_mip_and_resolve_duals` that is the fixed-integer LP, whose bound
  /// is not one of the MIP.  Read it before such a pass and before the
  /// model is edited (`LinearInterface` does).
  ///
  /// Default: empty (a backend that reports no bound).
  [[nodiscard]] virtual std::optional<SolverBound> best_bound() const
  {
    return std::nullopt;
  }

  /// Whether `is_proven_optimal()` accepted a solution that misses the
  /// requested tolerances (CPLEX `CPX_STAT_OPTIMAL_INFEAS` under
  /// `accept_optimal_infeas`, CLP "scaled optimal, unscaled infeasible").
  /// Empty when the backend cannot tell (the default; cuOpt only says it
  /// for LPs, and only the gtopt fork from 26.10.1-plx.2 on).
  [[nodiscard]] virtual std::optional<bool> accepted_relaxed_tolerance() const
  {
    return std::nullopt;
  }

  // ---- solver options ----
  // Replaces all #ifdef COIN_USE_* / OSI_EXTENDED blocks.
  // Each backend translates SolverOptions to its native API.

  virtual void apply_options(const SolverOptions& opts) = 0;

  /** @brief Counters of `apply_options` calls on this backend.
   *
   *  `applies` = bundles actually written to the solver, `skips` =
   *  identical bundles not re-applied, `resets` = full parameter resets
   *  (CPLEX `CPXsetdefaults` + `.prm` re-apply), `apply_seconds` = wall
   *  time spent writing parameters.  Lets tests and diagnostics check that
   *  a chain of warm re-solves switches the parameter profile once, not
   *  once per solve.  Backends without the bookkeeping return zeros.
   */
  struct ParamStats
  {
    std::uint64_t applies {0};
    std::uint64_t skips {0};
    std::uint64_t resets {0};
    double apply_seconds {0.0};
  };

  [[nodiscard]] virtual ParamStats param_stats() const noexcept { return {}; }

  /** @brief Return backend-optimal default options (benchmarked).
   *
   *  Called by LinearInterface before merging user-supplied options.
   *  Each backend returns its empirically best configuration; the caller
   *  overlays user-provided options on top so explicit settings always win.
   */
  [[nodiscard]] virtual SolverOptions optimal_options() const = 0;

  /** @brief Whether this backend should skip its own matrix scaling on an
   *  LP that gtopt already equilibrated.
   *
   *  Consulted by `LinearInterface` to resolve the default
   *  `SolverScaling::auto_equilibrated` (solver_scaling_policy.hpp), only
   *  for monolithic LPs with no cut rows that gtopt equilibrated.
   *  @p opts are the effective options of the solve (backend defaults +
   *  the caller's, before `apply_options`).  True only where a gain was
   *  measured: HiGHS dual / primal simplex, cuOpt PDLP.  Default false:
   *  the backend keeps its own scaling (CPLEX, Gurobi, MindOpt, OSI, SCIP).
   *  ABI 25. */
  [[nodiscard]] virtual bool skip_scaling_when_equilibrated(
      const SolverOptions& /*opts*/) const
  {
    return false;
  }

  /** @brief Query the currently configured LP algorithm. */
  [[nodiscard]] virtual LPAlgo get_algorithm() const = 0;

  /** @brief The algorithm this backend actually runs for @p algo.
   *
   *  Identity unless the backend substitutes one method for another
   *  (cuOpt has no primal simplex and runs `default` as dual simplex:
   *  `default` / `dual` / `primal` all map to `dual`).  The LP fallback
   *  cycle uses it to skip a step that would re-run the method that
   *  just failed (`next_distinct_fallback_algo`).  ABI 25.
   */
  [[nodiscard]] virtual LPAlgo native_lp_algo(LPAlgo algo) const noexcept
  {
    return algo;
  }

  /** @brief Query the currently configured thread count (0 = solver default).
   */
  [[nodiscard]] virtual int get_threads() const = 0;

  /** @brief Query whether presolve is currently enabled. */
  [[nodiscard]] virtual bool get_presolve() const = 0;

  /** @brief Query the current solver log verbosity level (0 = off). */
  [[nodiscard]] virtual int get_log_level() const = 0;

  /// Typed value of a backend-native parameter (`get_native_option`).
  using NativeOptionValue =
      std::variant<bool, std::int64_t, double, std::string>;

  /** @brief Live value of a backend-native parameter.
   *
   *  @p name is the backend's own parameter name (CPLEX `CPXPARAM_Threads`
   *  or `CPX_PARAM_THREADS`, HiGHS `threads`, Gurobi `Threads`, MindOpt
   *  `NumThreads`, CBC/CLP and SCIP their own names).  Reads the solver's
   *  own state, not gtopt's cache, so tests and diagnostics can check that
   *  an option really reached the solver and survived a model reload or a
   *  clone.  The alternative held matches the native type: bool, integer
   *  (int and long parameters), double or string.  nullopt when the
   *  backend does not implement the query (default) or has no such
   *  parameter.  ABI 22. */
  [[nodiscard]] virtual std::optional<NativeOptionValue> get_native_option(
      std::string_view /*name*/) const
  {
    return std::nullopt;
  }

  /** @brief Current value of a native integer solver parameter.
   *
   *  Thin wrapper over `get_native_option`: the value when the parameter
   *  is an integer that fits an `int`, else nullopt (unknown name, other
   *  type, no query).  For tests and diagnostics: it reads what the last
   *  `apply_options` (+ param files) left on the solver.
   */
  [[nodiscard]] std::optional<int> native_int_param(std::string_view name) const
  {
    const auto value = get_native_option(name);
    if (!value.has_value()) {
      return std::nullopt;
    }
    if (const auto* i = std::get_if<std::int64_t>(&*value);
        i != nullptr && std::in_range<int>(*i))
    {
      return static_cast<int>(*i);
    }
    return std::nullopt;
  }

  /** @brief Absolute MIP gap the native solver currently holds, in the
   *  solver's RAW (scale_objective-divided) objective units.
   *
   *  Read back from the native parameter where the backend can (CPLEX
   *  `EPAGAP`, HiGHS `mip_abs_gap`, Gurobi `MIPGapAbs`, MindOpt
   *  `MIP/GapAbs`, CBC `allowableGap`), else the value the next solve
   *  will apply.  `nullopt` = the backend has no absolute MIP gap
   *  (e.g. CLP).  Introspection for tests and diagnostics.
   */
  [[nodiscard]] virtual std::optional<double> get_mip_gap_abs() const
  {
    return std::nullopt;
  }

  // ---- diagnostics ----

  /** @brief Condition number of the current basis.
   *
   *  Returns `std::nullopt` when the backend cannot compute it
   *  (e.g. no basis after a barrier solve without crossover, the
   *  underlying query failed, or the backend does not expose a
   *  basis-conditioning query at all).  Callers MUST NOT interpret
   *  a missing value as `1.0` — doing so silently poisons any
   *  `std::max`-based aggregation across a (scene, phase) grid.
   */
  [[nodiscard]] virtual std::optional<double> get_kappa() const = 0;

  // ---- logging ----

  virtual void open_log(FILE* file, int level) = 0;
  virtual void close_log() = 0;

  /** @brief Redirect solver log output to a file by name.
   *
   * Backends override this to use their native file-based logging API
   * (e.g. CPXsetlogfilename for CPLEX, log_file option for HiGHS).
   * The default implementation is a no-op — backends that only support
   * FILE*-based logging via open_log/close_log need not override.
   *
   * The first argument is the full path to the log file (without .log
   * extension); the second is the verbosity level (0 = off, >0 = enabled).
   */
  virtual void set_log_filename(const std::string& /*filename*/, int /*level*/)
  {
  }

  /** @brief Stop file-based logging started by set_log_filename.
   *
   * Backends override to close/detach their native log file.
   * Default is a no-op.
   */
  virtual void clear_log_filename() {}

  // ---- names & LP file output ----

  virtual void push_names(const std::vector<std::string>& col_names,
                          const std::vector<std::string>& row_names) = 0;
  /** @brief Write the model to `<filename>.lp` or `<filename>.mps`.
   *
   * `filename` is the path stem (without extension); the backend appends
   * the extension of `format` (lp_file_extension()).  The row/column names
   * pushed through push_names() and the integrality of the columns are
   * kept.
   *
   * Every backend handles both formats explicitly: when its native library
   * cannot write `format` it returns `false` without touching the
   * filesystem.  `false` is also returned when the native writer reports
   * an error.  The caller (LinearInterface::write_lp) checks the file,
   * and decides whether to report an error or fall back to the other
   * format.
   *
   * @return true when the file was written.
   */
  [[nodiscard]] virtual bool write_lp(const char* filename,
                                      LpFileFormat format) = 0;

  // ---- deep copy ----

  [[nodiscard]] virtual std::unique_ptr<SolverBackend> clone() const = 0;

protected:
  /// The portable fix-and-resolve pass shared by `fix_mip_and_resolve_duals`
  /// and `fix_mip_at_and_resolve_duals`: pin to @p sol, relax integrality,
  /// optionally install @p warm_basis, re-solve (see their contracts).
  int fix_at_values_and_resolve(std::span<const double> sol,
                                const SolverOptions& opts,
                                std::span<const int> sos_member_cols,
                                const Basis* warm_basis)
  {
    const int n = get_num_cols();

    // Snapshot the original bounds of every column BEFORE any pin — the
    // bail path restores exactly these.  (`col_lower()`/`col_upper()`
    // may alias live backend storage, so the copy must precede the
    // first mutation.)
    const double* lb_ptr = col_lower();
    const double* ub_ptr = col_upper();
    const std::vector<double> lb0(lb_ptr, lb_ptr + n);
    const std::vector<double> ub0(ub_ptr, ub_ptr + n);

    std::vector<int> pinned_cols;  // bound-restore list (integers + SOS)
    std::vector<int> integer_cols;  // integrality-restore list

    for (int i = 0; i < n; ++i) {
      if (is_integer(i)) {
        // Round to the nearest integer: an integer column may report a
        // value a hair off the lattice (e.g. 0.9999997) under tolerance.
        const double pinned = std::round(sol[static_cast<std::size_t>(i)]);
        set_col_lower(i, pinned);
        set_col_upper(i, pinned);
        pinned_cols.push_back(i);
        integer_cols.push_back(i);
      }
    }

    // Pin the SOS-member columns to the incumbent (see the contract
    // above).  Continuous values — no rounding.  A column that is both
    // integer and SOS member is already pinned by the loop above.
    for (const int c : sos_member_cols) {
      if (c < 0 || c >= n || is_integer(c)) {
        continue;
      }
      set_col_lower(c, sol[static_cast<std::size_t>(c)]);
      set_col_upper(c, sol[static_cast<std::size_t>(c)]);
      pinned_cols.push_back(c);
    }

    if (pinned_cols.empty()) {
      return 0;  // pure LP — caller's duals are already valid
    }

    relax_all_integers();
    // Warm start: install the basis on the (now continuous) fixed LP and
    // re-solve it by dual simplex from there.  A basis the backend
    // rejects (no basis I/O, size mismatch) leaves the cold options.
    if (warm_basis != nullptr && !warm_basis->empty() && set_basis(*warm_basis))
    {
      SolverOptions warm = opts;
      warm.algorithm = LPAlgo::dual;
      warm.advanced_basis = true;
      warm.force_barrier_crossover = false;
      apply_options(warm);
    } else {
      // A COLD solve on every backend: drop the start resident from the
      // previous solve (the verify LP's barrier point, a MIP's basis).
      // CPLEX's default ADVIND = 1 otherwise crosses over from that point on
      // the unpresolved model (CEN weekly UC: 402-410 s instead of ~100 s);
      // HiGHS skips presolve whenever a basis is resident.
      clear_basis();
      apply_options(cold_fixed_lp_options(opts, solver_name(), get_num_rows()));
    }
    resolve();

    // TEST-ONLY: `GTOPT_TEST_FORCE_SOS_BAIL=1` forces the bail branch
    // below (as if the fixed-LP solve had failed) so tests can exercise
    // the full production bail contract end-to-end.  See
    // `test_force_fix_duals_bail()`.
    if (test_force_fix_duals_bail() || !is_proven_optimal()) {
      // The fixed LP did not solve — its primal/duals are garbage, and
      // the live problem currently holds them.  Honour the bail
      // contract: un-pin the mutated bounds, restore integrality, and
      // re-install the incumbent primal so downstream live-backend
      // reads see the MIP result.  Duals stay unavailable — correct:
      // there is no LP dual solution conditional on the incumbent.
      for (const int c : pinned_cols) {
        set_col_lower(c, lb0[static_cast<std::size_t>(c)]);
        set_col_upper(c, ub0[static_cast<std::size_t>(c)]);
      }
      restore_integers(integer_cols);
      set_col_solution(sol.data());
      return -1;
    }

    record_fixed_mip(pinned_cols, lb0, ub0, std::move(integer_cols));
    return static_cast<int>(pinned_cols.size());
  }

  /// What `unfix_mip` needs to release a fixed pass: the pinned columns
  /// with their pre-fix bounds, and the columns to re-mark integer.
  struct FixedMipRecord
  {
    std::vector<int> pinned_cols;
    std::vector<double> lb0;  ///< pre-fix lower bound, per pinned col
    std::vector<double> ub0;  ///< pre-fix upper bound, per pinned col
    std::vector<int> integer_cols;
  };

  /// Record an active fix pass.  @p lb0 / @p ub0 are indexed by column
  /// (full-width snapshots) and are subset to @p pinned_cols here.
  void record_fixed_mip(std::span<const int> pinned_cols,
                        std::span<const double> lb0,
                        std::span<const double> ub0,
                        std::vector<int> integer_cols)
  {
    FixedMipRecord rec {
        .pinned_cols = {pinned_cols.begin(), pinned_cols.end()},
        .lb0 = {},
        .ub0 = {},
        .integer_cols = std::move(integer_cols),
    };
    rec.lb0.reserve(pinned_cols.size());
    rec.ub0.reserve(pinned_cols.size());
    for (const int c : pinned_cols) {
      rec.lb0.push_back(lb0[static_cast<std::size_t>(c)]);
      rec.ub0.push_back(ub0[static_cast<std::size_t>(c)]);
    }
    m_fixed_mip_ = std::move(rec);
  }

  /// True when the record still describes the live problem: every pinned
  /// column still has equal bounds and no recorded integer column is
  /// integer again.  A reload (`load_problem`, low-memory reconstruct) or
  /// an external `restore_integers` invalidates it; the stale record is
  /// dropped here so a fresh MIP is never mistaken for a fixed one.
  [[nodiscard]] bool fixed_mip_live()
  {
    if (!m_fixed_mip_.has_value()) {
      return false;
    }
    const auto& rec = *m_fixed_mip_;
    bool live = pinned_cols_still_fixed(rec.pinned_cols);
    if (live) {
      live = std::ranges::none_of(rec.integer_cols,
                                  [this](int c) { return is_integer(c); });
    }
    if (!live) {
      m_fixed_mip_.reset();
    }
    return live;
  }

  /// True when every column of @p pinned_cols is in range and still has
  /// equal bounds.  Bounds are read only when there is something to
  /// check; a backend that cannot report them (null getter, allowed by
  /// the pointer-getter contract) cannot prove the pin, so the record is
  /// treated as stale rather than dereferenced.
  [[nodiscard]] bool pinned_cols_still_fixed(
      std::span<const int> pinned_cols) const
  {
    if (pinned_cols.empty()) {
      return true;
    }
    const double* lb = col_lower();
    const double* ub = col_upper();
    if (lb == nullptr || ub == nullptr) {
      return false;
    }
    const int n = get_num_cols();
    return std::ranges::all_of(pinned_cols,
                               [lb, ub, n](int c)
                               {
                                 return c >= 0 && c < n
                                     && lb[static_cast<std::size_t>(c)]
                                     == ub[static_cast<std::size_t>(c)];
                               });
  }

  /// Drop the record (a fresh `load_problem`, or a backend that released
  /// the pass natively).
  void clear_fixed_mip() noexcept { m_fixed_mip_.reset(); }

  std::optional<FixedMipRecord> m_fixed_mip_ {};
};

/// RAII helper that engages the solver's robust-solve mode for the
/// lifetime of the guard.  Construction calls SolverBackend::
/// engage_robust_solve(); destruction calls disengage_robust_solve().
/// Non-copyable, non-movable so the engage/disengage pair always
/// matches the surrounding scope.
class RobustSolveGuard
{
public:
  explicit RobustSolveGuard(SolverBackend& backend)
      : m_backend_(&backend)
  {
    m_backend_->engage_robust_solve();
  }

  ~RobustSolveGuard() { m_backend_->disengage_robust_solve(); }

  RobustSolveGuard(const RobustSolveGuard&) = delete;
  RobustSolveGuard& operator=(const RobustSolveGuard&) = delete;
  RobustSolveGuard(RobustSolveGuard&&) = delete;
  RobustSolveGuard& operator=(RobustSolveGuard&&) = delete;

  /// Layer another × 10 tolerance loosening on top of the current
  /// robust-mode state.  Equivalent to calling
  /// SolverBackend::engage_robust_solve() once more — the saved state
  /// captured by the first engage is preserved so disengage still
  /// restores baseline parameters when the guard expires.
  void escalate() { m_backend_->engage_robust_solve(); }

private:
  SolverBackend* m_backend_;
};

/// Plugin entry-point function type: creates a SolverBackend by solver name.
using solver_backend_factory_fn = SolverBackend* (*)(const char* solver_name);

/// Plugin name function type: returns the plugin name.
using solver_plugin_name_fn = const char* (*)();

/// Plugin solver-list function type: returns null-terminated array of names.
using solver_plugin_names_fn = const char* const* (*)();

/// Plugin ABI version function type: returns the ABI version the plugin was
/// built against.  SolverRegistry rejects plugins whose version differs from
/// k_solver_abi_version.
using solver_plugin_abi_version_fn = int (*)();

/// Plugin infinity function type: returns the solver's representation of
/// +infinity (CPLEX: `CPX_INFBOUND` = 1e20, HiGHS / OSI / Gurobi: 1e30,
/// MindOpt: ~1e30).  Queryable WITHOUT instantiating a `SolverBackend`,
/// so callers like `PlanningLP::auto_scale_*` can compare data values
/// against the solver's infinity threshold to detect "no bound"
/// sentinels (e.g. `Reservoir.fmax = 1e30`) without paying the cost
/// of creating a throwaway backend instance.
///
/// Optional: plugins built before ABI version `k_solver_abi_version`
/// added this symbol may not export it.  `SolverRegistry::load_plugin`
/// treats absence as a soft error and falls back to instance-level
/// query (creates a backend, calls `infinity()`, drops it).
using solver_plugin_infinity_fn = double (*)(const char* solver_name);

/// Plugin resource-descriptor function type: fills @p out with the solver's
/// @ref SolverResourceDescriptor (resource class + estimated per-solve GPU
/// footprint) and returns the descriptor `struct_version` it wrote, or 0 when
/// the solver name is unknown.  Queryable WITHOUT instantiating a backend so
/// the work-pool admission layer can classify tasks before dispatch.
///
/// Optional (same convention as `gtopt_solver_infinity`): plugins that do not
/// export `gtopt_solver_resource_descriptor` are treated as CPU-class —
/// today's behaviour, zero regression.  The POD's own `struct_version` lets
/// the descriptor grow without bumping `k_solver_abi_version`.
using solver_plugin_resource_desc_fn = int (*)(const char* solver_name,
                                               SolverResourceDescriptor* out);

/// Plugin solve-interrupt hook: the host passes the address of its
/// process-wide interrupt words (`int[2]`) once, right after loading the
/// plugin.  `word[1]` is positive while an interruptible solve runs;
/// `word[0]` is 0 while solves may run and becomes non-zero when the
/// user asked gtopt to stop (SIGTERM / SIGINT / SIGHUP during a
/// monolithic solve): a backend then makes the running LP / MIP return
/// as soon as it can, keeping the incumbent (CPLEX `CPXsetterminate`,
/// HiGHS interrupt callbacks, Gurobi `GRBterminate`, CLP / CBC event
/// handlers; MindOpt and SCIP through `gtopt_solver_interrupt_notify`;
/// cuOpt through `cuOptSetInterruptFlag` when the loaded libcuopt exports
/// it, `gtopt/cuopt_interrupt.hpp`; upstream cuOpt has no interrupt and
/// its solve finishes).  Read it with `plugin_interrupt_requested()`.
///
/// Optional (same convention as `gtopt_solver_infinity`): a plugin that
/// does not export `gtopt_solver_set_interrupt_flag` is never
/// interrupted; its solve finishes and the stop takes effect after it.
/// Adding the symbol does not change the `SolverBackend` vtable, so it
/// needs no `k_solver_abi_version` bump.
using solver_plugin_set_interrupt_fn = void (*)(int* word);

/// Plugin-side slot holding the host's interrupt word (one per plugin
/// DSO; set by the plugin's `gtopt_solver_set_interrupt_flag`).
[[nodiscard]] inline std::atomic<int*>& plugin_interrupt_slot() noexcept
{
  static std::atomic<int*> slot {nullptr};
  return slot;
}

/// True when the host asked the running solve to stop.
[[nodiscard]] inline bool plugin_interrupt_requested() noexcept
{
  int* word = plugin_interrupt_slot().load(std::memory_order_acquire);
  return word != nullptr
      && std::atomic_ref<int>(*word).load(std::memory_order_relaxed) != 0;
}

/// True while the host runs an interruptible solve (a monolithic solve):
/// backends whose interrupt check costs something (callbacks) install it
/// only then.  `word[1]` of the host's interrupt words.
[[nodiscard]] inline bool plugin_interrupt_armed() noexcept
{
  int* word = plugin_interrupt_slot().load(std::memory_order_acquire);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  return word != nullptr
      && std::atomic_ref<int>(word[1]).load(std::memory_order_relaxed) > 0;
}

/// Plugin interrupt-notify hook (optional export
/// `gtopt_solver_interrupt_notify`, #1115): the host calls it
/// every time it raises the interrupt word, from whatever thread raised
/// it (the signal dispatcher, a solver thread).  It serves the backends
/// whose running solve offers no polling hook the plugin can use
/// (MindOpt LP, SCIP): the plugin stops its in-flight solves from outside
/// (`MDOterminate`, `SCIPinterruptSolve`; see `gtopt/plugin_interrupt.hpp`).
/// Must return promptly, never throw and never call back into the host.
/// Same optional-symbol convention as `gtopt_solver_set_interrupt_flag`:
/// no `k_solver_abi_version` bump.
using solver_plugin_interrupt_notify_fn = void (*)();

/// Plugin shutdown function type (optional export `gtopt_plugin_shutdown`):
/// releases solver-global worker threads of the CALLING thread while the
/// process is still running.  `SolverRegistry::shutdown_plugins()` calls
/// it before the executable returns from main.
///
/// Why: on Windows, ExitProcess terminates every other thread first and
/// only then runs the DLLs' detach-time destructors.  A solver library
/// whose static / thread-local destructor joins its worker threads
/// (HiGHS' task executor) then waits for threads that no longer exist,
/// and the process never exits.  Plugins without solver-global threads
/// do not export it; the symbol is optional, no ABI bump.
using solver_plugin_shutdown_fn = void (*)();

}  // namespace gtopt
