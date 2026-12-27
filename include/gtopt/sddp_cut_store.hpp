/**
 * @file      sddp_cut_store.hpp
 * @brief     Per-scene + manager-level storage for SDDP Benders cuts
 * @date      2026-03-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides the per-scene `SceneCutStore` (owns one scene's cut vector
 * plus its `cuts_before` snapshot) and the cross-scene `SDDPCutManager`
 * (cut sharing, persistence, combined view).  No mutex: per-scene
 * vectors are single-writer during the forward/backward pass (phase
 * access within a scene is serial), and cross-scene reads happen at
 * synchronisation barriers.  Extracted from `SDDPMethod` to separate
 * cut bookkeeping from the solver orchestration; split into the two
 * classes by
 * `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`.
 */

#pragma once

#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_cut_store_enums.hpp>
#include <gtopt/state_variable.hpp>

namespace gtopt
{

// Forward declarations
class PlanningLP;
struct SDDPOptions;
struct PhaseStateInfo;
class SDDPWorkPool;

// ─── Stored cut types ──────────────────────────────────────────────────────

/// Result of a cut load operation.
struct CutLoadResult
{
  int count {};  ///< Number of unique cuts loaded
  IterationIndex max_iteration {};  ///< Highest iteration index found
  /// Per-scene α-rebase offsets (zero unless
  /// `SDDPOptions::boundary_cuts_mean_shift` is enabled and the
  /// scene received at least one cut on its α column).  Indexed by
  /// `SceneIndex`; consumed by `SDDPMethod` to shift UB / LB displays
  /// back to the algebraically-original (pre-shift) physical
  /// objective.  Empty when no offsets were applied.
  StrongIndexVector<SceneIndex, double> alpha_offsets_per_scene {};
  /// What the shift took off each scene's objective: the offset times the
  /// prices of the α columns that were shifted (`terminal_shift_weight`).
  /// This, not the offset, is the constant to add back.
  StrongIndexVector<SceneIndex, double> alpha_restitution_per_scene {};
  /// Cuts with at least one coefficient whose state key
  /// `(class, var, uid)` did not resolve in the target LP.
  int cuts_with_missing_keys {};
  /// Unresolved coefficients dropped from cuts that were kept
  /// (`CutMissingKeyMode::drop`).
  int coeffs_dropped {};
  /// Cuts left out because a key did not resolve
  /// (`CutMissingKeyMode::skip_cut`).
  int cuts_skipped {};
  /// First distinct unresolved keys, `"class:var:uid"` (at most
  /// `max_reported_missing_keys`).
  std::vector<std::string> missing_keys {};
  static constexpr std::size_t max_reported_missing_keys = 5;

  // ── Transfer accounting (see `format_cut_transfer_report`) ──
  int rows_read {};  ///< Unique cut rows read from the file(s)
  /// Rows not installed because their key is in
  /// `CutLoadOptions::skip_keys` (already installed); not in `rows_read`.
  int duplicates_skipped {};
  int cuts_phase_lost {};  ///< Rows on a phase uid this LP lacks
  int cuts_scene_lost {};  ///< Rows on a scene uid this LP lacks
  int cuts_transformed {};  ///< Installed cuts with a by-name / mapped coeff
  int coeffs_total {};  ///< Non-zero coefficients read
  int coeffs_identity {};  ///< Resolved by uid (same element)
  int coeffs_by_name {};  ///< Resolved by element name (renumbered)
  int coeffs_mapped {};  ///< Resolved through the state map (Mᵀb)
  int coeffs_unmapped {};  ///< Not resolved
  int alpha_remapped {};  ///< Multicut α re-routed by scene uid
  /// Coefficients whose uid resolves to an element of another name
  /// (a reused uid), and the first of them.
  int key_mismatches {};
  std::vector<std::string> mismatch_keys {};
  std::vector<PhaseUid> lost_phase_uids {};
  int legacy_files {};  ///< Files without a fingerprint
  bool fingerprinted {false};  ///< At least one file had a fingerprint

