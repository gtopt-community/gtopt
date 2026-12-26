/**
 * @file      lp_matrix_options.hpp
 * @brief     Configuration options for LP matrix assembly
 * @date      Mon Mar 24 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the LpMatrixOptions structure that controls how
 * LinearProblem instances are converted into the flat (column-major)
 * representation consumed by LP solver backends.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

#include <gtopt/basic_types.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/phase.hpp>  // PhaseIndex
#include <gtopt/planning_enums.hpp>  // CompressionCodec
#include <gtopt/scene.hpp>  // SceneIndex
#include <gtopt/sddp_enums.hpp>  // LowMemoryMode
#include <gtopt/utils.hpp>

namespace gtopt
{

class FlatLpDedupRegistry;

class SpillStore;  // fwd-decl: non-owning back-pointer carried below
class LpNameSpillStore;  // fwd-decl: non-owning back-pointer carried below

// ─── LpMatrixOptions struct ──────────────────────────────────────────────────

/**
 * @struct LpMatrixOptions
 * @brief Configuration options for converting to flat LP representation
 */
struct LpMatrixOptions
{
  double eps {0};  ///< Coefficient epsilon: |v| <= eps is treated as zero.
                   ///< If negative, no filtering is applied.
  double stats_eps {1e-10};  ///< Minimum |coefficient| tracked in stats
                             ///< min/max. Applied in addition to eps: only
                             ///< values with |v| > max(eps, stats_eps) update
                             ///< stats_min_abs. Defaults to 1e-10 for
                             ///< consistency with external LP analysis tools.
  bool col_with_names {
      false,
  };  ///< Include column names (state vars at level 0)
  bool row_with_names {false};  ///< Include row names (level >= 1)
  bool col_with_name_map {false};  ///< Include column name mapping (level >= 1)
  bool row_with_name_map {false};  ///< Include row name mapping
  OptBool compute_stats {};  ///< Compute coefficient min/max/ratio
  /// Keep the label metadata (`FlatLpMeta`) of every cell even when LP
  /// names are off.  Default false: with names off no label metadata is
  /// kept and diagnostics fall back to row / column indices.  True restores
  /// the previous behaviour (metadata always resident).
  OptBool label_meta_without_names {};
  /// Share the label metadata between a cell's LinearInterface and its
  /// retained flat-LP snapshot (one copy).  Default true; false restores
  /// the previous per-LinearInterface deep copy.
  OptBool share_label_meta {};
  /// Duplicate-label check of the LP build, run once at `flatten()`
  /// (default true): one 64-bit hash per column / row, radix-sorted with
  /// its index, exact label comparison inside equal-hash runs.  false
  /// restores the eager check (one label hash-map insert per
  /// `add_col` / `add_row`, raised at the offending call).  Same detected
  /// set and message either way.
  OptBool deferred_label_check {};

