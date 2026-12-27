/**
 * @file      sddp_types.hpp
 * @brief     Data types for the SDDP iterative solver
 * @date      2026-04-03
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Contains the configuration, result, and state types used by the SDDP
 * solver.  Extracted from sddp_method.hpp to reduce header size and
 * improve modularity: consumers that only need the types (e.g. monitors,
 * cut I/O, cascade orchestration) can include this lightweight header
 * instead of the full SDDPMethod class definition.
 *
 * Types provided:
 *   - SDDPOptions            — runtime solver configuration
 *   - SDDPIterationResult    — per-iteration convergence data
 *   - PhaseStateInfo         — per-phase alpha / links / cached solution
 *   - ForwardPassOutcome     — forward-pass summary
 *   - BackwardPassOutcome    — backward-pass summary
 *   - SDDPIterationCallback  — observer callback type
 *   - sddp_file namespace   — file naming constants
 *
 * Free functions:
 *   - parse_cut_sharing_mode()
 *   - parse_elastic_filter_mode()
 *   - compute_scene_weights()
 *   - compute_convergence_gap()
 */

#pragma once

#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basis.hpp>
#include <gtopt/basis_slot.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_cut_store_enums.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/state_variable.hpp>

namespace gtopt
{

// Forward declaration for compute_scene_weights()
class PhaseLP;
class SceneLP;
class SimulationLP;
class PlanningLP;

// ─── Cut sharing mode ───────────────────────────────────────────────────────
// CutSharingMode is now defined in <gtopt/sddp_enums.hpp>.
// The generic enum_from_name<CutSharingMode>() replaces the old
// parse_cut_sharing_mode() free function.

/// Parse a cut-sharing mode from a string ("none", "multicut",
/// "markov").
/// Throws `std::invalid_argument` on any other spelling — including
/// the modes REMOVED 2026-07-08 ("accumulate", "broadcast_mean" /
/// "expected", "max"), which get a dedicated removal message plus an
/// ERROR-level log (see `is_removed_cut_sharing_mode_name`).
[[nodiscard]] CutSharingMode parse_cut_sharing_mode(std::string_view name);

// ─── Configuration ──────────────────────────────────────────────────────────

/// File naming patterns for per-scene cut files
namespace sddp_file
{
/// Cut files: the combined file, the versioned one (iteration number), one
/// per scene (scene UID) and the one of an infeasible scene (scene UID).
/// Parquet (typed schema with list<struct<key,val>> coefficients, bit-exact
/// float64), or CSV in a build without Arrow.
#if GTOPT_USE_ARROW
constexpr auto cut_file_extension = ".parquet";
constexpr auto combined_cuts = "sddp_cuts.parquet";
constexpr auto versioned_cuts_fmt = "sddp_cuts_{}.parquet";
constexpr auto scene_cuts_fmt = "scene_{}.parquet";
constexpr auto error_scene_cuts_fmt = "error_scene_{}.parquet";
#else
constexpr auto cut_file_extension = ".csv";
constexpr auto combined_cuts = "sddp_cuts.csv";
constexpr auto versioned_cuts_fmt = "sddp_cuts_{}.csv";
constexpr auto scene_cuts_fmt = "scene_{}.csv";
constexpr auto error_scene_cuts_fmt = "error_scene_{}.csv";
#endif
/// Error LP file pattern for unrecoverable-infeasibility dumps.
/// Arguments, in order: scene UID, phase UID, iteration index.  Written
/// under `SDDPOptions::log_directory` when the forward pass can produce
/// no feasibility cut (phase 0, or relaxed clone still infeasible) AND
/// `SDDPOptions::lp_debug` is true.  Without `lp_debug` the dump is
/// suppressed (each LP can be ~10 MB on a CEN-sized case and a stalled
/// run can emit dozens per iteration).
/// `LinearInterface::write_lp` appends the `.lp` extension.
constexpr auto error_lp_fmt = "error_s{}_p{}_i{}";
/// Debug LP file pattern: scene UID, phase UID, iteration index,
/// attempt counter.  The attempt counter distinguishes successive
/// writes of the same `(scene, phase, iter)` cell under the PLP-style
/// backtracking forward pass — every time the loop re-enters a phase
/// (after a backtrack from p → p-1), the LP snapshot carries the
/// accumulated fcuts installed since the last visit, so a separate
/// file is needed to preserve the chronology.  `attempt=1` is the
/// first visit of that phase in this iteration; subsequent values
/// reflect backtrack re-entries.  Uses `s{}_p{}_i{}_a{}` short form
/// matching `error_lp_fmt`.
constexpr auto debug_lp_fmt = "gtopt_s{}_p{}_i{}_a{}";
/// Debug LP file pattern for aperture clones: scene UID, target phase
/// UID, aperture UID, iteration index.  Used by the aperture backward
/// pass when `lp_debug` is enabled and the current (scene, phase)
/// falls inside the `lp_debug_*_min/max` filter window.  The aperture
/// UID disambiguates the N clones built from the same target phase.
constexpr auto debug_aperture_lp_fmt = "gtopt_aperture_s{}_p{}_a{}_i{}";
/// Debug LP file pattern for backward-pass tgt LPs (one .lp file per
/// `(iter, scene, phase)`) immediately before each
/// `tgt_li.resolve(opts)`.  Captures the LP exactly as the solver
/// sees it (post-`update_lp_for_phase`, post-`apply_post_load_replay`
/// under compress).  Active when `lp_debug=true` AND `lp_debug_passes`
/// includes `backward` (or `all`).  No mode tag in the filename —
/// users that want to diff off↔compress dumps configure two
/// separate `log_directory` paths and diff in bulk.
constexpr auto debug_backward_lp_fmt = "gtopt_backward_s{}_p{}_i{}";
/// Sentinel file name: if this file exists in the output directory, the
/// SDDP solver stops gracefully after the current iteration and saves
/// cuts.  Created externally (e.g. by the webservice stop endpoint).
constexpr auto stop_sentinel = "sddp_stop";
// State-variable column file names were removed (2026-05-14) — the
// per-iter `sddp_state.csv` writer (and its retired `_<iter>` /
// `.json` siblings) had no readers anywhere; policy state is
// reconstructed from the versioned cut files at recovery time.
/// Monitoring API stop-request file name: if this file exists, the solver
/// stops gracefully after the current iteration (same behaviour as the
/// sentinel file).  Written by the webservice soft-stop endpoint as part
/// of the bidirectional monitoring API.  Complements rather than replaces
/// the sentinel mechanism so that external scripts using the raw sentinel
/// still work.  The solver checks: sentinel_file exists || stop_request
/// file exists.
constexpr auto stop_request = "sddp_stop_request.json";
}  // namespace sddp_file

// ─── Alpha (future-cost) variable naming ────────────────────────────────────
//
// Alpha is the method-owned cost-to-go variable added to every phase
// except the last.  It is registered in `sim.state_variables()` like any
// other state variable so that state/cut CSV I/O and cross-level
// resolution treat it uniformly.
//
// `sddp_alpha_lp_class` is the canonical `LPClassName` carrying both
// the PascalCase full_name ("Sddp") and precomputed snake_case
// short_name ("sddp").  `StateVariable::Key::class_name` and
// `StateVarLink::class_name` store `const LPClassName*` pointing at
// this constant (or at another LP class's static `ClassName`) so cut
// builders and AMPL lookups hit the right form without any runtime
// string conversion.  `sddp_alpha_class_name` (string_view) is kept
// as a convenience alias for `SparseRow`/`SparseCol` metadata, which
// store only the PascalCase view.
inline constexpr LPClassName sddp_alpha_lp_class {"Sddp"};
constexpr std::string_view sddp_alpha_class_name =
    sddp_alpha_lp_class.full_name();
constexpr std::string_view sddp_alpha_col_name = "alpha";

/// Variable-name tags for the elastic filter's slack columns added
/// by `relax_fixed_state_variable`.  Carried on `SparseCol` metadata
/// so serialised LPs (`CoinLpIO`, `LinearInterface::write_lp`) emit
/// distinct non-empty column labels — a hard requirement for the
/// COIN LP writer, which replaces every row/col name with generic
/// defaults when it encounters even one unnamed column.
constexpr std::string_view sddp_elastic_sup_col_name = "elastic_sup";
constexpr std::string_view sddp_elastic_sdn_col_name = "elastic_sdn";
/// Slack column added by `apply_fcut_relaxations` on every installed
/// feasibility-cut row of the elastic clone under
/// `elastic_filter_mode = elastic_recursive` (`a_rᵀx + z_r ≥ b_r`, the
/// Füllner–Rebennack §17.2 `+ I z` term).  Distinct from the sup/sdn
/// names so the disposable label dedup never collides.
constexpr std::string_view sddp_elastic_zfc_col_name = "elastic_zfc";

/// Constraint-name tags carried on LP row metadata for each kind
/// of Benders cut emitted by SDDP.  Paired with
/// `sddp_alpha_class_name` so the eager duplicate detector in
/// `LinearInterface::add_row` keys SDDP cuts on
/// `("Sddp", <tag>, uid, IterationContext)` — the tag distinguishes
/// the pass that produced the cut.  Multi-cuts (`mcut`) are the only
/// SDDP cut family tagged with the *source state-variable's* class
/// name instead of `sddp_alpha_class_name`, since each multi-cut row
/// is a per-link bound constraint on a single state variable.
constexpr std::string_view sddp_scut_constraint_name = "scut";
constexpr std::string_view sddp_aperture_cut_constraint_name = "aperture_cut";
constexpr std::string_view sddp_ecut_constraint_name = "ecut";
/// Expected aperture cut built with `aperture_drop_weighting =
/// renormalise` while apertures were dropped: renormalised over the
/// feasible apertures only, so possibly NOT a valid under-estimator of
/// the expected cost-to-go.  Distinct tag so such rows stay
/// identifiable in the LP and in saved cuts.
constexpr std::string_view sddp_rcut_constraint_name = "rcut";
constexpr std::string_view sddp_share_cut_constraint_name = "share_cut";
constexpr std::string_view sddp_bcut_constraint_name = "bcut";
constexpr std::string_view sddp_fcut_constraint_name = "fcut";
constexpr std::string_view sddp_mcut_constraint_name = "mcut";
/// PLP-exact per-link feasibility cut (`elastic_filter_mode =
/// state_repair`, alias `plp`).  Like `mcut`, each row is a
/// single-variable bound constraint on one state variable, so the row
/// is tagged with the *source state variable's* class name rather
/// than `sddp_alpha_class_name`.
constexpr std::string_view sddp_plpcut_constraint_name = "plpcut";
/// Füllner–Rebennack recursive feasibility cut (`elastic_filter_mode
/// = elastic_recursive`).  One aggregated multi-variable row per
/// event, tagged with `sddp_alpha_class_name` like the aggregated
/// `fcut`.
constexpr std::string_view sddp_frcut_constraint_name = "frcut";
/// Aperture feasibility cut (`aperture_infeasibility = feasibility_cut`):
/// an aggregated α-free row built in the backward pass from
/// an elastic clone of an infeasible aperture at phase s and installed on
/// phase s-1 at the iteration boundary.
constexpr std::string_view sddp_afcut_constraint_name = "afcut";

/// Class tags for cuts brought in by the loaders.  Each loader path
/// sets a distinct class_name so mixing loader sources never produces
/// identical metadata:
///   * `sddp_loaded_cut_class_name`   – generic `load_cuts_parquet`
///   * `sddp_boundary_cut_class_name` – `load_boundary_cuts_csv`
/// Both share a single constraint-name constant
/// (`sddp_loaded_cut_constraint_name`) since they describe the
/// same kind of Benders optimality row.  The legacy
/// ``sddp_named_cut_class_name`` ("NamedHs") was retired in 2026-05
/// alongside ``load_named_cuts_csv``.
constexpr std::string_view sddp_loaded_cut_class_name = "Loaded";
constexpr std::string_view sddp_boundary_cut_class_name = "Boundary";
constexpr std::string_view sddp_loaded_cut_constraint_name = "cut";

/// A `(class_name, constraint_name)` pair that identifies the kind
/// of cut a SparseRow represents.  Bundling the two metadata strings
/// makes them move together at every cut-construction site —
/// previously each builder hand-set the two fields independently,
/// which produced subtle mismatches when one rename forgot the
/// other.  All concrete tags are declared as namespace-scope
/// `constexpr CutTag sddp_*_tag` constants below; call sites use
/// `sddp_<x>_tag.apply_to(row)` instead of two assignments.
struct CutTag
{
  std::string_view class_name {};
  std::string_view constraint_name {};

  /// Stamp this tag's identity onto a SparseRow.  Returns the row
  /// reference for fluent chaining at call sites that also set
  /// `variable_uid` / `context` immediately after.
  constexpr auto apply_to(SparseRow& row) const noexcept -> SparseRow&
  {
    row.class_name = class_name;
    row.constraint_name = constraint_name;
    return row;
  }
};

/// SDDP-class cut tags: every Benders cut produced by an SDDP pass
/// is keyed under `(sddp_alpha_class_name, <pass-tag>)` so the eager
/// duplicate detector in `LinearInterface::add_row` distinguishes
/// the seven pass types at the row-metadata level.  These instances
/// replace the `cut.class_name = …; cut.constraint_name = …;` pair
/// at every cut-construction site.
inline constexpr CutTag sddp_scut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_scut_constraint_name,
};
inline constexpr CutTag sddp_fcut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_fcut_constraint_name,
};
inline constexpr CutTag sddp_bcut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_bcut_constraint_name,
};
inline constexpr CutTag sddp_ecut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_ecut_constraint_name,
};
inline constexpr CutTag sddp_rcut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_rcut_constraint_name,
};
inline constexpr CutTag sddp_aperture_cut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_aperture_cut_constraint_name,
};
inline constexpr CutTag sddp_share_cut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_share_cut_constraint_name,
};
inline constexpr CutTag sddp_frcut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_frcut_constraint_name,
};
/// Offset of the `IterationContext::extra` discriminator of aperture
/// feasibility cuts.  Forward-pass feasibility cuts of the same (scene,
/// phase s-1, iteration) use the small `infeas_count` there; the offset
/// keeps both families' `CutKey`s (type, scene, phase, iteration, extra)
/// disjoint in the cut store, and identifies an aperture fcut in a
/// `StoredCut` (`extra >= sddp_afcut_extra_base`).
inline constexpr int sddp_afcut_extra_base = 1 << 20;
/// Sub-offset of the aperture feasibility cuts installed at once by
/// `aperture_infeasibility = feasibility_cut_reforward` (on their own
/// scene, numbered per scene), disjoint from the per-commit numbering of
/// the staged ones (`sddp_afcut_extra_base + n`, n small).
inline constexpr int sddp_afcut_reforward_extra_offset = 1 << 19;
inline constexpr CutTag sddp_afcut_tag {
    .class_name = sddp_alpha_class_name,
    .constraint_name = sddp_afcut_constraint_name,
};

/// Loader-class cut tags: cuts loaded from disk use a distinct
/// class_name per source so a hot-start that mixes loaders produces
/// unique row-metadata keys for the duplicate detector, while sharing
/// the single `sddp_loaded_cut_constraint_name` constraint name (they
/// describe the same kind of optimality row).
inline constexpr CutTag sddp_loaded_cut_tag {
    .class_name = sddp_loaded_cut_class_name,
    .constraint_name = sddp_loaded_cut_constraint_name,
};
/// A loaded FEASIBILITY cut (no α): distinct constraint name, so it never
/// collides with the optimality cut of the same (scene, phase, iteration,
/// extra) on the row-label duplicate detector.
inline constexpr CutTag sddp_loaded_fcut_tag {
    .class_name = sddp_loaded_cut_class_name,
    .constraint_name = sddp_fcut_constraint_name,
};
inline constexpr CutTag sddp_boundary_cut_tag {
    .class_name = sddp_boundary_cut_class_name,
    .constraint_name = sddp_loaded_cut_constraint_name,
};
/// A feasibility row of the boundary-cut file (no α,
/// `FutureCost.load_feasibility_cuts`).
inline constexpr CutTag sddp_boundary_fcut_tag {
    .class_name = sddp_boundary_cut_class_name,
    .constraint_name = sddp_fcut_constraint_name,
};

namespace detail
{
/// Compile-time check: returns true iff @p prefix matches the
/// runtime row label produced by `LabelMaker::make_row_label`,
/// which emits `<lowercase(class_name)>_<constraint_name>_…`.  Used
/// in the `static_assert`s below to pin every `sddp_*_row_prefix`
/// to its `(class_short, constraint_name)` pair so a rename of
/// either constant fails the build instead of silently de-syncing
/// the prefixes from the emitted cut-row labels.
[[nodiscard]] consteval bool prefix_matches(
    std::string_view prefix,
    std::string_view class_short,
    std::string_view constraint) noexcept
{
  if (prefix.size() != class_short.size() + 1 + constraint.size() + 1) {
    return false;
  }
  if (!prefix.starts_with(class_short)) {
    return false;
  }
  if (prefix[class_short.size()] != '_') {
    return false;
  }
  const auto rest = prefix.substr(class_short.size() + 1);
  return rest.starts_with(constraint) && rest[constraint.size()] == '_';
}
}  // namespace detail

/// Row-name prefixes for the four SDDP pass-tagged cut types, for
/// dispatching on row-name shape without re-parsing the
/// (class, constraint) pair.  Each prefix is verified at compile
/// time against the corresponding `sddp_alpha_lp_class.short_name()`
/// + `sddp_<x>_constraint_name` pair via the `static_assert`s below.
constexpr std::string_view sddp_scut_row_prefix {"sddp_scut_"};
constexpr std::string_view sddp_fcut_row_prefix {"sddp_fcut_"};
constexpr std::string_view sddp_bcut_row_prefix {"sddp_bcut_"};
constexpr std::string_view sddp_ecut_row_prefix {"sddp_ecut_"};

static_assert(detail::prefix_matches(sddp_scut_row_prefix,
                                     sddp_alpha_lp_class.short_name(),
                                     sddp_scut_constraint_name));
static_assert(detail::prefix_matches(sddp_fcut_row_prefix,
                                     sddp_alpha_lp_class.short_name(),
                                     sddp_fcut_constraint_name));
static_assert(detail::prefix_matches(sddp_bcut_row_prefix,
                                     sddp_alpha_lp_class.short_name(),
                                     sddp_bcut_constraint_name));
static_assert(detail::prefix_matches(sddp_ecut_row_prefix,
                                     sddp_alpha_lp_class.short_name(),
                                     sddp_ecut_constraint_name));
/// Fixed uid used in the alpha `StateVariable::Key`.  The state-variable
/// map is partitioned by `(scene_index, phase_index)` and there is at
/// most one alpha per cell, so any constant uid disambiguates the key.
/// `Uid{0}` keeps the structured cut-key label as `Sddp:alpha:0`.
constexpr Uid sddp_alpha_uid {0};

/// Bootstrap lower bound on α at iter-0 cold start, in **physical ($)**
/// units.  Divided by `scale_alpha` at the call site.
///
/// Value 0.0 matches the project's pre-existing default (proven across
/// all integration tests).  α has a positive objective coefficient, so
/// without a lower bound the cold-start iter-0 LP would be unbounded;
/// a loose bound (e.g. −1e10) admits negative-cost futures but
/// produces very weak LB estimates that trigger premature stationary
/// convergence in tight-tolerance tests.  α ≥ 0 is a mild bias for
/// problems where future cost is positive (almost all dispatch), and
/// users with net-revenue phases can override via a custom cut.
///
/// A cleaner "lazy α" (create α only at first cut install) was tried
/// and abandoned: it interacted badly with the low-memory cached
/// col_sol/col_cost/col_scales vectors, producing out-of-bounds
/// access in the aperture path and a convergence slowdown on the
/// 3-phase hydro test.  Revisit only with proper cached-vector
/// invalidation work.
constexpr double sddp_alpha_bootstrap_min = 0.0;

/// Floating-point noise floor for the convergence gap.
///
/// SDDP theory says `LB ≤ optimum ≤ UB`, so the gap `(UB-LB)/|UB|`
/// is non-negative at the optimum.  A *tiny* negative gap (e.g.
/// `-1e-16` when `UB ≈ LB` exactly) is just IEEE-754 rounding
/// noise and must NOT trigger the "cuts overshoot the optimum"
/// guard.  A *significant* negative gap (`gap < -kSddpGapFpEpsilon`)
/// IS a real SDDP-theory violation that the convergence checks
/// refuse to declare `[CONVERGED]` on.
///
/// Distinct from `SDDPOptions::convergence_tol` (the user-facing
/// gap tolerance for declaring convergence): `convergence_tol`
/// sets the upper bound of the converged band and may be set to a
/// negative sentinel (e.g. `-1.0`) to disable the primary gap test
/// in favour of the stationary criterion.  `kSddpGapFpEpsilon` is
/// a fixed lower bound for the same band, expressed in absolute
/// terms because IEEE-754 rounding noise on `(UB - LB)/|UB|` for
/// values up to ~1e9 stays comfortably below `1e-9`.
constexpr double kSddpGapFpEpsilon = 1.0e-9;

/// Primary gap convergence predicate: `gap` lies inside the converged
/// band `(-kSddpGapFpEpsilon, convergence_tol)`.
///
/// The band is one-sided on purpose: a gap at or below
/// `-kSddpGapFpEpsilon` means `LB > UB` beyond rounding noise, i.e. the
/// cuts overshoot the optimum, and must not be read as "converged"
/// (otherwise every large negative gap, e.g. `-11.84`, would satisfy
/// `gap < convergence_tol`).  A negative `convergence_tol` empties the
/// band and so disables the gap test.
/// Signed relative gap at or below which a ΔUB-stationary stop logs a
/// note at INFO (LB above UB: expected when the loaded cuts come from a
/// different system — foreign boundary / hot-start base cuts), whatever
/// ``SDDPOptions::stationary_gap_floor`` is.
inline constexpr double kSddpLbAboveUbWarnGap = -0.05;

[[nodiscard]] constexpr bool sddp_gap_converged(double gap,
                                                double convergence_tol) noexcept
{
  return gap < convergence_tol && gap > -kSddpGapFpEpsilon;
}

// ─── Elastic filter mode ────────────────────────────────────────────────────
// ElasticFilterMode is now defined in <gtopt/sddp_enums.hpp>.
// The generic enum_from_name<ElasticFilterMode>() replaces the old
// parse_elastic_filter_mode() free function.

/// Parse an elastic filter mode from a string (backward-compatible
/// wrapper).  Accepts "single_cut" / "cut" (= single_cut), "multi_cut",
/// "chinneck" / "iis" (= chinneck).  Unknown strings — including the
/// retired "backpropagate" — fall back to the default mode (chinneck).
[[nodiscard]] ElasticFilterMode parse_elastic_filter_mode(
    std::string_view name);

// ─── Markov-chain SDDP configuration ────────────────────────────────────────

