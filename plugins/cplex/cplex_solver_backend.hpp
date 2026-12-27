/**
 * @file      cplex_solver_backend.hpp
 * @brief     CPLEX native solver backend via C Callable Library
 * @date      Tue Mar 25 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_backend_prep.hpp>
#include <gtopt/solver_options.hpp>

// Forward-declare opaque CPLEX types
struct cpxenv;
struct cpxlp;

namespace gtopt
{

/// Cached state used to (re)prepare a CPLEX env + lp pair.  The backend
/// updates this whenever the caller applies options, log settings, or a
/// problem name; CplexEnvLp's constructor consumes it as the single
/// point where an env and its lp are opened and configured.
using CplexPrep = SolverBackendPrep;

/// RAII owner of one CPLEX environment + one CPLEX problem.  Each
/// CplexSolverBackend holds exactly one; when a fresh env+lp is needed
/// (load_problem, clone) the member is move-assigned from a new
/// CplexEnvLp, which destroys the previous pair and runs all env/lp
/// preparation in its constructor.
class CplexEnvLp
{
public:
  /// Silent, option-free env with an empty "gtopt" problem.
  CplexEnvLp();

  /// Silent env with full preparation applied (options, log file, name).
  explicit CplexEnvLp(const CplexPrep& prep);

  ~CplexEnvLp();

  CplexEnvLp(const CplexEnvLp&) = delete;
  CplexEnvLp& operator=(const CplexEnvLp&) = delete;
  CplexEnvLp(CplexEnvLp&& other) noexcept;
  CplexEnvLp& operator=(CplexEnvLp&& other) noexcept;

  [[nodiscard]] cpxenv* env() const noexcept { return m_env_; }
  [[nodiscard]] cpxlp* lp() const noexcept { return m_lp_; }

  /// Release the held lp so a clone replacement can be installed.
  /// Intended for CplexSolverBackend::clone() only.
  void reset_lp(cpxlp* new_lp) noexcept;

private:
  cpxenv* m_env_ {};
  cpxlp* m_lp_ {};
};

/**
 * @brief Solver backend using the CPLEX C Callable Library directly.
 *
 * Uses CPXopenCPLEX / CPXcreateprob / CPXcopyLP / CPXlpopt etc.
 * from ``<ilcplex/cplex.h>`` without any OSI wrapper.
 */
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions,hicpp-special-member-functions)
class CplexSolverBackend final : public SolverBackend
{
public:
  CplexSolverBackend();
  ~CplexSolverBackend() override;

  // ---- identity ----
  [[nodiscard]] std::string_view solver_name() const noexcept override;
  [[nodiscard]] std::string solver_version() const override;
  [[nodiscard]] double infinity() const noexcept override;
  [[nodiscard]] bool supports_mip() const noexcept override;

  /// Plugin-level infinity constant — exposed so the plugin's
  /// `gtopt_solver_infinity` entry point can return the SAME value
  /// without instantiating a `CplexSolverBackend`.  The instance
  /// method `infinity()` returns this constant too, making it the
  /// single source of truth.  CPLEX uses `CPX_INFBOUND = 1e+20`.
  static double plugin_infinity() noexcept;

  // ---- problem name ----
  void set_prob_name(const std::string& name) override;
  [[nodiscard]] std::string get_prob_name() const override;

  // ---- bulk load ----
  void load_problem(int ncols,
                    int nrows,
                    const int* matbeg,
                    const int* matind,
                    const double* matval,
                    const double* collb,
                    const double* colub,
                    const double* obj,
                    const double* rowlb,
                    const double* rowub) override;

  // ---- dimensions ----
  [[nodiscard]] int get_num_cols() const override;
  [[nodiscard]] int get_num_rows() const override;

  // ---- column ops ----
  void add_col(double lb, double ub, double obj) override;
  void add_cols(int num_cols,
                const int* colbeg,
                const int* colind,
                const double* colval,
                const double* collb,
                const double* colub,
                const double* colobj) override;
  void set_col_lower(int index, double value) override;
  void set_col_upper(int index, double value) override;
  void set_obj_coeff(int index, double value) override;
  void set_obj_coeffs(const double* values, int num_cols) override;
  void set_obj_offset(double raw_offset) noexcept override;
  void set_col_bounds_bulk(int num,
                           const int* indices,
                           const char* lu,
                           const double* values) override;