  /// Cut rows read but not installed.
  [[nodiscard]] constexpr auto cuts_lost() const noexcept -> int
  {
    return cuts_skipped + cuts_phase_lost + cuts_scene_lost;
  }
  /// `cuts_lost() / rows_read` (0 when nothing was read).
  [[nodiscard]] constexpr auto lost_fraction() const noexcept -> double
  {
    return rows_read > 0 ? static_cast<double>(cuts_lost()) / rows_read : 0.0;
  }
};

/// Unique identifier of a Benders cut across save / load / dedup
/// paths.  The 5-tuple ``(scene, phase, iter, extra, type)`` is what
/// distinguishes any two cuts:
///
///   * ``scene_uid``:       the scene the cut was generated on (cut
///                          sharing preserves this UID on copies).
///   * ``phase_uid``:       the phase the cut was added to.
///   * ``iteration_index``: the SDDP iter at which it was generated.
///   * ``extra``:           the 4th element of :type:`IterationContext`
///                          — a free ``int`` discriminator that
///                          disambiguates multi-cut siblings (forward
///                          pass under ``multi_cut`` mode adds N
///                          feasibility cuts per ``(scene, phase)``
///                          cell per iter; they share everything
///                          except this offset).
///   * ``type``:            optimality vs feasibility.
///
/// Used by ``load_cuts_*`` to dedup combined + append-delta files and
/// by ``forget_first_cuts`` for cross-scene cleanup.  Spaceship
/// operator gives ordered + equality comparisons for free.
struct CutKey
{
  CutType type {CutType::Optimality};
  SceneUid scene_uid {};
  PhaseUid phase_uid {};
  IterationIndex iteration_index {};
  /// Sentinel ``-1`` = "no source context was attached at store
  /// time" (e.g. cuts constructed outside the SDDP backward path).
  /// Round-trips through save/load unchanged so dedup keys stay
  /// stable when an unset extra is the actual value rather than
  /// uninitialised memory.
  int extra {-1};

  [[nodiscard]] auto operator<=>(const CutKey&) const = default;
};

/// A serialisable representation of a Benders cut
struct StoredCut
{
  CutType type {CutType::Optimality};
  PhaseUid phase_uid {};  ///< Phase UID this cut was added to
  SceneUid scene_uid {};  ///< Scene UID that generated this cut (-1 = shared)
  /// SDDP iteration index at which this cut was generated.  Populated
  /// from the source ``SparseRow``'s :type:`IterationContext` at store
  /// time.  Authoritative for all consumers that previously parsed
  /// the cut name (which has been removed).
  IterationIndex iteration_index {};
  /// 4th element of :type:`IterationContext` — a free ``int``
  /// discriminator that disambiguates multi-cut siblings (forward
  /// pass under ``multi_cut`` mode emits N feasibility cuts per
  /// ``(scene, phase)`` cell per iter; they share everything except
  /// this offset).  Sentinel ``-1`` = "no source context was
  /// attached at store time"; matches :member:`CutKey::extra`
  /// default and round-trips unchanged.
  int extra {-1};
  double rhs {};  ///< Right-hand side (lower bound)
  double scale {1.0};  ///< Row scale (physical → LP), mirrors SparseRow::scale
  RowIndex row {};  ///< LP row index where this cut was added
  /// Pivot column for ``compose_physical`` normalization.  Preserves
  /// the alpha-column normalization used when the cut was first built,
  /// so that shared cuts replayed into other scenes use the same
  /// floating-point rounding as local cuts.
  ColIndex pivot_col {unknown_index};
  /// Coefficient pairs: (column_index, coefficient)
  std::vector<std::pair<ColIndex, double>> coefficients {};

