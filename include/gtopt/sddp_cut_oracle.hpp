/**
 * @file      sddp_cut_oracle.hpp
 * @brief     Independent cut-validity oracle for the SDDP method
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A cut installed on phase `t` of scene `s` is VALID iff, for every
 * feasible outgoing state `x` of that phase,
 *
 *     cut(x) <= Q_{t+1}(x)
 *
 * where `Q_{t+1}` is the true expected cost-to-go of the remaining
 * phases under the model's own data.  This module computes `Q` exactly
 * and checks every installed row against it.  It does NOT reuse any of
 * the SDDP cut code (`benders_cut.cpp`, `sddp_cut_sharing.cpp`, the cut
 * store, the aperture cut builders): it only reads
 *
 *   * the phase LPs as the solver backend holds them (matrix, bounds,
 *     objective, column scales), coefficient by coefficient;
 *   * the state-variable registry (source column -> dependent column of
 *     the next phase);
 *   * the aperture definitions and the elements' `update_aperture`
 *     (the LP-assembly side of an aperture), to build the nodes of the
 *     backward scenario tree.
 *
 * ## Truth model
 *
 * For a scene `s` the oracle stitches the phase LPs into the
 * deterministic equivalent of the tree the backward pass samples:
 *
 *   * without apertures the tree is the chain of the scene's own
 *     phases (the persistent sample path);
 *   * with apertures every target phase `t >= 1` branches into its
 *     effective apertures, weighted `count x probability_factor`
 *     normalised over ALL of them (an infeasible aperture makes
 *     `Q = +inf` at that state; it is never renormalised away).
 *
 * Non-terminal nodes contribute their structural rows only (rows below
 * `base_numrows`); their future-cost columns are removed, because the
 * tree itself is the future.  The terminal phase is kept literally —
 * its future-cost column and boundary cuts are model data (the terminal
 * future cost function).  Dependent (incoming-state) columns are freed
 * and tied to the parent's source columns by an equality row in physical
 * units: `scale_dep * y_dep = scale_src * y_src`.
 *
 * ## Checks
 *
 * A future-cost column stands for the next-phase value of ONE scene: its
 * own scene (single `alpha`), or scene `r` for `varphi_r` under
 * `cut_sharing = multicut`.  Its price in the cell's objective is the
 * weight of that subtree in the cell's future (1 for a single `alpha`,
 * `p_s` under multicut — the stagewise-resampled process).
 *
 * For a row `A_alpha alpha + sum_j A_j y_j >= b` of the phase-`t` LP:
 *
 *   * optimality row (`A_alpha != 0`): the implied bound on the column is
 *     `cut(x) = (scale_alpha / A_alpha) (b - sum_j (A_j / scale_j) x_j)`
 *     in physical units, to compare with the value `Q` of the column's
 *     own subtree.  Because
 *     `Q` is convex and the cut is affine, `min_x Q(x) - cut(x)` is ONE
 *     LP over the deterministic equivalent with `x` free in its domain —
 *     an exact, adversarial search, not a sample.
 *   * feasibility row (no `alpha`): `min_x sum_j (A_j / scale_j) x_j - b`
 *     over the states it must keep must be `>= 0`.  Those are the states
 *     whose backward tree is feasible AND whose own-data chain (the path
 *     the forward pass follows, when it is not part of the tree) is
 *     feasible: a forward feasibility cut may exclude a state that is
 *     infeasible on either.
 *   * alpha floor: `scale_alpha * lower(alpha) <= min_x Q(x)`.
 *
 * Two state domains are searched:
 *
 *   * `reachable` — states the scene can actually reach: the chain of
 *     its own phases `0..t` is prepended as constraints (zero cost);
 *   * `box` — the column bounds of the state variables.  A violation
 *     that only exists here cannot bite the forward pass, but shows a
 *     cut that is not a global underestimator.
 *
 * `true_optimum()` solves the whole tree from phase 0, the value every
 * reported lower bound must stay below.
 *
 * ## Cost
 *
 * The tree has `prod_t |A_t|` leaves, and the matrix is read with one
 * backend call per coefficient: this is a tool for small cases (tests,
 * toy studies).  `max_tree_nodes` / `max_probe_entries` refuse anything
 * larger instead of running for hours.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class ApertureDataCache;
class PlanningLP;
struct SDDPOptions;

/// What a checked row claims.
enum class CutOracleKind : std::uint8_t
{
  optimality = 0,  ///< Row with a future-cost column: cut(x) <= Q(x)
  feasibility = 1,  ///< Row on state columns only: must keep every
  ///< state whose tail is feasible
  alpha_floor = 2,  ///< Lower bound of the future-cost column
};

/// State domain a violation was found on.
enum class CutOracleDomain : std::uint8_t
{
  reachable = 0,  ///< States reachable through the scene's own phases
  box = 1,  ///< Column bounds of the state variables
  sampled = 2,  ///< A sampled state (one-step check)
};

[[nodiscard]] constexpr auto to_string(CutOracleKind k) noexcept
    -> std::string_view
{
  switch (k) {
    case CutOracleKind::optimality:
      return "optimality";
    case CutOracleKind::feasibility:
      return "feasibility";
    case CutOracleKind::alpha_floor:
      return "alpha_floor";
  }
  return "unknown";
}

[[nodiscard]] constexpr auto to_string(CutOracleDomain d) noexcept
    -> std::string_view
{
  switch (d) {
    case CutOracleDomain::reachable:
      return "reachable";
    case CutOracleDomain::box:
      return "box";
    case CutOracleDomain::sampled:
      return "sampled";
  }
  return "unknown";
}

struct CutOracleOptions
{
  /// A gap `Q - cut` below `-(abs_tol + rel_tol * (|Q| + |cut|))` is a
  /// violation.  Both in physical objective units (USD).
  double rel_tol {1.0e-6};
  double abs_tol {1.0e-6};
  bool check_reachable {true};
  bool check_box {true};
  bool check_alpha_floor {true};
  /// Refuse a tree with more nodes than this.
  std::size_t max_tree_nodes {20'000};
  /// Refuse a cell whose `rows x cols` exceeds this (one backend call
  /// per matrix entry).
  std::size_t max_probe_entries {50'000'000};
  /// Read the LP matrices at capture time.  Needed by `audit()`,
  /// `tail_value()` and `true_optimum()`; `audit_one_step()` only needs
  /// the structure (links, future-cost columns, trial states), so a
  /// one-step-only oracle sets this to false and skips the reading.
  bool matrices {true};
  /// Data of the apertures whose source scenario is not one of the
  /// planning's scenarios (`aperture_directory`).  Not owned; null = such
  /// apertures are skipped, as the backward pass does without a cache.
  const ApertureDataCache* aperture_cache {nullptr};
  /// Solver for the deterministic equivalents; empty = the solver of
  /// the planning's own LPs.
  std::string solver {};
  SolverOptions solver_options {};
};

/// One checked row (or alpha floor).
struct CutOracleRecord
{
  CutOracleKind kind {CutOracleKind::optimality};
  CutOracleDomain domain {CutOracleDomain::reachable};
  SceneUid scene_uid {};
  PhaseUid phase_uid {};  ///< Phase the row is installed on
  Index row {-1};  ///< LP row index (-1 for an alpha floor)
  /// `class:constraint` tag of the row label ("Sddp:scut",
  /// "Sddp:aperture_cut", "Loaded:cut", ...); "alpha" for a floor.
  std::string origin {};
  int iteration_uid {-1};  ///< From the row's `IterationContext`
  int extra {-1};
  /// `min_x Q(x) - cut(x)` in USD (optimality / floor), or
  /// `min_x a.x - b` in the row's physical units (feasibility).
  /// Negative beyond tolerance = violation; `-inf` = unbounded.
  double min_gap {0.0};
  double q_value {0.0};  ///< Q at the minimiser [USD]
  double cut_value {0.0};  ///< cut at the minimiser [USD]
  bool violated {false};
  /// `Q(x_trial) - cut(x_trial)` [USD] at the forward trial state seen
  /// at capture time (optimality rows of `audit()` only; NaN otherwise).
  /// About 0 for a cut that supports `Q` at the state it was built at;
  /// clearly positive for a loose cut (built from an approximate future,
  /// or from an LP other than the one the forward pass solved).
  double trial_gap {std::numeric_limits<double>::quiet_NaN()};
  /// The minimiser, one physical value per state link of the phase.
  std::vector<double> state {};
};

struct CutOracleReport
{
  std::vector<CutOracleRecord> records {};
  /// Rows / cells the oracle could not check, with the reason.
  std::vector<std::string> skipped {};
  /// Rows that repeat an earlier row of the same cell and iteration
  /// exactly (same coefficients and bound): a cut installed more than
  /// once.  Harmless for validity, but it is how a double
  /// install shows up.
  std::vector<std::string> duplicates {};
  std::size_t lps_solved {0};
  std::size_t tree_nodes {0};
  /// Sampled audit: states drawn, and those whose future is infeasible
  /// on some branch (no optimality cut can be checked there; a
  /// feasibility row needs the whole future feasible).
  std::size_t sampled_states {0};
  std::size_t infeasible_states {0};
  /// Sampled audit: rows that no drawn state could check (every state
  /// had an infeasible future for them); not in `records`.
  std::size_t unchecked_rows {0};

  [[nodiscard]] std::size_t violation_count(
      std::optional<CutOracleDomain> domain = {}) const noexcept;
  /// Largest violation `-(min_gap)` [USD] among the violated records.
  [[nodiscard]] double max_violation(
      std::optional<CutOracleDomain> domain = {}) const noexcept;
  /// One line per violated record, for logs and test messages.
  [[nodiscard]] std::string describe_violations(
      std::size_t max_lines = 20) const;
};

/// Outcome of `check_scene_exchangeability`.
struct SceneExchangeability
{
  /// No difference was found in what could be compared.
  bool exchangeable {true};
  /// The constraint matrices were compared too (false: only bounds,
  /// right-hand sides and objectives — the cells were too large to read
  /// entry by entry).
  bool matrix_checked {true};
  /// First differences found (against the first scene), one line each.
  std::vector<std::string> differences {};
  /// Group of each scene: scenes of one group share the same future (no
  /// difference from the group's first scene); `exchangeable` = one group.
  std::vector<int> group {};
  /// A stop was requested (`ExchangeabilityCheckOptions::stop_requested`)
  /// before the check finished: the verdict above is incomplete.
  bool stopped {false};
  /// (scene, phase, aperture) cells compared against their group's first
  /// scene.
  std::size_t comparisons {0};
  /// Wall time of the check.
  double seconds {0.0};
};

/// How `check_scene_exchangeability` runs.
struct ExchangeabilityCheckOptions
{
  /// A cell above this many `rows x cols` is compared without its matrix
  /// (`matrix_checked = false`).
  std::size_t max_probe_entries {5'000'000};
  /// Aperture data whose source scenario is not one of the planning's.
  const ApertureDataCache* aperture_cache {nullptr};
  /// `full`: every backward aperture; `sample`: at most
  /// `sample_apertures` per phase (first, last, evenly spaced between).
  /// (`off` is the caller's business: the check is not called.)
  ExchangeabilityCheck mode {ExchangeabilityCheck::full};
  std::size_t sample_apertures {3};
  /// Work-pool size factor for the per-phase comparisons
  /// (`make_solver_work_pool`); 0 = serial in the caller's thread.
  double pool_cpu_factor {0.0};
  double pool_memory_limit_mb {0.0};
  /// Polled per (phase, scene): true ends the check early
  /// (`SceneExchangeability::stopped`).
  std::function<bool()> stop_requested {};
  /// Seconds between INFO progress lines (<= 0: none).
  double progress_interval_s {30.0};
  /// Phases compared: `[first_phase, end_phase)`; `end_phase < 0` = up to
  /// the last phase.  The cut-sharing check compares phases 1..T-1; the
  /// shared-root check (`sddp_options.shared_root_phase`) phase 0 only.
  int first_phase {1};
  int end_phase {-1};
  /// Compare each scene on its own data only (no backward aperture
  /// applied): the forward-pass LP.
  bool own_data_only {false};
  /// Compare the future-cost (α / varphi) columns too — bounds and costs,
  /// costs up to the probability ratio — instead of skipping them.
  bool compare_future_cost {false};
};

/**
 * @brief Exact cut-validity checker.
 *
 * Usage:
 * @code
 *   SddpCutOracle oracle(planning_lp, sddp_options);
 *   oracle.capture();                 // read the model from the live LPs
 *   const auto report = oracle.audit();
 *   const double opt = oracle.true_optimum();
 * @endcode
 *
 * `capture()` reads the MODEL (structural rows, aperture variants,
 * state links); `audit()` reads the CUT rows from the live LPs at call
 * time and checks them against the captured model.  Capturing right
 * after a forward pass and auditing after the backward pass therefore
 * checks the cuts against the LPs the forward pass solved.
 */
