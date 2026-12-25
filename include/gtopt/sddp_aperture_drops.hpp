/**
 * @file      sddp_aperture_drops.hpp
 * @brief     Cross-iteration bookkeeping of dropped (infeasible) apertures
 * @date      2026-11-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * When an aperture LP of the SDDP backward pass is infeasible (or times
 * out / is abandoned / ends non-optimal), `solve_apertures_for_phase`
 * drops it and renormalises the expected cut over the remaining
 * apertures.  On a model without relatively complete recourse (e.g. a
 * hard `efin` with no `efin_cost`) the same aperture is dropped on every
 * iteration: the cut never carries the feasibility signal, the LB
 * freezes, and the bounds can describe a rescaled (typically wetter)
 * distribution instead of the declared one (issue #551).
 *
 * `ApertureDropTracker` records every aperture solve and drop per
 * (scene, phase, aperture) and per iteration so the solver can
 *  - escalate ONE "persistent aperture infeasibility" warning per triple
 *    ("persistent aperture solve failure" when no solve of the streak
 *    proved infeasibility, e.g. time-outs) once it has been dropped in
 *    `warn_after` consecutive iterations;
 *  - report the per-iteration drop count (`SDDPIterationResult::
 *    apertures_dropped`);
 *  - refuse to declare convergence on an iteration whose backward pass
 *    dropped apertures; and
 *  - print an end-of-run aperture summary (`summary()`,
 *    `log_aperture_summary`).
 *
 * Thread-safe: `record` is called concurrently from the per-scene
 * backward-pass tasks.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/// Consecutive iterations an aperture must be dropped before the
/// escalated "persistent aperture infeasibility / solve failure" warning
/// is emitted.
inline constexpr int default_sddp_aperture_drop_warn_after = 3;

/// Number of phases / apertures listed in the end-of-run summary.
inline constexpr std::size_t aperture_summary_top_n = 3;

/// One dropped aperture of a (scene, phase) cell.
struct ApertureDrop
{
  Uid aperture_uid {unknown_uid};
  /// true = proven infeasible; false = other non-optimal outcome (time
  /// limit, abandoned / numerical, non-optimal status).
  bool infeasible {true};
  /// the aperture was proven infeasible and a feasibility cut
  /// replaced it — counted in `fcuts`, NOT as a drop (no streak, no
  /// `apertures_dropped`).
  bool feasibility_cut {false};
  /// a feasibility cut was attempted but could not be built;
  /// the aperture is dropped as usual and also counted in
  /// `fcut_fallbacks`.
  bool fcut_fallback {false};
  /// `aperture_fcut_eps > 0`: the feasibility cut carries a positive
  /// repetition margin (counted in `fcuts_relaxed`).
  bool fcut_relaxed {false};
  /// `aperture_fcut_eps > 0`: the triple reached
  /// `aperture_fcut_max_repeats` and was dropped instead of cut
  /// (counted in `relax_capped`, also a `fcut_fallback`).
  bool relax_capped {false};
  /// `aperture_failure_value`: the failed aperture was valued by its
  /// elastic solve (`valued_elastic`) or its stale cut (`valued_stale`)
  /// and kept at full probability — NOT a drop (no streak, not in
  /// `apertures_dropped`), but still a proven infeasibility for the
  /// repetition counter when `infeasible`.
  bool valued_elastic {false};
  bool valued_stale {false};
  /// `aperture_failure_value = wettest`: the failed aperture's
  /// probability mass was TRANSFERRED onto the next wetter feasible aperture of
  /// its cell (nearest on the wet side of the ordered wetness list) —
  /// "mass_transferred".  Without a feasibility cut it is handled like
  /// `valued_elastic` / `valued_stale` (not a drop); with one
  /// (`feasibility_cut` also set) it still counts as a feasibility cut.
  bool valued_wettest {false};
};

/// How the expected optimality cut of one (scene, phase) cell was built
/// when some of its apertures were dropped (`aperture_drop_weighting`).
enum class ApertureDropCutOutcome : std::uint8_t
{
  none,  ///< no aperture dropped (or a feasibility cut replaced the cell)
  lower_bound,  ///< probability-preserving cut, dropped mass at alpha_min
  skipped,  ///< no optimality cut (`skip_cut`)
  skipped_no_bound,  ///< `lower_bound` without a finite alpha_min → skip
  renormalised,  ///< legacy renormalised cut (possibly invalid), `rcut`
};

/// One (scene, phase, aperture) triple that just crossed the
/// persistent-drop threshold.
struct PersistentApertureDrop
{
  Uid aperture_uid {unknown_uid};
  int consecutive {};  ///< consecutive iterations dropped (== threshold)
  /// A solve of the streak was proven infeasible; false = every one ended
  /// without a proof (time limit / numerical / non-optimal).
  bool infeasible {true};
};

/// What `ApertureDropTracker::record` learned from one cell's drops.
/// A (scene, phase, aperture) triple that switched from drop-and-rescale
/// to feasibility cuts (`aperture_fcut_after_drops`).
struct HardApertureSwitch
{
  Uid aperture_uid {unknown_uid};
  int drops {};  ///< proven-infeasible drops of the triple before the switch
};

struct ApertureDropRecord
{
  /// Triples that switched to feasibility cuts with this record (each one
  /// is reported exactly once over the tracker's lifetime).
  std::vector<HardApertureSwitch> newly_hard {};
  /// Triples that crossed the threshold with this record (each one is
  /// reported exactly once over the tracker's lifetime).
  std::vector<PersistentApertureDrop> newly_persistent {};
  /// True when every dropped aperture of this cell had ALREADY been
  /// escalated before this record — the caller can then demote its
  /// per-cell drop message to avoid flooding the log.
  bool all_already_persistent {false};
};

/// How the expected cuts of the cells with dropped apertures were built
/// (cell counts, `ApertureDropCutOutcome`).
struct ApertureDropCuts
{
  int lower_bound {};  ///< dropped mass charged its per-aperture floor
  int skipped {};  ///< no optimality cut installed
  int renormalised {};  ///< legacy renormalised cut (possibly invalid)

  bool operator==(const ApertureDropCuts&) const = default;
};

/// Aperture solve / drop counts of one iteration.
///
/// All aperture counters (here, in `ApertureSummary`, in
/// `SolverStatusSnapshot` and in `PlanningLP::SddpSummary`) are plain
/// `int`: they are bounded by scenes x phases x apertures x iterations
/// (~1e7 on real cases, far below 2^31).  The whole-solve / cascade
/// totals are summed with `gtopt::add_sat`, so even an out-of-range run
/// saturates at INT_MAX instead of overflowing.
struct ApertureIterationCounts
{
  IterationIndex iteration_index {};
  int solves {};  ///< aperture LPs solved (feasible + dropped)
  int infeasible {};  ///< dropped: proven infeasible
  int failed {};  ///< dropped: time limit / numerical / other
  /// Infeasible apertures replaced by a feasibility cut (not dropped).
  int fcuts {};
  /// Dropped infeasible apertures whose feasibility cut could not be
  /// built (a subset of `infeasible`).
  int fcut_fallbacks {};
  /// `feasibility_cut_reforward`: forward re-runs after aperture
  /// feasibility cuts (PLP "Se resuelven infactibilidades"), of which
  /// `reforwards_full` ran to the last phase and `reforward_failures`
  /// did not reach the end of their window.
  int reforwards {};
  int reforwards_full {};
  int reforward_failures {};
  /// `feasibility_cut_reforward`: (scene, phase) cells whose aperture
  /// solves reached `fact_max_cycles` (PLP FactMXC) and fell back to drop.
  int fcut_capped {};
  /// `aperture_fcut_eps > 0`: feasibility cuts built with a positive
  /// repetition margin, and infeasible apertures dropped because their
  /// triple reached `aperture_fcut_max_repeats`.
  int fcuts_relaxed {};
  int relax_capped {};
  /// `aperture_failure_value`: failed apertures valued (kept, not
  /// dropped) by an elastic solve / a stale per-aperture cut.
  int valued_elastic {};
  int valued_stale {};
  /// `aperture_failure_value = wettest`: failed apertures whose
  /// probability was transferred onto the next wetter feasible aperture of the
  /// cell (with or without a feasibility cut next to it).
  int valued_wettest {};
  /// Cells with dropped apertures whose expected cut was built with the
  /// probability-preserving lower-bound completion
  /// (`aperture_drop_weighting = lower_bound`).
  int lb_cuts {};
  /// Cells with dropped apertures that installed no optimality cut
  /// (`skip_cut`, or `lower_bound` without a finite `alpha_min`).
  int skipped_cuts {};
  /// Cells whose expected cut was renormalised over the feasible
  /// apertures (`renormalise`): possibly invalid cuts installed.
  int renormalised_cuts {};

  [[nodiscard]] constexpr auto dropped() const noexcept -> int
  {
    return gtopt::add_sat(infeasible, failed);
  }

  /// How the expected cuts of the cells with drops were built.
  [[nodiscard]] constexpr auto drop_cuts() const noexcept -> ApertureDropCuts
  {
    return {
        .lower_bound = lb_cuts,
        .skipped = skipped_cuts,
        .renormalised = renormalised_cuts,
    };
  }

  /// Proven-infeasible aperture solves (cut or dropped): PLP's
  /// "Apert Infac" count.
  [[nodiscard]] constexpr auto infeasible_solves() const noexcept -> int
  {
    return gtopt::add_sat(infeasible, fcuts);
  }
};

/// Why a met convergence criterion was refused for aperture reasons:
/// "<d> dropped, <f> aperture fcut(s)", plus "; expected cuts: ..."
/// (`aperture_drop_cuts_text`) when a cut was affected.  Feasibility cuts
/// (`fcuts`) are not drops, so a pass with only fcuts used to print "0
/// aperture(s) infeasible" (internal #1009).
[[nodiscard]] std::string aperture_blocked_text(int dropped,
                                                int fcuts,
                                                const ApertureDropCuts& cuts);

/// What happened to the expected cuts of the cells with dropped
/// apertures, e.g. "expected cuts: 18 skipped (no cut for those cells)";
/// "no expected cut affected" when every count is 0.
[[nodiscard]] std::string aperture_drop_cuts_text(const ApertureDropCuts& cuts);

/// "<n> aperture solve(s) dropped (<i> infeasible, <f> failed: time limit
/// / numerical / non-optimal)": time-limit and other failures are not
/// counted as infeasible.
[[nodiscard]] std::string aperture_drop_kinds_text(
    const ApertureIterationCounts& counts);

/// "s1 p2, s1 p3, ..." of (scene uid, phase uid) cells, at most
/// @p max_cells of them ("(+N more)"); "-" when empty.
[[nodiscard]] std::string aperture_cells_text(
    std::span<const std::pair<uid_t, uid_t>> cells, std::size_t max_cells = 40);

/// (uid, drop count) entry of the summary's top lists.
struct ApertureDropCount
{
  Uid uid {unknown_uid};
  int drops {};
};

/// End-of-solve aperture statistics (`ApertureDropTracker::summary()`).
struct ApertureSummary
{
  int solves {};  ///< aperture LPs solved over the whole solve
  int infeasible {};  ///< dropped as proven infeasible
  int failed {};  ///< dropped for another non-optimal status
  /// Infeasible apertures replaced by a feasibility cut.
  int fcuts {};
  /// Dropped infeasible apertures whose feasibility cut could not be
  /// built (subset of `infeasible`).
  int fcut_fallbacks {};
  /// `feasibility_cut_reforward` totals (see `ApertureIterationCounts`).
  int reforwards {};
  int reforwards_full {};
  int reforward_failures {};
  int fcut_capped {};
  /// `aperture_fcut_eps` totals (see `ApertureIterationCounts`).
  int fcuts_relaxed {};
  int relax_capped {};
  /// `aperture_failure_value`: failed apertures valued (kept, not
  /// dropped) by an elastic solve / a stale per-aperture cut.
  int valued_elastic {};
  int valued_stale {};
  /// `aperture_failure_value = wettest`: failed apertures whose
  /// probability was transferred onto the next wetter feasible aperture of the
  /// cell (with or without a feasibility cut next to it).
  int valued_wettest {};
  /// Expected-cut construction of cells with dropped apertures (see
  /// `ApertureIterationCounts`): lower-bound completed / skipped /
  /// renormalised (possibly invalid) cuts installed.
  int lb_cuts {};
  int skipped_cuts {};
  int renormalised_cuts {};
  /// Distinct (scene, phase, aperture) triples switched from
  /// drop-and-rescale to feasibility cuts (`aperture_fcut_after_drops`).
  int switched_to_hard {};
  int iterations {};  ///< iterations with at least one aperture solve
  /// Distinct (scene, phase, aperture) triples ever dropped.
  int distinct_dropped {};
  /// Distinct triples dropped in the LAST recorded iteration.
  int dropped_in_last_iteration {};
  /// Triples escalated as persistent (dropped `warn_after` consecutive
  /// iterations at least once).
  int persistent {};
  std::optional<ApertureIterationCounts> first {};
  std::optional<ApertureIterationCounts> last {};
  /// Phases / apertures with the most drops (descending, <= top_n each).
  std::vector<ApertureDropCount> top_phases {};
  std::vector<ApertureDropCount> top_apertures {};

  [[nodiscard]] constexpr auto dropped() const noexcept -> int
  {
    return gtopt::add_sat(infeasible, failed);
  }

  /// Dropped share of the aperture solves (0 when nothing was solved).
  [[nodiscard]] constexpr auto dropped_fraction() const noexcept -> double
  {
    return solves > 0
        ? static_cast<double>(dropped()) / static_cast<double>(solves)
        : 0.0;
  }

  /// Feasibility cuts of the last recorded iteration (0 without one).
  [[nodiscard]] constexpr auto fcuts_in_last_iteration() const noexcept -> int
  {
    return last.has_value() ? last->fcuts : 0;
  }

  /// Add another solve's counts (cascade total).  The additive counters
  /// are summed; `last` and `dropped_in_last_iteration` take `other`'s
  /// end state; `first` and the top lists are kept from the first
  /// non-empty solve.
  void accumulate(const ApertureSummary& other);
};

/// `aperture_fcut_eps`: the last feasibility cut of one (scene, phase,
/// aperture), rhs WITHOUT its margin, and its same-cut streak k (0 = it
/// was a new cut; k = its k-th consecutive repeat).
struct ApertureLastFcut
{
  SparseRow cut {};
  int streak {0};
};

class ApertureDropTracker
{
public:
  explicit ApertureDropTracker(
      int warn_after = default_sddp_aperture_drop_warn_after) noexcept
      : m_warn_after_(warn_after < 1 ? 1 : warn_after)
  {
  }

  /// Record one (scene, phase) cell of the backward pass of
  /// `iteration_index`: `n_solves` aperture LPs were solved and `drops`
  /// of them were dropped.  A streak breaks implicitly when an
  /// iteration records no drop for the triple; recording the same
  /// triple twice in one iteration counts it once.
  ApertureDropRecord record(SceneUid scene_uid,
                            PhaseUid phase_uid,
                            IterationIndex iteration_index,
                            int n_solves,
                            std::span<const ApertureDrop> drops);

  /// Convenience overload: every listed aperture proven infeasible and
  /// `n_solves = dropped_apertures.size()` (unit tests).
  ApertureDropRecord record(SceneUid scene_uid,
                            PhaseUid phase_uid,
                            IterationIndex iteration_index,
                            std::span<const Uid> dropped_apertures);

  /// Number of aperture drops recorded for `iteration_index`, summed
  /// over every (scene, phase) cell.
  [[nodiscard]] int drops_in_iteration(IterationIndex iteration_index) const;

  /// Number of infeasible apertures replaced by a feasibility cut at
  /// `iteration_index`, summed over every cell.
  [[nodiscard]] int fcuts_in_iteration(IterationIndex iteration_index) const;

  /// (scene uid, phase uid) of every cell with a dropped aperture at
  /// `iteration_index`, ascending.  Valid for the latest iteration
  /// recorded (a later drop of the triple replaces the earlier one).
  [[nodiscard]] std::vector<std::pair<uid_t, uid_t>> dropped_cells(
      IterationIndex iteration_index) const;

  /// Record one forward re-run after aperture feasibility cuts
  /// (`feasibility_cut_reforward`): @p full = the window ran to the last
  /// phase, @p ok = it reached the end of its window.
  void record_reforward(IterationIndex iteration_index, bool full, bool ok);

  /// Record one (scene, phase) cell that reached `fact_max_cycles`.
  void record_fcut_capped(IterationIndex iteration_index);

  /// Record how the expected cut of one cell with dropped apertures was
  /// built.  Returns true exactly once per tracker lifetime (until
  /// `reset()`): on the first `renormalised` outcome, so the caller can
  /// emit its once-per-run WARNING.
  bool record_drop_cut(IterationIndex iteration_index,
                       ApertureDropCutOutcome outcome);

  /// All counters of `iteration_index` (zero when nothing was recorded).
  [[nodiscard]] ApertureIterationCounts iteration_counts(
      IterationIndex iteration_index) const;

  /// Number of aperture drops recorded for one scene at
  /// `iteration_index`.
  [[nodiscard]] int scene_drops_in_iteration(
      SceneUid scene_uid, IterationIndex iteration_index) const;

  /// Configure the soft→hard switch of `aperture_infeasibility =
  /// feasibility_cut`: a triple becomes "hard" (gets
  /// feasibility cuts) once it has been dropped as proven infeasible
  /// @p after_drops times; 0 (or less) → hard from its first
  /// infeasibility.  nullopt (`drop` mode) → never hard.  Survives
  /// `reset()`.
  void set_hard_after_drops(std::optional<int> after_drops) noexcept
  {
    m_hard_after_ = after_drops.has_value()
        ? std::optional<int> {std::max(0, *after_drops)}
        : std::nullopt;
  }

  /// The configured threshold (nullopt → never hard).
  [[nodiscard]] constexpr auto hard_after_drops() const noexcept
      -> std::optional<int>
  {
    return m_hard_after_;
  }

  /// Apertures of (scene, phase) already switched to feasibility cuts.
  [[nodiscard]] std::vector<Uid> hard_apertures(SceneUid scene_uid,
                                                PhaseUid phase_uid) const;

  /// Proven-infeasible drops recorded for one (scene, phase, aperture).
  [[nodiscard]] int infeasible_drops(SceneUid scene_uid,
                                     PhaseUid phase_uid,
                                     Uid aperture_uid) const;

  /// Proven-infeasible solves recorded for one (scene, phase, aperture)
  /// over the solve, cut or dropped: the repetition counter k of
  /// `aperture_fcut_eps` (0 before the first infeasibility).
  [[nodiscard]] int infeasible_repeats(SceneUid scene_uid,
                                       PhaseUid phase_uid,
                                       Uid aperture_uid) const;

  /// (aperture, k) of every aperture of (scene, phase) with k > 0 —
  /// the read-only snapshot the chunk tasks of one cell use.
  [[nodiscard]] std::vector<std::pair<Uid, int>> infeasible_repeats(
      SceneUid scene_uid, PhaseUid phase_uid) const;

  /// `aperture_fcut_eps`: remember the last (un-margined) feasibility
  /// cut of a triple and its same-cut streak (replaces the previous).
  void record_last_fcut(SceneUid scene_uid,
                        PhaseUid phase_uid,
                        Uid aperture_uid,
                        ApertureLastFcut last);

  /// (aperture, last cut) of every aperture of (scene, phase) that has
  /// one — the read-only snapshot the chunk tasks of one cell use.
  [[nodiscard]] std::vector<std::pair<Uid, ApertureLastFcut>> last_fcuts(
      SceneUid scene_uid, PhaseUid phase_uid) const;

  /// `aperture_failure_value`: remember the last optimality cut of a
  /// triple (replaces the previous), the `stale` value of a later
  /// failure.
  void record_last_value_cut(SceneUid scene_uid,
                             PhaseUid phase_uid,
                             Uid aperture_uid,
                             SparseRow cut);

  /// (aperture, last optimality cut) of every aperture of (scene,
  /// phase) that has one — the read-only snapshot of one cell.
  [[nodiscard]] std::vector<std::pair<Uid, SparseRow>> last_value_cuts(
      SceneUid scene_uid, PhaseUid phase_uid) const;

  /// Infeasible apertures of one scene replaced by a feasibility cut at
  /// `iteration_index` (async per-scene convergence gate).
  [[nodiscard]] int scene_fcuts_in_iteration(
      SceneUid scene_uid, IterationIndex iteration_index) const;

  /// Aperture LPs solved by one scene at `iteration_index` (feasible +
  /// dropped): the denominator of `aperture_drop_tolerance` for the
  /// async per-scene convergence gate.
  [[nodiscard]] int scene_solves_in_iteration(
      SceneUid scene_uid, IterationIndex iteration_index) const;

  /// Number of (scene, phase, aperture) triples escalated as persistent.
  [[nodiscard]] int persistent_count() const;

  /// Total drops recorded over the tracker's lifetime.
  [[nodiscard]] int total_drops() const;

  /// End-of-solve statistics.
  [[nodiscard]] ApertureSummary summary(
      std::size_t top_n = aperture_summary_top_n) const;

  [[nodiscard]] constexpr int warn_after() const noexcept
  {
    return m_warn_after_;
  }

  /// Forget everything (start of a new solve).
  void reset();

private:
  struct Streak
  {
    int last_iteration {-1};
    int consecutive {0};
    bool escalated {false};
    /// Some drop of the current streak was proven infeasible.
    bool infeasible {false};
  };

  using TripleKey = std::tuple<uid_t, uid_t, uid_t>;  // scene, phase, ap
  using SceneIterKey = std::pair<uid_t, int>;  // scene, iteration

  int m_warn_after_;
  mutable std::mutex m_mutex_;
  std::map<TripleKey, Streak> m_streaks_;
  std::map<int, ApertureIterationCounts> m_iteration_counts_;
  std::map<SceneIterKey, int> m_scene_iteration_drops_;
  std::map<SceneIterKey, int> m_scene_iteration_fcuts_;
  std::map<SceneIterKey, int> m_scene_iteration_solves_;
  std::map<uid_t, int> m_phase_drops_;
  std::map<uid_t, int> m_aperture_drops_;
  int m_persistent_count_ {0};
  int m_total_drops_ {0};
  // Soft→hard switch.
  std::optional<int> m_hard_after_ {};
  std::map<TripleKey, int> m_infeasible_drops_;
  /// Proven-infeasible solves per triple (cut or dropped).
  std::map<TripleKey, int> m_infeasible_repeats_;
  /// Last un-margined feasibility cut per triple (`aperture_fcut_eps`).
  std::map<TripleKey, ApertureLastFcut> m_last_fcuts_;
  /// Last per-aperture optimality cut (`aperture_failure_value`).
  std::map<TripleKey, SparseRow> m_last_value_cuts_;
  std::set<TripleKey> m_hard_;
  bool m_renormalised_warned_ {false};
};

/// Log `summary` as a compact INFO block (nothing when no aperture was
/// solved).  `prefix` names the run, e.g. "SDDP" or "Cascade [L1]".
void log_aperture_summary(const ApertureSummary& summary,
                          std::string_view prefix);

}  // namespace gtopt
