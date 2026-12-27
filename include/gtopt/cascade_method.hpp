/**
 * @file      cascade_method.hpp
 * @brief     Multi-level cascade method with configurable LP formulations
 * @date      2026-03-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements a multi-level hybrid algorithm where each level can have a
 * different LP formulation (single bus, transport, full network) and solver
 * configuration (Benders vs SDDP, iteration limits, tolerances).
 *
 * Between levels, state variable values and/or named cuts are transferred
 * to guide the next level's solution trajectory.  When a level's LP options
 * differ from the previous level, a new PlanningLP is built automatically.
 * When LP options are absent, the previous LP and solver are reused.
 *
 * When no levels are specified (empty CascadeOptions), the solver
 * behaves as a single level using the base SDDP options and the
 * caller's PlanningLP directly.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_seal.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_method.hpp>

namespace gtopt
{

// ─── Per-level statistics ────────────────────────────────────────────────────

/// Statistics collected for each cascade level after solving.
/// How the cuts inherited by a cascade level transferred (empty when
/// the level inherited nothing).  Mirrors `CutLoadResult`'s accounting.
struct InheritedCutStats
{
  bool loaded {false};  ///< A cut file was loaded into this level
  int rows_read {};
  int installed {};
  int lost {};
  double lost_fraction {};
  int coeffs_total {};
  int coeffs_identity {};
  int coeffs_by_name {};
  int coeffs_mapped {};
  int coeffs_unmapped {};
  int alpha_remapped {};
  int key_mismatches {};
  /// Inherited rows not installed: the level's hot start had already
  /// installed the same cut from the same base `cuts_input_file`.
  int duplicates_skipped {};
  /// Inherited-bound check after the level's first iteration.
  double first_lower_bound {};
  double first_upper_bound {};
  bool lb_check_failed {false};
  /// `inherit_cuts_lb_failed = purge` acted: the level's cuts were
  /// removed after the failed check and it re-solved with its own cuts.
  bool purged {false};
};

/// The level-end note of a failed inherited-bound check
/// (internal #1100): what the level did with the inherited cuts.
[[nodiscard]] inline auto inherited_lb_check_note(bool purged) -> std::string
{
  return purged
      ? std::string {
            "the inherited cuts failed the bound check and were purged "
            "(inherit_cuts_lb_failed = purge): the level's bounds and gap "
            "come from its own cuts only"}
      : std::string {
            "the inherited cuts put LB above UB and were kept "
            "(inherit_cuts_lb_failed = warn): the level iterated on and "
            "its gap may be negative; inherit_cuts_lb_failed = purge "
            "re-solves it with its own cuts only"};
}

/// Suffix of a level's summary line after a failed inherited-bound
/// check; empty when the check passed.
[[nodiscard]] constexpr auto inherited_lb_summary_suffix(
    const InheritedCutStats& stats) noexcept -> std::string_view
{
  if (!stats.lb_check_failed) {
    return {};
  }
  return stats.purged ? " [inherited cuts purged]"
                      : " [LB above UB from the inherited cuts]";
}

/// Relative excess of a lower bound over an upper bound beyond @p tol
/// (relative to max(1, |ub|)); nullopt when within tolerance or when
/// @p tol is negative (check disabled).
[[nodiscard]] constexpr auto inherited_bound_excess(double lb,
                                                    double ub,
                                                    double tol) noexcept
    -> std::optional<double>
{
  if (tol < 0.0) {
    return std::nullopt;
  }
  const double scale = std::max(1.0, ub < 0.0 ? -ub : ub);
  const double excess = (lb - ub) / scale;
  return excess > tol ? std::optional<double> {excess} : std::nullopt;
}

struct CascadeLevelStats
{
  std::string name {};  ///< Level name (from config or auto-generated)
  int iterations {};  ///< Number of SDDP iterations (excludes final fwd pass)
  double lower_bound {};  ///< Final lower bound
  double upper_bound {};  ///< Final upper bound
  double gap {};  ///< Final relative gap
  double gap_initial {};  ///< First training iter's gap (level entry gap)
  double gap_delta {};  ///< `gap − gap_initial` (signed; negative = closed)
  bool have_gap_delta {false};  ///< False when the level produced ≤1 iter
                                ///< (then `gap_initial` / `gap_delta` are
                                ///< undefined and the per-level / summary
                                ///< logs must suppress them).
  bool converged {};  ///< Whether convergence tolerance was met
  double elapsed_s {};  ///< Wall-clock time for this level
  int cuts_added {};  ///< Total cuts added across all iterations
  /// LP build options of the PlanningLP this level solved (inherited from
  /// the caller's PlanningLP when the level rebuilt its LP).
  LpMatrixOptions lp_options {};
  /// Backward-pass aperture statistics of this level (all of its solves).
  ApertureSummary apertures {};
  /// Transfer accounting of the cuts this level inherited.
  InheritedCutStats inherited {};
  /// Cuts installed from the level's own `sddp_options.cuts_input_file`
  /// (0 when the level names none).
  int input_cuts {};
};

/// `cascade_levels.csv` (one row per finished level, written through
/// Arrow by the cascade).  Exposed for unit tests.
[[nodiscard]] CsvTable cascade_levels_csv_table(
    const std::vector<CascadeLevelStats>& stats);

// ─── CascadePlanningMethod ──────────────────────────────────────────────────

/// A level that inherits `use_line_losses = false` from an earlier
/// level (`source`) while `line_losses_mode` names a loss model: since
/// an explicit false wins, the level runs lossless.  Returns the error
/// message to log, or nothing (the level sets `use_line_losses` itself,
/// the effective value is not false, no loss mode is set, or `source`
/// is empty: the false comes from the global options).
///
/// Also catches the mirror trap: the level sets
/// `use_line_losses = true` WITHOUT a `line_losses_mode` while the
/// effective options inherit `line_losses_mode = "none"` — the level
/// would silently run lossless.  Pass the RAW effective options (before
/// `resolve_inherited_line_loss_mode`); the check fires whether or not
/// `source` is empty, because the "none" may come from the cascade base
/// rather than a level.  A `line_losses_mode` the level declares itself
/// (including an intentional "none") never triggers the check.
[[nodiscard]] std::optional<std::string> cascade_inherited_loss_off(
    std::string_view level,
    const ModelOptions& level_options,
    const ModelOptions& effective,
    std::string_view source);

/// Why the caller's base LP of a cascade would never be solved, so
/// `build_solve_and_output()` may build a `PlanningLP::DeferCells` shell
/// instead (`cascade_options.lazy_base_build`, default `true`): level 0
/// swaps in its own `system_file`, or level 0 is inactive.  Only level 0
/// can reuse the caller's LP.  Empty when the options are not a cascade,
/// `lazy_base_build = false`, there are no levels, level 0 may reuse
/// the base LP, or the cascade runs as the monolithic solver because it
/// has fewer than 2 phases (`multi_phase_method_runs_monolithic`): the
/// monolithic solver needs the base cells built.  `num_phases` counts the
/// phases as `effective_num_phases()` does (an empty `phase_array` is one
/// phase).
[[nodiscard]] std::optional<std::string> cascade_deferred_base_reason(
    const PlanningOptions& options, std::size_t num_phases);

/// Representative forward scene of a cascade level with
/// `forward_scenes = 1`: the position in `simulation.scene_array` of the
/// active scene holding the source scenario of the first selected
/// aperture of the first phase with an aperture list (the selection of
/// the level: @p num_apertures, @p mode, @p aperture_quantile, weighted
/// by `Phase::aperture_probabilities`).  Falls back to the first active
/// scene.  nullopt when the simulation has at most one active scene
/// (nothing to restrict).  @p simulation_lp (when given) supplies each
/// phase's wetness index (`PhaseLP::aperture_wet_order`, `aperture_order
/// = auto`), so the selection reads the list in wetness order as the
/// backward pass does.
[[nodiscard]] std::optional<std::size_t> cascade_forward_scene_position(
    const Simulation& simulation,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode,
    const std::optional<double>& aperture_quantile,
    const SimulationLP* simulation_lp = nullptr);

/**
 * @class CascadePlanningMethod
 * @brief Multi-level solver with configurable LP formulations per level
 *
 * Each level can specify LP construction options, solver parameters,
 * and transition rules.  The solver automatically rebuilds the PlanningLP
 * when a level's LP options differ from the previous level.
 */