  /// Build a :type:`CutKey` from this cut's identifying fields.
  [[nodiscard]] auto key() const noexcept -> CutKey
  {
    return CutKey {.type = type,
                   .scene_uid = scene_uid,
                   .phase_uid = phase_uid,
                   .iteration_index = iteration_index,
                   .extra = extra};
  }
};

/// Relative tolerance factor `c` of the duplicate-cut test: two values
/// `a`, `b` are the same when `|a - b| <= c * eps * max(|a|, |b|)`
/// (roundoff floor c·eps with c = 1e3, i.e. about 2.2e-13 relative).
inline constexpr double kDuplicateCutRoundoffFactor = 1e3;

/// True when @p cut (physical row `Σ a_j x_j >= lowb`, upper side free)
/// is the cut @p stored of type @p type on phase @p phase_uid: same type,
/// same phase, same columns, and right-hand side and every coefficient
/// equal within the roundoff floor `kDuplicateCutRoundoffFactor · eps`
/// relative to their magnitude.  Installing such a cut again adds a
/// parallel copy of an existing row and changes nothing in the LP.
[[nodiscard]] bool same_stored_cut(const SparseRow& cut,
                                   CutType type,
                                   PhaseUid phase_uid,
                                   const StoredCut& stored) noexcept;

/// Per-scene container for SDDP Benders cuts (step 1 of the
/// `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`
/// refactor).
///
/// Wraps the per-scene `std::vector<StoredCut>` plus the per-scene
/// snapshot that cut-sharing reads to identify newly-added cuts.
/// Single-writer during the forward/backward pass (phase access within
/// a scene is serial), so no mutex is needed.
///
/// In step 1 the methods on `SDDPCutManager` continue to do all the
/// per-scene work; this type just changes the layout of `m_scene_cuts_`
/// from `vector<StoredCut>` to `SceneCutStore`.  Subsequent migration
/// steps move per-scene operations onto this class proper.
///
/// The class exposes vector-like forwarders (`size`, `empty`,
/// `begin/end`, `front/back`, `operator[]`, `push_back`, `clear`,
/// `erase`, `resize`) so existing call sites that read or mutate the
/// per-scene vector compile unchanged after the layout swap.  Direct
/// access to the underlying vector is available via `cuts()` for the
/// rare sites that need to call `std::erase_if` or other free
/// algorithms specialised on `std::vector`.
class SceneCutStore
{
public:
  SceneCutStore() = default;

  // ── Vector-like forwarders ──────────────────────────────────────────
  [[nodiscard]] auto begin() noexcept { return m_cuts_.begin(); }
  [[nodiscard]] auto end() noexcept { return m_cuts_.end(); }
  [[nodiscard]] auto begin() const noexcept { return m_cuts_.begin(); }
  [[nodiscard]] auto end() const noexcept { return m_cuts_.end(); }
  [[nodiscard]] auto cbegin() const noexcept { return m_cuts_.cbegin(); }
  [[nodiscard]] auto cend() const noexcept { return m_cuts_.cend(); }
  [[nodiscard]] auto size() const noexcept { return m_cuts_.size(); }
  [[nodiscard]] bool empty() const noexcept { return m_cuts_.empty(); }
  [[nodiscard]] auto& front() noexcept { return m_cuts_.front(); }
  [[nodiscard]] const auto& front() const noexcept { return m_cuts_.front(); }
  [[nodiscard]] auto& back() noexcept { return m_cuts_.back(); }
  [[nodiscard]] const auto& back() const noexcept { return m_cuts_.back(); }
  [[nodiscard]] auto& operator[](std::size_t i) noexcept { return m_cuts_[i]; }
  [[nodiscard]] const auto& operator[](std::size_t i) const noexcept
  {
    return m_cuts_[i];
  }

  void push_back(const StoredCut& c) { m_cuts_.push_back(c); }
  void push_back(StoredCut&& c) { m_cuts_.push_back(std::move(c)); }
  template<class... Args>
  auto& emplace_back(Args&&... args)
  {
    return m_cuts_.emplace_back(std::forward<Args>(args)...);
  }
  void clear() noexcept { m_cuts_.clear(); }
  void resize(std::size_t n) { m_cuts_.resize(n); }
  template<class It>
  auto erase(It first, It last)
  {
    return m_cuts_.erase(first, last);
  }
  template<class It>
  auto erase(It it)
  {
    return m_cuts_.erase(it);
  }