  // ---- row ops ----
  void add_row(int num_elements,
               const int* columns,
               const double* elements,
               double rowlb,
               double rowub) override;
  void add_rows(int num_rows,
                const int* rowbeg,
                const int* rowind,
                const double* rowval,
                const double* rowlb,
                const double* rowub) override;
  void set_row_lower(int index, double value) override;
  void set_row_upper(int index, double value) override;
  void set_row_bounds(int index, double lb, double ub) override;
  void delete_rows(int num, const int* indices) override;
  // Note: `set_row_bounds_bulk` uses the base class default (per-row
  // loop calling set_row_lower/upper/bounds).  CPLEX has bulk
  // CPXchgsense/CPXchgrhs/CPXchgrngval but each row needs a
  // (sense, rhs, range) recomputation from the (new_lb, new_ub) tuple
  // — that recompute is the dominant cost, not the dispatch overhead.
  // A future PR can override this if profiling shows row-bound mutation
  // on the hot path.

  // ---- coefficients ----
  [[nodiscard]] double get_coeff(int row, int col) const override;
  void get_row_coeffs(int row,
                      std::vector<int>& cols,
                      std::vector<double>& vals) const override;
  void set_coeff(int row, int col, double value) override;
  [[nodiscard]] bool supports_set_coeff() const noexcept override;

  // ---- variable types ----
  void set_continuous(int index) override;
  void set_integer(int index) override;
  [[nodiscard]] bool is_continuous(int index) const override;
  [[nodiscard]] bool is_integer(int index) const override;
  int relax_all_integers() override;
  int fix_mip_and_resolve_duals(const SolverOptions& opts,
                                std::span<const int> sos_member_cols) override;

  // ---- SOS sets ----
  /// Delegates to ``CPXaddsos`` with sostype 2 (CPX_TYPE_SOS2).  See
  /// ``SolverBackend::add_sos2`` for the contract — gtopt uses
  /// implicit weights ``1, 2, …, N`` aligned with the geometric
  /// breakpoint order encoded by the caller.
  void add_sos2(std::span<const int> columns) override;
  [[nodiscard]] bool supports_sos2() const noexcept override { return true; }

  // ---- solution access ----
  [[nodiscard]] const double* col_lower() const override;
  [[nodiscard]] const double* col_upper() const override;
  [[nodiscard]] const double* obj_coefficients() const override;
  [[nodiscard]] const double* row_lower() const override;
  [[nodiscard]] const double* row_upper() const override;
  [[nodiscard]] const double* col_solution() const override;
  [[nodiscard]] const double* reduced_cost() const override;
  [[nodiscard]] const double* row_price() const override;
  [[nodiscard]] double obj_value() const override;
  void release_scratch() const noexcept override;
  [[nodiscard]] std::size_t scratch_bytes() const noexcept override;

  // ---- solution access (span-out) ----
  // Override to call CPXgetx/CPXgetdj/CPXgetpi directly into the
  // caller's buffer — bypasses the per-instance scratch members
  // (`m_col_solution_/m_reduced_cost_/m_row_price_`), which are now
  // off-mode-only.
  void fill_col_sol(std::span<double> out) const override;
  void fill_col_cost(std::span<double> out) const override;
  void fill_row_dual(std::span<double> out) const override;
  // Override to call CPXgetlb/CPXgetub directly into the caller's
  // buffer — avoids growing the per-instance lazy bound caches
  // `m_collb_` / `m_colub_` (allocated by `fill_collb_if_needed` /
  // `fill_colub_if_needed`) when the LinearInterface only wants to
  // snapshot the bounds into its own LpCache post-solve.
  void fill_col_lower(std::span<double> out) const override;
  void fill_col_upper(std::span<double> out) const override;

  // ---- solution hints ----
  void set_col_solution(const double* sol) override;
  void set_row_price(const double* price) override;
  bool set_mip_start(std::span<const double> col_values,
                     MipStartEffort effort) override;
  int restore_integers(std::span<const int> integer_cols) override;
  int unfix_mip() override;
  [[nodiscard]] bool mip_fixed() override;

  // ---- simplex basis (advanced warm start) ----
  [[nodiscard]] std::optional<Basis> get_basis() const override;
  bool set_basis(const Basis& basis) override;
  /// Make the NEXT solve cold: `CPX_PARAM_ADVIND = 0` for that one solve
  /// (the previous value is restored right after it).  CPLEX's default
  /// `ADVIND = 1` otherwise restarts every `CPXlpopt` from the resident
  /// basis / barrier point, unpresolved.  Cancelled by `set_basis`.
  void clear_basis() override;

  // ---- infeasibility diagnosis ----
  std::optional<std::vector<std::string>> diagnose_infeasibility(
      int max_items) override;

  // ---- solve ----
  void initial_solve() override;
  void resolve() override;
  [[nodiscard]] SolveEffort last_solve_effort() const override;

  // ---- robust-solve mode ----
  void engage_robust_solve() override;
  void disengage_robust_solve() noexcept override;