  /// Threads of the CSC passes of `flatten()` and of the Ruiz
  /// equilibration of one LP cell.  1 = the serial loops (the previous
  /// behaviour); N > 1 splits them into N fixed chunks with bit-identical
  /// results; <= 0 = auto.  Unset: `PlanningLP` resolves it to the
  /// physical cores divided by the cells it builds at once (all cores for
  /// a single-cell run, 1 when there are more cells than cores); a direct
  /// `LinearProblem::flatten` call without it stays serial.  A loop only
  /// goes parallel with at least `lp_build_min_nnz_per_thread` nonzeros
  /// per thread.
  OptInt lp_build_threads {};
  /// Minimum nonzeros per thread before a flatten / Ruiz loop is split
  /// (see `lp_build_threads`).  Build-control field, not JSON-bound;
  /// tests lower it to exercise the chunked path on small LPs.
  static constexpr std::size_t default_lp_build_min_nnz_per_thread = 1U << 18U;
  std::size_t lp_build_min_nnz_per_thread {
      default_lp_build_min_nnz_per_thread,
  };
  /// Drop the disposable (non-`HasUpdateLP`) element collections after the
  /// build under `low_memory = off` for SDDP / cascade, rebuilding them for
  /// `write_out` as `compress` does.  Default true; false keeps them
  /// resident for the whole run (the previous behaviour).  Ignored by
  /// monolithic (always keeps them) and by `compress` (always drops them).
  OptBool drop_element_collections {};
  /// Write-out source of a cell whose collections were dropped:
  /// `capture` (default: replay the output plan recorded at the first
  /// build) or `rebuild` (throw-away re-flatten at write-out).  See
  /// `OutputPlanMode`.
  std::optional<OutputPlanMode> output_plan {};
  /// `output_plan = capture` only for runs with at most this many
  /// (scene, phase) cells; above it every cell uses `rebuild`.  A captured
  /// cell keeps the element types its plan cannot replay (those whose
  /// output reads the solution: generators, demands, lines, ...) resident
  /// until write-out, so the resident memory grows with the cell count.
  /// Unset = `PlanningOptionsLP::output_plan_max_cells()` (default 1024);
  /// 0 = no cap (capture on every cell, the previous behaviour).
  OptInt output_plan_max_cells {};
  /// Where a captured output plan waits for its write-out: `memory` (as
  /// before), `compressed` (whole plan packed in RAM) or `disk` (packed,
  /// spilled to the run's `SpillStore`).  See `ResidentStorage`.
  std::optional<ResidentStorage> output_plan_storage {};
  /// Where the aperture state of the aperture-resident element types
  /// (`aperture_resident_collections`) waits between aperture visits:
  /// `memory` (element objects resident, as before), `compressed` or
  /// `disk` (their index state packed; the objects are re-created from
  /// the system on the visit).  See `ResidentStorage`.
  std::optional<ResidentStorage> aperture_resident_storage {};
  /// Where a released cell's solution cache (col_sol, col_cost,
  /// row_dual and the clamp bounds, kept under `low_memory` for the
  /// readers that run while the backend is gone) waits: `memory` (as
  /// before), `compressed` (packed in RAM) or `disk` (packed, spilled
  /// to the run's `SpillStore`); the first read restores it.
  std::optional<ResidentStorage> solution_cache_storage {};
  /// Where the saved SDDP warm-start bases of each cell (forward,
  /// backward and first-aperture basis) wait between iterations:
  /// `memory` (plain one byte per column / row, as before) or
  /// `compressed` (2 bits per status + `memory_codec` + XXH3-64 checksum
  /// in RAM; `disk` packs them like `compressed`).  Unset = `compressed`
  /// under `low_memory = compress`, `memory` otherwise.
  std::optional<ResidentStorage> basis_storage {};
  /// Keep the element types an SDDP aperture step updates (Flow and the
  /// generator / demand / capacity profiles, `HasUpdateAperture`)
  /// resident when the other disposable collections are dropped, so the
  /// backward aperture pass needs no per-visit collection rebuild
  /// (default true).  false: drop them too and rebuild per visit.
  OptBool aperture_resident_collections {};
  std::optional<LpEquilibrationMethod>
      equilibration_method {};  ///< Matrix equilibration method.
                                ///< See LpEquilibrationMethod for options.
                                ///< Unset resolves through
                                ///< `PlanningOptionsLP::equilibration_method`
                                ///< (ruiz for multi-bus Kirchhoff, else
                                ///< row_max).
  std::optional<FastSqrtMethod>
      fast_sqrt_method {};  ///< Approximate sqrt for Ruiz scaling.
                            ///< See FastSqrtMethod for options.
                            ///< Default is `ieee_halve`.