  // ── Append a stored cut ─────────────────────────────────────────────
  /// Push one cut into this scene's per-scene vector.  Single-writer
  /// during the forward/backward pass (phase access within a scene
  /// is serial), so no mutex is needed even when multiple scene
  /// workers call `store` concurrently — each touches its own
  /// `SceneCutStore`.
  void store(const SparseRow& cut,
             CutType type,
             RowIndex row,
             SceneUid scene_uid_val,
             PhaseUid phase_uid_val);

  // ── Per-scene cap (forget the first N cuts) ─────────────────────────
  /// Erase the first `count` cuts from this scene (clamped to the
  /// current size).  Used by the manager-level `forget_first_cuts`
  /// pass that walks every scene applying the same cap.  The
  /// per-scene erase is the only piece of `forget_first_cuts` that
  /// is naturally per-scene; the cross-scene name-set + row-shift
  /// bookkeeping stays on the manager because it spans every
  /// per-scene store.
  void forget_first(std::ptrdiff_t count);

  // ── Per-scene rollback (LP-deleting variant) ────────────────────────
  /// Drop every cut this scene has accumulated, deleting matching LP
  /// rows from each `(scene_index, phase)` cell via
  /// `LinearInterface::delete_rows` + `SystemLP::record_cut_deletion`.
  /// Used by `SDDPOptions::forward_infeas_rollback` to roll back a
  /// scene declared infeasible in the forward pass — both forward-pass
  /// feasibility cuts and earlier backward-pass optimality cuts go.
  /// Returns the number of LP rows actually deleted.
  ///
  /// `scene_index` is required: it identifies which
  /// `PlanningLP::system(s, p)` cells own the rows (cuts in this
  /// store live on `(scene_index, *)` cells by ownership invariant).
  /// The caller already has it in scope.
  ///
  /// @param planning_lp PlanningLP whose cells hold the cut rows.
  /// @param scene_index Scene that owns this store's cuts.
  /// @param keep_feasibility When true (`elastic_filter_mode =
  ///   state_repair` / `elastic_recursive`),
  ///   `CutType::Feasibility` rows are EXEMPT from the rollback: PLP's
  ///   feasibility cuts are bound-consistent state-space constraints
  ///   valid independently of the iteration that produced them, and
  ///   PLP keeps them for the whole run.  Only optimality rows are
  ///   deleted; kept cuts get their LP row indices shifted down by
  ///   the number of deleted rows below them.
  /// @param keep_optimality When true (`forward_infeas_rollback_scope =
  ///   fcuts_only`), every non-feasibility cut is EXEMPT: optimality
  ///   cuts come from valid subproblem duals and stay valid whatever the
  ///   trajectory.  Same row-shift bookkeeping as @p keep_feasibility.
  std::ptrdiff_t clear_with_lp(PlanningLP& planning_lp,
                               SceneIndex scene_index,
                               bool keep_feasibility = false,
                               bool keep_optimality = false);

  // ── Direct access to the underlying vector ──────────────────────────
  /// Mutable view; used by call sites that need
  /// `std::erase_if(cuts(), ...)` or other free algorithms specialised
  /// on `std::vector<T>`.
  [[nodiscard]] std::vector<StoredCut>& cuts() noexcept { return m_cuts_; }
  [[nodiscard]] const std::vector<StoredCut>& cuts() const noexcept
  {
    return m_cuts_;
  }

  // ── Per-scene snapshot for cut sharing ──────────────────────────────
  /// Cut count snapshot before the backward pass starts.  The cut-
  /// sharing pass uses `cuts().size() - cuts_before()` to identify
  /// newly-added cuts.  Stored per-scene here (replaces the parallel
  /// `m_scene_cuts_before_` vector that the legacy class kept beside
  /// `m_scene_cuts_`).
  [[nodiscard]] std::size_t cuts_before() const noexcept
  {
    return m_cuts_before_;
  }
  void set_cuts_before(std::size_t n) noexcept { m_cuts_before_ = n; }

private:
  std::vector<StoredCut> m_cuts_ {};
  std::size_t m_cuts_before_ {0};
};

/// Storage for SDDP Benders cuts.
///
/// Single source of truth: per-scene vectors in `m_scene_cuts_`.
/// The combined view is rebuilt on demand via `build_combined_cuts`.
/// No global mutex: per-scene vectors are single-writer during the
/// forward/backward pass (phase access within a scene is serial).
/// Cross-scene cut sharing reads from these vectors after the
/// phase-step barrier in `run_backward_pass_synchronized`, so no lock
/// is needed there either.
class SDDPCutManager
{
public:
  SDDPCutManager() = default;