/// Configuration for `CutSharingMode::markov` (Markov-chain SDDP,
/// opt-in / experimental — `docs/formulation/sddp-markov.md`).
///
/// Each scene `s` is statically assigned a Markov state
/// `state_of_scene[s] ∈ [0, num_states)`; `transition` is the
/// row-major `num_states × num_states` row-stochastic matrix `P`.
/// Every non-terminal scene-LP then carries `num_states` future-cost
/// columns `varphi_0..M-1` (uid = `sddp_alpha_uid + m`), scene-S's
/// backward cut lands on `varphi_{m(S)}` in every scene-LP, and
/// `varphi_{m'}` is priced `w_{s,m'} = p_s·P[m(s)][m'] / pi_{m'}`
/// where `pi_{m'}` is the state's total scene-probability mass
/// (theorem MK1).  Validate with `validate_markov_config` before use.
struct MarkovChainConfig
{
  /// Scene → Markov-state assignment (size = number of scenes, each
  /// value in `[0, num_states)`).  Static per scene (v1).
  std::vector<int> state_of_scene {};
  /// Row-major `num_states × num_states` row-stochastic transition
  /// matrix `P` (rows sum to ≈ 1, entries ≥ 0).
  std::vector<double> transition {};
  /// Number of Markov states `M` (the transition matrix dimension).
  std::size_t num_states {0};

  /// True when no Markov configuration was supplied.
  [[nodiscard]] constexpr bool empty() const noexcept
  {
    return num_states == 0;
  }

  /// Transition probability `P[from][to]` (callers go through
  /// `validate_markov_config` first; the assert catches the one that
  /// forgets).
  [[nodiscard]] double probability(std::size_t from,
                                   std::size_t to) const noexcept
  {
    assert(from < num_states && to < num_states);
    return transition[(from * num_states) + to];
  }

  /// Markov state `m(s)` of the given scene (callers go through
  /// `validate_markov_config` first).  Absorbs the double-cast chain
  /// at the α-routing call sites.
  [[nodiscard]] std::size_t state_of(SceneIndex scene_index) const noexcept
  {
    assert(static_cast<std::size_t>(scene_index) < state_of_scene.size());
    return static_cast<std::size_t>(
        state_of_scene[static_cast<std::size_t>(scene_index)]);
  }
};

/// True when Markov-chain SDDP pricing/routing is in effect: the mode
/// is `markov` AND a non-empty chain configuration is present.  THE
/// single predicate shared by `alpha_col_weights` (pricing) and
/// `register_alpha_variables` (column layout) so the two cannot drift.
[[nodiscard]] constexpr bool markov_active(
    CutSharingMode cut_sharing, const MarkovChainConfig* markov) noexcept
{
  return cut_sharing == CutSharingMode::markov && markov != nullptr
      && !markov->empty();
}

/// Build a `MarkovChainConfig` from the JSON-facing arrays
/// (`SddpOptions::markov_states` / `markov_transition`).  `num_states`
/// is inferred as the integer square root of the transition length;
/// a non-square length yields the raw length preserved so
/// `validate_markov_config` can report it.  No validation here.
[[nodiscard]] MarkovChainConfig make_markov_config(
    std::vector<int> state_of_scene, std::vector<double> transition);

/// Validate a Markov configuration against the scene count: `M ≥ 1`,
/// square transition of matching dimension with finite non-negative
/// entries and row sums within `1e-6` of 1, one assignment per scene,
/// every assignment in range, and every state non-empty (an empty
/// state has zero mass and the `w = p_s·P/pi` pricing divides by it).
/// Returns the error message, or `nullopt` when valid.
[[nodiscard]] std::optional<std::string> validate_markov_config(
    const MarkovChainConfig& markov, std::size_t num_scenes);

/// Per-scene probability mass `p_s` — THE single derivation shared by
/// the M4/MK1 pricing (`alpha_col_weights` → `alpha_unit_cost` /
/// `markov_alpha_weights`) and the resampled forward draw
/// (`sample_forward_realization`).
///
/// Rule: `mass_s = max(SceneLP::probability_factor(), 0)` — negative
/// data is clamped to 0 — and when EVERY scene is degenerate
/// (total ≤ 0) the whole vector falls back to all-ones (uniform).  A
/// single zero-mass scene among positive ones stays 0: it must never
/// be sampled and its folded objective contributes 0.
/// (`compute_scene_weights` keeps its own per-scene feasibility layer
/// on top of raw probabilities — that path masks infeasible scenes,
/// which this pure mass derivation has no business knowing about.)
[[nodiscard]] std::vector<double> scene_probability_masses(
    const SimulationLP& sim);

/// Per-column pricing weights of scene-@p scene_index's LP under
/// `CutSharingMode::markov`: `w_{s,m'} = p_s·P[m(s)][m'] / pi_{m'}`
/// for `m' = 0..M-1` (theorem MK1 in `docs/formulation/sddp-markov.md`
/// §2).  Scene probabilities come from `scene_probability_masses`
/// (single shared derivation); the weights are scale-invariant in the
/// total mass, so no normalization is applied.  A zero-mass state
/// (every assigned scene degenerate) prices its column 0 — the state
/// is unreachable under the folded measure.  Consumed via the
/// mode-aware `alpha_col_weights` accessor, which
/// `register_alpha_variables` (objective pricing) and the forward-pass
/// UB strip both call so the two always agree.
[[nodiscard]] std::vector<double> markov_alpha_weights(
    const SimulationLP& sim,
    const MarkovChainConfig& markov,
    SceneIndex scene_index);

/// Configuration options for the SDDP iterative solver
struct SDDPOptions  // NOLINT(clang-analyzer-optin.performance.Padding)
{
  // ── Convergence policy (single coherent story) ────────────────────────
  //
  // Default: converge when UB stops moving (ΔUB over
  // ``stationary_window`` iters < ``stationary_tol`` = 0.5 %) — the
  // sole signal while stationarity is enabled.  When stationarity is
  // disabled (``stationary_tol <= 0``, ``stationary_window <= 0`` or
  // ``convergence_mode = gap_only``) the run instead stops once the gap
  // enters ``(-kSddpGapFpEpsilon, convergence_tol)``.  Otherwise keep
  // iterating up to ``max_iterations``.
  // The statistical CI test (``convergence_confidence``) is opt-in
  // (default 0) because it is too easily fooled by σ scatter when scene
  // UBs are heterogeneous (e.g. large hydrothermal cases).  ``min_iterations``
  // = 1 is the minimum that still lets the convergence check fire — set higher
  // (e.g. 3) only at noisy bootstrap levels (cascade L0) where the very-first
  // iter's gap is structurally meaningless; cascade L1+ inherit a converged
  // envelope and may legitimately exit on their first qualifying iter.
  //
  // Override individually only when you know what you're doing — the
  // defaults are deliberately consistent so most users never set them.
  int max_iterations {DefaultRef<int> {
      "sddp", "max-iterations"}};  ///< Maximum forward/backward iterations
  int min_iterations {DefaultRef<int> {
      "sddp", "min-iterations"}};  ///< Minimum iterations before convergence
  /// Relative gap tolerance; the stop criterion only when ΔUB
  /// stationarity is disabled (see `stationarity_enabled()`).
  double convergence_tol {DefaultRef<double> {"sddp", "convergence-tol"}};
  double elastic_penalty {DefaultRef<double> {
      "sddp", "elastic-penalty"}};  ///< Penalty for elastic slack variables
  /// Scale for α (0 = auto: max state var_scale).  α itself is a free
  /// variable (no explicit bounds): per-row row-max equilibration on
  /// every Benders cut already controls LP conditioning, and α can
  /// legitimately go negative (net-revenue phases, mid-convergence
  /// cuts that haven't yet tightened LB above zero).
  double scale_alpha {DefaultRef<double> {"sddp", "scale-alpha"}};
  /// Cut sharing mode across scenes.  Two modes remain
  /// (`docs/formulation/sddp-cut-validity.md` §7–§8):
  ///
  ///  * `none` (default): each scene's single α is bounded only by its
  ///    own cuts — the per-scene persistent-path (wait-and-see) lower
  ///    bound, **unconditionally valid** (theorem N1).
  ///  * `multicut`: PLP-faithful per-scenario varphi columns priced at
  ///    the M4 weight `w_r = p_s` (`alpha_col_weights`; = 1/N under
  ///    uniform probabilities); the LB is the lower bound of the
  ///    stagewise-RESAMPLED process with measure `q_r = p_r`, valid for
  ///    any probability vector (theorems M1/M4 — an INFO notes the
  ///    persistent-UB vs resampled-LB process mismatch at SDDP setup
  ///    when probabilities are non-uniform).
  ///
  /// REMOVED 2026-07-08: `accumulate`, `broadcast_mean` (alias
  /// `expected`), and `max` — KNOWN INVALID broadcasts onto the
  /// destination scene's own α that produced compounding LB > UB on
  /// distinct sample paths (the large hydrothermal case regressed at 7225×
  /// before this was diagnosed).  Their names now hard-error at ingestion. See
  /// `test/source/test_sddp_bounds_sanity.cpp` for the regression guards and
  /// `test/source/test_sddp_cut_oracle.cpp` for the extensive-form
  /// certification harness.
  CutSharingMode cut_sharing {
      DefaultRef<CutSharingMode> {"sddp", "cut-sharing-mode"}};
  /// `cut_sharing = one_phi` only: run even WITHOUT backward apertures
  /// (each scene's cuts then describe its own sample path; the start-up
  /// check warns instead of refusing).  For experiments and for the tests
  /// that measure by how much the cuts are off.  Not a JSON option.  A
  /// failed exchangeability check never refuses one_phi (a warning only:
  /// the shared cuts are then an approximation, PLP-like).
  bool one_phi_allow_unexchangeable {false};
  /// Exchangeability check of `one_phi` / `exchangeable`: `input`
  /// (default; groups from the input data, `Scene.exchange_group`),
  /// `full`, `sample` (start-up LP check), `both` or `off`.  See
  /// `ExchangeabilityCheck`.
  ExchangeabilityCheck exchangeability_check {
      DefaultRef<ExchangeabilityCheck> {"sddp", "exchangeability-check"}};
  /// `cut_sharing = exchangeable`: group of each scene, filled at
  /// start-up by the exchangeability check.  A cut is shared inside its
  /// group only.  Empty = every scene in one group.
  std::vector<int> scene_share_groups {};
  /// When shared cuts reach the other scenes (`one_phi` / `exchangeable`).
  /// See `CutSharingSync`.
  CutSharingSync cut_sharing_sync {
      DefaultRef<CutSharingSync> {"sddp", "cut-sharing-sync"}};
  /// Solve phase 0 once for all scenes in the training forward passes
  /// (`auto`, after a start-up identity check) or not (`off`).  See
  /// `SharedRootPhase`.
  SharedRootPhase shared_root_phase {
      DefaultRef<SharedRootPhase> {"sddp", "shared-root-phase"}};

  /// Markov-chain configuration for `cut_sharing = markov` (scene →
  /// state assignment + row-stochastic transition matrix).  Ignored by
  /// every other mode.  Validated by `validate_markov_config` at SDDP
  /// setup; see `docs/formulation/sddp-markov.md`.
  MarkovChainConfig markov {};

  /// Integer-cut mode for backward-pass cells whose LP carries integer
  /// columns (integer expansion modules, unit-commitment binaries):
  ///
  ///  * `none` (default): legacy behaviour, byte-identical.  Pure-LP
  ///    cells emit the certified Theorem-O1 cut; integer-bearing cells
  ///    are UNSOUND (no reduced costs on a MIP — see
  ///    `docs/analysis/investigations/sddp/`
  ///    `sddip_integer_expansion_2026-07.md` §1).
  ///  * `strengthened`: LP-relaxation cut + one-MIP Lagrangian
  ///    intercept (Zou, Ahmed & Sun 2019).  Valid by weak Lagrangian
  ///    duality (Theorem SB1), never looser than the LP cut
  ///    (Corollary SB2); silent LP fallback on MIP failure/timeout.
  IntegerCutsMode integer_cuts {
      DefaultRef<IntegerCutsMode> {"sddp", "integer-cuts-mode"}};

  /// Time limit [s] of the auxiliary Lagrangian MIP of a strengthened
  /// cut (`SddpOptions::strengthened_mip_time_limit`).  nullopt →
  /// historical rule (backward `time_limit` if set, else
  /// `default_strengthened_mip_time_limit`); `> 0` → that limit;
  /// `<= 0` → no limit.  Administrative limit on an auxiliary
  /// sub-solve: on expiry the valid LP-relaxation cut is kept.
  std::optional<double> strengthened_mip_time_limit {};
  static constexpr const auto& default_strengthened_mip_time_limit =
      gtopt::default_strengthened_mip_time_limit;

  /// How terminal/boundary cuts are shared across scenes on the terminal α —
  /// the terminal-phase analogue of `cut_sharing` (resolved from
  /// `SddpOptions::boundary_cut_sharing_mode`, with the legacy
  /// `boundary_cuts_mode` scope as the fallback: separated→per_scene,
  /// combined→shared).  `per_scene` (default) and `multicut` are valid;
  /// `shared` is valid only when the post-horizon value is scenario-identical.
  BoundaryCutSharingMode boundary_cut_sharing {
      DefaultRef<BoundaryCutSharingMode> {"future-cost", "sharing"}};

  /// How to drain in-flight cuts after the aggregate-convergence stop
  /// signal fires in `SDDPMethod::solve_async`.  See `CutDrainMode`
  /// in `sddp_enums.hpp` for the full rationale.  Default `iteration`:
  /// symmetric across scenes, run-to-run reproducible.
  CutDrainMode cut_drain_mode {
      DefaultRef<CutDrainMode> {"sddp", "cut-drain-mode"}};

  /// What a graceful stop leaves of the simulation pass.  See
  /// `StopSimulationMode` in `sddp_enums.hpp`.
  StopSimulationMode stop_simulation_mode {
      DefaultRef<StopSimulationMode> {"sddp", "stop-simulation-mode"}};

  /// What a problem without state variables does (default `auto`: one
  /// simulation pass, no training).  See `StatelessMode` in
  /// `sddp_enums.hpp`.
  StatelessMode stateless_mode {
      DefaultRef<StatelessMode> {"sddp", "stateless-mode"}};

  /// Which backward optimality cuts equal to an installed one are
  /// skipped (default `stateless`).  See `CutDedupMode` in
  /// `sddp_enums.hpp`.
  CutDedupMode cut_dedup {DefaultRef<CutDedupMode> {"sddp", "cut-dedup"}};

  /// How the forward pass samples stochastic scene data:
  ///
  ///  * `persistent` (default): each scene-driver simulates its own
  ///    scenario path at every phase — historical behaviour,
  ///    byte-identical (the resampling code is never entered).
  ///  * `resampled`: per-phase-boundary probability-weighted re-draw
  ///    applied via the bound-only `update_aperture` machinery; the UB
  ///    then estimates the same `q_r = p_r` resampled process the
  ///    multicut LB certifies.  v1: one sampled path per scene-driver
  ///    per iteration, deterministic in (iteration, scene, phase).
  ///
  /// See `ForwardSamplingMode` (sddp_enums.hpp) for the full story.
  ForwardSamplingMode forward_sampling {
      DefaultRef<ForwardSamplingMode> {"sddp", "forward-sampling-mode"}};

  /// Reported lower bound (`sddp_options.lower_bound_mode`, #947):
  /// `best` = running maximum of the master values of this solve,
  /// `last` = current master value.  The raw value is always kept in
  /// `SDDPIterationResult::lower_bound_raw`.
  LowerBoundMode lower_bound_mode {
      DefaultRef<LowerBoundMode> {"sddp", "lower-bound-mode"}};

  /// Elastic filter mode: how the FORWARD pass emits feasibility
  /// cuts when a phase LP is infeasible at the trial state.  Only
  /// the forward pass has an elastic branch; the backward pass
  /// produces optimality cuts exclusively.
  ///   `single_cut` (default): one classical PLP/Birge-Louveaux
  ///                 Benders feasibility cut from row duals of the
  ///                 state-fixing equations at the elastic clone's
  ///                 Phase-1 optimum.  Matches `plp-agrespd.f`.
  ///   `multi_cut` : `single_cut` plus one bound-constraint cut per
  ///                 activated slack variable.
  ///   `chinneck`  : IIS-filtered multi-cut — runs an extra re-fix
  ///                 pass to narrow the cut set to the irreducible
  ///                 infeasible subset of relaxed bounds.  Not
  ///                 re-validated against the row-dual fcut builder
  ///                 introduced in commit 0307c58e.
  ///   `state_repair` (alias `plp`): PLP-exact single-variable cuts
  ///                 from the unit-cost (+0.01·rc tilt) elastic
  ///                 clone — see `ElasticFilterMode::state_repair`
  ///                 in sddp_enums.hpp and
  ///                 `build_plp_feasibility_cuts`.
  ///   `elastic_recursive`: Füllner–Rebennack §17.2–17.3 recursive
  ///                 aggregated cut — installed feasibility-cut rows
  ///                 are elasticized with a `+z` slack in the clone
  ///                 and their intercepts folded into the emitted
  ///                 cut's RHS via the clone optimum V — see
  ///                 `build_elastic_recursive_cut`.
  ElasticFilterMode elastic_filter_mode {
      DefaultRef<ElasticFilterMode> {"sddp", "elastic-mode"}};

  /// PLP `FactEPS` parity tolerance, consumed ONLY under
  /// `elastic_filter_mode = state_repair` (alias `plp`) or
  /// `elastic_recursive` (mirrors PLP `getopts.f` FactEPS, default
  /// 1e-8).  Under `state_repair` it drives all four PLP tolerances
  /// in `build_plp_feasibility_cuts`:
  ///  * ray-zero threshold:   |ray| < fact_eps + 2⁻³⁶  →  ray = 0
  ///  * dx activation filter: |dx| < fact_eps·(|trial| + 1e-8)
  ///                          →  dx = 0 AND ray = 0
  ///  * emission skip:        |ray| ≤ 1e-3·fact_eps·|Σ rhsi| + 2⁻³⁶
  ///  * outward RHS margin:   rhs += fact_eps·|rhs|
  /// Under `elastic_recursive` it drives the σ/ω zero-guard
  /// (|dual| < fact_eps + 2⁻³⁶) and the same outward RHS margin.
  double fact_eps {DefaultRef<double> {"sddp", "fact-eps"}};

  /// PLP `FactMXC` parity, consumed ONLY under
  /// `elastic_filter_mode = state_repair` (alias `plp`) or
  /// `elastic_recursive` (default 500 — the CEN production
  /// runs' setting; PLP's own compiled default is 5000): maximum
  /// solve cycles per (scene, phase) LP within ONE forward pass.
  /// Exceeding it declares the scene infeasible for the iteration,
  /// preventing an infinite cut-retry loop.  The counter resets at
  /// every forward pass, matching PLP's per-iteration cycle counter
  /// (`plp-faseprim.f`).  Complements (does not replace) the
  /// per-scene `forward_max_attempts` total-solves cap.
  int fact_max_cycles {DefaultRef<int> {"sddp", "fact-max-cycles"}};

  /// Write the PLP-style feasibility-cut debug log `gtopt_fcut.log`
  /// to `log_directory` (default: false) — gtopt's analogue of PLP's
  /// `plpfact.log` (gated there by `FactDBL ≥ 1`).  One record per
  /// forward-pass infeasibility event: the `INFEASIBLE` detection
  /// line, the emitted cut coefficients + RHS (physical units), the
  /// `INSTALLED` / `HOLGURAS` / `FAIL` outcome, and `ROLLBACK`
  /// events from `forward_infeas_rollback`.  Works with every
  /// `elastic_filter_mode`.  See `FcutLogWriter` (`fcut_log.hpp`) and
  /// `docs/methods/sddp.md` §5.4.
  bool fcut_log {DefaultRef<bool> {"sddp", "fcut-log"}};

  /// Absolute tolerance for filtering tiny Benders cut coefficients.
  /// Coefficients with |value| < cut_coeff_eps are dropped from the cut.
  /// 0.0 = no filtering (default).
  double cut_coeff_eps {DefaultRef<double> {"sddp", "cut-coeff-eps"}};

  /// Forward-pass infeasibility counter threshold for automatic switching
  /// from single_cut / chinneck-fcut-only to multi_cut.  When the forward
  /// pass has encountered infeasibility at (scene, phase) this many times
  /// without recovery, the elastic branch additionally installs
  /// `build_multi_cuts` bound cuts alongside the Benders fcut.
  ///  = 0  always use multi_cut for any infeasibility (force multi_cut).
  ///  > 0  switch to multi_cut after the counter reaches this threshold.
  ///  < 0  never auto-switch (disabled; use explicit mode only).
  /// Default: 100.  Raised from 10 because `build_multi_cuts` emits
  /// `source_col {<=,>=} dep_val_phys` bound cuts from the Chinneck
  /// Phase-1 LP, whose `dep_val_phys` may exceed the source phase's
  /// physically reachable set (observed on the large hydrothermal case after ~3
  /// iterations: phase 0 gets `reservoir_energy_1 >= 330.33` while its
  /// physical cap is ~207.78 + small inflow).  Keeping the IIS-filtered
  /// fcut alone for longer avoids the structurally-infeasible cuts that
  /// mcut mode can install before the master has found a good trial.
  int multi_cut_threshold {DefaultRef<int> {"sddp", "multi-cut-threshold"}};

  /// Forward-pass backtracking cap: maximum cumulative LP solves per
  /// scene per iteration.  When an elastic branch fires at phase p,
  /// gtopt (PLP-style) installs the feasibility cut on phase p-1 and
  /// BACKTRACKS to phase p-1, re-solving it under the new cut.  If
  /// p-1 is also infeasible, an fcut is installed on p-2 and the
  /// backtrack continues until a feasible phase is reached, after
  /// which the pass resumes forward.  `forward_max_attempts` caps
  /// the total number of solves to prevent an infinite
  /// backtrack/retry loop — when exceeded, the scene is declared
  /// infeasible for this iteration and excluded from UB aggregation.
  /// Matches PLP's `FactMXC` knob in `plp-faseprim.f` (`getopts.f:257`,
  /// default **5000**).  Prior gtopt default was 100 — too tight for
  /// pathological cases whose iter-0 forward pass needs to backtrack
  /// across many phases to build the initial cut set (observed on
  /// the large hydrothermal case: every scene hits 100 before phase 1 master
  /// has enough cuts to be feasible).  Default now matches PLP's 5000.
  int forward_max_attempts {5000};