class SddpCutOracle
{
public:
  SddpCutOracle(PlanningLP& planning_lp,
                const SDDPOptions& sddp_options,
                CutOracleOptions options = {});
  ~SddpCutOracle();
  SddpCutOracle(const SddpCutOracle&) = delete;
  SddpCutOracle& operator=(const SddpCutOracle&) = delete;
  SddpCutOracle(SddpCutOracle&&) noexcept;
  SddpCutOracle& operator=(SddpCutOracle&&) noexcept;

  /// Read the model of every (scene, phase) cell from the live LPs.
  void capture();
  /// Read the model of one cell (e.g. from a forward-phase observer).
  void capture_cell(SceneIndex scene_index, PhaseIndex phase_index);

  /// Size the model store.  Call once before `capture_cell` is used
  /// from several threads (one scene per thread).
  void prepare();

  /// Check every cut row currently installed, and the alpha floors.
  /// With @p iteration_uid only the rows stamped with that iteration
  /// (their `IterationContext`) are checked — the cuts one backward pass
  /// built, against the model captured during its forward pass.
  [[nodiscard]] CutOracleReport audit(std::optional<int> iteration_uid = {});

  /// One-step check at sampled states, for cases too large for
  /// `audit()`.  A row of phase `t` is compared, at every sampled
  /// outgoing state `x`, with the expected value of the phase `t+1` LPs
  /// AS THEY ARE NOW (their own cuts and future-cost floors installed),
  /// every backward aperture solved and weighted over ALL apertures:
  ///
  ///     cut(x) <= sum_a w_a V_hat_{t+1,a}(x)
  ///
  /// A cut built by an exact backward step satisfies it at every state,
  /// and by induction over the phases the cuts that pass underestimate
  /// the true cost-to-go.  Sampled states: the forward trial point seen
  /// at capture time, the low and high corners of the state box and
  /// @p random_samples uniform points of the box (deterministic seed).
  /// The next-phase LPs are cloned and solved; nothing is modified.
  /// The LP coefficients are those of the live LPs at call time, so a
  /// coefficient change between the forward and the backward pass is
  /// NOT seen here (use `audit()` on a forward-captured model for that).
  [[nodiscard]] CutOracleReport audit_one_step(
      std::optional<int> iteration_uid = {}, int random_samples = 4);

