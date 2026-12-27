/**
 * @file      sddp_cut_io.hpp
 * @brief     Cut persistence (save/load) for SDDP solver
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from sddp_solver.cpp into standalone free functions following
 * the same pattern as benders_cut.hpp.  Each function takes explicit
 * parameters instead of accessing class members, making them independently
 * testable and reusable.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/error.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>

namespace gtopt
{

// Forward declarations
class PlanningLP;

// ─── UID lookup helpers ─────────────────────────────────────────────────────

/// Build a phase UID -> PhaseIndex lookup from a SimulationLP.
/// Uses flat_map for cache-friendly sorted lookup.
[[nodiscard]] auto build_phase_uid_map(const PlanningLP& planning_lp)
    -> flat_map<PhaseUid, PhaseIndex>;

/// Canonical state-variable column name that may appear as a cut
/// coefficient column in boundary / hot-start cut CSV headers.
///
/// Mirrors the value of ``StorageLP<...>::EfinName`` (the LP
/// assembly emits this name from ``StorageLP::add_to_lp`` for
/// reservoir / battery / lng-terminal final energy).  We define a
/// local mirror — instead of reaching ``StorageLP::EfinName``
/// directly — because ``StorageLP`` is a class template and its
/// static members aren't reachable without an instantiation.
///
/// Defined as a named constexpr constant — never spelled inline as a
/// string literal — so a regression that breaks the allow-list shows
/// up at the type/symbol level, not as a silent string mismatch.
inline constexpr std::string_view EfinColName {"efin"};

/// Returns true if @p col_name is a final-state column name that may
/// appear in boundary / hot-start cut CSV headers.
///
/// Used by the cut CSV loader to decide whether a header column is a
/// state variable (and thus a candidate cut coefficient column) or
/// metadata (rhs / scene / phase / iteration).
///
/// Exposed for unit testing: the predicate is the source of truth for
/// the cut-file column allow-list, and a regression here silently
/// drops state coefficients on load.
[[nodiscard]] constexpr auto is_final_state_col(
    std::string_view col_name) noexcept -> bool
{
  return col_name == EfinColName;
}

/// Resolve the PHASE-STATE column of a state variable on a (scene, phase)
/// cell: among the registered state variables with @p class_name, @p uid
/// and a column name accepted by @p col_match, the one of the phase's
/// LAST stage.
///
/// A phase spanning several stages registers one `efin` state variable
/// per stage for the same element (same class / uid / column name); only
/// the last stage's column is the phase state that SDDP links to the next
/// phase, that Benders cuts are written on, and that a terminal FCF
/// prices.  Taking the first registry match instead (the map is ordered
/// by stage) silently binds cut coefficients to the FIRST stage's
/// end-volume.  For single-stage phases the result is the unique match.
///
/// @param scenario  Only the state variables of this scenario.  Unset: the
/// first scenario that matches, which is the whole answer only when the
/// scene holds one scenario.
///
/// @return the column, or `nullopt` when no state variable matches.
template<typename ColNameMatch>
[[nodiscard]] auto find_phase_state_col(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    std::string_view class_name,
    Uid uid,
    ColNameMatch&& col_match,
    std::optional<ScenarioUid> scenario = std::nullopt)
    -> std::optional<ColIndex>
{
  const auto& stages = sim.phases()[phase_index].stages();
  std::optional<ColIndex> found;
  std::ptrdiff_t found_pos = -1;
  for (const auto& [key, svar] : sim.state_variables(scene_index, phase_index))
  {
    if (key.uid != uid || key.class_name != class_name
        || (scenario.has_value() && key.scenario_uid != *scenario)
        || !std::forward<ColNameMatch>(col_match)(key.col_name))
    {
      continue;
    }
    // Stage position inside the phase (a key outside it ranks last-most).
    const auto pos = std::ranges::distance(
        stages.begin(),
        std::ranges::find(stages,
                          key.stage_uid,
                          [](const auto& stage) { return stage.uid(); }));
    if (pos > found_pos) {
      found_pos = pos;
      found = svar.col();
    }
  }
  return found;
}

/// First scene of @p sim that holds several scenarios that each have
/// their OWN column of the same state (class, uid, column name) on a phase
/// that hands its state to a later one.  A cut file names a state without
/// its scenario, so its cuts cannot be put on such a scene.  nullopt when
/// every state has one column per scene.
[[nodiscard]] auto find_per_scenario_state_scene(const SimulationLP& sim)
    -> std::optional<SceneIndex>;

/// Error of a cut WRITER on such a simulation: the file would add the
/// coefficients of different scenarios under one state name.  nullopt when
/// every state has one column per scene.
[[nodiscard]] auto multi_scenario_cut_save_error(const SimulationLP& sim,
                                                 std::string_view target)
    -> std::optional<Error>;

/// Build a scene UID -> SceneIndex lookup from a SimulationLP.
/// Uses flat_map for cache-friendly sorted lookup.
[[nodiscard]] auto build_scene_uid_map(const PlanningLP& planning_lp)
    -> flat_map<SceneUid, SceneIndex>;

// ─── Boundary-cut coefficient extraction ────────────────────────────────────

/// Per-state-variable summary of a boundary cut's coefficient across all cut
/// rows: the ``min``, ``avg`` (mean) and ``max`` of that column.  The cut
/// ships coefficient ``−wv`` on each reservoir's efin state, so the marginal
/// water value is the negated statistic; ``scale_alpha`` uses the magnitude.
struct BoundaryCutCoeffStats
{
  double min {};  ///< minimum coefficient seen for this state column
  double avg {};  ///< mean coefficient over all cut rows
  double max {};  ///< maximum coefficient seen for this state column
};

/// Read a boundary-cut file as an Arrow table: a CSV through the Arrow CSV
/// reader (iteration / scene int32, rhs float64, states inferred), a
/// Parquet cut file (certified or internal SDDP layout, detected by its
/// magic) through the Parquet cut reader (`cuts::read_cut_file`) — same
/// `[phase,][iteration,][scene,][type,]rhs,<states>` columns either way
/// (`type`: a CSV column read as text, `optimality` / `feasibility` or
/// `0` / `1`; int32 from Parquet).  The one reader of
/// `load_boundary_cuts_csv`, `boundary_cut_coeff_stats` and
/// `boundary_cut_scene_count`.  @p keep_feasibility: keep the
/// feasibility rows of an internal SDDP Parquet file (default: skipped).
[[nodiscard]] auto read_boundary_cuts_table(const std::string& filepath,
                                            bool keep_feasibility = false)
    -> std::expected<ArrowTable, std::string>;

/// Number of leading metadata columns of a boundary-cut table: the leading
/// headers among `phase`, `iteration`, `scene`, `type` and `rhs` (2 for the
/// legacy `scene,rhs,...`, 3 for `iteration,scene,rhs,...`).  Every later
/// column is a state variable.
[[nodiscard]] auto boundary_cut_state_start(const SchemaRef& schema) -> int;

/// Per-row "feasibility" flags of a boundary-cut table's `type` column
/// (all false when the table has none).  Fails on a cell that is neither
/// `optimality` / `0` nor `feasibility` / `1`.
[[nodiscard]] auto boundary_cut_feasibility_flags(const TableRef& table)
    -> std::expected<std::vector<bool>, std::string>;

/// Input-bomb caps of the boundary-cut materialisation (audit 2026-12,
/// P1): `load_boundary_cuts_csv` builds one heap-allocated coefficient
/// vector per row, so a small file of tiny rows would OOM the planner
/// long before the LP sees a cut.  Real files sit near 10^3 rows × 10^1
/// state columns; the caps leave 4+ orders of magnitude of headroom and
/// turn the bomb into a clean error.
inline constexpr std::int64_t k_max_boundary_cut_rows = 10'000'000;
inline constexpr std::size_t k_max_boundary_cut_state_columns = 100'000;
/// Rows × state columns: the total coefficient count the materialised
/// `std::vector<double>` per row adds up to.
inline constexpr std::size_t k_max_boundary_cut_coefficients = 100'000'000;

/// Why a boundary-cut table of @p num_rows rows and @p num_state_cols
/// state columns must not be materialised (over one of the caps above),
/// or "" when it is loadable.
[[nodiscard]] auto boundary_cut_table_problem(std::int64_t num_rows,
                                              std::size_t num_state_cols)
    -> std::string;

/// Extract the per-state-variable coefficient statistics from a boundary-cut
/// CSV: ``{state_var_name → {min, avg, max}}`` over every cut row, read
/// through the same Arrow CSV path as ``load_boundary_cuts_csv``.  The state
/// variable name is the trailing CSV column header (reservoir / battery
/// name).  This is the parse the scale-alpha derivation builds on (the
/// reservoir efin soft-cost / water-value is now computed in the Python
/// converters, not here).  Empty when the file is missing, malformed, or has
/// no state columns.
[[nodiscard]] auto boundary_cut_coeff_stats(const std::string& filepath)
    -> flat_map<std::string, BoundaryCutCoeffStats>;

/// ``max_i |avg(coeff_i)|`` over ``boundary_cut_coeff_stats`` — the cut-coeff
/// magnitude used to scale α.  Returns 0.0 when the file yields no columns.
[[nodiscard]] auto boundary_cut_max_avg_coeff(const std::string& filepath)
    -> double;

/// Count the DISTINCT values of the boundary-cut CSV's ``scene`` column —
/// the NVarPhi of `BoundaryCutsMode::phi_expectation` (the number of PLP
/// plane hydrologies whose per-hydrology FCFs the file carries; PLP
/// ``ISimul`` / ``leeplaem.f``).  Read through the same Arrow CSV path as
/// ``load_boundary_cuts_csv`` so layout / type handling stays identical.
/// Returns 0 when the file is missing, malformed, or has no ``scene``
/// column — callers treat 0 as "phi layout unavailable".  Deterministic on
/// the same file, so the α-registration pre-scan and the loader's
/// plane-rank mapping (sorted distinct ``scene`` values) always agree.
[[nodiscard]] auto boundary_cut_scene_count(const std::string& filepath)
    -> std::size_t;

/// Compute the effective scale_alpha: if the option is > 0 use it,
/// otherwise auto-compute as ``max(scale_objective,
/// 10^ceil(log10(cut_max_coeff)))`` — the log10 round-up SDDP uses for its
/// α estimate.  ``cut_max_coeff`` is the column-averaged max boundary-cut
/// coefficient (see ``boundary_cut_max_avg_coeff``) and is required: α only
/// exists when boundary cuts are installed, so this is never called without
/// a cut to scale against.  A non-positive ``cut_max_coeff`` (unreadable /
/// empty CSV) falls back to the floor ``max(1, scale_objective)``.
[[nodiscard]] auto effective_scale_alpha(const PlanningLP& planning_lp,
                                         double option_scale_alpha,
                                         double cut_max_coeff) -> double;

/// Compute scale_alpha for a boundary-cut workflow straight from the cut
/// file: ``effective_scale_alpha(planning_lp, option_scale_alpha,
/// boundary_cut_max_avg_coeff(boundary_cuts_file))``.  This is the single
/// entry point both MonolithicMethod and SDDPMethod use when boundary cuts
/// are installed, so α is scaled identically regardless of solver method.
[[nodiscard]] auto boundary_cut_scale_alpha(
    const PlanningLP& planning_lp,
    const std::string& boundary_cuts_file,
    double option_scale_alpha) -> double;

// ─── Boundary / named-cut CSV loaders ──────────────────────────────────────
//
// The combined SDDP cut path (save_cuts / load_cuts) is now Parquet-only —
// see `save_cuts_parquet` and `load_cuts_parquet` below.  The legacy CSV
// save/load functions were removed in the Phase 1.3 cleanup; the only
// remaining CSV readers are for **externally-produced** boundary and
// named-cut files (e.g. PLP-generated input).

/// Load boundary (future-cost) cuts from a named-variable CSV file.
///
/// The CSV header names the state variables (e.g. reservoir or battery
/// names); subsequent rows provide {name, [iteration,] scene, rhs,
/// coefficients}.  Cuts are added only to the last phase, with an
/// alpha column created if needed.  Analogous to PLP's "planos de
/// embalse".
///
/// @param planning_lp         The PlanningLP to add cuts to
/// @param filepath            Input CSV file path
/// @param options             SDDP options (boundary mode, max iters)
/// @param label_maker         Label maker for LP row names
/// @param scene_phase_states  Per-scene phase state (for alpha columns)
/// @return CutLoadResult with count and max iteration, or an error
[[nodiscard]] auto load_boundary_cuts_csv(
    PlanningLP& planning_lp,
    const std::string& filepath,
    const SDDPOptions& options,
    const LabelMaker& label_maker,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>&
        scene_phase_states) -> std::expected<CutLoadResult, Error>;

// ``load_named_cuts_csv`` was retired in 2026-05.  "Named hot-start
// cuts" are gtopt's own internal format and now travel via the
// Parquet writer / loader (``save_cuts_parquet`` /
// ``load_cuts_parquet``) only — the same path every other internal
// SDDP cut uses.  Boundary cuts (PLP-imported "planos de embalse")
// remain CSV-compatible via ``load_boundary_cuts_csv`` above; that
// is the only CSV cut path left.

// ─── Parquet save/load functions ────────────────────────────────────────────
//
// Parquet schema v3 (2026-05):
//   {type:int8, phase:int32, scene:int32, iteration:int32, extra:int32,
//    rhs:float64, dual:float64?, coeffs:list<struct<key:utf8, val:float64>>}
// File-level KeyValueMetadata: {version: "3", scale_objective: "<.17g>"}
//
// Cut identity is the structured :class:`CutKey` 5-tuple
// {type, scene_uid, phase_uid, iteration_index, extra}; the file has
// no ``name`` column.  LP row labels
// (``LabelMaker::make_row_label``) are still emitted for
// CoinLpIO / debug-dump consumers but live only on the live LP, never
// in the on-disk cut file.
//
// `append_mode = true` writes a sibling file with a unique suffix
// (`<stem>.append-<stamp>.parquet`) in the same directory.  The loader
// globs all sibling parquet files to reconstruct the full cut set, since
// Parquet has no row-level append primitive.

class CutSealKey;

/// Optional extras of a Parquet cut file (part 2).
struct CutParquetWriteOptions
{
  /// Cut provenance manifest JSON, embedded as `gtopt.cut_manifest`
  /// (empty = none).
  std::string manifest_json {};
  /// Seal the file for a cascade hand-off (`gtopt.cut_seal.*`: run id,
  /// row digest, HMAC); nullptr = unsealed.
  const CutSealKey* seal {nullptr};
  /// fsync class (`critical` for the final combined save).
  fio::FileClass file_class {fio::FileClass::bulk};
  /// Write @p filepath in place instead of through the atomic writer:
  /// only when the caller's own atomic writer already owns that path
  /// (the cascade hand-off inside `sealed_private_write`).
  bool in_place {false};
};

/// Save accumulated cuts to a Parquet file with typed schema.
[[nodiscard]] auto save_cuts_parquet(std::span<const StoredCut> cuts,
                                     const PlanningLP& planning_lp,
                                     const std::string& filepath,
                                     bool append_mode = false,
                                     const CutParquetWriteOptions& extras = {})
    -> std::expected<void, Error>;

/// Save cuts for a single scene to a per-scene Parquet file.
[[nodiscard]] auto save_scene_cuts_parquet(std::span<const StoredCut> cuts,
                                           SceneIndex scene_index,
                                           SceneUid scene_uid,
                                           const PlanningLP& planning_lp,
                                           const std::string& directory)
    -> std::expected<void, Error>;

/// Load cuts from a Parquet file (plus any sibling `*.append-*.parquet`
/// files) and add to all scenes' phase LPs.  Coefficient keys must be
/// structured `class:var:uid`.
///
/// @param planning_lp         PlanningLP whose phase LPs receive the cuts
/// @param filepath            Input Parquet file path (base stem)
/// @param scale_alpha         α column scale (unused; kept for API parity
///                            with the CSV loader)
/// @param label_maker         Label maker for LP row names (unused; kept
///                            for API parity with the CSV loader)
/// @param scene_phase_states  Per-scene phase state (unused; kept for API
///                            parity with the CSV loader)
/// @param cut_store           When non-null, every loaded cut is also
///        pushed into this SDDPCutManager via ``store_cut`` so the
///        manager's per-scene vectors stay authoritative for inherited +
///        generated cuts.  Without this,
///        ``SDDPCutManager::forget_first_cuts(N)`` would walk a store
///        that doesn't know about the loaded cuts and would delete the
///        wrong rows from the LP — root cause of the cascade
///        ``forget_first_cuts`` + ``low_memory=compress`` crash observed
///        on the large hydrothermal case when ``inherit_optimality_cuts > 0``.
/// @param expect_seal  When non-null, every file must carry a seal of this
///        run (`gtopt.cut_seal.run_id` = the key's run id, a valid HMAC):
///        a stale file from another run or a forged / edited one is an
///        error.  Independently of it, a file that carries
///        `gtopt.cut_seal.digest` always has its row digest checked.
/// @return CutLoadResult with count and max iteration, or an error
[[nodiscard]] auto load_cuts_parquet(
    PlanningLP& planning_lp,
    const std::string& filepath,
    double scale_alpha,
    const LabelMaker& label_maker,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>*
        scene_phase_states = nullptr,
    SDDPCutManager* cut_store = nullptr,
    const CutLoadOptions& load_opts = {},
    const CutSealKey* expect_seal = nullptr)
    -> std::expected<CutLoadResult, Error>;

/// Multi-line transfer report of a load: rows read / installed / lost
/// (unresolved keys, unknown phases, unknown scenes) and how every
/// coefficient resolved (uid, name, state map, unmapped), α re-routes,
/// reused-uid mismatches and legacy files.
[[nodiscard]] auto format_cut_transfer_report(const CutLoadResult& result)
    -> std::string;

/// True when the load lost, re-resolved or re-routed anything — i.e. the
/// transfer was not a plain identity copy and deserves a report.
[[nodiscard]] auto cut_transfer_needs_report(
    const CutLoadResult& result) noexcept -> bool;

/// One-line summary of the unresolved cut keys of a load (empty when
/// every key resolved), e.g. "3 of 8 cuts reference 2 unresolved state
/// keys (Line:capainst:7, …): dropped 3 coefficients".
[[nodiscard]] auto format_missing_key_summary(const CutLoadResult& result)
    -> std::string;

/// True when @p directory exists and holds a file that
/// `load_scene_cuts_from_directory_parquet` would read.
[[nodiscard]] bool has_scene_cut_files(const std::string& directory);

/// Load all per-scene Parquet cut files from a directory.
///
/// Files matching `scene_<N>.parquet` and the combined
/// `sddp_cuts.parquet` are loaded.  Files with the `error_` prefix
/// (from infeasible scenes in a previous run) are skipped.
///
/// @p cut_store: when non-null, every installed cut (optimality and
/// feasibility) is also recorded in the SDDP cut store, so it is saved
/// again and handed to the next cascade level (,
/// `sddp_options.hot_start_cuts_persist`); null = LP rows only.
[[nodiscard]] auto load_scene_cuts_from_directory_parquet(
    PlanningLP& planning_lp,
    const std::string& directory,
    double scale_alpha,
    const LabelMaker& label_maker,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>*
        scene_phase_states = nullptr,
    SDDPCutManager* cut_store = nullptr) -> std::expected<CutLoadResult, Error>;

}  // namespace gtopt

// `sddp_state_io.hpp` was removed (2026-05-14) along with its
// `save_state_csv` writer — no consumer in the codebase reads the
// resulting state CSV; policy state is reconstructed from the
// versioned cut files at recovery.