  /// Scene-level fail-stop forward pass (default: false — this member
  /// and the JSON-resolved `PlanningOptionsLP::sddp_forward_fail_stop`).
  ///
  /// When true, an infeasible phase that produces a feasibility cut on
  /// its predecessor causes the scene's forward pass to STOP for the
  /// current iteration: the fcut is installed on phase p-1, the scene
  /// is marked failed (returned Error → caller sets scene_feasible=0),
  /// and the next iteration starts fresh from p1 with the newly
  /// accumulated cuts (preserved in the global cut store).  Other
  /// scenes continue uninterrupted.  Avoids the iter-0 cascade that
  /// walks back through many stages and produces degenerate cuts.
  ///
  /// When false, restores the legacy PLP-style backtracking forward
  /// pass: after installing the fcut on p-1, `phase_idx` is decremented
  /// and p-1 is re-solved under the new cut.  If p-1 is still
  /// infeasible, a fresh fcut is installed on p-2 and the cascade
  /// continues — bounded by `forward_max_attempts`.  Kept available
  /// for regression tests and academic fixtures that depend on the
  /// cascade dynamics.
  // Default flipped 2026-04-29 — see planning_options_lp.hpp's
  // ``default_sddp_forward_fail_stop`` for rationale.  PLP-style
  // backtracking cascade is the natural-intuition default; the
  // single-fcut-and-exit coordination strategy is opt-in.
  bool forward_fail_stop {DefaultRef<bool> {"sddp", "forward-fail-stop"}};

  /// No-progress stop of the backtracking forward pass (this member and
  /// the JSON-resolved `PlanningOptionsLP::sddp_forward_no_progress_stop`
  /// default to true).  After the feasibility cut of an infeasible
  /// phase p is installed on p-1, the backtrack is pointless when
  ///   * no installed cut row is violated at p-1's trial state (the
  ///     elastic repair needs a state outside the source box, the
  ///     builder clamped the cut to the box edge, and the trial already
  ///     sits there), or
  ///   * p-1 returned a trial state it already returned in this pass
  ///     (a cycle: the cut set did not shrink p-1's feasible region).
  /// Re-solving p-1 then reproduces the same infeasible p, so the scene
  /// is declared infeasible for this iteration with a warning naming
  /// the phase and the state links (trial, required value, box).
  /// false = the legacy loop, bounded only by `forward_max_attempts`.
  bool forward_no_progress_stop {
      DefaultRef<bool> {"sddp", "forward-no-progress-stop"}};

  /// Tolerance snap of a no-progress backtrack (this member and the
  /// JSON-resolved `PlanningOptionsLP::sddp_forward_snap_tol` default to
  /// 1e-6).  When the elastic repair of an infeasible phase p moves every
  /// state link by at most `forward_snap_tol × max(1, |box|)` and no
  /// installed cut row cuts off the trial state of p-1, p is infeasible
  /// only by a solver-tolerance margin (the 2026-12-06 CL-PE s4/s14 p7
  /// events: Junín efin moved by < 5e-4 hm³).  p is then re-solved once,
  /// cold, with its incoming state pinned at the repaired values, before
  /// the no-progress stop may fire.  0 disables the snap.
  double forward_snap_tol {DefaultRef<double> {"sddp", "forward-snap-tol"}};

  /// Forward tolerance accept (this member and the
  /// JSON-resolved `PlanningOptionsLP::sddp_forward_tolerance_factor`
  /// default to 10).  An infeasible phase whose elastic repair V, in
  /// unit-cut units, is at most `max(forward_roundoff_factor · eps ·
  /// |rhs|, forward_tolerance_factor · feasible_eps)` is feasible within
  /// tolerance: no fcut, no backtrack, the phase is re-solved once, cold,
  /// at the elastic solution (incoming state within ±k·feasible_eps of
  /// the clone's, inside the source box).  Colombia s3 p34 (CPLEX): V =
  /// 2.6e-13 at |rhs| = 2569 (roundoff), two V ≈ 1e-8 events (solver
  /// tolerance); the smallest real event was 4.9e-3.
  double forward_tolerance_factor {
      DefaultRef<double> {"sddp", "forward-tolerance-factor"}};
  /// Roundoff factor c of the forward tolerance accept (default 1000).
  double forward_roundoff_factor {
      DefaultRef<double> {"sddp", "forward-roundoff-factor"}};

  /// Inward safety margin of forward feasibility cuts, in units of the
  /// solver feasibility tolerance ε (this member and the JSON-resolved
  /// `PlanningOptionsLP::sddp_fcut_inward_margin` default to 0 = off).  The
  /// cut bound moves inward by `margin × ε × max(1, max_i |π_i|·cs_i)`
  /// (capped at the row's maximum over the state box), so the next
  /// trial state of p-1 lands strictly inside instead of ε short (the
  /// 2026-12-06 CL-BO GWh reservoirs, conversion 0.001, scale 1: the
  /// trial landed 5e-7 GWh short and p cycled).  0 disables.  Off by
  /// default: on a knife-edge case whose ONLY feasible state lies on the
  /// boundary the tightened cut makes p-1 infeasible; the tolerance snap
  /// (`forward_snap_tol`) handles such cycles without moving the cut.
  double fcut_inward_margin {DefaultRef<double> {"sddp", "fcut-inward-margin"}};

  /// Valid per-state multi_cut bounds (this member and the JSON-resolved
  /// `PlanningOptionsLP::sddp_multi_cut_projection` default to true).
  /// A multi_cut row bounds one state at the value the elastic repair
  /// picked; when several states can supply the same shortfall (e.g. two
  /// upstream reservoirs feeding one downstream floor) that bound cuts
  /// off feasible states.  Each bound is replaced by the projection of
  /// the phase's feasible region on the state (`project_multi_cuts`) and
  /// dropped when the projection does not cut off the trial state.
  /// false = the legacy, possibly invalid, bounds.
  bool multi_cut_projection {DefaultRef<bool> {"sddp", "multi-cut-projection"}};

  /// Deepest aggregated feasibility cut (this member and the JSON-
  /// resolved `PlanningOptionsLP::sddp_fcut_deepen` default to true).
  /// The right-hand side of an aggregated forward fcut `π·x ≥ r` is
  /// raised to `min π·x` over the infeasible phase's feasible region with
  /// every incoming state free in its box (`deepen_feasibility_cut`), so
  /// each cut supports that region instead of shaving one vertex.
  bool fcut_deepen {DefaultRef<bool> {"sddp", "fcut-deepen"}};

  /// Skip forward feasibility-cut rows an installed fcut already implies
  /// (this member and the JSON-resolved
  /// `PlanningOptionsLP::sddp_fcut_skip_implied` default to true).  A
  /// predecessor phase solved to its feasibility tolerance (barrier
  /// without crossover) keeps an installed bound only to that tolerance;
  /// the elastic repair of the next phase then re-emits the SAME bound,
  /// whose trial violation is solver noise.  Such a duplicate changes
  /// nothing in the predecessor LP, yet it counted as progress: it hid
  /// the aggregated fallback that carries the real (substitutable)
  /// requirement and the no-progress escalation, and the backtrack
  /// looped (CL-PE Atarjea 2026-12-08: 514 identical rows).  true = the
  /// implied rows are neither installed nor counted (`fcut_row_implied`).
  /// false = the legacy behaviour.
  bool fcut_skip_implied {DefaultRef<bool> {"sddp", "fcut-skip-implied"}};

  /// Cheap cut sign check after each backward pass (this member and the
  /// JSON-resolved `PlanningOptionsLP::sddp_cut_sign_check` default to
  /// true; owner decision 2026-12-22).  Reads the coefficients of the
  /// optimality cuts just stored (O(nnz) per cut, no solve) and warns
  /// when one has a positive slope d(alpha)/d(state) on a volume-like
  /// state (more stored volume -> higher future cost), aggregated per
  /// state with count, max slope and units; one summary line when all
  /// slopes are <= 0, and the totals at the end of the solve.
  /// false = no check, no log line.
  bool cut_sign_check {DefaultRef<bool> {"sddp", "cut-sign-check"}};

  /// Box limit of new feasibility-cut rows (this member and
  /// `PlanningOptionsLP::sddp_fcut_box_check` default to `clip`,
  ///; `fcut_box_clip` in `benders_cut.hpp`). Before a set
  /// of fcut rows is installed on phase p−1, a row no state of p−1's
  /// physical box satisfies is limited to its box maximum, and a set
  /// infeasible over the box (with the fcuts already on p−1) gets each
  /// new bound shifted by its minimal violation.  The part beyond the
  /// box is the physical shortfall: logged as `BOX_CLIPPED`.  `off` =
  /// install the rows unchanged (legacy).
  FcutBoxMode fcut_box_check {
      DefaultRef<FcutBoxMode> {"sddp", "fcut-box-check"}};

  /// LP algorithm of pass 1 of the forward elastic clone (this member
  /// and `PlanningOptionsLP::sddp_elastic_algorithm` default to `dual`,
  /// independent of the forward algorithm). See
  /// `ElasticAlgorithm`.
  ElasticAlgorithm elastic_algorithm {
      DefaultRef<ElasticAlgorithm> {"sddp", "elastic-algorithm"}};

  /// Second solve of the forward elastic clone, warm from pass 1 (this
  /// member and `PlanningOptionsLP::sddp_elastic_second_pass` default to
  /// `dual`). Barrier + crossover locates a tiny repair
  /// V only to its convergence tolerance and picks an arbitrary vertex
  /// of a degenerate dual face; a warm dual simplex gives exact vertex
  /// duals.  `none` = single solve (legacy).  See `ElasticSecondPass`.
  ElasticSecondPass elastic_second_pass {
      DefaultRef<ElasticSecondPass> {"sddp", "elastic-second-pass"}};

  /// Accept the priced elastic repair of a phase at a forward
  /// no-progress point instead of failing the scene (this member and
  /// `PlanningOptionsLP::sddp_forward_accept_elastic` default to
  /// `box_clipped`). See `ForwardAcceptElastic`.
  ForwardAcceptElastic forward_accept_elastic {
      DefaultRef<ForwardAcceptElastic> {"sddp", "forward-accept-elastic"}};

  /// Price of the accepted elastic repair, $ per MWh of the repaired
  /// state energy (`demand_fail_cost`; filled by the planning method).
  double forward_accept_price {1000.0};

  /// Elastic slack price blend (`sddp_options.elastic_energy_alpha` α in
  /// [0, 1], default 1, and `sddp_options.elastic_base_cost` b, unset =
  /// the mean energy factor of the phase's elastic states).  Under
  /// `elastic_cost_model = energy` each elastic slack of a state costs, in
  /// money per physical unit, `max((1 − α) · b · VOLL + α · VOLL · |f_i|,
  /// 1e-3 · b · VOLL)` × cost_factor (VOLL = `demand_fail_cost`, f_i the
  /// state's energy_equivalent_factor; `elastic_value_price`).  α = 1 is the
  /// per-state energy price, α = 0 the uniform price b · VOLL (the `penalty`
  /// model).
  double elastic_energy_alpha {
      DefaultRef<double> {"sddp", "elastic-energy-alpha"}};
  std::optional<double> elastic_base_cost {};

  /// Keep box-edge degenerate duals out of the elastic feasibility cuts
  /// (this member and `PlanningOptionsLP::sddp_fcut_strip_edge_duals`
  /// default to true): a trial parked exactly on its emin / emax is
  /// nudged inside its box in the elastic clone
  /// (`ElasticCostPolicy::edge_nudge`), so its fixing-row dual is the true
  /// sensitivity instead of the slack price.  Without it the previous
  /// phase satisfies the cut by moving a free state that repairs nothing
  /// and the forward pass loops.  false = legacy clone.  Not applied
  /// under `state_repair` (PLP parity).
  bool fcut_strip_edge_duals {
      DefaultRef<bool> {"sddp", "fcut-strip-edge-duals"}};

  /// Cost factor of the elastic slacks on the phase's installed fcut rows
  /// (this member and `PlanningOptionsLP::sddp_fcut_slack_cost_factor`
  /// default to 2): the slack costs `factor × row_scale`, so a cut the
  /// incoming state relieves 1:1 no longer ties with the state slack
  /// (a tie gives a degenerate zero fixing-row dual and no usable fcut).
  /// 1 = legacy.  Applied with `fcut_strip_edge_duals`, not under
  /// `state_repair`.
  double fcut_slack_cost_factor {
      DefaultRef<double> {"sddp", "fcut-slack-cost-factor"}};

  /// Consumed edge-nudge shrink κ (this member and
  /// `PlanningOptionsLP::sddp_fcut_edge_nudge_shrink` default to 0.05,
  ///): when the box-edge nudge eats the whole repair, the
  /// elastic clone is re-solved inside the box with the nudge's free
  /// water scaled to κ × the at-trial repair.  0 = legacy at-trial clone
  /// (degenerate edge duals).  The cut then separates its trial by at
  /// least (1 − 2κ)·V; values are clamped to [0, 0.45].  Applied with
  /// `fcut_edge_dual_mode = nudge | both`.
  double fcut_edge_nudge_shrink {
      DefaultRef<double> {"sddp", "fcut-edge-nudge-shrink"}};

  /// Box-edge dual handling of the elastic fcuts (this member and
  /// `PlanningOptionsLP::sddp_fcut_edge_dual_mode` default to
  /// `nudge`: sparse cut support with both dual simplex
  /// and barrier, where `free_bound` / `rc_strip` can still return the
  /// degenerate bus-balance duals).  See `FcutEdgeDualMode`.  Applied with
  /// `fcut_strip_edge_duals`, not under `state_repair`.
  FcutEdgeDualMode fcut_edge_dual_mode {
      DefaultRef<FcutEdgeDualMode> {"sddp", "fcut-edge-dual-mode"}};

  /// Relative cut-coefficient threshold (`cut_coeff_filter.hpp`; this
  /// member and `PlanningOptionsLP::sddp_cut_coeff_rel_eps` default to
  /// 1e-9).  0 disables the relative rule.
  double cut_coeff_rel_eps {DefaultRef<double> {"sddp", "cut-coeff-rel-eps"}};

  /// Validity-preserving drop of tiny cut coefficients (default true):
  /// a dropped term relaxes the row bound by its worst case over the
  /// column box.  false = the legacy plain drop.
  bool cut_coeff_safe_drop {DefaultRef<bool> {"sddp", "cut-coeff-safe-drop"}};

  /// Per-scene rollback on forward-pass infeasibility.  This member
  /// defaults to false; the JSON-resolved default that the planning
  /// path copies in (`PlanningOptionsLP::sddp_forward_infeas_rollback`)
  /// is true.
  ///
  /// When `true` and a scene S is declared infeasible at iteration k's
  /// forward pass (`scene_feasible[S] == 0`):
  ///   1. Every cut S has accumulated in `m_cut_store_.scene_cuts()[S]`
  ///      is deleted (rows removed from S's LP cells via
  ///      `LinearInterface::delete_rows` + `record_cut_deletion`,
  ///      vector cleared).  Both forward-pass fcuts and earlier
  ///      backward-pass optcuts are dropped — the bad trajectory that
  ///      produced any of them is no longer trusted.
  ///   2. The global stored-cut count is snapshot in
  ///      `m_scene_retry_state_[S].global_cuts_at_last_failure`.
  ///   3. At iteration k+1's forward dispatch, S retries iff the
  ///      global cut count grew (peers contributed cuts via cut sharing
  ///      or their own backward pass).  Otherwise S is "stalled" — and
  ///      if every previously-failed scene is stalled, the run aborts
  ///      with `Error{SolverError, "no recovery path"}` to avoid an
  ///      infinite-loop on degenerate single-scene / no-progress runs.
  ///
  /// When `false` (legacy): cuts S installed on its own bad
  /// trajectory persist across iterations, and the run loops until
  /// `max_iterations` without rollback or stall detection.
  bool forward_infeas_rollback {
      DefaultRef<bool> {"sddp", "forward-infeas-rollback"}};

  /// Cuts the rollback deletes (`all` / `fcuts_only`).  See
  /// `sddp_options.hpp::forward_infeas_rollback_scope`.
  RollbackScope forward_infeas_rollback_scope {
      DefaultRef<RollbackScope> {"sddp", "forward-infeas-rollback-scope"}};

  /// Re-solve target phase t LP at v̂_{t-1} before extracting cut data
  /// (default: true).  When true, cuts on α_t added earlier in this
  /// backward pass (when the loop processed phase t+1) are reflected
  /// in z_t and reduced costs, producing a one-iter-tight Benders
  /// cut on α_{t-1}.  See `SDDPOptions::backward_resolve_target` for
  /// the full rationale and cost analysis.
  bool backward_resolve_target {
      DefaultRef<bool> {"sddp", "backward-resolve-target"}};

  /// Re-solve the source LP after installing an aperture backward cut
  /// (optimality check only; default false).  See
  /// `SddpOptions::aperture_cut_resolve`.
  bool aperture_cut_resolve {DefaultRef<bool> {"sddp", "aperture-cut-resolve"}};

  /// Save cuts after each training iteration (default: true).
  /// When false, cuts are only saved at the end of the solve or on stop.
  bool save_per_iteration {DefaultRef<bool> {"sddp", "save-per-iteration"}};

  /// Save feasibility cuts produced during the simulation pass (default:
  /// false).  When false, only training-iteration cuts are persisted,
  /// ensuring hot-start reproducibility.
  bool save_simulation_cuts {false};

  /// Skip the post-training **simulation pass** entirely (default:
  /// false → sim pass runs).  When `true`, `solve()` returns immediately
  /// after the last training iteration: no final forward pass with
  /// `crossover=true`, no per-cell `SystemLP::write_out()`, no sim-pass
  /// feasibility-cut bookkeeping.
  ///
  /// Set to `true` for **non-final** cascade levels — their sim-pass
  /// output would be overwritten by the next level's sim pass anyway,
  /// and their crossover-quality duals are not consumed by anything
  /// (state-variable targets are read from the last training forward
  /// pass via `svar.col_sol_physical()`, and stored optimality cuts
  /// come from the training backward passes).  See
  /// `CascadePlanningMethod::solve` for the orchestration.  On
  /// large-case scale this saves the ~9 s/cell × 816 cells / 16-way
  /// parallel ≈ 7 min per intermediate level.
  bool skip_simulation_pass {false};

  /// Keep, per cell, the analytic line losses and served demand of the last
  /// forward solve (`SystemLP::capture_demand_losses`).  Set by the cascade
  /// on the level before one with `transition.demand_loss_estimate`.
  bool capture_demand_losses {false};

  /// Global solve timeout in seconds (0 = no timeout).
  /// When non-zero, each forward-pass LP solve is given this time limit;
  /// if exceeded, the LP is saved to a debug file, a CRITICAL message is
  /// logged, and the scene is marked as failed.
  double solve_timeout {0.0};

  /// File path for saving cuts (empty = no save)
  std::string cuts_output_file {};
  /// File path for loading initial cuts (empty = no load / cold start)
  std::string cuts_input_file {};
  /// Directory of the directory hot start (`cut_recovery_mode != none`,
  /// no `cuts_input_file`); empty = the directory of `cuts_output_file`.
  /// Set by simulation mode, which clears `cuts_output_file` (no cut
  /// saving) but still hot-starts from the output cut directory
  ///.
  std::string hot_start_cut_directory {};
  /// Hot-start mode: controls both cut loading and output file handling.
  /// - `none`:    cold start -- no cuts loaded (default)
  /// - `keep`:    load cuts; keep original output file unchanged
  /// - `append`:  load cuts; append new cuts to original file
  /// - `replace`: load cuts; replace original file with all cuts
  HotStartMode cut_recovery_mode {
      DefaultRef<HotStartMode> {"sddp", "cut-recovery-mode"}};

  /// Controls what is recovered from a previous SDDP run:
  /// - `none`:  no recovery (cold start)
  /// - `cuts`:  recover only Benders cuts
  /// - `full`:  recover cuts + state variable solutions (default)
  RecoveryMode recovery_mode {
      DefaultRef<RecoveryMode> {"sddp", "recovery-mode"}};

  /// Caller-supplied lower bound for the iteration index at which this
  /// solver should start counting.  Composed with the hot-start offset
  /// via `std::max`, so hot-start cuts always win when they demand a
  /// higher offset.  Used by CascadePlanningMethod to place each level's
  /// iteration indices in a disjoint global range (avoids in-memory cut
  /// store collisions and gives log lines a globally monotonic index).
  /// Absent = solver starts at iteration 0 (or at the hot-start offset,
  /// whichever is higher).
  std::optional<IterationIndex> iteration_offset_hint {};

  /// Index from which `max_iterations` is counted.  When set, training
  /// stops at `iteration_cap_base + max_iterations - 1` even when a hot
  /// start (loaded cuts) moved the first iteration past the base: the
  /// iterations a resumed run already did count against the cap.  Set
  /// by CascadePlanningMethod on the level `--hot-start` resumes from its
  /// intra-level checkpoint.  Absent = the cap counts from the first
  /// iteration of this solve (a plain SDDP hot start runs
  /// `max_iterations` more).
  std::optional<IterationIndex> iteration_cap_base {};

  /// Path to a sentinel file: if the file exists, the solver stops
  /// gracefully after the current iteration (analogous to PLP's userstop).
  /// All accumulated cuts are saved before stopping.
  std::string sentinel_file {};

  /// A stop request (signal, sentinel or API stop file) seen during the
  /// α / state-link setup cancels it: the remaining cells are skipped and
  /// initialisation returns `ErrorCode::Cancelled`, so the run exits as
  /// stopped before the solve (no iteration, no simulation pass, no
  /// solution output).  The same holds for a stop that arrives after the
  /// setup but before the first iteration.  false: the setup runs to
  /// completion and the run goes on to the simulation pass and the
  /// output (the previous behaviour).  Default: true.
  bool setup_honours_stop {DefaultRef<bool> {"sddp", "setup-honours-stop"}};
  /// `sddp_options.hot_start_cuts_persist`: the cuts of a
  /// directory hot start are stored (saved again, handed over by the
  /// cascade); false = LP rows only (the previous behaviour).
  bool hot_start_cuts_persist {
      DefaultRef<bool> {"sddp", "hot-start-cuts-persist"}};

  /// Which stop / sentinel files are trusted (`ApiStopAuth`, default
  /// `owner`: own regular file, not a symlink, not world-writable,
  /// group-writable only by the user's primary group).
  ApiStopAuth api_stop_auth {DefaultRef<ApiStopAuth> {"sddp", "api-stop-auth"}};

  /// Directory for log and error LP files (default: "logs").
  /// Error LP files for infeasible scenes are saved here.
  std::string log_directory {"logs"};

  /// When true, save a debug LP file for every (iteration, scene, phase)
  /// in the SDDP passes selected by `lp_debug_passes`.
  /// Files land in `log_directory` and are named using
  /// `sddp_file::debug_lp_fmt` (forward) /
  /// `debug_backward_lp_fmt` (backward) /
  /// `debug_aperture_lp_fmt` (aperture).
  bool lp_debug {false};

  /// When true, write an error LP file when a (scene, phase) is infeasible
  /// (independent of `lp_debug`, which gates the per-pass debug dumps).
  bool lp_error {false};