  // ---- status ----
  [[nodiscard]] bool is_proven_optimal() const override;
  [[nodiscard]] bool has_mip_incumbent() const override;
  /// Best bound proven by the last solve (see `SolverBackend::best_bound`).
  [[nodiscard]] std::optional<SolverBound> best_bound() const override;
  [[nodiscard]] std::optional<bool> accepted_relaxed_tolerance() const override;
  [[nodiscard]] bool is_abandoned() const override;
  [[nodiscard]] std::pair<int, std::string> raw_status() const override;
  [[nodiscard]] std::optional<SolutionQuality> solution_quality()
      const override;
  [[nodiscard]] bool is_proven_primal_infeasible() const override;
  [[nodiscard]] bool is_proven_dual_infeasible() const override;
  // ---- solver options ----
  void apply_options(const SolverOptions& opts) override;
  [[nodiscard]] ParamStats param_stats() const noexcept override
  {
    return m_param_stats_;
  }
  [[nodiscard]] SolverOptions optimal_options() const override;
  [[nodiscard]] LPAlgo get_algorithm() const override;
  [[nodiscard]] int get_threads() const override;
  [[nodiscard]] bool get_presolve() const override;
  [[nodiscard]] int get_log_level() const override;
  [[nodiscard]] std::optional<NativeOptionValue> get_native_option(
      std::string_view name) const override;
  [[nodiscard]] std::optional<double> get_mip_gap_abs() const override;

  // ---- diagnostics ----
  [[nodiscard]] std::optional<double> get_kappa() const override;

  // ---- logging ----
  void open_log(FILE* file, int level) override;
  void close_log() override;
  void set_log_filename(const std::string& filename, int level) override;
  void clear_log_filename() override;

  // ---- names & LP output ----
  void push_names(const std::vector<std::string>& col_names,
                  const std::vector<std::string>& row_names) override;
  [[nodiscard]] bool write_lp(const char* filename,
                              LpFileFormat format) override;

  // ---- deep copy ----
  [[nodiscard]] std::unique_ptr<SolverBackend> clone() const override;

private:
  /// Per-member lazy fillers for the problem-data getters.  Each fills
  /// its own buffer on demand and trips its own cached flag.  Mutations
  /// invalidate every flag via `invalidate_problem_data()` so the next
  /// read re-queries CPLEX — but only for the buffer the caller asks
  /// for, sparing the unread members.  Production paths read only
  /// `col_lower`/`col_upper` (via `LinearInterface::ScaledView`); the
  /// other three (`obj_coefficients`, `row_lower`, `row_upper`) are
  /// populated only when test paths request them.
  void fill_collb_if_needed() const;
  void fill_colub_if_needed() const;
  void fill_obj_if_needed() const;
  void fill_row_bounds_if_needed() const;
  void invalidate_problem_data() const noexcept;
  /// Rows were added: only the row-bound cache is stale.  The column
  /// bounds and the objective stay valid; re-reading them for every cut
  /// row costs (cuts x columns) on a large LP.
  void invalidate_row_data() const noexcept;
  /// Turn a `CPXPROB_FIXEDMILP` / `FIXEDMIQP` view (left by a successful
  /// `fix_mip_and_resolve_duals`) into the portable frozen-plan LP
  /// (integers + SOS members pinned, integrality relaxed) so the problem
  /// can be modified.  No-op for any other problem type.
  void leave_fixed_view();
  /// MIP type to flip a fixed view @p fixed_type back to.
  [[nodiscard]] int fixed_view_mip_type(int fixed_type) const noexcept;
  /// After a successful `CPXPROB_FIXEDMILP` pass whose incumbent had
  /// integer values off the integer lattice: re-solve the fixed LP at the
  /// ROUNDED values (`leave_fixed_view` + warm dual simplex from the fixed
  /// basis), the portable post-fix contract (#1167).  Returns
  /// `m_fixed_count_`, or `-1` after restoring the MILP + incumbent when
  /// the rounded plan has no usable LP solution.
  [[nodiscard]] int snap_fixed_pass_to_lattice(
      std::span<const double> incumbent,
      int n_off_lattice,
      double max_off_lattice,
      int saved_solve_status);

  /// Re-open env+lp from scratch with all cached preparation applied.
  void reset_env_lp();
  /// After `load_problem` opened a fresh env: put back the session state
  /// the prep cache does not hold (an engaged robust solve, an open log).
  void restore_session_state();
  /// Write the engaged robust-solve overrides onto the live env.
  void reapply_robust_state();

  CplexEnvLp m_env_lp_;
  CplexPrep m_prep_;

