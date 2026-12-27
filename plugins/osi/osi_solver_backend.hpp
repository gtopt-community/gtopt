/**
 * @file      osi_solver_backend.hpp
 * @brief     OSI-based solver backend for CLP and CBC
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_backend_prep.hpp>
#include <gtopt/solver_options.hpp>

class CoinMessageHandler;
class OsiSolverInterface;

namespace gtopt
{

/// Cached state used to replay options + logging + prob name onto a fresh
/// OsiSolverInterface.  Mirrors the CPLEX plugin's CplexPrep: reset_solver_()
/// and clone() read this cache and apply its fields to the new solver so
/// backend state survives a load_problem() cycle or a deep-copy clone.
using OsiPrep = SolverBackendPrep;

/**
 * @brief Solver backend using COIN-OR Open Solver Interface.
 *
 * Wraps OsiClpSolverInterface or OsiCbcSolverInterface depending
 * on the solver name passed to the constructor.
 */
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions,hicpp-special-member-functions)
class OsiSolverBackend final : public SolverBackend
{
public:
  enum class OsiSolverType : uint8_t
  {
    clp,
    cbc,
  };

  explicit OsiSolverBackend(OsiSolverType type);

  /// Constructor from a pre-existing solver (used by clone)
  OsiSolverBackend(OsiSolverType type,
                   std::shared_ptr<OsiSolverInterface> solver);

  ~OsiSolverBackend() override;

  // ---- identity ----
  [[nodiscard]] std::string_view solver_name() const noexcept override;
  [[nodiscard]] std::string solver_version() const override;
  [[nodiscard]] double infinity() const noexcept override;
  [[nodiscard]] bool supports_mip() const noexcept override;

  /// Plugin-level infinity constant — single source of truth shared
  /// with the instance method `infinity()` and the plugin entry
  /// `gtopt_solver_infinity`.  COIN-OR (CLP / CBC) returns `1e+30`
  /// from `OsiSolverInterface::getInfinity()` for both backends, so
  /// we report the same value here without instantiating a solver.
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

  // ---- solution hints ----
  void set_col_solution(const double* sol) override;
  void set_row_price(const double* price) override;
  /// MIP start: only meaningful under CBC (CLP is LP-only → returns false).
  /// Buffered here and replayed onto the CbcModel in `resolve()` right before
  /// `branchAndBound()` (so it lands on the model that actually solves).
  bool set_mip_start(std::span<const double> col_values,
                     MipStartEffort effort) override;

  // ---- simplex basis (advanced warm start) ----
  /// Capture the resident CLP simplex basis via
  /// `OsiSolverInterface::getWarmStart()` (a `CoinWarmStartBasis`), mapping its
  /// structural/artificial statuses to the solver-agnostic `Basis`.  Returns
  /// `nullopt` when no basis is resident (the LP was never solved by simplex).
  [[nodiscard]] std::optional<Basis> get_basis() const override;

  /// Install a `Basis` as an advanced warm start via
  /// `OsiSolverInterface::setWarmStart(CoinWarmStartBasis*)`.  The next
  /// `resolve()` (which OSI/CLP always warm-starts from the resident basis)
  /// picks it up; pair with `SolverOptions::advanced_basis` so a simplex
  /// method — not barrier — runs the re-solve.
  bool set_basis(const Basis& basis) override;

  // ---- solve ----
  void initial_solve() override;
  void resolve() override;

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
  [[nodiscard]] bool is_proven_primal_infeasible() const override;
  [[nodiscard]] bool is_proven_dual_infeasible() const override;
  // ---- options ----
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

  // ---- names ----
  void push_names(const std::vector<std::string>& col_names,
                  const std::vector<std::string>& row_names) override;
  [[nodiscard]] bool write_lp(const char* filename,
                              LpFileFormat format) override;