  /// Ruiz equilibration iteration cap and convergence tolerance.  JSON-bound
  /// (sibling of `equilibration_method` / `fast_sqrt_method`), so the
  /// converter can emit them and `--set lp_matrix_options.ruiz_max_iterations`
  /// can tune them.  The iterative Ruiz pass (`apply_ruiz_scaling`) runs at
  /// most `ruiz_max_iterations` row/column rescaling rounds, stopping early
  /// when the worst infinity-norm deviation from 1 drops below
  /// `ruiz_tolerance`.  Only consulted when `equilibration_method == ruiz`.
  ///
  /// Default cap is 5 (was 10).  Solvers with their own internal scaling
  /// re-equilibrate the matrix anyway, so additional Ruiz iterations add
  /// little conditioning while costing build time linearly.  5 keeps a margin
  /// of equilibration headroom for scaling-free backends (HiGHS / CLP) while
  /// halving the per-build Ruiz cost vs the old 10.
  ///
  /// Optional so a caller-supplied value and the planning-level JSON value
  /// can be told apart when the two are merged (see
  /// `PlanningOptionsLP::resolve_lp_matrix_options`); unset resolves to
  /// `default_ruiz_max_iterations` / `default_ruiz_tolerance` at the
  /// consumer site.
  static constexpr DefaultRef<int> default_ruiz_max_iterations {
      "lp-matrix",
      "ruiz-max-iterations",
  };
  static constexpr DefaultRef<double> default_ruiz_tolerance {
      "lp-matrix",
      "ruiz-tolerance",
  };
  OptInt ruiz_max_iterations {};
  OptReal ruiz_tolerance {};

  /// Keep rows tagged `SparseRow::pin_scale` (pure commitment-logic rows:
  /// u / v / w transitions, exclusion, start-up tiers, start limits,
  /// charge / discharge exclusivity, plant unit counts with unit
  /// coefficients — all ±1 rows) out of the row equilibration (row_max, Ruiz
  /// and the incremental `add_row` normalisation): their row factor stays 1.
  /// Unset = `default_pin_logic_rows` (false): they are balanced like
  /// every other row.  Opt-in: on cuc39 (MIP) pinning made the solve much
  /// slower, and kappa never moved.
  static constexpr DefaultRef<bool> default_pin_logic_rows {
      "lp-matrix",
      "pin-logic-rows",
  };
  OptBool pin_logic_rows {};

  /// Post-build cut rows (SDDP / boundary cuts: rows with a
  /// `SparseRow::pivot_col`): drop a non-pivot coefficient whose LP-space
  /// magnitude, after the α-pivot normalisation, is below the LP
  /// validator's tiny threshold (`validation.coeff_warn_min`, 1e-10), and
  /// relax the row's finite side by `|a| · max(|lb|, |ub|)` of that
  /// column so the installed row stays implied by the original (valid,
  /// marginally weaker).  Such a coefficient is dual noise below the
  /// solver tolerance (e.g. a 3e-6 $/hm³ water value under an α scale of
  /// 1e5).  Kept when the column has an infinite bound or the row is
  /// ranged / equality.  Unset = `default_drop_tiny_cut_coeffs` (true);
  /// `false` installs every coefficient as before.
  static constexpr DefaultRef<bool> default_drop_tiny_cut_coeffs {
      "lp-matrix",
      "drop-tiny-cut-coeffs",
  };
  OptBool drop_tiny_cut_coeffs {};

  /// LP-raw floor of cut coefficients, applied AFTER scaling to every
  /// cut install (loaded boundary / hot-start cuts, generated SDDP
  /// optimality and feasibility cuts, shared cuts): a term whose scaled
  /// coefficient |a_i s_i| (s_i the column scale) is below this fraction
  /// of the row's largest scaled coefficient is dropped and the row's
  /// finite side relaxed by the term's worst case over the column box
  /// (`cut_coeff_filter.hpp`), so the installed cut stays implied by the
  /// original.  The physical filters (`cut_coeff_eps`,
  /// `cut_coeff_rel_eps`) look at the unscaled row, where such a term can
  /// look fine.  Kept when the column box is unbounded or fixed.
  /// Unset = `default_cut_coeff_raw_rel_eps` (1e-9, measured on the CEN
  /// UC week: the gas-tank terms of the loaded cuts sit at 7e-15..7e-11
  /// of the row maximum, the smallest real term at 2e-5; HiGHS's default
  /// `small_matrix_value` is 1e-9 too); 0 = off (previous behaviour).
  static constexpr DefaultRef<double> default_cut_coeff_raw_rel_eps {
      "lp-matrix",
      "cut-coeff-raw-rel-eps",
  };
  OptReal cut_coeff_raw_rel_eps {};

