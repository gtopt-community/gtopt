/**
 * @file      mindopt_solver_backend.hpp
 * @brief     MindOpt native solver backend via C API
 * @date      Fri Apr  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_backend_prep.hpp>
#include <gtopt/solver_options.hpp>

// MindOpt opaque types (typedef void)
using MDOenv = void;
using MDOmodel = void;

namespace gtopt
{

/// Cached state used to replay options + logging + prob name onto a
/// freshly recreated MindOpt model.  Mirrors the CPLEX plugin's CplexPrep:
/// clone() and load_problem() paths read this cache and apply its fields
/// to the new (env,model) pair so backend state survives a deep-copy
/// clone or a load_problem() cycle.
using MindOptPrep = SolverBackendPrep;

/**
 * @brief Solver backend using the MindOpt C API (Alibaba DAMO Academy).
 *
 * Uses MDOloadenv / MDOnewmodel / MDOoptimize etc. from Mindopt.h.
 * MindOpt uses ranged constraints natively via MDOaddrangeconstr().
 */
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions,hicpp-special-member-functions)
class MindOptSolverBackend final : public SolverBackend
{
public:
  MindOptSolverBackend();
  ~MindOptSolverBackend() override;

  // ---- identity ----
  [[nodiscard]] std::string_view solver_name() const noexcept override;
  [[nodiscard]] std::string solver_version() const override;
  [[nodiscard]] double infinity() const noexcept override;
  [[nodiscard]] bool supports_mip() const noexcept override;

  /// Plugin-level infinity constant — single source of truth shared
  /// with the instance method `infinity()` and the plugin entry
  /// `gtopt_solver_infinity`.  MindOpt uses `MDO_INFINITY` (~1e+30).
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

  // ---- coefficients ----
  [[nodiscard]] double get_coeff(int row, int col) const override;
  void set_coeff(int row, int col, double value) override;
  [[nodiscard]] bool supports_set_coeff() const noexcept override;

  // ---- variable types ----
  void set_continuous(int index) override;
  void set_integer(int index) override;
  [[nodiscard]] bool is_continuous(int index) const override;
  [[nodiscard]] bool is_integer(int index) const override;

  // NOTE: add_sos2 is deliberately NOT overridden.  MindOpt 2.3.0 has a
  // working MDOaddsos API but its optimizer mis-handles SOS2 on real
  // models — silent NON-ENFORCEMENT (returns non-adjacent nonzeros
  // while reporting OPTIMAL on the two-bus loss fixture) and spurious
  // INFEASIBLE (meshed IEEE 4-bus, 5 SOS2 sets); both reproduced with
  // minimal MDOreadmodel probes on 2026-07-05, independent of
  // Presolve/Method settings.  The base-class fail-fast throw is safer
  // than silently wrong results; revisit when upstream fixes it.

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
  // Override to call MDOgetdblattrarray directly into the caller's
  // buffer — bypasses the per-instance scratch members
  // (`m_col_solution_/m_reduced_cost_/m_row_price_`), which are now
  // off-mode-only.
  void fill_col_sol(std::span<double> out) const override;
  void fill_col_cost(std::span<double> out) const override;
  void fill_row_dual(std::span<double> out) const override;

  // ---- solution hints ----
  void set_col_solution(const double* sol) override;
  void set_row_price(const double* price) override;
  bool set_mip_start(std::span<const double> col_values,
                     MipStartEffort effort) override;

  // ---- simplex basis (advanced warm start) ----
  /// Capture the resident MindOpt simplex basis via the `ColBasis`/`RowBasis`
  /// integer attribute arrays (`MDOgetintattrarray`), mapping each native
  /// status code to the solver-agnostic `Basis`.  Returns `nullopt` when no
  /// basis is resident (barrier/IPM without crossover, or never solved by
  /// simplex).  The status encoding (undocumented in the SDK) was determined
  /// empirically to follow the COIN convention (0 = free, 1 = basic,
  /// 2 = at upper, 3 = at lower) — NOT the Gurobi negative-code one; see the
  /// mapper in the .cpp and the round-trip doctest.
  [[nodiscard]] std::optional<Basis> get_basis() const override;

  /// Install a `Basis` as an advanced warm start by writing the `ColBasis`/
  /// `RowBasis` attributes (`MDOsetintattrarray`).  MindOpt's simplex
  /// warm-starts from the resident basis automatically; pair with
  /// `SolverOptions::advanced_basis` so a simplex method — not IPM — runs.
  bool set_basis(const Basis& basis) override;