  /// Comma-separated list of SDDP passes whose LP-debug dump is
  /// active when `lp_debug=true`.  Empty / unset selects the legacy
  /// default `"forward,aperture"`.  Tokens (case-insensitive,
  /// comma-separated): `forward`, `backward`, `aperture`, `all`.
  /// Inspected at debug-write time via
  /// `lp_debug_passes_includes(...)` from `lp_debug_passes.hpp` —
  /// kept as a string (rather than parsed enum bitmask) to mirror
  /// the sister field `lp_debug_compression`, which is also a
  /// pass-through JSON string.
  std::string lp_debug_passes {};

  /// Compression format for LP debug files ("gzip" / "uncompressed" / "").
  /// Empty or "uncompressed" means no compression; any other value uses
  /// gzip.
  std::string lp_debug_compression {};

  /// Selective LP debug filters: when set, only save LP files whose
  /// scene/phase UIDs fall within [min, max] (inclusive).
  OptInt lp_debug_scene_min {};
  OptInt lp_debug_scene_max {};
  OptInt lp_debug_phase_min {};
  OptInt lp_debug_phase_max {};

  /// When true, every LP-debug dump is gated on the SDDP method being
  /// in its simulation pass (``m_in_simulation_ == true``).  Training
  /// iterations produce no LP files.  Useful for diagnosing residual
  /// infeasibilities that surface only on the simulation pass after
  /// the training cuts have matured — without flooding the log
  /// directory with hundreds of intermediate iter-N forward LPs that
  /// the training loop already considered "transient" and recovered
  /// from.  Combine with `lp_debug_scene_min/max` and
  /// `lp_debug_phase_min/max` for a tightly scoped capture.
  bool lp_debug_simulation_only {false};

  /// Enable the monitoring API: write a JSON status file after each
  /// iteration and periodically update real-time workpool statistics.
  /// Consumers (e.g. sddp_monitor.py) can poll this file to display
  /// live charts.  Default: true.
  bool enable_api {DefaultRef<bool> {"sddp", "api-enabled"}};

  /// Path for the JSON status file.  If empty, the solver writes to
  /// "<output_directory>/solver_status.json" (derived at solve time from
  /// the PlanningLP options).
  std::string api_status_file {};

  /// Path for the monitoring API stop-request file.  When this file
  /// exists the solver stops gracefully after the current iteration and
  /// saves cuts, exactly like the sentinel_file mechanism.  The file is
  /// written by the webservice soft-stop endpoint as part of the
  /// bidirectional monitoring API.  Use sddp_file::stop_request
  /// ("sddp_stop_request.json") as the filename in the output directory.
  /// Empty = feature disabled.
  std::string api_stop_request_file {};

  /// Interval at which the background monitoring thread refreshes
  /// real-time workpool statistics (CPU load, active workers) in the
  /// status file.
  std::chrono::milliseconds api_update_interval {500};

  /// Number of apertures (hydrological realisations) to solve in each
  /// backward-pass phase.  Each aperture clones the phase LP and updates
  /// the flow column bounds to the corresponding scenario's discharge
  /// values, then solves the clone to obtain an independent Benders cut.
  /// The final cut added to the previous phase is the
  /// probability-weighted average of all aperture cuts (expected cut).
  /// Aperture UIDs for the backward pass.
  ///
  ///  nullopt -- use per-phase `Phase::apertures` or simulation-level
  ///            `aperture_array` (default behaviour).
  ///  empty   -- no apertures; use pure Benders backward pass.
  ///  [1,2,3] -- use exactly these aperture UIDs, overriding per-phase
  ///             sets.
  ///
  /// When a non-empty list is given but no matching `Aperture` definitions
  /// exist in `simulation.aperture_array`, synthetic apertures are built
  /// from scenarios whose UIDs match.
  ///
  /// Note: apertures only update flow column bounds (affluent values).
  /// Other stochastic parameters (demand, generator profiles) are not
  /// updated.  State variable bounds remain fixed at the forward-pass
  /// trial values.
  std::optional<std::vector<Uid>> apertures {};

  /// First-N selector applied to each phase's `Phase::apertures` list.
  ///
  /// - `nullopt`  – no truncation; use the full per-phase list (default).
  /// - `0`        – no apertures (pure Benders).
  /// - `N > 0`    – take `Phase::apertures.first(N)` per phase.
  ///
  /// Pairs with the wettest-first sort applied by `plp2gtopt` to
  /// `Phase::apertures`: `num_apertures = N` picks the N wettest
  /// apertures per phase.  Each cascade level can override this value
  /// (e.g. L0 = 4, L1 = 8, L2 absent → all).
  ///
  /// `apertures` and `num_apertures` compose: truncation happens on
  /// `Phase::apertures` first, then each surviving UID is resolved
  /// against the (possibly whitelisted) aperture pool.
  std::optional<int> num_apertures {};

  /// True unless the backward apertures are switched off explicitly:
  /// `apertures = []` or `num_apertures = 0` (documented as "no
  /// apertures", i.e. the deterministic Benders backward pass).  Whether
  /// an aperture pool exists at all is decided later by
  /// `resolve_effective_apertures`.
  [[nodiscard]] constexpr bool apertures_requested() const noexcept
  {
    return (!apertures.has_value() || !apertures->empty())
        && num_apertures.value_or(-1) != 0;
  }

  /// Selection rule used by `num_apertures` to pick a subset from
  /// each phase's `Phase::apertures` list.
  ///
  /// - `strata` (default since 1.5.0): N quantile ranges of the wetness
  ///   order with their own probabilities, median representatives moved
  ///   wetter only as needed, never drier than the whole list (`stride`
  ///   when the phase has no energies).
  /// - `head`: first N entries = N wettest per phase.
  /// - `stride`: N entries spread over the wetness order, wettest and
  ///   driest included.
  ///
  /// See `ApertureSelectionMode` for details.  Ignored when
  /// `num_apertures` is `nullopt` or ≥ the per-phase list length.
  ApertureSelectionMode aperture_selection_mode {
      DefaultRef<ApertureSelectionMode> {"sddp", "aperture-selection-mode"}};

  /// Quantile selection (`sddp_options.aperture_quantile`): when set
  /// (with `num_apertures`), the N entries nearest this exceedance
  /// probability of the wettest → driest per-phase list are kept and
  /// `aperture_selection_mode` is ignored (0.10 = the P10 hydrology).
  std::optional<double> aperture_quantile {};

  /// Order in which the selected apertures of a (scene, phase) are
  /// solved (the warm chain): `reverse` (default, `Phase::apertures`
  /// backwards), `given`, `uid`.  See `ApertureSolveOrder`.
  ApertureSolveOrder aperture_solve_order {
      DefaultRef<ApertureSolveOrder> {"sddp", "aperture-solve-order"}};

  /// Treatment of `Stage.dependent_hydrology` stages in the backward
  /// apertures: `apertures` (default) re-draws only the flows marked
  /// `Flow.independent_hydrology` there; `persistent` also prices only
  /// the scene's own future-cost column on a dependent phase (PLP);
  /// `off` ignores the stage flag.
  /// See `DependentHydrologyMode`.
  DependentHydrologyMode dependent_hydrology_mode {
      DefaultRef<DependentHydrologyMode> {"sddp", "dependent-hydrology-mode"}};

  /// Timeout in seconds for individual aperture LP solves in the backward
  /// pass.  When an aperture LP exceeds this time, it is treated as
  /// infeasible (skipped), a WARNING is logged, and the solver continues
  /// with the remaining apertures.  0 = no timeout (default).
  double aperture_timeout {DefaultRef<double> {"sddp", "aperture-timeout"}};

  /// Adaptive warm aperture time-out: k x the cell's cold barrier +
  /// crossover time, capped by `aperture_timeout` (0 = off).  See
  /// `sddp_options.hpp::aperture_timeout_barrier_factor`.
  double aperture_timeout_barrier_factor {
      DefaultRef<double> {"sddp", "aperture-timeout-barrier-factor"}};

  /// Warm aperture time-outs of a (scene, phase) cell after which its
  /// apertures go straight to barrier + crossover (0 = off).  See
  /// `sddp_options.hpp::aperture_barrier_after_timeouts`.
  int aperture_barrier_after_timeouts {
      DefaultRef<int> {"sddp", "aperture-barrier-after-timeouts"}};

  /// Shortest adaptive warm aperture time-out [s].  See
  /// `sddp_options.hpp::aperture_timeout_floor`.
  double aperture_timeout_floor {
      DefaultRef<double> {"sddp", "aperture-timeout-floor"}};

  /// One warm dual try per backward pass for a cell on barrier.  See
  /// `sddp_options.hpp::aperture_barrier_reset`.
  bool aperture_barrier_reset {
      DefaultRef<bool> {"sddp", "aperture-barrier-reset"}};

  /// Save LP files for infeasible apertures to log_directory (default:
  /// false).
  bool save_aperture_lp {DefaultRef<bool> {"sddp", "save-aperture-lp"}};

  /// Use the manual `clone_from_flat` route for aperture clones instead
  /// of the backend's native `clone()` (`CPXcloneprob`).  Manual route
  /// uses only env-local solver calls and does NOT acquire
  /// `s_global_clone_mutex`, so 80 aperture clones can be built in
  /// parallel rather than one-at-a-time under the lock.  Pre-condition:
  /// the source phase LP must hold a decompressed `FlatLinearProblem`
  /// snapshot (typical for `low_memory_mode = compress` SDDP runs).
  /// When the pre-condition is not met, the call site falls back to
  /// the native route.  This member defaults to false; the JSON-resolved
  /// default the planning path copies in
  /// (`PlanningOptionsLP::sddp_aperture_use_manual_clone`) is true.
  bool aperture_use_manual_clone {
      DefaultRef<bool> {"sddp", "aperture-use-manual-clone"}};

  /// Under low_memory_mode = off, release each solver backend after its solve
  /// and rebuild it from an uncompressed flat-LP snapshot on the next visit,
  /// warm-starting from the saved basis (false: keep every LP live for the
  /// whole run, the previous default). Under compress backends are always
  /// released. Default: true.
  bool release_backends {DefaultRef<bool> {"sddp", "release-backends"}};

  /// Free the CPLEX / Gurobi / MindOpt copy-out getter scratch after each solve
  /// under low_memory = off (false: keep it, the previous behaviour). Default:
  /// true.
  bool free_solver_scratch {DefaultRef<bool> {"sddp", "free-solver-scratch"}};

  /// Release each low-memory backend right after alpha registration (false:
  /// keep it live until the post-initialisation sweep, the previous behaviour).
  /// Default: true.
  bool release_after_alpha {DefaultRef<bool> {"sddp", "release-after-alpha"}};

  /// Under low_memory = compress, share the cells' scale metadata (column /
  /// row scale vectors, objective scale types) between the scenes of a phase
  /// through the snapshot dedup registry (false: one private copy per cell,
  /// the previous behaviour).  A cell is handed back to the shared copy
  /// after the setup, right after each per-cell release of every pass, and
  /// in the end-of-iteration sweep.  Same values either way.  Default: true.
  bool share_cell_scales {DefaultRef<bool> {"sddp", "share-cell-scales"}};

  /// How backward-pass apertures are grouped into work-pool tasks
  /// (`per_scene` / `per_aperture` / `chunked`).  `nullopt` = not set →
  /// `per_scene` unless the legacy integer `aperture_chunk_size` selects
  /// another mode.  Resolved once at SDDPMethod setup by
  /// `resolve_aperture_chunk()` (`sddp_aperture.hpp`); the resolved
  /// grouping is exposed via `SDDPMethod::aperture_chunk_mode()` /
  /// `aperture_chunk_size()` and these input fields are left untouched.
  /// See `sddp_options.hpp::aperture_chunk_mode` for the JSON-facing
  /// documentation.
  std::optional<ApertureChunkMode> aperture_chunk_mode {};

  /// Apertures per task for `aperture_chunk_mode = chunked` (`0` =
  /// unset).  With the mode unset, the legacy integer encoding still
  /// selects it (deprecated): `0` → per_scene (default), `-1` →
  /// per_scene, `1` → per_aperture, `K > 1` → chunked K.
  int aperture_chunk_size {DefaultRef<int> {"sddp", "aperture-chunk-size"}};

  /// Aperture solve / cut-recovery mode: `cold` (barrier + crossover,
  /// vertex reduced-cost cuts), `warm` (warm simplex off the resident
  /// chunk basis; default), `reduced_cost` (barrier without crossover,
  /// interior-point reduced-cost cuts), `dual_shared` (representative
  /// solve + Infanger–Morton dual-shared synthesis), or `screened`
  /// (`dual_shared` + exact re-solve of the top `aperture_screen_count`
  /// cuts by |correction|).  See
  /// `sddp_options.hpp::aperture_solve_mode` for the full rationale.
  ApertureSolveMode aperture_solve_mode {
      DefaultRef<ApertureSolveMode> {"sddp", "aperture-solve-mode"}};

  /// Number of dual-shared aperture cuts re-solved exactly under
  /// `aperture_solve_mode = screened` (picked by largest |intercept
  /// correction|).  Ignored by every other mode.  Default: the shared
  /// `default_sddp_aperture_screen_count` constant (sddp_enums.hpp).
  /// See `sddp_options.hpp::aperture_screen_count`.
  int aperture_screen_count {DefaultRef<int> {"sddp", "aperture-screen-count"}};

  /// Seed each iteration's first backward aperture from the previous
  /// iteration's first-aperture basis (dual warm start).  Orthogonal to
  /// `aperture_solve_mode`; acts for every basis-capable (vertex) mode
  /// — i.e. all modes except `reduced_cost`, which has no basis to
  /// capture.  Default false.  See
  /// `sddp_options.hpp::aperture_seed_basis`.
  bool aperture_seed_basis {DefaultRef<bool> {"sddp", "aperture-seed-basis"}};

  /// Keep solver presolve on for the warm aperture re-solves (apertures
  /// 2..N of a chunk and seeded first solves).  Default false.  See
  /// `sddp_options.hpp::aperture_warm_presolve`.
  bool aperture_warm_presolve {
      DefaultRef<bool> {"sddp", "aperture-warm-presolve"}};

  /// Re-evaluate the volume-dependent LP coefficients before the backward
  /// pass of the same iteration (legacy).  Default false: the backward /
  /// aperture LPs keep the forward's coefficients.  See
  /// `sddp_options.hpp::backward_update_lp`.
  bool backward_update_lp {DefaultRef<bool> {"sddp", "backward-update-lp"}};

  /// Solve identical backward apertures once, with the summed weight of
  /// the copies, and report phases whose aperture list repeats a
  /// hydrology.  See `sddp_options.hpp::aperture_dedup`.
  bool aperture_dedup {DefaultRef<bool> {"sddp", "aperture-dedup"}};

  /// Handling of a proven-infeasible backward aperture:
  /// `feasibility_cut` (default; elastic fcut on phase s-1, committed at
  /// the iteration boundary, drop fallback when no cut can be built),
  /// `feasibility_cut_reforward` (PLP fasedual: fcut installed at once,
  /// re-forward, re-solve) or `drop` (renormalise, 1.2.0 behaviour).  See
  /// `sddp_options.hpp::aperture_infeasibility`.
  ApertureInfeasibilityMode aperture_infeasibility {
      DefaultRef<ApertureInfeasibilityMode> {"sddp", "aperture-infeasibility"}};

  /// Install each aperture feasibility cut on every scene (synchronous
  /// path only).  Default false.  See
  /// `sddp_options.hpp::aperture_fcut_sharing`.
  bool aperture_fcut_sharing {
      DefaultRef<bool> {"sddp", "aperture-fcut-sharing"}};

  /// `aperture_fcut_sharing`: group of each scene, filled at start-up by
  /// the exchangeability check.  A feasibility cut is copied only to the
  /// scenes of its source scene's group.  Empty = every scene in one
  /// group.
  std::vector<int> aperture_fcut_share_groups {};

  /// Proven-infeasible drops per (scene, phase, aperture) before that
  /// aperture switches to feasibility cuts (0 → immediately).  See
  /// `sddp_options.hpp::aperture_fcut_after_drops`.
  int aperture_fcut_after_drops {
      DefaultRef<int> {"sddp", "aperture-fcut-after-drops"}};

  /// Margin step of repeated aperture feasibility cuts: the k-th
  /// repetition of a (scene, phase, aperture) raises the cut rhs by
  /// k·eps·max(1, |rhs|) (the rhs already holds the repair).  0 = off.
  /// See `sddp_options.hpp::aperture_fcut_eps`.
  double aperture_fcut_eps {DefaultRef<double> {"sddp", "aperture-fcut-eps"}};

  /// Feasibility cuts per (scene, phase, aperture) under
  /// `aperture_fcut_eps > 0`; -1 = auto = 2·(state variables).  See
  /// `sddp_options.hpp::aperture_fcut_max_repeats`.
  int aperture_fcut_max_repeats {
      DefaultRef<int> {"sddp", "aperture-fcut-max-repeats"}};

  /// Normalised distance under which a new aperture feasibility cut
  /// repeats the previous one (only repeats are relaxed).  See
  /// `sddp_options.hpp::aperture_fcut_repeat_tol`.
  double aperture_fcut_repeat_tol {
      DefaultRef<double> {"sddp", "aperture-fcut-repeat-tol"}};

  /// Proven infeasibilities of an aperture from which it is dumped under
  /// `aperture_fcut_eps > 0`; -1 = auto = floor(state variables / 2) + 1,
  /// 0 = off.  See `sddp_options.hpp::aperture_fcut_dump_after`.
  int aperture_fcut_dump_after {
      DefaultRef<int> {"sddp", "aperture-fcut-dump-after"}};

  /// Largest infeasible share of an iteration's aperture solves that
  /// still lets a convergence stop through (0 = strict).  See
  /// `sddp_options.hpp::aperture_drop_tolerance`.
  double aperture_drop_tolerance {
      DefaultRef<double> {"sddp", "aperture-drop-tolerance"}};

  /// Expected cut of a cell with dropped apertures: `lower_bound`
  /// (default; Σ_F pₖcₖ + Σ_D pₖ·alpha_min, `skip_cut` without a finite
  /// `alpha_min`), `skip_cut` or `renormalise` (legacy, possibly
  /// invalid).  See `sddp_options.hpp::aperture_drop_weighting`.
  ApertureDropWeighting aperture_drop_weighting {
      DefaultRef<ApertureDropWeighting> {"sddp", "aperture-drop-weighting"}};

  /// Which failed backward apertures get their LP dumped to
  /// `<log_directory>/aperture_failures/`.  See
  /// `sddp_options.hpp::aperture_failure_dump`.
  ApertureFailureDump aperture_failure_dump {
      DefaultRef<ApertureFailureDump> {"sddp", "aperture-failure-dump"}};

  /// Aperture-failure dump cap per run (also the separate cap of the
  /// infeasibility-loop dumps).  See
  /// `sddp_options.hpp::aperture_failure_dump_max`.
  int aperture_failure_dump_max {
      DefaultRef<int> {"sddp", "aperture-failure-dump-max"}};

  /// Optimality cut of a cell whose infeasible apertures produced
  /// feasibility cuts.  See `sddp_options.hpp::aperture_fcut_cell_cut`.
  ApertureFcutCellCut aperture_fcut_cell_cut {
      DefaultRef<ApertureFcutCellCut> {"sddp", "aperture-fcut-cell-cut"}};

  /// Value of an aperture that stays failed (wettest / drop_weighting /
  /// elastic / stale).  See `sddp_options.hpp::aperture_failure_value`.
  ApertureFailureValue aperture_failure_value {
      DefaultRef<ApertureFailureValue> {"sddp", "aperture-failure-value"}};

  /// Retry of an abandoned / non-optimal aperture solve.  See
  /// `sddp_options.hpp::aperture_rescue`.
  ApertureRescueMode aperture_rescue {
      DefaultRef<ApertureRescueMode> {"sddp", "aperture-rescue"}};

  /// Handling of a timed-out aperture solve (`elastic` = elastic filter
  /// with barrier + crossover, `none` = drop).  See
  /// `sddp_options.hpp::aperture_timeout_retry`.
  ApertureTimeoutRetry aperture_timeout_retry {
      DefaultRef<ApertureTimeoutRetry> {"sddp", "aperture-timeout-retry"}};

  /// Infeasibility-loop dump threshold (-1 = auto ceil(factor·M), 0 =
  /// off, N > 0 = explicit).  See
  /// `sddp_options.hpp::infeasibility_dump_after`.
  int infeasibility_dump_after {
      DefaultRef<int> {"sddp", "infeasibility-dump-after"}};

  /// k of the auto loop threshold.  See
  /// `sddp_options.hpp::infeasibility_dump_factor`.
  double infeasibility_dump_factor {
      DefaultRef<double> {"sddp", "infeasibility-dump-factor"}};

  /// Loop dumps kept per key.  See
  /// `sddp_options.hpp::infeasibility_dump_keep`.
  int infeasibility_dump_keep {
      DefaultRef<int> {"sddp", "infeasibility-dump-keep"}};

  /// Size cap of all loop dumps of a run, MiB.  See
  /// `sddp_options.hpp::infeasibility_dump_max_mb`.
  int infeasibility_dump_max_mb {
      DefaultRef<int> {"sddp", "infeasibility-dump-max-mb"}};

  /// Conflict refiner output in infeasibility-loop dumps.  See
  /// `sddp_options.hpp::infeasibility_dump_iis`.
  bool infeasibility_dump_iis {
      DefaultRef<bool> {"sddp", "infeasibility-dump-iis"}};

  /// Iterations (from the first of this solve) whose aperture re-forward
  /// covers phases s-1..s only; later ones re-forward to the last phase
  /// (`feasibility_cut_reforward`, PLP DualFactIter).  See
  /// `sddp_options.hpp::aperture_fcut_reduced_iterations`.
  int aperture_fcut_reduced_iterations {
      DefaultRef<int> {"sddp", "aperture-fcut-reduced-iterations"}};

  /// State links kept in the aggregated forward-pass feasibility cut
  /// (`build_feasibility_cut_physical`): `all` (default,
  /// valid with coupled reservoirs) or `plp` (PLP parity: also drop links
  /// whose slack barely moved).  See `sddp_options.hpp::feasibility_cut_links`.
  FeasibilityCutLinks feasibility_cut_links {
      DefaultRef<FeasibilityCutLinks> {"sddp", "feasibility-cut-links"}};

  /// Cross-pass simplex-basis warm-start reuse between the forward and
  /// backward passes.  Default `off`.  See `sddp_options.hpp::basis_cross_mode`
  /// and `BasisCrossMode` for the full rationale.
  BasisCrossMode basis_cross_mode {
      DefaultRef<BasisCrossMode> {"sddp", "basis-cross-mode"}};

  /// Solver parameter profile of a seeded forward solve.  Default `warm`
  /// (dual simplex off the seed basis).  See
  /// `sddp_options.hpp::forward_param_profile` / `ForwardParamProfile`.
  ForwardParamProfile forward_param_profile {
      DefaultRef<ForwardParamProfile> {"sddp", "forward-param-profile"}};