  /// Target magnitude of the LP-space dual of rows that carry a
  /// `SparseRow::dual_hint` (reservoir energy balances).  Unset / <= 0 = off
  /// (bit-identical LP).  Rows are multiplied AFTER equilibration by
  /// `c = clamp(expected|y_LP| / target, 1/clamp, clamp)`; physical duals,
  /// cuts and outputs are unchanged (the stored row scale absorbs `c`).
  OptReal water_dual_target {};
  /// Symmetric clamp `c in [1/k, k]` for the factor above (default 1e3).
  OptReal water_dual_clamp {};
  static constexpr DefaultRef<double> default_water_dual_clamp {
      "lp-matrix",
      "water-dual-clamp",
  };

  /// EXPERIMENTAL.  Post-equilibration conditioning of the node-angle KVL
  /// rows (`Line.theta`).  The KVL dual is `dLMP / x_tau`, up to 1e6-1e7
  /// on congested low-impedance corridors.  When true, each KVL row is
  /// multiplied after equilibration by
  /// `c = clamp(x_ref / x_tau, 1/kvl_row_clamp, kvl_row_clamp)` with
  /// `x_ref` = median(X/V^2) of the network (the LP dual becomes `y / c`;
  /// physical duals, cuts and outputs unchanged).  Default off.
  OptBool kvl_row_scale {};
  OptReal kvl_row_clamp {};  ///< k in c in [1/k, k] (default 100)
  static constexpr DefaultRef<double> default_kvl_row_clamp {
      "lp-matrix",
      "kvl-row-clamp",
  };
  /// Reference x_tau.  Unset: `PlanningLP::auto_scale_theta` fills it with
  /// median(X/V^2) when `kvl_row_scale` is true.  An explicit value (also
  /// enables the scaling) overrides the median.
  OptReal kvl_x_ref {};
  /// Row scale of the KVL rows (node_angle and cycle_basis): true stores
  /// each row in rad with `SparseRow::scale = 1/scale_theta`, so its LP
  /// coefficients are ±1 on θ_LP and `x_tau·scale_theta` ≈ 1/3 on the
  /// median flow whatever the impedance base. false
  /// keeps the natural rad row of the node_angle rows (coefficients of
  /// size x_tau, 1/S_base below the bus balance rows on per-unit data);
  /// cycle_basis rows always carry the scale.  Numerics only: optimum,
  /// physical duals and outputs are the same, but a degenerate LP may
  /// land on another optimal vertex.  Unset: true only under
  /// `model_options.line_impedance_units = "pu"`
  /// (`PlanningOptionsLP::kvl_theta_row_scale`), else false.
  OptBool kvl_theta_row_scale {};

  /// Effective symmetric clamp `k` of `water_dual_clamp` /
  /// `kvl_row_clamp`: @p def when unset.  `validate_planning` rejects a
  /// value that is not finite or < 1 (`std::clamp(x, 1/k, k)` needs
  /// `1/k <= k`, and `k = 0` would scale a row by inf); a planning built
  /// without validation (library API) falls back to `1` here, i.e. the
  /// conditioning factor is the identity.
  [[nodiscard]] static constexpr double effective_row_clamp(
      const OptReal& clamp, double def) noexcept
  {
    if (!clamp.has_value()) {
      return def;
    }
    const double k = *clamp;
    return (k >= 1.0 && k <= std::numeric_limits<double>::max()) ? k : 1.0;
  }