  // ---- clone ----
  [[nodiscard]] std::unique_ptr<SolverBackend> clone() const override;

private:
  /// Undo CbcModel::branchAndBound's node-bound tightening (see
  /// `resolve()`): put back @p lb0 / @p ub0 where they changed, keeping
  /// the incumbent primal.
  void restore_bounds_after_bnb(const std::vector<double>& lb0,
                                const std::vector<double>& ub0);
  /// A CBC branch-and-bound already ran on this model (see `resolve()`).
  bool m_cbc_bnb_done_ {false};
  /// The last solve was a CBC branch and bound (its tree bound is valid),
  /// not an LP: `best_bound()`.
  bool m_last_solve_was_bnb_ {false};
  /// CLP / CBC interrupt event handlers installed (signal manager).
  bool m_interrupt_handlers_ {false};
  /// Install / remove the interrupt event handlers before a solve.
  void sync_interrupt_handlers();

  /// write_lp() helpers: `<filename>.lp` through the Clp interface, and
  /// `<filename>.mps` through CoinMpsIO (uncompressed).
  /// Interface whose names the file writers use (see the definition).
  [[nodiscard]] OsiSolverInterface& file_writer_();
  [[nodiscard]] bool write_lp_file_(const char* filename);
  [[nodiscard]] bool write_mps_file_(const char* filename);

  /// Recreate m_solver_ + m_handler_ from m_prep_.  Used by load_problem()
  /// so every bulk load starts with a clean solver instance, guaranteeing
  /// no leftover per-LP state (basis, factorization, work arrays).
  void reset_solver_();
  /// Write the engaged robust-solve overrides onto the live solver.
  void reapply_robust_state_();

  OsiSolverType m_type_;
  std::shared_ptr<OsiSolverInterface> m_solver_;
  std::unique_ptr<CoinMessageHandler> m_handler_;

  /// Buffered CBC MIP start (empty = none) + whether CBC should validate it
  /// (`setBestSolution` check flag; false only for `MipStartEffort::no_check`).
  /// `m_mip_start_repair_` (effort=repair) additionally feeds the start as a
  /// `setHotstartSolution` branching guide so CBC's dive/heuristics mend an
  /// infeasible start rather than discard it on the `setBestSolution` check.
  std::vector<double> m_mip_start_ {};
  bool m_mip_start_check_ {true};
  bool m_mip_start_repair_ {false};

  /// Cache of everything needed to replay backend state onto a fresh
  /// OsiSolverInterface (see CplexPrep for the pattern).
  OsiPrep m_prep_;

  // Cached option values (updated by apply_options)
  LPAlgo m_algorithm_ {LPAlgo::default_algo};
  int m_threads_ {0};
  bool m_presolve_ {true};
  int m_log_level_ {0};
  /// Native objective offset (raw/scaled units), stored as gtopt's ADD
  /// convention.  Applied to the underlying ClpModel as `-m_obj_offset_`
  /// (ClpModel SUBTRACTS its stored offset).  LP-only backend, so this never
  /// affects a MIP gap — kept for get_obj_value() consistency + reload/clone.
  double m_obj_offset_ {0.0};

  /// Sanitised names cached from the most recent `push_names` call.
  /// Owned FILE* for set_log_filename; closed in clear_log_filename.
  struct FileCloser
  {
    void operator()(FILE* f) const noexcept
    {
      (void)std::fclose(f);  // NOLINT(cppcoreguidelines-owning-memory)
    }
  };
  using log_file_ptr_t = std::unique_ptr<FILE, FileCloser>;
  log_file_ptr_t m_log_file_ptr_;

  /// Snapshot of OSI/CLP tolerances captured by engage_robust_solve().
  struct RobustState
  {
    double dual_tolerance {};
    double primal_tolerance {};
    int presolve_passes {0};
    /// CLP scaling flag before the engage (robust forces 2 = geometric).
    int clp_scaling {-1};
    int engage_count {0};
    /// Loosened tolerances currently in force (re-applied when
    /// load_problem recreates the solver while the solve is engaged).
    double active_dual_tolerance {};
    double active_primal_tolerance {};
  };
  std::optional<RobustState> m_saved_robust_state_;
  /// `open_log` destination + level in force (nullptr / 0 = closed).  The
  /// FILE* is the caller's (LinearInterface keeps it open); load_problem
  /// re-attaches it to the fresh solver.
  FILE* m_open_log_file_ {nullptr};
  int m_open_log_level_ {0};
};

}  // namespace gtopt