  /// Warm forward guard: a cell whose warm forward solves are slower than
  /// this factor times its last cold forward solve, twice in a row, solves
  /// its next forward cold (no seed).  <= 0 = off.  See
  /// `sddp_options.hpp::forward_warm_fallback_ratio` and
  /// `sddp_forward_crossover.hpp::forward_warm_guard_note`.
  double forward_warm_fallback_ratio {
      DefaultRef<double> {"sddp", "forward-warm-fallback-ratio"}};

  /// Seed basis of the first solve of each backward aperture chain.
  /// Default `auto` (the previous first-aperture basis under
  /// aperture_seed_basis, else the forward basis).  See
  /// `sddp_options.hpp::backward_seed_source` / `BackwardSeedSource` and
  /// `sddp_backward_seed.hpp`.
  BackwardSeedSource backward_seed_source {
      DefaultRef<BackwardSeedSource> {"sddp", "backward-seed-source"}};

  /// Backward warm guard: a cell whose seeded backward chain starts are
  /// slower than this factor times its last cold start (or its cold
  /// forward solve), twice in a row, starts its next chain cold.  <= 0 =
  /// off (default).  See `sddp_backward_seed.hpp::backward_warm_guard_note`.
  double backward_warm_fallback_ratio {
      DefaultRef<double> {"sddp", "backward-warm-fallback-ratio"}};

  /// Training forward pass crosses over because a (vertex) simulation
  /// pass follows.  Default true (the 2026-12-06 coupling); false =
  /// barrier without crossover unless a vertex is consumed.  See
  /// `sddp_options.hpp::forward_crossover_with_simulation`.
  bool forward_crossover_with_simulation {
      DefaultRef<bool> {"sddp", "forward-crossover-with-simulation"}};

  /// Mixed LP algorithm schedule: from this training iteration on
  /// (counted per run, i.e. per cascade level) both passes solve with
  /// `algorithm_after_switch` + `advanced_basis`, warm-started from the
  /// saved per-cell bases.  0 = off (default).  See
  /// `sddp_options.hpp::algorithm_switch_iteration` and
  /// `sddp_algorithm_switch.hpp`.
  int algorithm_switch_iteration {
      DefaultRef<int> {"sddp", "algorithm-switch-iteration"}};

  /// LP algorithm after the switch.  Default `dual`.
  LPAlgo algorithm_after_switch {
      DefaultRef<LPAlgo> {"sddp", "algorithm-after-switch"}};

  /// Simulation-vs-training upper bound check.  Default
  /// `warn_and_unconverge`.  See `SimulationUbCheck`.
  SimulationUbCheck simulation_ub_check {
      DefaultRef<SimulationUbCheck> {"sddp", "simulation-ub-check"}};

  /// Enable warm-start optimizations for SDDP resolves (forward pass,
  /// backward pass, apertures, elastic filter).  When true, resolves use
  /// dual simplex + no presolve, pivoting from the saved forward-pass
  /// solution.  Especially important when the initial solve uses barrier
  /// (the default).
  bool warm_start {true};

  /// Maximum number of retained cuts per (scene, phase) LP after pruning.
  /// 0 = unlimited (default, no pruning).  When non-zero, at every
  /// cut_prune_interval iterations the solver removes inactive cuts
  /// (|dual| < prune_dual_threshold) until at most max_cuts_per_phase
  /// active cuts remain.
  int max_cuts_per_phase {DefaultRef<int> {"sddp", "max-cuts-per-phase"}};

  /// Number of iterations between cut pruning passes.
  /// Only used when max_cuts_per_phase > 0.  Default: 10.
  int cut_prune_interval {DefaultRef<int> {"sddp", "cut-prune-interval"}};

  /// Dual-value threshold for considering a cut inactive.
  /// Cuts with |dual| below this value are candidates for removal.
  /// Default: 1e-8.
  double prune_dual_threshold {
      DefaultRef<double> {"sddp", "prune-dual-threshold"}};

  /// Use single cut storage: store cuts only in per-scene vectors.
  /// Combined storage for persistence is built on demand from the
  /// per-scene vectors.  Halves the memory cost of stored cuts.
  /// Default: false (backward compatible).
  bool single_cut_storage {DefaultRef<bool> {"sddp", "single-cut-storage"}};

  /// Maximum total stored cuts per scene (0 = unlimited).  When
  /// non-zero, the oldest cuts beyond this limit are dropped after
  /// each iteration.  Default: 0 (no cap).
  int max_stored_cuts {DefaultRef<int> {"sddp", "max-stored-cuts"}};

  /// Dominated-cut filter mode ("fase A", exact):
  /// `off` (default) or `dominance`.  In `dominance` mode every
  /// `cut_filter_interval` iterations the next over-threshold
  /// (scene, phase) cell (more than `cut_filter_min_cell_cuts` stored
  /// optimality cuts) is swept in a round-robin schedule: a cut whose
  /// Q̂ hyperplane lies below another same-pivot cut on the whole frozen
  /// state box is deleted — exact, the lower bound does not move (see
  /// `gtopt/cut_dominance_filter.hpp`).  Only optimality cuts are
  /// candidates; cuts of the last `cut_filter_keep_recent_iters`
  /// iterations and feasibility / boundary cuts are never deleted.
  /// Deletion goes through `SDDPCutManager::forget_cuts` (LP rows +
  /// store + low-memory replay stay consistent).
  CutFilterMode cut_filter_mode {
      DefaultRef<CutFilterMode> {"sddp", "cut-filter-mode"}};

  /// Iterations between dominance-filter sweeps.  Default: 10.
  /// Over-threshold cells are visited round-robin, one cell per trigger,
  /// so the per-iteration cost stays bounded on cases with thousands of
  /// cells.
  int cut_filter_interval {DefaultRef<int> {"sddp", "cut-filter-interval"}};

  /// Never delete cuts younger than this many iterations (per cell).
  /// Default: 10.  Also guarantees a cut is never filtered in the
  /// iteration that created it.
  int cut_filter_keep_recent_iters {
      DefaultRef<int> {"sddp", "cut-filter-keep-recent-iters"}};

  /// Only cells with more than this many stored optimality cuts are
  /// swept.  Default: 50 — small cells keep every cut (their sweep would
  /// save little and they are usually still tightening fast).
  int cut_filter_min_cell_cuts {
      DefaultRef<int> {"sddp", "cut-filter-min-cell-cuts"}};

  /// Dominance tolerance: a cut k is deleted when the box-test margin
  /// δ(k, j) is >= -cut_filter_tol for some kept cut j (δ ≥ 0 is exact
  /// dominance; the tolerance only absorbs floating-point roundoff of
  /// sibling cuts).  Default: 1e-7.
  double cut_filter_tol {DefaultRef<double> {"sddp", "cut-filter-tol"}};

  /// Low memory mode: off (default), snapshot, compress, or rebuild.
  /// Trades CPU time (reconstruction + optional decompression, or full
  /// re-flatten under `rebuild`) for significant memory savings on
  /// large problems.  Under `rebuild` the initial up-front build loop
  /// is skipped and each per-(scene, phase) LP is built lazily inside
  /// the same task that solves or clones it.
  LowMemoryMode low_memory_mode {
      DefaultRef<LowMemoryMode> {"sddp", "low-memory-mode"}};

  /// In-memory compression codec for low_memory compress mode.
  /// Default: auto_select (resolves to zstd level 1; `lz4` selectable).
  CompressionCodec memory_codec {
      DefaultRef<CompressionCodec> {"sddp", "memory-codec"}};

  /// XXH3-64 integrity checksum of in-memory snapshots
  /// (`sddp_options.memory_checksum`).
  bool memory_checksum {DefaultRef<bool> {"sddp", "memory-checksum"}};

  /// Where the saved warm-start bases of each cell wait
  /// (`lp_matrix_options.basis_storage`): `memory` = plain `Basis`,
  /// `compressed` / `disk` = packed in RAM (`BasisSlot`; bases are small,
  /// `disk` packs them like `compressed`).  Unset = `compressed` under
  /// `low_memory_mode = compress` (with a compressed snapshot), `memory`
  /// otherwise.
  std::optional<ResidentStorage> basis_storage {};

  /// The `BasisSlot::store` options this run resolves to.
  [[nodiscard]] BasisPackOptions basis_pack_options() const noexcept
  {
    // `off` + `release_backends` resolves to `compress` with an
    // uncompressed snapshot: still `off` for the user, plain bases.
    const bool compress = low_memory_mode == LowMemoryMode::compress
        && memory_codec != CompressionCodec::uncompressed;
    const auto storage = basis_storage.value_or(
        compress ? ResidentStorage::compressed : ResidentStorage::memory);
    return BasisPackOptions {
        .pack = storage != ResidentStorage::memory,
        .codec = memory_codec,
        .checksum = memory_checksum,
    };
  }

  // ── Resolved FutureCost (boundary-cut) settings ──────────────────────
  // The `boundary_*` / `missing_cut_var_mode` fields below are the RESOLVED
  // form of the active `FutureCost` element (see `apply_future_cost_config`
  // in `future_cost_lp.hpp`), the internal carrier both methods hand to
  // `load_boundary_cuts_csv`.  They are NOT populated from `sddp_options`:
  // the planning layer's single source is `system.future_cost_array`.

  /// CSV file with boundary (future-cost) cuts for the last phase.
  ///
  /// These cuts approximate the expected future cost beyond the planning
  /// horizon, analogous to PLP's "planos de embalse" (reservoir
  /// future-cost function).  Each cut has the form:
  ///   a >= rhs + S_i coeff_i . state_var_i
  ///
  /// The CSV header row names the state variables (reservoirs /
  /// batteries).  The solver maps these names to LP columns in the last
  /// phase and adds each cut as a lower-bound constraint on the future
  /// cost variable a.  Empty = no boundary cuts.
  std::string boundary_cuts_file {};

  /// How boundary cuts are loaded:
  /// - "noload"    -- skip loading even if a file is specified
  /// - "separated" -- assign each cut to the scene matching its `scene`
  ///                 column (scene UID); unmatched UIDs are skipped
  /// - "combined"  -- broadcast all cuts to all scenes
  /// - "phi_expectation" -- PLP-literal: the CSV `scene` column is a
  ///                 plane-hydrology index (PLP `ISimul`); every
  ///                 scene's terminal LP carries NVarPhi φ_j columns
  ///                 priced `p_s/NVarPhi`, each bounded by
  ///                 hydrology-j's cuts at FULL magnitude (RAW CSV, no
  ///                 pre-division).  The forward UB carries the
  ///                 terminal `E_j[FCF_j]` at realized volumes (PLP
  ///                 `ZSPFAdd`).  Requires
  ///                 `boundary_cut_sharing != multicut`; forces
  ///                 `boundary_cuts_mean_shift` off at load.  See
  ///                 `BoundaryCutsMode::phi_expectation`.
  /// - "average"   -- per source iteration, the equal-weight average of
  ///                 the N plane cuts (NEWAVE/DECOMP single cut),
  ///                 installed on the single α like "combined".
  /// Default: "separated".
  BoundaryCutsMode boundary_cuts_mode {
      DefaultRef<BoundaryCutsMode> {"future-cost", "mode"}};

  /// `FutureCost::iteration_limit`: keep only the cuts of the last N
  /// distinct iterations of the source run (by the `iteration` column /
  /// PLP IPDNumIte).  0 = load all.
  int boundary_max_iterations {
      DefaultRef<int> {"future-cost", "iteration-limit"}};

  /// `FutureCost::cut_filter`: reduction of the boundary cut set before
  /// install (`none` = keep every cut; `dominated` = drop the cuts
  /// dominated over the terminal state box).
  BoundaryCutFilter boundary_cut_filter {
      DefaultRef<BoundaryCutFilter> {"future-cost", "cut-filter"}};

  /// How to handle cut rows referencing state variables not in the model.
  MissingCutVarMode missing_cut_var_mode {
      DefaultRef<MissingCutVarMode> {"future-cost", "missing-cut-var-mode"}};

  /// Valuation basis of the boundary cuts (`FutureCost::valuation`):
  /// `present_value` applies the last stage's effective discount factor to
  /// the cut RHS and coefficients on load.
  BoundaryCutsValuation boundary_cuts_valuation {
      DefaultRef<BoundaryCutsValuation> {"future-cost", "valuation"}};

  /// Apply an α-rebase (mean-shift) to boundary cuts on load.
  ///
  /// When `true`, per scene: subtract the per-scene mean from every
  /// boundary cut's `lowb`, and carry the offset via
  /// `LinearInterface::add_obj_constant` so `get_obj_value()` stays
  /// algebraically equivalent to the unshifted formulation.
  /// Mathematically exact (α' = α − c̄); LP-side α is centred near
  /// zero so equilibration sees comparable RHS magnitudes for
  /// boundary vs. runtime cuts.  See `FutureCost::mean_shift` (input-side
  /// option, default true) and
  /// `source/sddp_boundary_cuts.cpp` for the implementation.  Plain-bool
  /// storage default is `true` so callers that construct an
  /// `SddpOptions` directly (test fixtures, etc.) inherit the same
  /// default as the input-option path.
  bool boundary_cuts_mean_shift {
      DefaultRef<bool> {"future-cost", "mean-shift"}};

  // ``named_cuts_file`` was retired in 2026-05.  Internal hot-start
  // cuts now use the typed Parquet path (``cuts_input_file``); the
  // legacy CSV-with-column-per-state-variable format is no longer
  // supported.

  // ── Secondary (stationary gap) convergence ────────────────────────────

  /// Convergence rule (see docs/methods/sddp.md §4.5):
  ///
  ///  * ΔUB stationarity ENABLED (``stationarity_enabled()``: mode is
  ///    not ``gap_only``, ``stationary_tol > 0`` and
  ///    ``stationary_window > 0``) — stationarity is the stop
  ///    signal (plus the opt-in statistical CI test); the gap test
  ///    itself never stops the run, because under multi-cut / aperture
  ///    overshoot the signed gap zero-crosses before the policy has
  ///    stabilised:
  ///      ΔUB        = |UB[i] - UB[i - window]| / max(1e-10, |UB[i - window]|)
  ///      ΔLB        = |LB[i] - LB[i - window]| / max(1e-10, |LB[i - window]|)
  ///      converged  <- ΔUB < stationary_tol                 (current UB
  ///                                                         stopped moving)
  ///                    AND ΔLB < stationary_lb_tol          (LB moderately
  ///                                                         stationary)
  ///                    AND >= window iterations with cuts
  ///                    AND signed gap > stationary_gap_floor (opt-in,
  ///                                                         off by default)
  ///    The UB-LB gap (either sign) is NOT a convergence criterion: the
  ///    goal is to minimise the UB.
  ///  * stationarity DISABLED — the primary gap test
  ///    ``sddp_gap_converged(gap, convergence_tol)`` (band
  ///    ``(-kSddpGapFpEpsilon, convergence_tol)``) is the stop signal.
  ///
  /// Default: gap_stationary.  The statistical CI test
  /// (``ConvergenceMode::statistical``) is opt-in because
  /// heterogeneous-scene σ scatter (large hydrothermal cases) can trivially
  /// fire it at large %gap.
  ConvergenceMode convergence_mode {
      DefaultRef<ConvergenceMode> {"sddp", "convergence-mode"}};

  /// Tolerance for "UB stopped moving" detection (gap_change < tol).
  /// Default: 0.005 (0.5%).  Set to 0.0 to disable stationarity, which
  /// makes ``convergence_tol`` the stop criterion.
  double stationary_tol {DefaultRef<double> {"sddp", "stationary-tol"}};

  /// Number of iterations to look back when checking UB stationarity.
  /// Only used when stationary_tol > 0.0.  Default: 4 (one season).
  /// ``<= 0`` disables stationarity like ``stationary_tol = 0``.
  int stationary_window {DefaultRef<int> {"sddp", "stationary-window"}};

  /// Which bound signal the stationary stop watches (``StationaryBound``):
  /// ``ub_best`` stops when the best (minimum) UB seen so far
  /// has not improved by more than ``stationary_tol`` (relative) over the
  /// last ``stationary_window`` iterations — we minimise, so the UB is
  /// what matters, and a noisy UB that oscillates without improving no
  /// longer runs to ``max_iterations``; it ignores the LB and the gap
  /// sign.  ``ub`` is the pre-2026-12 ``|ΔUB|`` rule; ``lb`` /
  /// ``either`` / ``both`` watch the LB alone / UB or LB / both;
  /// ``ub_best_lb`` (default 2026-12-07 .. 2026-12-18, internal #975)
  /// needs the best UB not improving AND the LB stalled; ``ub_lb``
  /// (default since 2026-12-18, owner rule) needs the CURRENT UB stalled
  /// (``|ΔUB| < stationary_tol``: the last iteration's UB is the one the
  /// run saves, so a UB drifting away from an earlier best does not stop
  /// the run) AND the LB moderately stationary (``stationary_lb_tol``,
  /// looser than ``stationary_tol``: keeps going while the LB still
  /// rises fast, not while it only creeps); ``off``
  /// disables the stationary stop (the gap test decides, like
  /// ``stationary_tol = 0``).  Motivation: a cascade level whose LB froze
  /// (LB above UB from foreign boundary cuts) while the UB kept drifting
  /// ~0.4 % per window never tripped the ``|ΔUB|`` rule.
  StationaryBound stationary_bound {
      DefaultRef<StationaryBound> {"sddp", "stationary-bound"}};

  /// Which iterations the best-UB signal ranks (``UbBestFilter``, #975):
  /// ``clean`` skips outlier iterations (lost scene, gap above
  /// ``stationary_ub_best_max_gap``, UB below the current LB) and ranks
  /// the effective UB; ``none`` (default) is
  /// the raw minimum over every iteration (pre-#975 behaviour).  Feeds
  /// ``ub_best`` and the best-UB half of ``ub_best_lb``.
  UbBestFilter stationary_ub_best_filter {
      DefaultRef<UbBestFilter> {"sddp", "stationary-ub-best-filter"}};

  /// True when the user set ``stationary_ub_best_filter`` (JSON / ``--set``
  /// ``sddp_options.stationary_ub_best_filter``, or a cascade's global or
  /// per-level value).  When false and the training forward pass is
  /// sampled (``SDDPMethod::forward_pass_sampled()``) the solve uses
  /// ``clean`` instead of the default: a sampled UB below the LB is a
  /// lucky draw, not a best UB (gtopt 1.5.0).  A value from a
  /// ``gtopt-defaults.conf`` file counts as a default.
  bool stationary_ub_best_filter_user_set {false};

  /// Largest ``effective_gap()`` of an iteration eligible for the best UB
  /// under ``stationary_ub_best_filter = clean``.  Default 0.10; ``<= 0``
  /// disables this clause.
  double stationary_ub_best_max_gap {
      DefaultRef<double> {"sddp", "stationary-ub-best-max-gap"}};

  /// Which iterations the ``stationary_window`` minimum and look-back
  /// count at a cascade level (``StationaryWindowScope``):
  /// ``cumulative`` (default) counts the (UB, LB) pairs seeded from the
  /// previous levels (``SDDPMethod::seed_prior_bounds``); ``level`` only
  /// the level's own iterations with cuts (pre-2026-12-07).  No effect
  /// without a seed (plain SDDP, first cascade level).
  StationaryWindowScope stationary_window_scope {
      DefaultRef<StationaryWindowScope> {"sddp", "stationary-window-scope"}};

  /// Independent cut-validity oracle (diagnostic; default off).  See
  /// `CutAuditOracleMode` and `gtopt/sddp_cut_oracle.hpp`.
  CutAuditOracleMode cut_audit_oracle {
      DefaultRef<CutAuditOracleMode> {"sddp", "cut-audit-oracle"}};
  /// States sampled per (scene, phase) and iteration under
  /// `cut_audit_oracle = sample`, besides the forward trial point and the
  /// two extreme corners of the state box.
  int cut_audit_oracle_samples {4};

  // ── Nested risk measure (experimental) ────────────────────────────────
  //
  // `model_options.risk_measure = "cvar"` under SDDP / cascade: every
  // backward cell's aperture cuts are combined with the risk-adjusted
  // weights of ρ = (1 − λ)·E + λ·CVaR_α instead of the probabilities
  // (`include/gtopt/sddp_nested_cvar.hpp`).  The LB is then the
  // risk-adjusted value; the forward UB stays an expected cost, so the
  // gap stops nothing (`evaluate_convergence_check`).  Wired from the
  // model options by `build_sddp_options`; `expected` (default) or
  // λ = 0 leave every cut byte-identical.

  /// `model_options.risk_measure` (only `expected` and `cvar` reach SDDP;
  /// validation rejects `trim` and index ranking there).
  RiskMeasure risk_measure {DefaultRef<RiskMeasure> {"model", "risk-measure"}};
  double cvar_alpha {DefaultRef<double> {
      "model", "cvar-alpha"}};  ///< `model_options.cvar_alpha`
  double cvar_weight {DefaultRef<double> {
      "model", "cvar-weight"}};  ///< `model_options.cvar_weight`

  /// True when the backward pass applies the nested mean-CVaR (cvar with
  /// λ > 0).
  [[nodiscard]] constexpr bool risk_averse() const noexcept
  {
    return risk_measure == RiskMeasure::cvar && cvar_weight > 0.0;
  }

  /// True when bound stationarity is the active convergence signal.
  /// When false the primary gap test (``convergence_tol``) is used
  /// instead.
  [[nodiscard]] constexpr bool stationarity_enabled() const noexcept
  {
    return convergence_mode != ConvergenceMode::gap_only && stationary_tol > 0.0
        && stationary_window > 0 && stationary_bound != StationaryBound::off;
  }

  /// Tolerance of the LB stall test of ``stationary_bound = ub_lb``
  /// (the default): the LB only has to be MODERATELY stationary
  /// (``lb_change < max(stationary_tol, stationary_lb_tol)``) while the
  /// current UB must have stopped moving (``gap_change`` = ``|ΔUB| <
  /// stationary_tol``).  The goal is to minimise the UB, so a flat best
  /// UB with an LB still creeping up slowly stops the run.  The other
  /// ``stationary_bound`` modes test the LB against ``stationary_tol``.
  /// The UB-LB gap is not a stop criterion (owner rule, 2026-12-18).
  ///
  /// Default: 0.02 (2 %, four times the default ``stationary_tol``).
  double stationary_lb_tol {DefaultRef<double> {"sddp", "stationary-lb-tol"}};

  /// Aperture feasibility cuts of the iteration do not refuse a
  /// stationary stop (default, owner rule 2026-12-21); false = they
  /// block it like dropped apertures.  See
  /// `sddp_options.hpp::stationary_stop_with_fcuts`.
  bool stationary_stop_with_fcuts {
      DefaultRef<bool> {"sddp", "stationary-stop-with-fcuts"}};