  double scale_objective {1.0};  ///< Global divisor for all objective
                                 ///< coefficients (numerical conditioning).
                                 ///< Applied uniformly during flatten().
  std::string solver_name {};  ///< Solver backend name (empty = auto-detect)

  /// Low-memory build hint.  When set to a non-`off` value, `SystemLP`'s
  /// constructor skips the initial `LinearInterface::load_flat()` call and
  /// installs the flat LP as a deferred snapshot instead — the solver
  /// backend is reconstructed lazily on first use.  Used by SDDP and
  /// cascade methods to avoid loading every (scene, phase) backend
  /// upfront only to release it again before the first solve.
  /// Default `off`: backend is loaded eagerly (current behavior).
  LowMemoryMode low_memory_mode {LowMemoryMode::off};

  /// Codec for the deferred snapshot when `low_memory_mode == compress`.
  /// `auto_select` defers to `select_codec()` which resolves to zstd (level 1).
  CompressionCodec memory_codec {CompressionCodec::auto_select};

  /// Store an XXH3-64 integrity checksum of the original bytes in every
  /// compressed snapshot and verify it on decompression
  /// (`sddp_options.memory_checksum`).  false = legacy buffers, no check.
  bool memory_checksum {true};

  /// Compute LP fingerprint (structural hash) during flatten.
  /// Default false — only enabled when `--lp-fingerprint` is set.
  bool compute_fingerprint {false};

  /// Fingerprint depth when `compute_fingerprint` is set (see
  /// `IntegrityOptions::fingerprint_level`): 1 = structural template,
  /// 2 = + per-element value Merkle digests, 3 = + exact hash of the flat
  /// LP.
  int fingerprint_level {1};

  /// Skip the entire `LinearProblem::flatten()` matrix-build body and
  /// return an empty `FlatLinearProblem`.  Used by the write-out
  /// rebuild path in `system_lp.cpp::rebuild_collections_if_needed`
  /// where the produced flat LP is discarded — only the `add_to_lp`
  /// side effects (XLP per-element col/row indices) are needed.
  /// Setting this kills the CSC build pass, the row-bound scan, the
  /// col-bound scan, the label-name pass and the equilibration pass
  /// — typically 5–10× faster on the rebuild slice for CEN-scale
  /// cells.  Default false.
  bool skip_matrix_build {false};

  /// Release each cell's AMPL variable + metadata registry immediately
  /// after `flatten()`.  That registry exists only to resolve user
  /// constraints during the build (`find_ampl_col` / `collect_sum_cols`)
  /// and is never read afterwards, so freeing it reclaims memory —
  /// hundreds of MB at CEN scale — for the rest of the solve.  INTERNAL
  /// build-control flag (like `skip_matrix_build`), deliberately NOT
  /// JSON-bound: the production solve path
  /// (`gtopt_lp_runner::prepare_matrix_options`) turns it on, while the
  /// direct `PlanningLP` / `SystemLP` APIs leave it `false` so white-box
  /// tests can still inspect the registry via `find_ampl_col` after
  /// building.  Default false.
  bool release_ampl_after_flatten {false};

  /** @brief LP coefficient ratio threshold for numerical conditioning
   * diagnostics.  When the global max/min |coefficient| ratio exceeds this
   * value, a per-scene/phase breakdown is printed.  (default: 1e7) */
  OptReal lp_coeff_ratio_threshold {};

  /// Build-time LP validation thresholds and on/off flag.  When enabled
  /// (default true at the consumer site), LinearInterface emits
  /// spdlog::warn lines as bad coefficients / bounds / RHS / objective
  /// values land in the LP, capped per-kind to avoid log-spam.  See
  /// LpValidationOptions for individual thresholds.
  LpValidationOptions validation {};