  /// Expected cost-to-go of phases `phase_index..T` of the scene at the
  /// incoming state @p state (one physical value per state link of
  /// phase `phase_index - 1`, in registry order — see `state_names`).
  /// In USD; `+inf` when the tail is infeasible at that state.
  [[nodiscard]] double tail_value(SceneIndex scene_index,
                                  PhaseIndex phase_index,
                                  const std::vector<double>& state);

  /// Optimum of the whole tree (all scenes, from phase 0) [USD]: the
  /// value no lower bound may exceed.  NaN when a cell is not modelled
  /// (see `CutOracleReport::skipped`), `+inf` when infeasible.
  [[nodiscard]] double true_optimum();

  /// Labels of the state links leaving @p phase_index (same order as
  /// the `state` vectors).
  [[nodiscard]] std::vector<std::string> state_names(
      SceneIndex scene_index, PhaseIndex phase_index) const;

  /// Physical `[lower, upper]` box of the state links leaving
  /// @p phase_index.
  [[nodiscard]] std::vector<std::pair<double, double>> state_box(
      SceneIndex scene_index, PhaseIndex phase_index) const;

  /// Implied future cost [USD] of one optimality row of the phase at a
  /// state, read from the live LP (for sampled comparisons).  `nullopt`
  /// when the row is not an optimality row the oracle understands.
  [[nodiscard]] std::optional<double> cut_value(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      Index row,
      const std::vector<double>& state);