  /// Signed relative-gap floor for the ΔUB-stationary (and statistical +
  /// stationary) stop: such a stop is accepted only while
  /// ``effective_gap() > stationary_gap_floor``.  Small negative gaps
  /// (multi-cut / aperture overshoot, dual noise) pass; a lower bound
  /// far above the upper bound means the loaded cuts overestimate this
  /// system's future cost — e.g. a hot start from the cuts of a base
  /// without a new unit — and a stationary UB is then refused (WARNING)
  /// instead of being reported as converged.  With boundary cuts the
  /// effective gap is the corrected gap (terminal FCF accounted).
  ///
  /// Default: -1e30 (off: no gap test at all).  A negative gap is expected
  /// whenever the loaded cuts are not coherent with the solved system (foreign
  /// boundary cuts, hot-start base cuts), so refusing the stop is opt-in: -0.05
  /// refuses LB more than 5 % above UB.  Independent of the floor, a stationary
  /// stop with ``effective_gap() <= kSddpLbAboveUbWarnGap`` logs an INFO note.
  double stationary_gap_floor {
      DefaultRef<double> {"sddp", "stationary-gap-floor"}};

  /// Confidence level for statistical convergence criterion (0-1).
  /// When > 0 and multiple scenes exist, convergence is also checked
  /// via confidence interval: UB - LB <= z_{α/2} · σ (PLP-style).
  /// Combined with ``stationary_tol``, declares convergence when the
  /// gap stabilises above the CI threshold (non-zero-gap case).
  ///
  /// Default: 0.0 (DISABLED) — the CI test is opt-in because under
  /// heterogeneous-scene scatter (σ ≈ 50 % of mean on the large case) z·σ
  /// trivially exceeds the absolute gap at 25 % relative, declaring
  /// premature convergence.  Set to 0.95 to enable the standard 95 %
  /// CI test, or 0.50 for a much tighter narrow-CI variant.
  double convergence_confidence {
      DefaultRef<double> {"sddp", "convergence-confidence"}};

  /// Number of consecutive iterations of structural infeasibility
  /// (Chinneck filter produces no useful fcut at the same scene)
  /// before the scene is marked terminal and skipped at dispatch
  /// until fresh cuts arrive globally.  Set to 0 to disable the
  /// terminal-skip mechanism entirely (legacy behaviour: every
  /// failed scene is re-dispatched every iteration).  Default: 2 —
  /// one bad iteration may be transient (state still settling), but
  /// two identical structural failures in a row indicate an
  /// LP-level issue that more iterations of the same forward-pass
  /// cannot resolve.  Observed on the large hydrothermal case 2026-05-02
  /// trace_29: 10 of 16 scenes wasted ~33 min before this guard
  /// existed.
  int terminal_failure_threshold {
      DefaultRef<int> {"sddp", "terminal-failure-threshold"}};

  /// Optional LP solver options for the forward pass.
  /// When set, these override the global solver options for forward-pass
  /// solves.  The options are pre-merged with the global solver options
  /// at construction time (forward takes precedence).
  std::optional<SolverOptions> forward_solver_options {};

  /// Optional LP solver options for the backward pass.
  /// When set, these override the global solver options for
  /// backward-pass solves.  The options are pre-merged with the global
  /// solver options at construction time (backward takes precedence).
  std::optional<SolverOptions> backward_solver_options {};

  /// SDDP work pool CPU over-commit factor.  Multiplied by
  /// hardware_concurrency to set max pool threads.  Default 4.0 — extra
  /// threads keep CPUs busy while others block on the clone mutex.
  ///
  /// When the user did NOT set this explicitly (`pool_cpu_factor_user_set
  /// == false`), `SDDPMethod::effective_pool_cpu_factor()` caps it to 1.0
  /// for many-scene runs (see that helper for the threshold + rationale):
  /// the scene×aperture backward tasks already saturate every core, so the
  /// 4× over-commit only adds scheduler/futex contention.
  double pool_cpu_factor {DefaultRef<double> {"sddp", "pool-cpu-factor"}};

  /// True when the user explicitly set `pool_cpu_factor` (via `--cpu-factor`
  /// or `sddp_options.pool_cpu_factor` in JSON).  When true the value above
  /// is honored verbatim; when false the scene-aware auto-cap may lower it.
  bool pool_cpu_factor_user_set {false};

  /// Process memory limit in MB for the SDDP work pool.
  /// When non-zero, the pool blocks task dispatch if process RSS exceeds
  /// this value.  0 = no limit (default).
  double pool_memory_limit_mb {
      DefaultRef<double> {"sddp", "pool-memory-limit-mb"}};

  /// Maximum iteration spread between fastest and slowest scene when
  /// cut_sharing == none and multiple scenes exist.  When > 0, the
  /// solver runs scenes asynchronously: each scene progresses through
  /// its own forward/backward iteration loop, and the pool's priority
  /// queue (SDDPTaskKey) naturally gives higher priority to scenes at
  /// earlier iterations, self-regulating the spread.
  /// EXPERIMENTAL: a graceful stop loses output and runs are not
  /// reproducible.  0 = synchronous (default).
  int max_async_spread {DefaultRef<int> {"sddp", "max-async-spread"}};
};

/// Apply a per-level (cascade) aperture-grouping override onto @p opts.
///
///   * @p mode set: replaces the inherited mode; when the new mode is not
///     `chunked` an inherited K is dropped (it would only trigger a
///     spurious "size ignored" warning).  @p size, if also set, wins.
///   * only @p size set (legacy per-level integer): if the inherited mode
///     is `chunked` and K > 0 only K changes; otherwise the inherited mode
///     is cleared so the integer re-selects it (deprecated encoding, see
///     `resolve_aperture_chunk()`).
constexpr void apply_aperture_chunk_override(
    SDDPOptions& opts,
    std::optional<ApertureChunkMode> mode,
    std::optional<int> size) noexcept
{
  if (mode.has_value()) {
    opts.aperture_chunk_mode = mode;
    if (*mode != ApertureChunkMode::chunked) {
      opts.aperture_chunk_size = 0;
    }
    if (size.has_value()) {
      opts.aperture_chunk_size = *size;
    }
    return;
  }
  if (!size.has_value()) {
    return;
  }
  const bool keep_chunked =
      opts.aperture_chunk_mode == ApertureChunkMode::chunked && *size > 0;
  if (!keep_chunked) {
    opts.aperture_chunk_mode.reset();
  }
  opts.aperture_chunk_size = *size;
}

// ─── Boundary-cut gap diagnostics ───────────────────────────────────────────

/// Gap accounting under boundary (terminal FutureCost) cuts.
///
/// With boundary cuts the SDDP lower bound carries the terminal future
/// cost Φ(v_T) through the master's α, while the forward-pass upper bound
/// strips every α — including the terminal one — and so omits it.  The
/// mean-shift rebase (`boundary_cuts_mean_shift`) moves the constant
/// c̄ = mean(Φ) out of the cuts (Φ' = Φ − c̄) and into the first-phase
/// objective, so it is present in BOTH bounds.  Hence, at convergence,
///
///     LB − UB  →  E[Φ'(v_T)] + (cut over-estimation)
///
/// and a negative raw gap is expected even with perfectly valid cuts
/// (docs/formulation/sddp-cut-validity.md §9).  The corrected upper bound
/// `UB* = UB + E[Φ'(v_T)]` = E[stage costs] + c̄ + E[Φ'(v_T)] =
/// E[stage costs + Φ(v_T)] puts the terminal term back, so the residual
/// `LB − UB*` isolates the over-estimation: ≈ 0 (or negative while the
/// policy is still improving) with valid cuts, > 0 when some cut claims
/// more future cost than the forward pass realises (e.g. cuts that are
/// invalid for this system's phases).
///
/// Under `BoundaryCutsMode::phi_expectation` the forward pass does NOT
/// strip the terminal φ_j columns (PLP `ZSPF` convention), so E[Φ'] is
/// already inside the UB: `terminal_in_ub = true` and `UB* = UB`.
///
/// All amounts are in the bounds' units (physical $, scene probability
/// folded in, summed over feasible scenes).
struct BoundaryGapDiagnostics
{
  /// True when boundary cuts were loaded; every other field is 0 otherwise.
  bool active {false};
  /// True when the forward-pass UB already includes E[Φ'(v_T)]
  /// (`phi_expectation`); the correction then adds nothing.
  bool terminal_in_ub {false};
  /// E[Φ'(v_T)]: the (rebased) terminal future cost at the forward pass's
  /// final states — Σ_s of the last phase's weighted α / φ_j values.
  double terminal_future_cost {0.0};
  /// c̄ folded into the objective (Σ_s of the per-scene restitution).
  double alpha_offset {0.0};
  /// Expected stage cost (opex), EXCLUDING c̄ and the terminal term.  Can
  /// be negative (net-reward cases); see `expected_abs_opex`.
  double expected_opex {0.0};
  /// Σ_s |opex_s| — scale for the over-estimation test that stays
  /// meaningful when positive and negative scene opex cancel.
  double expected_abs_opex {0.0};
  /// UB* = UB + E[Φ'(v_T)] (= UB under `terminal_in_ub`).
  double corrected_upper_bound {0.0};
  /// (UB* − LB) / max(1, |UB*|), same normalisation as the raw gap.
  double corrected_gap {0.0};
  /// LB − UB*: cut over-estimation (> 0) beyond the terminal accounting.
  double overestimation {0.0};

  /// `overestimation` relative to |UB*| (0 when |UB*| < 1).
  [[nodiscard]] constexpr double overestimation_vs_ub() const noexcept
  {
    const double d = corrected_upper_bound < 0.0 ? -corrected_upper_bound
                                                 : corrected_upper_bound;
    return d >= 1.0 ? overestimation / d : 0.0;
  }

  /// `overestimation` relative to E[|opex|] (0 when E[|opex|] < 1).
  [[nodiscard]] constexpr double overestimation_vs_opex() const noexcept
  {
    return expected_abs_opex >= 1.0 ? overestimation / expected_abs_opex : 0.0;
  }

  /// True when the residual over-estimation exceeds `tol` relative to
  /// BOTH |UB*| and E[|opex|] (i.e. `overestimation > tol · max(|UB*|,
  /// E|opex|, 1)`), so a near-zero UB of a net-reward case cannot
  /// trigger it on its own.
  [[nodiscard]] constexpr bool overestimation_exceeds(double tol) const noexcept
  {
    const double ub_abs = corrected_upper_bound < 0.0 ? -corrected_upper_bound
                                                      : corrected_upper_bound;
    double scale = ub_abs > expected_abs_opex ? ub_abs : expected_abs_opex;
    scale = scale > 1.0 ? scale : 1.0;
    return active && overestimation > tol * scale;
  }
};

/// Build the boundary-cut gap diagnostics from the aggregated bounds.
///
/// @param upper_bound          Raw SDDP UB (Σ feasible scenes).
/// @param lower_bound          Raw SDDP LB.
/// @param terminal_future_cost E[Φ'(v_T)] at the forward final states.
/// @param alpha_offset         Σ_s c̄ restitution folded into the objective.
/// @param expected_abs_opex    Σ_s |opex_s|.
/// @param terminal_in_ub       UB already carries E[Φ'] (`phi_expectation`).
[[nodiscard]] BoundaryGapDiagnostics compute_boundary_gap_diagnostics(
    double upper_bound,
    double lower_bound,
    double terminal_future_cost,
    double alpha_offset,
    double expected_abs_opex,
    bool terminal_in_ub) noexcept;

/// The lower bound an SDDP iteration reports (`lower_bound_mode`, #947):
/// under `best` the larger of @p raw and the best finite master value of
/// the earlier iterations (@p best_so_far, unset at the first one);
/// under `last` @p raw.  Every master value is a valid lower bound while
/// the cuts and the α floor are valid, so their maximum is too.
[[nodiscard]] constexpr double reported_lower_bound(
    double raw, std::optional<double> best_so_far, LowerBoundMode mode) noexcept
{
  if (mode == LowerBoundMode::last || !best_so_far) {
    return raw;
  }
  // NaN raw: report the best (a comparison with NaN is false).
  return (raw >= *best_so_far) ? raw : *best_so_far;
}

// ─── Iteration result ───────────────────────────────────────────────────────

/// Result of a single SDDP iteration (forward + backward pass)
struct SDDPIterationResult
{
  IterationIndex iteration_index {};  ///< Iteration number (0-based)
  /// LP algorithm of this iteration's forward / backward pass solves
  /// (the mixed schedule of `algorithm_switch_iteration` changes it
  /// mid-run; `default_algo` = the solver default).
  LPAlgo forward_algorithm {LPAlgo::default_algo};
  LPAlgo backward_algorithm {LPAlgo::default_algo};
  /// Reported lower bound: the running maximum of `lower_bound_raw`
  /// under `lower_bound_mode = best` (default), else `lower_bound_raw`.
  double lower_bound {};
  /// This iteration's master value (phase 0 obj including α), summed
  /// over the feasible scenes — the LB before the `best` running max.
  double lower_bound_raw {};
  /// The master value was solved with the first phase's α still pinned
  /// at the bootstrap 0 and the future cost is not proven >= 0, and no
  /// earlier iteration of the solve gave a valid bound: `lower_bound` is
  /// that value, reported as before, but it is NOT a lower bound.
  bool lower_bound_pinned {false};
  double upper_bound {};  ///< Upper bound (sum of actual phase costs)
  /// Objective contribution of the water-rights reward terms (positive
  /// `uvalue`, e.g. irrigation-agreement delivery values) folded into
  /// `upper_bound`, summed like it over feasible scenes.  <= 0; 0 when
  /// no right is rewarded.  See `SystemLP::agreement_rewards_objective`.
  double agreement_rewards {};
  /// `upper_bound − agreement_rewards`: the UB as a pure cost, without
  /// the agreement valuations.
  double upper_bound_net {};
  double gap {};  ///< Relative gap: (UB - LB) / max(1, |UB|)
  /// Relative change in **UB** vs. ``stationary_window`` iterations ago:
  ///
  ///     gap_change = |UB[i] - UB[i - window]| / max(eps, |UB[i - window]|)
  ///
  /// Under multi-cut / aperture-mode SDDP the cuts can over-tighten the
  /// master LB above the true optimum, producing a negative ``gap``
  /// (LB > UB) that oscillates while the cut family is still being
  /// refined.  The relative-Δgap stationarity test that previously
  /// drove this field was confounded by the LB drift (Δgap_relative
  /// explodes near gap = 0 because of the small denominator).  UB is
  /// the unbiased Monte-Carlo estimate of the realised policy cost —
  /// it is what we are optimising — so stationarity of **UB** is the
  /// signal that actually says "the policy has stopped moving".
  /// Populated only when ``stationary_tol > 0`` and enough iterations
  /// have elapsed; 1.0 otherwise (meaning "not yet checked / not
  /// applicable"), so the convergence test naturally skips early
  /// iters that do not yet have a usable look-back window.
  double gap_change {1.0};
  /// Relative change in **LB** vs. ``stationary_window`` iterations ago,
  /// the LB twin of ``gap_change``:
  ///
  ///     lb_change = |LB[i] - LB[i - window]| / max(eps, |LB[i - window]|)
  ///
  /// Read by the bound-stall stop when ``SDDPOptions::stationary_bound``
  /// is ``either`` / ``lb`` / ``both``.  1.0 = not yet checked.
  double lb_change {1.0};
  /// Relative improvement of the best (minimum) UB seen so far over
  /// ``stationary_window`` iterations, read by ``stationary_bound =
  /// ub_best``:
  ///
  ///     ub_best_change = (best_ub[i - w] - best_ub[i])
  ///                      / max(eps, |best_ub[i - w]|)   (>= 0)
  ///
  /// ``best_ub[i] = min_{k <= i} UB[k]`` over this solve's own
  /// iterations (seeded cascade bounds are not used).  1.0 = not yet
  /// checked (fewer than ``stationary_window`` own prior iterations).
  double ub_best_change {1.0};
  /// Which signal had stalled when the stationary stop fired
  /// (``ub_best`` / ``ub`` / ``lb`` / ``both``); ``off`` = no stationary
  /// stop.
  StationaryBound stalled_bound {StationaryBound::off};
  /// True once a convergence criterion fired: ΔUB stationarity (when
  /// enabled), the primary gap test (only when stationarity is
  /// disabled — see `SDDPOptions::stationarity_enabled`), or the
  /// statistical CI test — and the iteration's backward pass dropped no
  /// aperture (`apertures_dropped == 0`).
  bool converged {};
  /// True when convergence was declared by the stationary-gap criterion
  /// (gap_change < stationary_tol) rather than the primary criterion.
  bool stationary_converged {};
  /// The stationary stop was accepted although the iteration's aperture
  /// feasibility cuts exceed `aperture_drop_tolerance`
  /// (`stationary_stop_with_fcuts`).
  bool stationary_with_fcuts {};
  /// The stationary criterion is met and only dropped apertures (beyond
  /// `aperture_drop_tolerance`) refuse the stop.
  bool stationary_drop_blocked {};
  /// The training ended here because `stationary_drop_blocked` held in
  /// `stationary_window` consecutive iterations: the same cells lose their
  /// cut every time, so more iterations change nothing.  NOT a
  /// convergence: `converged` stays false.
  bool stalled {};
  /// True when convergence was declared by the statistical CI criterion
  /// (|UB - LB| <= z_{a/2} * s / sqrt(N)) rather than the primary
  /// criterion.
  bool statistical_converged {};
  /// A stop request cut this iteration's backward pass short.  Its cuts
  /// are valid, but the iteration is never judged for convergence: the
  /// cells it did not reach may be the ones that block it.
  bool backward_cancelled {};
  int cuts_added {};  ///< Number of Benders cuts added this iteration
  bool feasibility_issue {};  ///< True if elastic filter was activated
  /// Backward-pass aperture solves dropped this iteration (infeasible,
  /// timed out or abandoned), summed over every (scene, phase) cell.
  /// The expected cut of each affected cell is skipped, completed with a
  /// lower bound or renormalised (`aperture_drop_cuts`), so the bounds say
  /// nothing about those apertures: an iteration with drops beyond
  /// `aperture_drop_tolerance` never sets `converged` (issue #551).  0
  /// without apertures.
  int apertures_dropped {};
  /// How the expected cuts of the cells with dropped apertures were built.
  ApertureDropCuts aperture_drop_cuts {};
  /// Backward cuts not installed because the cell's forward solution sits
  /// at a drawn realization (`forward_sampling_mode = resampled` /
  /// `apertures`) and no successful backward re-solve at the cut's own
  /// data replaced it: a cut from the drawn data would be a cut of
  /// another value function (#1113).  Large with
  /// `backward_resolve_target = false` (about (N-1)/N of the cells).
  int foreign_cuts_dropped {};
  /// Optimality cuts not built this iteration because the target cell's
  /// future-cost column was still at its bootstrap pin `[0, 0]` while the
  /// future cost after it is not proven non-negative: the target's value
  /// then over-estimates its true cost-to-go and a cut built from it is
  /// invalid (it stays for the rest of the run).
  int pinned_alpha_cuts_skipped {};
  /// Cut-validity oracle (`cut_audit_oracle`, diagnostic): rows and
  /// future-cost floors checked this iteration, how many overestimate
  /// the true cost-to-go, and the largest overestimate [USD].  All 0
  /// when the oracle is off.
  int cut_oracle_checked {};
  int cut_oracle_violations {};
  /// Rows that repeat another row of the same cell and iteration
  /// exactly (a cut installed twice).  `full` mode only.
  int cut_oracle_duplicates {};
  double cut_oracle_max_violation {};
  /// Cut sign check (`cut_sign_check`): optimality cuts of this
  /// iteration's backward pass checked, and how many have a positive
  /// future-cost slope on a volume-like state.  0 when off.
  int cut_sign_checked {};
  int cut_sign_flagged {};
  /// `cut_audit_oracle = full`: optimum [USD] of the deterministic
  /// equivalent of this iteration's LPs — no lower bound may exceed it.
  /// NaN when not computed.
  double cut_oracle_optimum {std::numeric_limits<double>::quiet_NaN()};
  /// Infeasible backward apertures replaced by a feasibility cut this
  /// iteration (`aperture_infeasibility = feasibility_cut`).
  /// They block the gap, statistical and stateless stops like a drop
  /// (unless `aperture_drop_tolerance` accepts them), and the stationary
  /// stop only with `stationary_stop_with_fcuts = false`.
  int aperture_fcuts {};
  /// Backward aperture LPs solved this iteration (feasible + dropped +
  /// cut), the denominator of `aperture_drop_tolerance`.  0 without
  /// apertures.
  int aperture_solves {};
  /// Forward re-runs after aperture feasibility cuts this iteration
  /// (`aperture_infeasibility = feasibility_cut_reforward`, PLP's
  /// "Se resuelven infactibilidades" count).  0 in the other modes.
  int aperture_reforwards {};
  /// NUMERICAL_ACCEPT events of this iteration: forward (scene, phase)
  /// solves and backward aperture solves declared infeasible by the
  /// solver whose elastic repair was within the tolerance floor, taken
  /// at the real-cost elastic solution / value cut (no feasibility cut).
  int forward_numerical_accepts {};
  int aperture_numerical_accepts {};

  /// Wall-clock time in seconds for the forward pass (all scenes).
  double forward_pass_s {};
  /// Wall-clock time in seconds for the backward pass (all scenes).
  double backward_pass_s {};
  /// Total wall-clock time in seconds for this iteration.
  double iteration_s {};

  /// Number of successful elastic-filter solves this iteration.
  /// Each elastic-filter solve corresponds to an LP infeasibility event;
  /// in the backward pass these become Benders feasibility cuts.
  int infeasible_cuts_added {};

  /// Per-scene upper bounds (forward-pass costs).  Size = num_scenes.
  std::vector<double> scene_upper_bounds {};
  /// Per-scene lower bounds (phase-0 objective values).  Size =
  /// num_scenes.
  std::vector<double> scene_lower_bounds {};
  /// Per-scene feasibility flag (1 = feasible, 0 = infeasible).
  /// Mirror of ``ForwardPassOutcome::scene_feasible``.  Size =
  /// num_scenes when populated, empty otherwise (e.g. async mode
  /// where scenes complete out-of-order).  Surfaces in the
  /// per-iteration headline as ``feasible=K/N`` so operators see
  /// the fraction of the original problem the bounds actually
  /// cover — UB / LB are computed *only over feasible scenes*
  /// (renormalising probability weights), so a low K/N means the
  /// gap reflects a sub-problem, not the original N-scene SDDP.
  std::vector<uint8_t> scene_feasible {};

  /// Total original probability mass of scenes that were marked
  /// infeasible this iteration.  Computed as
  /// ``Σ_{infeasible i} p_orig_i / Σ_all p_orig_j`` so the value is
  /// always in [0, 1] regardless of how the user normalised the
  /// scenario probability_factors.  Lets downstream tooling and
  /// solver-status JSON readers see "47 % of probability mass is
  /// missing from this iteration's bounds" without recomputing
  /// from scene_feasible.  Stays 0 when every scene is feasible.
  double scene_probability_lost {};