  /// Optional (scene, phase) UIDs of the LP cell currently being
  /// flattened.  Used to prepend `[s14 p46]` to per-cell LP_QUALITY
  /// messages so they line up with `SDDP Forward / Backward` info
  /// lines (which also print UIDs, not internal indices).  Set by
  /// `system_lp.cpp::flatten_from_collections` and read by
  /// `LinearProblem::flatten`.  Stored as strong-typed UIDs, not a
  /// pre-formatted string, so consumers can also use them for
  /// structured logging or per-cell stat aggregation.  Not merged
  /// across LpMatrixOptions.
  std::optional<SceneUid> flatten_scene_uid {};
  std::optional<PhaseUid> flatten_phase_uid {};

  /// Non-owning back-pointer to the run-lifetime async metadata store
  /// (`PlanningLP::m_name_store_`).  When non-null (set only when names are
  /// kept and the method is not monolithic), `create_linear_interface` spills
  /// each cell's label metadata here and drops the resident copy; `write_lp`
  /// reloads it on demand.  Null disables the spill (current behaviour).
  /// Build-control carrier only — NOT merged, serialised, or compared.
  LpNameSpillStore* name_store {nullptr};

  /// Non-owning back-pointer to the run-lifetime spill store of the
  /// `disk` resident storages (`PlanningLP::m_spill_store_`).  Null: a
  /// `disk` storage falls back to `compressed`.  Build-control carrier
  /// only — NOT merged, serialised, or compared.
  SpillStore* spill_store {nullptr};

  /// Shared cross-cell snapshot dedup registry (see
  /// `FlatLpDedupRegistry` in memory_compress.hpp).  Installed by
  /// `PlanningLP::create_systems` under `low_memory = compress`; each
  /// cell's compressed flat LP is then stored as an XOR delta against
  /// one base per (kind, phase).  Null disables dedup.  Build-control
  /// carrier only — NOT merged, serialised, or compared.
  std::shared_ptr<FlatLpDedupRegistry> dedup_registry {};

  /// Drop the disposable (non-`HasUpdateLP`) element collections after the
  /// build even under `low_memory = off`, and rebuild them on demand for
  /// `write_out` exactly as `compress` does.  Set by
  /// `PlanningLP::create_systems` for SDDP / cascade (whose code already
  /// follows the compress rebuild discipline); left false for monolithic,
  /// whose post-solve paths (MIP start, investment master) read the
  /// collections directly.  On the CEN 2y case the disposable wrappers
  /// were ~10.7 GiB of the 26 GiB `off` peak.  Build-control carrier only
  /// — NOT merged, serialised, or compared.
  bool drop_disposable_collections {false};

  /// Keep the structural ROW label metadata even with names off.  Only the
  /// SDDP investment master needs it (it finds each candidate's capacity
  /// row through `row_label_at`); every other names-off build keeps no
  /// label metadata at all.  Build-control carrier only — NOT merged,
  /// serialised, or compared.
  bool keep_row_label_meta {false};