// ``final`` removed (2026-05): unit tests in
// ``test/source/test_cascade_method.cpp::TestableCascade`` derive from
// this class to wrap the protected ``build_level_sddp_opts`` helper
// and pin the 3-layer priority chain (base SDDPOptions →
// cascade-global → per-level override).  Keep the class behaviour
// the same — derived overrides are not part of any production path.
class CascadePlanningMethod : public PlanningMethod
{
public:
  explicit CascadePlanningMethod(SDDPOptions base_opts,
                                 CascadeOptions cascade_opts) noexcept;

  [[nodiscard]] auto solve(PlanningLP& planning_lp, const SolverOptions& opts)
      -> std::expected<int, Error> override;

  /// Access all iteration results across all cascade levels.
  [[nodiscard]] const auto& all_results() const noexcept
  {
    return m_all_results_;
  }

  /// Access per-level statistics (populated after solve).
  [[nodiscard]] const auto& level_stats() const noexcept
  {
    return m_level_stats_;
  }

  /// Number of PlanningLPs owned by the cascade solver.  One entry is
  /// added per level that required a fresh LP build; level 0 is skipped
  /// when the caller-supplied PlanningLP is reused (no model-option
  /// overrides from cascade globals or level 0).
  [[nodiscard]] std::size_t owned_lps_count() const noexcept
  {
    return m_owned_lps_.size();
  }