  /**
   * @brief Do all scenes share the same future from every phase on?
   *
   * The condition under which one scene's cut is valid for another scene
   * (`cut_sharing = one_phi`): for every phase `t >= 1` the scenes' LPs,
   * with each backward aperture applied in turn, are the same LP — same
   * column bounds, row bounds and coefficients in physical units — and
   * their objectives are proportional to the scene probabilities.  Then
   * the folded cost-to-go functions are `V_s(x) = p_s V(x)` with one
   * common `V`, and scene s's cut rescaled by `p_d / p_s` is a valid cut
   * of scene d.
   *
   * Incoming-state and future-cost columns are not compared (they carry
   * trial values and cuts).  A phase without backward apertures is
   * compared on the scenes' own data, so scenes with different inflows
   * are then reported as different.  Call it before the first iteration:
   * the comparison reads the LPs as built.
   *
   * @param max_probe_entries  A cell above this many `rows x cols` is
   *        compared without its matrix (`matrix_checked = false`).
   */
  [[nodiscard]] static SceneExchangeability check_scene_exchangeability(
      PlanningLP& planning_lp,
      const SDDPOptions& sddp_options,
      std::size_t max_probe_entries = 5'000'000,
      const ApertureDataCache* aperture_cache = nullptr);

  /**
   * @brief Same check, with the run options (sampling, parallelism, stop
   *        polling, progress log).
   *
   * Nothing is cloned and no coefficient is read from the solver: each
   * (scene, phase) cell is read once — bounds and costs in one bulk read
   * each, the matrix from gtopt's own model data
   * (`LinearInterface::get_rows_raw`) — and each aperture's writes are
   * captured on the live LP (`LinearInterface::WriteCaptureScope`)
   * instead of being applied to a clone.  A scene is then compared with
   * the group's first scene once on the shared data and, per aperture,
   * only on the entries either aperture writes.  Phases run in parallel
   * on a work pool; the verdict and the difference lines are the same
   * as a serial run.
   */
  [[nodiscard]] static SceneExchangeability check_scene_exchangeability(
      PlanningLP& planning_lp,
      const SDDPOptions& sddp_options,
      const ExchangeabilityCheckOptions& check_options);

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl_;
};

}  // namespace gtopt