  /// Merge optional fields from another LpMatrixOptions.
  /// Non-optional fields (eps, col_with_names, etc.) are not merged —
  /// first-value-wins semantics like SolverOptions.
  void merge(const LpMatrixOptions& other)
  {
    merge_opt(lp_coeff_ratio_threshold, other.lp_coeff_ratio_threshold);
    merge_opt(equilibration_method, other.equilibration_method);
    merge_opt(fast_sqrt_method, other.fast_sqrt_method);
    merge_opt(compute_stats, other.compute_stats);
    merge_opt(drop_element_collections, other.drop_element_collections);
    merge_opt(output_plan, other.output_plan);
    merge_opt(output_plan_max_cells, other.output_plan_max_cells);
    merge_opt(output_plan_storage, other.output_plan_storage);
    merge_opt(aperture_resident_storage, other.aperture_resident_storage);
    merge_opt(solution_cache_storage, other.solution_cache_storage);
    merge_opt(basis_storage, other.basis_storage);
    merge_opt(aperture_resident_collections,
              other.aperture_resident_collections);
    merge_opt(share_label_meta, other.share_label_meta);
    merge_opt(deferred_label_check, other.deferred_label_check);
    merge_opt(lp_build_threads, other.lp_build_threads);
    merge_opt(label_meta_without_names, other.label_meta_without_names);
    merge_opt(ruiz_max_iterations, other.ruiz_max_iterations);
    merge_opt(ruiz_tolerance, other.ruiz_tolerance);
    merge_opt(pin_logic_rows, other.pin_logic_rows);
    merge_opt(drop_tiny_cut_coeffs, other.drop_tiny_cut_coeffs);
    merge_opt(cut_coeff_raw_rel_eps, other.cut_coeff_raw_rel_eps);
    merge_opt(water_dual_target, other.water_dual_target);
    merge_opt(water_dual_clamp, other.water_dual_clamp);
    merge_opt(kvl_row_scale, other.kvl_row_scale);
    merge_opt(kvl_row_clamp, other.kvl_row_clamp);
    merge_opt(kvl_x_ref, other.kvl_x_ref);
    merge_opt(kvl_theta_row_scale, other.kvl_theta_row_scale);
    validation.merge(other.validation);
    if (!other.solver_name.empty()) {
      solver_name = other.solver_name;
    }
  }

  /// Fill every *unset* user-facing optional field from @p base, keeping
  /// the fields already set here (explicit value wins only when set).
  /// Covers exactly the JSON-mapped fields (`merge` above); the
  /// build-internal fields (names, eps, solver, low-memory, ...) are
  /// untouched.
  void fill_unset_from(const LpMatrixOptions& base)
  {
    auto merged = base;
    merged.merge(*this);
    lp_coeff_ratio_threshold = merged.lp_coeff_ratio_threshold;
    equilibration_method = merged.equilibration_method;
    fast_sqrt_method = merged.fast_sqrt_method;
    compute_stats = merged.compute_stats;
    drop_element_collections = merged.drop_element_collections;
    output_plan = merged.output_plan;
    output_plan_max_cells = merged.output_plan_max_cells;
    output_plan_storage = merged.output_plan_storage;
    aperture_resident_storage = merged.aperture_resident_storage;
    solution_cache_storage = merged.solution_cache_storage;
    basis_storage = merged.basis_storage;
    aperture_resident_collections = merged.aperture_resident_collections;
    share_label_meta = merged.share_label_meta;
    deferred_label_check = merged.deferred_label_check;
    lp_build_threads = merged.lp_build_threads;
    label_meta_without_names = merged.label_meta_without_names;
    ruiz_max_iterations = merged.ruiz_max_iterations;
    ruiz_tolerance = merged.ruiz_tolerance;
    pin_logic_rows = merged.pin_logic_rows;
    drop_tiny_cut_coeffs = merged.drop_tiny_cut_coeffs;
    cut_coeff_raw_rel_eps = merged.cut_coeff_raw_rel_eps;
    water_dual_target = merged.water_dual_target;
    water_dual_clamp = merged.water_dual_clamp;
    kvl_row_scale = merged.kvl_row_scale;
    kvl_row_clamp = merged.kvl_row_clamp;
    kvl_x_ref = merged.kvl_x_ref;
    kvl_theta_row_scale = merged.kvl_theta_row_scale;
    validation = merged.validation;
  }
};

/// True when `lp_matrix_options.output_plan_max_cells` turns
/// `output_plan = capture` into `rebuild` for a run of @p num_cells
/// (scene, phase) cells: a positive cap below the cell count.  A cap
/// <= 0 never applies (capture on every cell).
[[nodiscard]] constexpr bool output_plan_capped(std::int64_t num_cells,
                                                std::int64_t max_cells) noexcept
{
  return max_cells > 0 && num_cells > max_cells;
}

}  // namespace gtopt