  // Per-member problem-data caches.  `m_rowbounds_cached_` covers
  // both `m_rowlb_` and `m_rowub_` — they share the CPXgetsense+
  // CPXgetrhs+CPXgetrngval round-trip, so splitting them would
  // duplicate work.
  mutable bool m_collb_cached_ {false};
  mutable bool m_colub_cached_ {false};
  mutable bool m_obj_cached_ {false};
  mutable bool m_rowbounds_cached_ {false};
  mutable std::vector<double> m_collb_;
  mutable std::vector<double> m_colub_;
  mutable std::vector<double> m_obj_;
  mutable std::vector<double> m_rowlb_;
  mutable std::vector<double> m_rowub_;

  /// C-API write target for `col_solution()` / `reduced_cost()` /
  /// `row_price()`.  Each accessor refills *only its own* buffer on
  /// every call (via the matching CPXget*) — this is plain scratch
  /// storage, not a cache: there is no validity flag, no caching
  /// semantics, and no cross-accessor refill.  The storage exists
  /// because CPLEX's C-API takes a caller-owned write buffer and the
  /// returned pointer must outlive the function call.  The
  /// LinearInterface's `populate_solution_cache_post_solve` is the
  /// single caching layer in the architecture.
  mutable std::vector<double> m_col_solution_;
  mutable std::vector<double> m_reduced_cost_;
  mutable std::vector<double> m_row_price_;

  int m_solve_status_ {0};
  /// MIP type (CPXPROB_MILP / CPXPROB_MIQP) the last
  /// `fix_mip_and_resolve_duals` flipped from; -1 until the first flip.
  int m_fixed_from_type_ {-1};
  /// Pinned-column count and SOS members of the last successful pass.
  int m_fixed_count_ {0};
  std::vector<int> m_fixed_sos_cols_ {};
  SolveEffort m_last_effort_ {};  // wall + ticks of the most recent solve
  /// One "accepted CPX_STAT_OPTIMAL_INFEAS" warning per solve
  /// (`is_proven_optimal` is queried many times per solve).
  mutable bool m_optimal_infeas_warned_ {false};
  /// `clear_basis` was called: the next solve runs with ADVIND 0.
  bool m_cold_start_pending_ {false};
  // Cached option values (updated by apply_options)
  LPAlgo m_algorithm_ {LPAlgo::default_algo};
  int m_threads_ {0};
  bool m_presolve_ {true};
  /// True while the env's parameters are exactly `*m_prep_.options` as
  /// applied by `apply_options` (or the env ctor).  Lets `apply_options`
  /// skip an identical re-apply — notably the `.prm` re-read
  /// (`CPXreadcopyparam`) that used to run before EVERY solve.
  /// Cleared by every path that changes env parameters directly.
  bool m_env_options_current_ {false};
  /// `apply_options` bookkeeping (`param_stats`).
  ParamStats m_param_stats_ {};
  int m_log_level_ {0};
  /// Native objective offset (raw/scaled units).  Absolute value set via
  /// `set_obj_offset`; re-applied after `CPXcopylp` (which resets it) and
  /// carried into `clone()` alongside the native `CPXcloneprob` copy.
  double m_obj_offset_ {0.0};

  void save_sos_sets();
  void restore_sos_sets();

  /// SOS sets saved by ``relax_all_integers``.  ``CPXchgprobtype`` to
  /// LP/QP discards the SOS information together with the ctypes, so
  /// ``restore_integers`` re-adds these sets after re-imposing the
  /// integer ctypes; without that, every MIP solved after a relax /
  /// restore round-trip (the MIP-start stage) silently ignored its SOS2
  /// loss ladders.  Empty when the relaxed problem had no SOS.
  struct SavedSos
  {
    std::vector<char> type;
    std::vector<int> beg;
    std::vector<int> ind;
    std::vector<double> wt;
  };
  std::optional<SavedSos> m_relaxed_sos_ {};

  /// Snapshot of the CPLEX numerical-robustness parameters captured by
  /// engage_robust_solve().  When set, disengage_robust_solve() restores
  /// the saved values.  Repeated engage calls keep this snapshot
  /// (so the very first baseline survives the chain) and simply
  /// loosen the tolerances another × 10.
  struct RobustState
  {
    double epopt {};
    double eprhs {};
    double barepcomp {};
    int numerical_emphasis {};
    int perind {};
    int repeat_presolve {};
    int scaind {};
    double epmrk {};
    int engage_count {0};
    /// Loosened tolerances currently in force (re-applied when
    /// load_problem opens a fresh env while the solve is engaged).
    double active_epopt {};
    double active_eprhs {};
    double active_barepcomp {};
  };
  std::optional<RobustState> m_saved_robust_state_;
  /// `open_log` level in force (0 = closed); a fresh env starts with
  /// SCRIND off, so load_problem re-applies it.
  int m_open_log_level_ {0};
};

}  // namespace gtopt