  // ── Accessors ────────────────────────────────────────────────────────

  /// Per-scene cut storage.
  [[nodiscard]] const auto& scene_cuts() const noexcept
  {
    return m_scene_cuts_;
  }

  // `scene_cuts_before` accessors retired in step 4 of the cut-store
  // split plan: the per-scene snapshot now lives on each
  // `SceneCutStore::cuts_before()` member.  Callers use
  // `at(si).cuts_before()` / `at(si).set_cuts_before(n)`.

  /// Mutable per-scene cuts (for direct iteration access).
  [[nodiscard]] auto& scene_cuts() noexcept { return m_scene_cuts_; }

  /// Per-scene store accessor (step 3 of
  /// `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`).
  /// Replaces `scene_cuts()[si]` at call sites that touch one scene's cuts;
  /// keeps the migration mechanical (the wrapper's vector-like
  /// forwarders mean most reads compile unchanged after the
  /// substitution).  Returns a `SceneCutStore&`; use `.cuts()` to
  /// get the underlying `std::vector<StoredCut>&` for span-taking
  /// APIs (e.g. `save_scene_cuts_csv`).
  [[nodiscard]] SceneCutStore& at(SceneIndex scene_index) noexcept
  {
    return m_scene_cuts_[scene_index];
  }
  [[nodiscard]] const SceneCutStore& at(SceneIndex scene_index) const noexcept
  {
    return m_scene_cuts_[scene_index];
  }

  /// Resize per-scene storage to the given number of scenes.
  void resize_scenes(Index num_scenes) { m_scene_cuts_.resize(num_scenes); }

  // ── Cut count ────────────────────────────────────────────────────────

  /// Total number of stored cuts across all scenes.
  [[nodiscard]] std::ptrdiff_t num_stored_cuts() const noexcept
  {
    std::ptrdiff_t total = 0;
    for (const auto& sc : m_scene_cuts_) {
      total += std::ssize(sc);
    }
    return total;
  }

  // ── Core operations ──────────────────────────────────────────────────

  /// Store a cut in the per-scene vector.  Safe to call from scene
  /// workers concurrently since each scene has its own vector and
  /// phase access within a scene is serial.
  void store_cut(SceneIndex scene_index,
                 PhaseIndex src_phase_index,
                 const SparseRow& cut,
                 CutType type,
                 RowIndex row,
                 SceneUid scene_uid_val,
                 PhaseUid phase_uid_val);

  /// Clear all stored cut metadata (combined + per-scene).
  void clear();

  /// Remove the first @p count cuts of EACH scene from stored cuts and
  /// from the LP (a per-scene cap).
  void forget_first_cuts(std::ptrdiff_t count, PlanningLP& planning_lp);

  /// Number of stored cuts of each scene (for `stored_cut_keys_since`).
  [[nodiscard]] auto stored_cut_counts() const -> std::vector<std::ptrdiff_t>;

  /// Keys of the cuts stored after a `stored_cut_counts()` snapshot
  /// @p first (scene by scene; a scene missing from it counts from 0).
  [[nodiscard]] auto stored_cut_keys_since(
      std::span<const std::ptrdiff_t> first) const -> std::set<CutKey>;

  /// Remove exactly the stored cuts whose key is in @p keys, from the
  /// store and from their LP rows; the rows of the kept cuts are
  /// renumbered.  Returns the number of cuts removed.
  auto forget_cuts(const std::set<CutKey>& keys, PlanningLP& planning_lp)
      -> std::ptrdiff_t;