  /// Per-scene iteration at the time this result was computed.
  /// Populated only in async mode (max_async_spread > 0).  Shows the
  /// iteration each scene had completed when this aggregate convergence
  /// check was triggered.  Size = num_scenes when populated, empty
  /// otherwise.
  std::vector<int> scene_iterations {};

  /// Boundary-cut gap accounting (`active == false` without boundary
  /// cuts).  See `BoundaryGapDiagnostics`.
  BoundaryGapDiagnostics boundary {};

  /// The gap the convergence tests read: the corrected gap
  /// `(UB* − LB)/max(1,|UB*|)` when boundary cuts are loaded (the raw gap
  /// is then biased by −E[Φ'(v_T)]), the raw `gap` otherwise.
  [[nodiscard]] constexpr double effective_gap() const noexcept
  {
    return boundary.active ? boundary.corrected_gap : gap;
  }

  /// UB the convergence tests read: `boundary.corrected_upper_bound` when
  /// boundary cuts are loaded, the raw `upper_bound` otherwise.
  [[nodiscard]] constexpr double effective_upper_bound() const noexcept
  {
    return boundary.active ? boundary.corrected_upper_bound : upper_bound;
  }
};

/// A single (UB, LB) pair from one prior cascade iteration: one element
/// of the stationary look-back seed (``SDDPMethod::seed_prior_bounds``,
/// alias ``SDDPMethod::PriorIterBounds``).  Raw ``upper_bound`` /
/// ``lower_bound`` of the previous level's iteration result.
struct SDDPPriorIterBounds
{
  double upper_bound {0.0};
  double lower_bound {0.0};
};

// ─── Utility free functions (independently testable) ────────────────────────

/// Compute normalised per-scene probability weights.
///
/// For each scene: weight = sum of scenario probability_factors if
/// positive, else 1.0.  Infeasible scenes (scene_feasible[si]==0) get
/// weight 0.  Weights are normalised to sum to 1 across feasible scenes.
/// Falls back to equal weights when no positive probabilities are found.
///
/// @param scenes         The scene objects from SimulationLP
/// @param scene_feasible Per-scene feasibility flag (0 = infeasible);
///                       output size equals scene_feasible.size()
/// @param rescale_mode   When `runtime`, normalize weights over feasible
///                       scenes to sum 1.0.  When `build` or `none`, use
///                       raw probability weights (no re-normalization).
/// @returns Weight vector of size scene_feasible.size()
[[nodiscard]] std::vector<double> compute_scene_weights(
    std::span<const SceneLP> scenes,
    std::span<const uint8_t> scene_feasible,
    ProbabilityRescaleMode rescale_mode = ProbabilityRescaleMode::runtime);

/// Compute relative convergence gap: (UB - LB) / max(1.0, |UB|).
/// Always returns a non-negative value.
[[nodiscard]] double compute_convergence_gap(double upper_bound,
                                             double lower_bound) noexcept;

/// Look up the alpha (future-cost) state variable registered by
/// `SDDPMethod::initialize_alpha_variables` for the given (scene, phase).
/// Returns `nullptr` for any phase that has not yet been initialised.
///
/// Callers should read the alpha column index freshly via
/// `svar->col()` and the forward-pass trial value via `svar->col_sol()`,
/// which is populated by `capture_state_variable_values` after every
/// successful solve.  This replaces the former `PhaseStateInfo::alpha_col`
/// cache, which could become stale on low_memory reconstruct/clone paths.
/// @param sim          SimulationLP holding the state-variable registry.
/// @param scene_index  Scene of the (scene, phase) cell.
/// @param phase_index  Phase of the (scene, phase) cell.
/// @param kind  Which registry to look in — `forward` (default) for the
///              regular system's α, `aperture` for the backward-pass
///              aperture system's α (registered in parallel).
[[nodiscard]] const StateVariable* find_alpha_state_var(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    SystemKind kind = SystemKind::forward) noexcept;

/// Multicut overload: look up the α column dedicated to @p source_scene
/// within the (scene_index, phase_index) cell.  Under
/// `CutSharingMode::multicut` each scene-LP carries N α columns
/// (`varphi_0..N-1`), keyed by `uid = sddp_alpha_uid + source_scene`; a
/// scenario-s backward cut is installed on `varphi_s` in EVERY destination
/// scene-LP (never the destination's own α).  For the single-α modes the
/// only registered column is `source_scene == scene_index` (uid offset 0),
/// so passing `source_scene = scene_index` reproduces the legacy lookup.
[[nodiscard]] const StateVariable* find_alpha_state_var(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    SceneIndex source_scene,
    SystemKind kind = SystemKind::forward) noexcept;

/// Resolve THE α column a scene-S backward/aperture cut must target on
/// `(scene_index, src_phase_index)` under the configured cut-sharing
/// mode — the single mode-dispatch shared by the pure-Benders backward
/// pass and both aperture backward variants (a fourth cut-sharing mode
/// extends the routing here, in exactly one place):
///
///  * `markov`: the Markov-STATE column `varphi_{m(S)}`
///    (uid = `sddp_alpha_uid + m(S)` — the state index rides the
///    multicut overload's uid-offset scheme;
///    `docs/formulation/sddp-markov.md` §2/§6).
///  * `multicut`: scene S's OWN column `varphi_S`
///    (uid = `sddp_alpha_uid + S`; PLP `plp-agrespd.f:94` parity).
///  * single-α modes: the legacy offset-0 lookup.
///
/// Does NOT handle the user-overridable FCF (`use_user_alpha`) — the
/// one call site that supports it (`backward_pass_single_phase`)
/// dispatches to `find_user_alpha_state_var` BEFORE falling back to
/// this resolution.  Returns `nullptr` when the cell has no registered
/// α (mirrors `find_alpha_state_var`).
[[nodiscard]] const StateVariable* find_source_alpha_state_var(
    const SimulationLP& sim,
    const SDDPOptions& options,
    SceneIndex scene_index,
    PhaseIndex src_phase_index) noexcept;

/// Look up the USER-authored α (future-cost) state variable for the dynamic
/// `AmplFutureCost` recourse (piece 5 step 2c).  Unlike `find_alpha_state_var`
/// (which is keyed on the built-in `sddp_alpha_lp_class`), this resolves the
/// user's global `state`/`link` `DecisionVariable` registered under
/// `DecisionVariableLP::StateClassName` ("UserStateVar") with `key.uid ==
/// user_alpha_uid`.  Returns `nullptr` when no such state variable exists on
/// `(scene_index, phase_index, kind)`.  A separate function — NOT an overload —
/// because the built-in overloads are class-keyed; keeping the intent explicit
/// avoids ambiguity at the call sites that must dispatch on
/// `has_active_use_user_alpha`.
[[nodiscard]] const StateVariable* find_user_alpha_state_var(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    Uid user_alpha_uid,
    SystemKind kind = SystemKind::forward) noexcept;

/// Enumerate every α (future-cost) column registered on
/// `(scene_index, phase_index, kind)`, in source-scene order, as
/// `(col, uid)` pairs.  Single-α modes yield exactly one entry (uid
/// `sddp_alpha_uid`, offset 0); `CutSharingMode::multicut` (or terminal
/// `BoundaryCutSharingMode::multicut`) yields N entries
/// `varphi_0..N-1` (uid = `sddp_alpha_uid + source_scene`).  The
/// terminal phase under `BoundaryCutsMode::phi_expectation` yields
/// NVarPhi entries (uid = `sddp_alpha_uid + plane_rank` — the plane
/// hydrology's rank in the boundary CSV's sorted distinct `scene`
/// values; NVarPhi may exceed the scene count).  α uids are
/// contiguous from `sddp_alpha_uid`, so enumeration stops at the first
/// registry gap.  Shared by `apply_alpha_floor` and `bound_alpha_for_cut`
/// so the per-`varphi_s` iteration lives in one place.
[[nodiscard]] std::vector<std::pair<ColIndex, Uid>> alpha_cols_on_cell(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    SystemKind kind = SystemKind::forward);

/// THE single mode-aware accessor for the per-column objective weights
/// of the `n_alpha` α (future-cost) columns on a scene-LP cell —
/// shared by `register_alpha_variables` (column pricing) and the
/// forward-pass UB strip so the priced future term and the stripped
/// future term are structurally unable to diverge.  This is the ONLY
/// public pricing accessor; the uniform M4 weight it replicates for
/// non-Markov layouts (`alpha_unit_cost`) is an implementation detail
/// internal to `sddp_method_alpha.cpp`.
///
///  * `markov_active(cut_sharing, markov)` on a NON-terminal phase
///    with `markov->num_states == n_alpha`: the MK1 per-state weights
///    `w_{s,m'} = p_s·P[m(s)][m']/pi_{m'}`
///    (`markov_alpha_weights`; `docs/formulation/sddp-markov.md` §2).
///  * every other layout — `none` (n_alpha = 1 → weight 1.0),
///    `multicut`, and ANY terminal phase (which follows
///    `boundary_cut_sharing`, never markov): the uniform M4 weight
///    `w_r = p_s` replicated `n_alpha` times (Prop. M4,
///    `docs/formulation/sddp-cut-validity.md` §8; ledger §1.2) — the
///    normalized probability of the scene that OWNS the LP, uniform
///    across the N columns (NOT `p_r` per column).  With
///    `varphi_r ≈ V_r = p_r·Ṽ_r`, the scene-LP future term becomes
///    `Σ_r p_s·p_r·Ṽ_r`, i.e. after dividing by `p_s` the Bellman
///    recursion of the process resampled with measure `q_r = p_r` — a
///    certified lower bound for that process for ANY probability
///    vector.  Under uniform probabilities `p_s = 1/N` this reproduces
///    the historical `1/N` pricing exactly.  Masses come from
///    `scene_probability_masses`; a zero-mass OWNING scene prices its
///    columns 0 (as the MK1 weight does): priced `1/n_alpha` they would
///    carry the other scenes' cuts into the LB of a scene without
///    probability.  The uniform `1/n_alpha` is kept for a degenerate
///    total mass ≤ 0 only.
///  * TERMINAL phase under `BoundaryCutsMode::phi_expectation`
///    (`terminal_phi_count > 0`): the PLP-literal weight
///    `w_j = p_s / NVarPhi` replicated across the NVarPhi φ_j columns.
///    The boundary cuts on each φ_j are RAW (unfolded — no `1/NVarPhi`
///    pre-division, no `p_s` folding), so the WHOLE probability
///    composition rides on the column price: the folded future term is
///    `Σ_j (p_s/NVarPhi)·Φ_j = p_s · E_j[Φ_j]` — the scene's
///    probability weighting composes exactly once, mirroring how the
///    M4 pricing composes `w_r = p_s` with `p_r`-folded backward cuts
///    (Prop. M4 §8; §9 "phi_expectation" in
///    `docs/formulation/sddp-cut-validity.md`).  This is PLP's
///    stage-52 LP verbatim: NVarPhi φ columns each priced `1/NVarPhi`
///    (`PlaCFFO`, `defprbpd.f`), lifted into gtopt's `p_s`-folded
///    per-scene LP.
///
/// On a terminal phase with one α set per scenario
/// (`SimulationLP::terminal_alpha_scenarios` = K > 1) the rule is applied
/// to the `n_alpha / K` columns of one scenario; a weight that carries the
/// scene probability is then split by `scenario_shares`.
///
/// Always returns exactly `n_alpha` entries.  @p markov may be null
/// (treated as empty — non-markov pricing).  @p terminal_phi_count is
/// the boundary CSV's NVarPhi (0 = not `phi_expectation`); it is only
/// consulted when `terminal_phase` is true, where it must equal
/// `n_alpha`.
[[nodiscard]] std::vector<double> alpha_col_weights(
    const SimulationLP& sim,
    CutSharingMode cut_sharing,
    const MarkovChainConfig* markov,
    SceneIndex scene_index,
    std::size_t n_alpha,
    bool terminal_phase,
    std::size_t terminal_phi_count = 0,
    bool own_only = false);

/// True when @p phase is a dependent-hydrology phase: its LAST stage
/// carries `Stage.dependent_hydrology` (PLP `FDesh = T`).  Used by
/// `DependentHydrologyMode::persistent` to price only the scene's own
/// future-cost column on that phase (`alpha_col_weights(own_only)`).
[[nodiscard]] bool phase_has_dependent_hydrology(const PhaseLP& phase) noexcept;

/// True when the forward pass under `ForwardSamplingMode::resampled` must
/// keep the scene's OWN hydrology in @p phase_index instead of re-drawing
/// it (PLP snowmelt rule, `FDesh = T`).  Only with @p mode != `off`:
///  * the phase holds a `Stage.dependent_hydrology` stage — its backward
///    apertures keep the forward inflow of every non-independent Flow and
///    the cut lands on the solving scene's own column, so that inflow
///    must be the scene's own;
///  * under `persistent`, the previous phase is dependent
///    (`phase_has_dependent_hydrology`) — the transition that leaves a
///    dependent phase is the identity (`plp-fijasimu.f`), so the
///    hydrological class persists into this phase.
/// Phase 0 always keeps the scene's own data (never re-drawn).
[[nodiscard]] bool phase_keeps_scene_hydrology(
    const SimulationLP& sim,
    PhaseIndex phase_index,
    DependentHydrologyMode mode) noexcept;

/// Deterministic probability-weighted index draw for the forward-pass
/// resampling (`ForwardSamplingMode::resampled`).
///
/// Pure function of `(weights, iteration, scene, phase)` — a
/// splitmix64 hash chain mapped through the normalized weight CDF —
/// deliberately NOT a `<random>` engine/distribution pair, whose
/// output is implementation-defined across standard libraries: the
/// sampled path must be bit-reproducible everywhere, stable under
/// forward-pass BACKTRACKING (re-entering the same (iteration, scene,
/// phase) re-draws the SAME realization) and independent of thread
/// scheduling.
///
/// Degenerate inputs: an empty span returns 0; a non-positive total
/// weight falls back to a uniform draw over `weights.size()`.
/// Negative entries are clamped to 0.
[[nodiscard]] std::size_t sample_weighted_index(std::span<const double> weights,
                                                std::uint64_t iteration,
                                                std::uint64_t scene,
                                                std::uint64_t phase) noexcept;

/// SimulationLP-facing wrapper over `sample_weighted_index`: draws a
/// SCENE index with probability proportional to each scene's
/// `probability_factor` (sum of its scenarios'), keyed on
/// `(iteration_index, scene_index, phase_index)`.  Consumed by the
/// forward pass under `ForwardSamplingMode::resampled`; single-scene
/// simulations always return scene 0.
[[nodiscard]] SceneIndex sample_forward_realization(
    const SimulationLP& sim,
    IterationIndex iteration_index,
    SceneIndex scene_index,
    PhaseIndex phase_index) noexcept;

/// Data and α column of one pure-Benders backward cut under
/// `ForwardSamplingMode::resampled` (internal #1113).
struct ResampledCutRoute
{
  /// Scene whose stochastic data the backward target re-solve carries.
  SceneIndex realization {};
  /// Multicut column the cut bounds (`varphi_{alpha_source}`); the
  /// driver scene itself for every other mode.
  SceneIndex alpha_source {};
  /// Factor on the cut's intercept and state coefficients (never on α):
  /// `p_{alpha_source} / p_{driver}`.  The driver's LP folds its own
  /// probability into the objective, `varphi_r` carries `p_r`.
  double scale {1.0};
};

/// Route of a pure-Benders backward cut of scene-driver @p scene_index
/// whose forward pass drew realization @p sampled (internal #1113).
///
/// A cut built at the sampled realization r is a cut of the value
/// function of r, not of the driver's own:
///  * `multicut`: the cut bounds `varphi_r` (the column of "next phase
///    data = r"), rescaled by `p_r / p_s`.  Every `varphi_r` then gets
///    cuts at the trial states of every driver, which is what the
///    multicut bound of the resampled process needs to converge.
///  * every other mode (one α per scene-LP, or `markov`): the cut is
///    built from the driver's OWN data at the trial state, so it bounds
///    the driver's own future cost; the draw only moves the trial state.
///
/// No draw, a draw of the driver itself, or a non-positive mass (driver
/// or drawn scene) → the driver's own data and column, scale 1.
/// @p masses: `scene_probability_masses` of the simulation.
[[nodiscard]] ResampledCutRoute resampled_cut_route(
    CutSharingMode mode,
    SceneIndex scene_index,
    std::optional<SceneIndex> sampled,
    std::span<const double> masses) noexcept;

/// Release α's bootstrap pin (`lowb = uppb = 0`) at the given
/// `(scene, phase)` cell.  Sets `lowb = -DblMax`, `uppb = +DblMax`
/// on the live LP backend and mirrors the change into the
/// `m_dynamic_cols_` entry so release+reload replay preserves the
/// freed bounds.  Idempotent and safe to call on a cell whose α
/// has not been registered (no-op).  Shared by the SDDPMethod
/// backward/feasibility paths and the boundary-cut loader in
/// `source/sddp_cut_io.cpp` so every cut-install site uses the
/// same free-α semantics.
void bound_alpha(PlanningLP& planning_lp,
                 SceneIndex scene_index,
                 PhaseIndex phase_index,
                 SystemKind kind = SystemKind::forward);

/// Release α's bootstrap pin at `(scene, phase)` ONLY when @p cut
/// actually references α — i.e., α is registered on the cell AND
/// the cut's sparse coefficient map contains the α column.  No-op
/// otherwise.  Meant to be called at every optimality-cut install
/// site (backward-pass aperture expected-cut, aperture bcut fallback,
/// and cut-file loaders for CSV/JSON optimality cuts) so a cut that
/// does not constrain α — e.g. α coefficient filtered by
/// `cut_coeff_eps` at save time, or a pure state-coupling cut —
/// does not prematurely release the bootstrap pin.  Feasibility cuts
/// should never call this (they carry no lower-bound information on
/// the future-cost variable); callers must gate on cut type upstream.
void bound_alpha_for_cut(PlanningLP& planning_lp,
                         SceneIndex scene_index,
                         PhaseIndex phase_index,
                         const SparseRow& cut,
                         SystemKind kind = SystemKind::forward);

/// How the batch cut installers (`bound_alpha_for_cuts`, `add_cut_rows`)
/// re-derive α's column floor after a batch of cuts landed on one cell.
///
/// `apply_alpha_floor` recomputes the floor from scratch over EVERY active
/// cut of the cell, for every α column.  The batch installers (boundary-cut
/// load, cut-file load / cascade transfer, `share_cuts_for_phase`) record
/// all rows first and then used to call `bound_alpha_for_cut` once PER CUT —
/// `k` identical full rescans for a batch of `k` cuts, i.e. O(k² × n_alpha)
/// work on the coordinator thread (serial).
enum class AlphaFloorBatchMode : std::uint8_t
{
  /// One re-floor per batch (default).  Same final bounds as `per_cut`.
  batched,
  /// Legacy: one full re-floor per α-referencing cut in the batch.
  per_cut,
};

/// Process-wide batch mode.  Initial value: `per_cut` when the environment
/// variable `GTOPT_ALPHA_FLOOR_PER_CUT` is set to a non-empty value other
/// than `0`, else `batched`.
[[nodiscard]] AlphaFloorBatchMode alpha_floor_batch_mode() noexcept;

/// Override the process-wide batch mode (A/B runs and tests).
void set_alpha_floor_batch_mode(AlphaFloorBatchMode mode) noexcept;

/// Batch form of `bound_alpha_for_cut`: @p cuts are ALREADY installed and
/// recorded on the cell (they are in `active_cuts()`); release / re-floor α
/// for the whole batch.
///
/// `batched` mode runs the release once when at least one cut of the batch
/// references α (or the user α), instead of once per such cut.  The final
/// column bounds are identical: `apply_alpha_floor` is a pure function of
/// the cell's active cuts and column bounds, and the only bounds it writes
/// are the α columns', which another α's floor reads only when a single cut
/// row references two α columns.  That one case (never produced by gtopt's
/// own cut builders, where each cut carries exactly one α / `varphi_s` /
/// `φ_j`) is detected and falls back to the per-cut sequence, so the result
/// is the legacy one unconditionally.
void bound_alpha_for_cuts(PlanningLP& planning_lp,
                          SceneIndex scene_index,
                          PhaseIndex phase_index,
                          std::span<const SparseRow> cuts,
                          SystemKind kind = SystemKind::forward);

/// Release the bootstrap pin (`lowb = uppb = 0`) on the USER-authored α
/// (dynamic `AmplFutureCost`, piece 5 step 2c) at `(scene, phase)`.  Locates
/// the user α via `find_user_alpha_state_var` and frees its column to
/// `[-∞, +∞]` on the live backend, mirroring the change into the
/// compress-replay channel so a `release_backend` + `ensure_backend` cycle
/// preserves the freed bounds.  No-op when the user α is not registered on the
/// cell.  The user α is a single column (NOT N `varphi_s`), so this is the
/// `bound_alpha` analogue for the user-overridable FCF — it does NOT compute a
/// cut-derived floor (the user's own `UserConstraint` cuts already bound it).
void bound_user_alpha(PlanningLP& planning_lp,
                      SceneIndex scene_index,
                      PhaseIndex phase_index,
                      Uid user_alpha_uid,
                      SystemKind kind = SystemKind::forward);

/// Set the RAW `(lowb, uppb)` bounds on column @p col at `(scene, phase)` AND
/// record the change into the compress-replay channel, so a `release_backend` +
/// `ensure_backend` cycle (`LowMemoryMode::compress`) preserves the bounds.
/// Used by the user-α bootstrap pin / release (piece 5 step 2c) — a dedicated
/// helper rather than `bound_alpha` (which is keyed on the built-in α class and
/// computes a cut-derived floor).  `±DblMax` is accepted as the "unbounded"
/// sentinel (mapped to the solver's infinity via `normalize_bound`).  The
/// replay record is established by `LinearInterface::set_col_*_raw`, which
/// write the pending-col-bounds channel (keyed by column index) whenever the
/// interface is not mid-replay and not a throwaway clone.  No-op when @p col is
/// out of range or the cell's system is absent.
void record_col_bounds_dynamic(PlanningLP& planning_lp,
                               SceneIndex scene_index,
                               PhaseIndex phase_index,
                               ColIndex col,
                               double lowb,
                               double uppb,
                               SystemKind kind = SystemKind::forward) noexcept;