  // ---- solve ----
  void initial_solve() override;
  void resolve() override;
  [[nodiscard]] SolveEffort last_solve_effort() const override;

  // ---- status ----
  [[nodiscard]] bool is_proven_optimal() const override;
  [[nodiscard]] bool has_mip_incumbent() const override;
  /// Best bound proven by the last solve (see `SolverBackend::best_bound`).
  [[nodiscard]] std::optional<SolverBound> best_bound() const override;
  [[nodiscard]] std::optional<bool> accepted_relaxed_tolerance() const override;
  [[nodiscard]] bool is_abandoned() const override;
  [[nodiscard]] bool is_proven_primal_infeasible() const override;
  [[nodiscard]] bool is_proven_dual_infeasible() const override;

  // ---- robust-solve mode ----
  void engage_robust_solve() override;
  void disengage_robust_solve() noexcept override;
  // ---- solver options ----
  void apply_options(const SolverOptions& opts) override;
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
  /// read re-queries MindOpt — but only for the buffer the caller asks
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
  static void check_error(int rc, const char* func);

  /// Recreate m_model_ from m_prep_ (env-level params were already applied
  /// onto m_env_ by apply_options_to_env).  Used by load_problem() so every
  /// bulk load starts with a pristine model — mirrors the CPLEX plugin's
  /// reset_env_lp() pattern.
  void reset_model_();

  /// Capture the last solve's SolutionTime (ticks=time) into m_last_effort_.
  void capture_effort_();

  /// MDOoptimize with the MIP guard: MindOpt 2.3.0 segfaults inside its
  /// MIP warm-start path (MipSolverData::solveMIPwithWarmstart) when the
  /// model env has Method = 2 (barrier) on a model with integer columns.
  /// Barrier is an LP choice: a MIP solve runs with
  /// Method = -1 (auto) and the env's Method is restored afterwards, so
  /// a later LP solve (e.g. the fixed-integer polish) still uses barrier.
  /// Returns MDOoptimize's code.
  int optimize_();

  /// The env whose parameters the live model solves with: MindOpt gives
  /// every model its own COPY of the env at MDOnewmodel / MDOcopymodel,
  /// so a parameter set on m_env_ afterwards never reaches an existing
  /// model.  m_env_ when there is no model yet.
  [[nodiscard]] MDOenv* model_env_() const noexcept;

  /// Call `f(env)` on m_env_ (inherited by the next model) and on the
  /// live model's own env, so a parameter takes effect now and survives
  /// the next load_problem().  Every parameter write goes through here.
  template<typename F>
  void for_each_param_env_(F&& f) const
  {
    if (m_env_ != nullptr) {
      f(m_env_);
    }
    if (auto* menv = model_env_(); menv != nullptr && menv != m_env_) {
      f(menv);
    }
  }

  MDOenv* m_env_ {};
  MDOmodel* m_model_ {};
  SolveEffort m_last_effort_ {};  // SolutionTime (ticks=time) of last solve

  /// Cache of everything needed to replay backend state onto a fresh
  /// (env,model) pair (see CplexPrep for the pattern).
  MindOptPrep m_prep_;

  // Per-member problem-data caches.  `m_rowbounds_cached_` covers
  // both `m_rowlb_` and `m_rowub_` — the MindOpt MDOgetdblattrarray
  // round-trip yields both at once.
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
  /// every call (via the matching MDOget*) — this is plain scratch
  /// storage, not a cache: there is no validity flag, no caching
  /// semantics, and no cross-accessor refill.  The single caching
  /// layer is in `LinearInterface::populate_solution_cache_post_solve`.
  mutable std::vector<double> m_col_solution_;
  mutable std::vector<double> m_reduced_cost_;
  mutable std::vector<double> m_row_price_;

  // Cached option values (updated by apply_options)
  LPAlgo m_algorithm_ {LPAlgo::default_algo};
  int m_threads_ {0};
  bool m_presolve_ {true};
  int m_log_level_ {0};
  /// Native objective offset (raw/scaled units).  Absolute value set via
  /// `set_obj_offset`; the single source of the constant in obj_value()
  /// (= c·x* + m_obj_offset_).  Mirrored to `MDO_DBL_ATTR_OBJ_CON` only for
  /// MindOpt's MIP gap; re-applied in load_problem and copied in clone().
  double m_obj_offset_ {0.0};

  /// Snapshot of MindOpt tolerances captured by engage_robust_solve().
  struct RobustState
  {
    double dual_tol {};
    double primal_tol {};
    double ipm_gap_tol {};
    int engage_count {0};
  };
  std::optional<RobustState> m_saved_robust_state_;
};

}  // namespace gtopt