  /// Discard every cut scene `scene_index` has accumulated.  Deletes
  /// the corresponding rows from the scene's LP cells and clears
  /// `m_scene_cuts_[scene_index]`.  Used by
  /// `SDDPOptions::forward_infeas_rollback` to roll back a scene
  /// declared infeasible in the forward pass — both forward-pass
  /// feasibility cuts (PLP-style backtrack chain) and earlier
  /// backward-pass optimality cuts go: the bad trajectory that
  /// produced any of them is no longer trusted.  Returns the number
  /// of LP rows actually deleted.
  ///
  /// Shared cuts received by `scene_index` from peers via
  /// `share_cuts_for_phase` are NOT in `m_scene_cuts_[scene_index]`
  /// (they live only as LP rows + `m_active_cuts_` replay entries),
  /// so they survive this rollback — exactly the invariant that lets
  /// the next iteration's stall check distinguish "made no progress"
  /// from "received peer cuts and can retry".
  ///
  /// @param scene_index Scene whose accumulated cuts are discarded.
  /// @param planning_lp PlanningLP whose cells hold the cut rows.
  /// @param keep_feasibility Exempt `CutType::Feasibility` rows from
  ///   the rollback (PLP elastic mode) — see
  ///   `SceneCutStore::clear_with_lp`.
  /// @param keep_optimality Exempt the non-feasibility (optimality)
  ///   rows — `forward_infeas_rollback_scope = fcuts_only`.
  std::ptrdiff_t clear_scene_cuts(SceneIndex scene_index,
                                  PlanningLP& planning_lp,
                                  bool keep_feasibility = false,
                                  bool keep_optimality = false);

  /// Prune inactive cuts from all (scene, phase) LPs.
  void prune_inactive_cuts(
      const SDDPOptions& options,
      PlanningLP& planning_lp,
      const StrongIndexVector<SceneIndex,
                              StrongIndexVector<PhaseIndex, PhaseStateInfo>>&
          scene_phase_states);

  /// Cap per-scene stored cuts to max_stored_cuts (oldest dropped).
  void cap_stored_cuts(const SDDPOptions& options,
                       const PlanningLP& planning_lp);

  /// Build combined stored cuts from per-scene vectors.
  [[nodiscard]] std::vector<StoredCut> build_combined_cuts(
      const PlanningLP& planning_lp) const;

  /// Save cuts (combined + per-scene) after an iteration.
  ///
  /// When @p pool is non-null, the per-scene cut-file writes are
  /// dispatched as parallel tasks (16 sequential writes → 16 in
  /// parallel on a saturated pool, ~0.5–1 s saved per iteration on
  /// the large hydrothermal case scale).  When @p pool is null, falls back
  /// to a sequential loop — used by code paths that do not have a
  /// pool available (e.g. unit tests that exercise this method
  /// directly without going through `SDDPMethod::solve`).
  void save_cuts_for_iteration(
      IterationIndex iteration_index,
      std::span<const uint8_t> scene_feasible,
      const SDDPOptions& options,
      PlanningLP& planning_lp,
      const LabelMaker& label_maker,
      const StrongIndexVector<SceneIndex,
                              StrongIndexVector<PhaseIndex, PhaseStateInfo>>&
          scene_phase_states,
      SDDPWorkPool* pool = nullptr);

private:
  /// Per-scene cut storage — the single source of truth for every
  /// cut the SDDP method has stored.  Optimality and feasibility cuts
  /// both live here; `build_combined_cuts` exposes a union view for
  /// save paths.  Phase access within a scene is serial in the SDDP
  /// forward/backward passes, so per-scene vectors are single-writer
  /// and need no mutex.  Each `SceneCutStore` wraps the per-scene
  /// `vector<StoredCut>` plus a per-scene `cuts_before` snapshot —
  /// the wrapper exposes vector-like forwarders so existing call sites
  /// (`m_scene_cuts_[si].push_back/size/empty/clear`, range-for) keep
  /// working unchanged.  See `SceneCutStore` doc for the migration
  /// rationale.
  StrongIndexVector<SceneIndex, SceneCutStore> m_scene_cuts_ {};
};

}  // namespace gtopt