/// Install an SDDP cut (feasibility or optimality) on the LP backend
/// at `(scene, phase)`.  Single unified entry point for every cut
/// install site:
///   1. Add the row to the live LP backend and record it in
///      `active_cuts()` / the low-memory replay via
///      `LinearInterface::add_cut_row`.
///   2. For optimality cuts that reference α, release α's bootstrap
///      pin via `bound_alpha_for_cut`, whose floor is derived from
///      `active_cuts()` — so it must run after step 1 (otherwise a
///      cell's first cut floors α at the `0` fallback).  Feasibility
///      cuts, and optimality cuts with no α term, leave the pin intact.
/// Callers that also persist the cut into `SDDPCutManager` should call
/// `SDDPMethod::store_cut(...)` afterwards using the returned
/// `RowIndex` — `store_cut` no longer re-records the cut for replay
/// (that now happens once inside this function).
[[nodiscard]] RowIndex add_cut_row(PlanningLP& planning_lp,
                                   SceneIndex scene_index,
                                   PhaseIndex phase_index,
                                   CutType cut_type,
                                   const SparseRow& cut,
                                   double eps = 0.0);

/// Batch form of `add_cut_row`: install every cut of @p cuts on
/// `(scene, phase)` in order — same rows, same row indices, same replay
/// records and same aperture dual install as calling `add_cut_row` once per
/// cut — and release / re-floor α for the batch through
/// `bound_alpha_for_cuts` (one re-floor per batch under
/// `AlphaFloorBatchMode::batched`; the per-cut legacy sequence under
/// `per_cut`).  Returns the row index of the first installed cut
/// (`unknown_index` for an empty batch).
RowIndex add_cut_rows(PlanningLP& planning_lp,
                      SceneIndex scene_index,
                      PhaseIndex phase_index,
                      CutType cut_type,
                      std::span<const SparseRow> cuts,
                      double eps = 0.0);

/// Register the α (future-cost) column on every (scene, phase)
/// cell of @p planning_lp that does not already have it.  Each α
/// is added as a `SparseCol` pinned at `lowb = uppb = 0` (bootstrap)
/// with `cost = scale_alpha`, mirrored into `m_dynamic_cols_` for
/// low-memory replay, and registered in the simulation-level
/// `StateVariable` map so cross-level / cut I/O machinery treats α
/// uniformly.  Cut-install sites (backward pass, boundary/named
/// cut loaders) subsequently call `bound_alpha(...)` to release the
/// pin.  Called once per scene during `SDDPMethod::initialize_solver`;
/// exposed here so isolated callers (tests, direct cut-loader
/// harnesses) can establish the same precondition without standing
/// up a full `SDDPMethod`.
/// @param planning_lp  PlanningLP whose cells receive the α columns.
/// @param scene_index  Scene whose (scene, phase) cells are processed.
/// @param scale_alpha  Column scale of every α column (physical α in $
///        = LP value × scale_alpha).
/// @param cut_sharing  Cut-sharing mode; under `multicut` (or `markov`)
///        non-terminal phases carry one α column per source scene (or
///        Markov state) instead of a single α.
/// @param boundary_cut_sharing  Terminal-phase α layout; `multicut`
///        gives one terminal α column per scene.
/// @param register_as_state_variable  When `true` (default) each α column is
///        registered in the simulation `StateVariable` map (the byte-for-byte
///        legacy behaviour, drives cut routing + the forward-pass UB
///        estimator).  When `false` (a user-overridable FCF —
///        `FutureCost::use_user_alpha`), the α columns are still ADDED to each
///        LP but with `cost = 0` and are NOT registered as state variables, so
///        the built-in α is inert (pinned `lowb = uppb = 0`, never priced,
///        never floored, never cut) and the user-authored α + cuts fully
///        replace it.
/// @param markov  Markov-chain configuration, consulted only when
///        `cut_sharing == CutSharingMode::markov`: non-terminal phases
///        then carry `markov->num_states` α columns priced by
///        `markov_alpha_weights` (theorem MK1,
///        `docs/formulation/sddp-markov.md`).  `nullptr` / empty keeps
///        the mode-independent legacy layout.
/// @param terminal_phi_count  NVarPhi for
///        `BoundaryCutsMode::phi_expectation` (0 = mode inactive,
///        byte-identical legacy layout).  When > 0, the TERMINAL phase
///        carries `terminal_phi_count` φ_j columns
///        (uid = `sddp_alpha_uid + j`), each priced `p_s / NVarPhi`
///        via `alpha_col_weights`, overriding the
///        `boundary_cut_sharing` terminal layout.  Callers derive it
///        from `boundary_cut_scene_count(boundary_cuts_file)` — the
///        count of distinct plane hydrologies in the boundary CSV.
/// @param stop_requested  Polled before each phase; when it returns true
///        the remaining phases are skipped (`sddp_options.
///        setup_honours_stop`: the setup is being cancelled).  Empty =
///        never stop.
/// @param terminal_alpha_per_scenario  `true` when the run loads boundary
///        cuts: the last phase of a scene with K > 1 active scenarios then
///        gets K sets of α columns, one per scenario
///        (`SimulationLP::terminal_alpha_scenarios`), because the cuts
///        price the end state of each scenario.  No effect with one
///        scenario per scene.
void register_alpha_variables(PlanningLP& planning_lp,
                              SceneIndex scene_index,
                              double scale_alpha,
                              CutSharingMode cut_sharing = CutSharingMode::none,
                              BoundaryCutSharingMode boundary_cut_sharing =
                                  BoundaryCutSharingMode::per_scene,
                              bool register_as_state_variable = true,
                              const MarkovChainConfig* markov = nullptr,
                              std::size_t terminal_phi_count = 0,
                              bool release_after = true,
                              const std::function<bool()>& stop_requested = {},
                              bool persistent_dependent_phases = false,
                              bool terminal_alpha_per_scenario = false);

/// Share of each active scenario of @p scene in the scene's probability
/// (sums to 1; exactly 1.0 with one scenario).  A scene without
/// probability gets equal shares.
[[nodiscard]] std::vector<double> scenario_shares(const SceneLP& scene);

/// True when the TERMINAL α columns of a cell carry the probability on
/// their price (`p_s` / `p_s / NVarPhi`) and the cuts are installed
/// without it: terminal multicut with several source scenes, or
/// `phi_expectation`.  Otherwise α has cost 1 and the cuts carry the
/// probability.  @p n_source = α columns per scenario.
[[nodiscard]] constexpr bool terminal_alpha_priced_by_probability(
    std::size_t n_source, std::size_t terminal_phi_count) noexcept
{
  return n_source > 1 || terminal_phi_count > 0;
}

/// Objective change of scene @p scene_index per unit of a common shift of
/// its terminal cuts: the sum of the prices of the α columns that have
/// cuts.  1 for one cost-1 α per scenario; `p_s·n_shifted` for multicut
/// over several source scenes; `p_s·n_shifted/NVarPhi` for
/// `phi_expectation`.  @p n_source = α columns per scenario, @p n_shifted =
/// those with at least one cut.
[[nodiscard]] double terminal_shift_weight(const SimulationLP& sim,
                                           SceneIndex scene_index,
                                           std::size_t n_source,
                                           std::size_t n_shifted,
                                           std::size_t terminal_phi_count);

/// Apply a derived lower-bound floor on α_T at the last phase by
/// projecting every installed boundary cut onto the worst-case
/// trial-state box.  For each cut
///
///     α + Σⱼ coefⱼ · vⱼ ≥ rhs
///
/// the universal floor over the feasible state-variable box
/// ``[vⱼ_min, vⱼ_max]`` is
///
///     floor_cut = rhs − Σⱼ max(coefⱼ · vⱼ_max, coefⱼ · vⱼ_min)
///
/// (when ``coefⱼ > 0`` the maximiser is ``vⱼ_max``; when ``coefⱼ < 0``
/// it is ``vⱼ_min``).  Taking the ``max`` of ``floor_cut`` across every
/// cut and clamping at ``0`` (cost-to-go is non-negative under
/// non-negative stage costs) gives the tightest universal lower bound
/// on α_T implied by the cuts alone, independent of which trial state
/// the master / aperture clones pick.
///
/// The motivation is the plain-variant hydrothermal case pathology: boundary
/// cuts cover only the trial-state regions they were generated at,
/// and aperture-perturbed trial states can fall outside that
/// polyhedral approximation, leaving α_T effectively unbounded below
/// in the aperture clone (CPLEX returns ``CPX_STAT_UNBOUNDED``,
/// logged as "infeasible (status 2)" by the aperture pass).  Pinning
/// the column at the cut-derived floor closes that hole without
/// over-tightening (boundary cuts that produce a tighter row-based
/// bound still dominate).
///
/// The floor is seeded at ``0`` before any cut is examined and only
/// ratchets UP from there, so the function is safe to call even when
/// no cuts (or no α-referencing cuts) are installed at the last phase
/// — the result in that case is the weak universal floor ``α_T ≥ 0``,
/// which always holds under non-negative stage costs and prevents
/// α_T from going unbounded below in aperture clones.  No-op only
/// when α is not registered at the last phase on @p scene_index (a
/// pre-`register_alpha_variables` call site).  The mirror
/// `update_dynamic_col_bounds` is called so the floor survives a
/// `release_backend` + `ensure_backend` cycle under
/// `LowMemoryMode::compress`.
///
/// **Unit convention.** All arithmetic in this helper runs in
/// **physical-space** units:
///   * `LinearInterface::active_cuts()` returns rows captured by
///     `record_cut_row` BEFORE `compose_physical` mutated them — so
///     ``cut.lowb`` is ``rhs_phys`` and ``cut.cmap[col]`` is
///     ``coef_phys``.
///   * State-variable column bounds are read via
///     `get_col_low()` / `get_col_upp()` (ScaledView returning
///     ``raw × col_scale``), so the multiplication
///     ``coef_phys · v_phys`` lands in the same units as
///     ``rhs_phys``.
///   * The floor is written via the **physical** setter
///     `set_col_low(α_col, floor_phys)` (which divides by α's
///     ``col_scale = scale_alpha`` internally to land raw in the
///     backend) and mirrored to `update_dynamic_col_bounds` with the
///     same physical floor (``SparseCol.lowb`` is physical — see
///     `LinearProblem::flatten`).  Both representations stay
///     coherent across `release_backend` / `ensure_backend` cycles.
void apply_terminal_alpha_floor(PlanningLP& planning_lp,
                                SceneIndex scene_index);

/// Generalised cut-derived α floor for an arbitrary phase.
///
/// Same projection logic as `apply_terminal_alpha_floor` but
/// parametrised on the phase index and on the seed (universal weak
/// floor that always holds before any cut is examined).  The terminal
/// helper is a one-line wrapper around this with
/// ``phase_index = sim.last_phase_index()`` and ``seed_phys = 0.0``.
///
/// Exposed so a follow-up can refresh the floor at every interior
/// (scene, phase) cell after a new optimality cut is installed —
/// closing the same `CPX_STAT_UNBOUNDED` window at intermediate
/// phases whose backward cuts cover only a sub-region of the
/// post-aperture trial-state polytope.  See plan §4 in the issue
/// thread for the wiring proposal (`SDDPOptions::alpha_floor_mode`).
///
/// @param planning_lp Owning planning LP carrying the per-cell
///                    LinearInterface / SystemContext.
/// @param scene_index Target scene cell.
/// @param phase_index Target phase cell.  No-op when α is not
///                    registered on (scene_index, phase_index).
/// @param kind        Which system's α to floor — `forward` (default)
///                    or the backward-pass `aperture` system.
/// @param bound_above When true, ALSO clamp α's column UPPER bound to the
///                    cut-derived ceiling
///                    ``ceil = rhs − Σⱼ min(coefⱼ·vⱼ_max, coefⱼ·vⱼ_min)``
///                    (symmetric to the floor), turning α from a one-sided
///                    / free column into a finite box ``[floor, ceil]``.
///                    Only safe where the full cut set is already installed
///                    (monolithic boundary-cut load) — NOT the SDDP
///                    per-cut path, where a later cut can legitimately push
///                    α above a ceiling derived from earlier cuts.  Both
///                    bounds are in the rebased-physical frame (``cut.lowb``
///                    already carries the mean-shift offset ``c``) and are
///                    written via ``set_col_low/upp`` which divide by the
///                    α column's ``col_scale`` (= ``scale_alpha``), so the
///                    offset and α-scale are both accounted for.  Defaults
///                    to false (SDDP behaviour unchanged: upper stays +∞).
void apply_alpha_floor(PlanningLP& planning_lp,
                       SceneIndex scene_index,
                       PhaseIndex phase_index,
                       SystemKind kind = SystemKind::forward,
                       bool bound_above = false);

/// Minimum of an LP objective over its column box (#947):
/// `constant + Σ_j min(c_j·low_j, c_j·upp_j)`, in the units of the inputs
/// (raw LP units: obj, bounds and `obj_constant_raw`).  Columns in
/// @p skip_cols (the α columns, whose value is the cost-to-go itself) are
/// left out.  `value` is −∞ when a priced column is unbounded in the
/// direction that lowers the objective, NaN on NaN input.
struct ObjectiveBoxMinimum
{
  double value {};  ///< the box minimum of the objective
  double magnitude {};  ///< |constant| + Σ_j |min term|, for a tolerance
  std::optional<ColIndex> most_negative {};  ///< column of the lowest term
  double most_negative_term {};  ///< its minimum c_j·x_j
};

[[nodiscard]] ObjectiveBoxMinimum objective_box_minimum(
    std::span<const double> obj,
    std::span<const double> col_low,
    std::span<const double> col_upp,
    std::span<const ColIndex> skip_cols = {},
    double constant = 0.0) noexcept;

/// True when the LP objective is provably >= 0 on its column box: its
/// box minimum (`objective_box_minimum`) is >= −1e-9·max(1, magnitude).
/// The demand-failure substitution (`−fail_cost·load` plus the
/// `fail_cost·lmax` objective constant) passes; a negative generation
/// cost, a reward or a priced column with a negative bound fails.  The
/// proof behind `alpha_floor_mode = auto`.
/// True when one of @p alpha_cols with a non-zero objective coefficient
/// is pinned at `lowb = uppb = 0` (the SDDP bootstrap pin, still in place
/// because no optimality cut released it).  Inert columns (cost 0, e.g.
/// the built-in α under a user-authored future cost) are ignored.  The
/// spans are the cell's raw bounds and objective; columns out of range
/// are skipped.  `SDDPMethod::target_future_cost_pinned` adds the
/// last-phase and non-negativity-proof exemptions.
[[nodiscard]] bool future_cost_columns_pinned(
    std::span<const double> col_low,
    std::span<const double> col_upp,
    std::span<const double> obj,
    std::span<const std::pair<ColIndex, Uid>> alpha_cols) noexcept;

[[nodiscard]] bool objective_terms_nonnegative(
    std::span<const double> obj,
    std::span<const double> col_low,
    std::span<const double> col_upp,
    std::span<const ColIndex> skip_cols = {},
    double constant = 0.0) noexcept;

// ─── Per-phase tracking ─────────────────────────────────────────────────────

/// Per-phase SDDP state: a variable, outgoing links, forward-pass cost.
///
/// Per-state-variable trial values (consumed by cut building and
/// next-phase propagation) live on `StateVariable::col_sol()`, populated
/// by `capture_state_variable_values` after every forward solve.
struct PhaseStateInfo
{
  std::vector<StateVarLink> outgoing_links {};  ///< Links TO next phase
  size_t base_nrows {0};  ///< Row count before any Benders cuts
  double forward_objective {0.0};  ///< Opex from last forward pass
  /// Penalty of an accepted elastic repair inside `forward_objective`
  /// (`forward_accept_elastic`; 0 = the phase solved at its own trial).
  double forward_accept_penalty {0.0};
  /// Water-rights reward terms inside `forward_objective` (<= 0), from
  /// `SystemLP::agreement_rewards_objective` on the same solve.
  double forward_agreement_rewards {0.0};
  /// Full objective from last forward solve (including α), in physical
  /// ($) space — i.e. `LinearInterface::get_obj_value()`, not
  /// the scaled LP raw value.  Cached here so the backward pass can
  /// call `build_benders_cut_physical` without re-querying the
  /// original LP.
  double forward_full_obj_physical {0.0};
  /// Future-cost term of the last forward solve, in physical ($) space:
  /// `Σ_r w_r · α_r` over the cell's α / φ_j columns with the same
  /// weights the objective prices them at.  On the LAST phase with
  /// boundary cuts this is the cell's Φ'(v_T) contribution (read by the
  /// boundary-cut gap diagnostics); recorded even when the UB does not
  /// strip it (`phi_expectation`).
  double forward_future_cost {0.0};
  /// The cut data above come from an interior solve (barrier without
  /// crossover): cuts built from them get the interior intercept guard
  /// (`guarded_cut_intercept`).
  bool forward_interior {false};
  /// First phase only: the forward solve ran with a future-cost column
  /// still at the bootstrap pin `[0, 0]` and no proof that the future
  /// cost is >= 0 (`SDDPMethod::target_future_cost_pinned`), so its value
  /// is not a lower bound and must not enter the running maximum.
  bool forward_alpha_pinned {false};
  /// Cross-iteration warm-start seed: the simplex basis captured from this
  /// cell's FIRST backward aperture last iteration.  Empty until first
  /// captured; only populated/consumed when `aperture_seed_basis` is on.
  /// One per `(scene, phase)` cell — `O(cells)` memory, not per-aperture.
  /// Packed under `basis_storage = compressed` (see `BasisSlot`); shares
  /// the forward basis' payload when it is the same basis.
  BasisSlot aperture_warm_basis {};
  /// Cross-pass warm-start seed: the simplex basis captured from this cell's
  /// FORWARD-pass solve last iteration, reused to warm-start the backward
  /// dual/aperture solve (`BasisCrossMode::forward_to_backward`/`full_cross`).
  /// Empty until first captured; only populated/consumed when
  /// `basis_cross_mode` requests forward→backward reuse.  `O(cells)` memory.
  BasisSlot forward_basis {};
  /// Cross-pass warm-start seed: the simplex basis captured from this cell's
  /// BACKWARD-pass solve last iteration, reused to warm-start the next
  /// forward solve (`BasisCrossMode::backward_to_forward`/`full_cross`).
  BasisSlot backward_basis {};
  /// Warm forward guard of this cell (`forward_warm_fallback_ratio`):
  /// cold reference time and the slow-warm streak.  Like the bases it
  /// lives here, not on the LP, so it survives a low_memory release.
  ForwardWarmGuard forward_warm_guard {};
  /// Backward warm guard of this cell (`backward_warm_fallback_ratio`):
  /// the same state for the first solve of the cell's backward aperture
  /// chain.  Lives here for the same reason (low_memory release).
  ForwardWarmGuard backward_warm_guard {};
  /// Barrier reference of this cell's aperture LP
  /// (`aperture_timeout_barrier_factor`): wall seconds of a cold barrier
  /// + crossover aperture solve, refreshed by every later one
  /// (`aperture_barrier_ref_update`); <= 0 = none yet.  Lives here for
  /// the same reason as the guards (low_memory release).
  double aperture_barrier_ref_s {-1.0};
  /// Warm aperture solves of this cell stopped by their time limit so far
  /// (`aperture_barrier_after_timeouts`).
  int aperture_warm_timeouts {0};
  /// Forward-sampling realization cache (`ForwardSamplingMode::resampled`):
  /// the scene whose scenario data the forward pass pinned onto this
  /// cell's forward-LP stochastic bounds — drawn by
  /// `sample_forward_realization`.  The pure-Benders backward re-solve
  /// reads it through `resampled_cut_route` (internal #1113): multicut
  /// re-applies it and cuts `varphi_r`, every other mode re-solves at the
  /// scene's own data.  `nullopt` under `persistent` (never
  /// written — byte-identical default path) and after the simulation
  /// pass restores the scene's own data.
  std::optional<SceneIndex> sampled_scene {};
  /// Forward-sampling aperture cache (`ForwardSamplingMode::apertures`,
  /// internal #1112): the source scenario of the aperture the forward
  /// pass drew and pinned onto this cell.  The aperture backward pass
  /// ignores it; a pure-Benders re-solve of the cell (fallback) restores
  /// the scene's own data, and the simulation pass restores it too.
  /// `nullopt` under `persistent` / `resampled`.
  std::optional<ScenarioUid> sampled_aperture_scenario {};
  /// Physical values of this cell's outgoing state columns (aligned with
  /// `outgoing_links`, i.e. `link.source_col`) from the cell's last
  /// optimal TRAINING forward solve: the last training trajectory, for
  /// diagnostics and tests.  Never written by the simulation pass.
  std::vector<double> training_state_values {};
  /// Training iteration that wrote `training_state_values` (nullopt until
  /// a training forward solve of this cell was optimal).
  std::optional<IterationIndex> training_state_iteration {};
};

// ─── Callback / observer API ────────────────────────────────────────────────

/// Callback invoked after each SDDP iteration.
/// If the callback returns `true`, the solver stops after this iteration.
using SDDPIterationCallback =
    std::function<bool(const SDDPIterationResult& result)>;

/// Outcome of running the forward pass across all scenes
struct ForwardPassOutcome
{
  std::vector<double> scene_upper_bounds {};
  std::vector<uint8_t> scene_feasible {};
  int scenes_solved {0};
  bool has_feasibility_issue {false};
  /// A cooperative stop (`request_stop`, sentinel or API stop file)
  /// cancelled at least one scene mid-pass.  Cancelled scenes are NOT
  /// infeasible: their retry state is untouched and their cuts are not
  /// rolled back.  The caller must discard this (partial) iteration —
  /// no backward pass — and proceed to the normal post-training tail
  /// (simulation pass / output).
  bool cancelled {false};
  /// Total feasibility cuts (including multi-cut bound rows) installed
  /// across all scenes in this pass.  When zero and
  /// has_feasibility_issue is true, retrying will produce the same
  /// result — the caller's retry loop should break.
  int n_fcuts_installed {0};
  double elapsed_s {0.0};
};

/// Outcome of running the backward pass across all scenes
struct BackwardPassOutcome
{
  int total_cuts {0};
  bool has_feasibility_issue {false};
  /// A stop request cut the pass short: some (scene, phase) cells were not
  /// visited, so the pass says nothing about convergence.
  bool cancelled {false};
  double elapsed_s {0.0};
};

/// Effective time limit [s] of the strengthened-cut Lagrangian MIP.
///
/// @param option        `SDDPOptions::strengthened_mip_time_limit`.
/// @param backward_limit the backward solver's `time_limit` (if any).
/// @return nullopt = no limit.  Unset @p option keeps the historical
///         rule (@p backward_limit, else 30 s); `> 0` is used as is;
///         `<= 0` means no limit.
[[nodiscard]] constexpr auto strengthened_mip_time_limit(
    std::optional<double> option, std::optional<double> backward_limit)
    -> std::optional<double>
{
  if (!option.has_value()) {
    return backward_limit.has_value()
        ? backward_limit
        : std::optional<double> {
              SDDPOptions::default_strengthened_mip_time_limit};
  }
  if (*option <= 0.0) {
    return std::nullopt;
  }
  return option;
}

}  // namespace gtopt