  /// Observer installed on every level's SDDP solver: called after each
  /// training iteration with the level index and the iteration result.
  /// Returning `true` asks that level's solver to stop (the same
  /// cooperative stop as a signal): the level ends at its safe point and
  /// stays `in_progress` in `cascade_progress.json`, so `--hot-start`
  /// resumes it.  Used by tests to stop a level at a deterministic point.
  using LevelIterationCallback =
      std::function<bool(std::size_t level_idx, const SDDPIterationResult&)>;
  void set_level_iteration_callback(LevelIterationCallback cb) noexcept
  {
    m_level_iteration_callback_ = std::move(cb);
  }

protected:
  /// Audit every active level against a nonanticipative scene merge of
  /// @p sim: the level's effective SDDP options
  /// (`validate_nonanticipative_sddp`) and its cut transition.  nullopt
  /// when nothing conflicts (or there is no merge).
  [[nodiscard]] auto validate_nonanticipative_levels(const SimulationLP& sim,
                                                     int remaining_budget) const
      -> std::optional<Error>;

  /// Scenes with one state column per scenario cannot receive cuts from a
  /// file (`find_per_scenario_state_scene`).  Checks every active level
  /// from @p first_level on: a transition that inherits cuts from an
  /// earlier active level, and the level's own or the base
  /// `cuts_input_file`, are errors.  Called with each level's LP before
  /// it is solved, so everything the case shares fails before the first
  /// level solves; a level with another system is checked again.
  [[nodiscard]] auto validate_multi_scenario_levels(const SimulationLP& sim,
                                                    std::size_t first_level,
                                                    int remaining_budget) const
      -> std::optional<Error>;

  /// Build SDDPOptions for a level, overriding base with level solver opts.
  /// @param level_solver      Per-level solver configuration (may be absent).
  /// @param remaining_budget  Global iteration budget remaining (-1 = no cap).
  /// @param level_index       Index of the level within `level_array`
  ///                          (0 = first level; the level-0 iteration
  ///                          default applies only at index 0).
  ///
  /// ``protected`` (not ``private``) so unit-test subclasses can wrap
  /// it via a public ``test_build_level_sddp_opts`` shim and pin the
  /// 3-layer priority chain (base → cascade-global → per-level) —
  /// see ``test/source/test_cascade_method.cpp::TestableCascade``.
  [[nodiscard]] auto build_level_sddp_opts(
      const std::optional<CascadeLevelMethod>& level_solver,
      int remaining_budget,
      std::size_t level_index = 0) const -> SDDPOptions;

  /// The stopping options of @p level as stored in the checkpoint
  /// (`cascade_progress.json`): uncapped by the budget.
  /// @param level_index  Index of @p level within `level_array`, so the
  ///                     level-0 iteration default is fingerprinted too.
  [[nodiscard]] auto level_fingerprint(const CascadeLevel& level,
                                       std::size_t level_index = 0) const
      -> CascadeLevelFingerprint;

private:
  /// Clone Planning data with @p model_opts as its complete model options
  /// (the level's base ⊕ its overrides, already resolved by the caller).
  [[nodiscard]] static auto clone_planning_with_overrides(
      const Planning& source, const ModelOptions& model_opts) -> Planning;

  /// Clear all cut rows (>= base_nrows) from every (scene, phase) LP.
  static void clear_all_cuts(PlanningLP& planning_lp, const SDDPMethod& solver);

  SDDPOptions m_base_opts_;
  CascadeOptions m_cascade_opts_;
  std::vector<SDDPIterationResult> m_all_results_ {};
  std::vector<CascadeLevelStats> m_level_stats_ {};
  /// Owns PlanningLPs built for levels that need different LP formulations.
  std::vector<std::unique_ptr<PlanningLP>> m_owned_lps_ {};
  /// Temp file path holding previous level's cuts, pre-filtered according
  /// to the NEXT level's transition.inherit_* settings.  Populated at end
  /// of level N so the owned LP and solver can be released before level
  /// N+1 allocates its own LP.  Consumed by the next level.
  std::string m_prev_cuts_file_ {};
  /// Private (mkdtemp, 0700) directory holding the level-to-level cut
  /// files; created on first use, removed when solve() returns.
  std::filesystem::path m_tmp_dir_ {};
  /// Per-run ephemeral HMAC key + run id sealing the hand-off files
  /// (`integrity_options.cascade_cut_seal`, default on); created when
  /// solve() starts, wiped when it returns.
  std::optional<CutSealKey> m_seal_key_ {};
  /// See set_level_iteration_callback().
  LevelIterationCallback m_level_iteration_callback_ {};

  /// True when @p path lives directly in m_tmp_dir_, i.e. it is a
  /// level-to-level hand-off file this run created (and may delete).
  [[nodiscard]] bool is_owned_temp_file(const std::string& path) const;
};

}  // namespace gtopt
