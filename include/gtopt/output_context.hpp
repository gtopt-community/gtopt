/**
 * @file      output_context.hpp
 * @brief     Output context for writing LP results to Parquet/CSV
 * @date      Mon Mar 24 20:39:03 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the OutputContext class and the probe_parquet_codec
 * utility for writing LP solution results to Parquet or CSV files.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/output_encoding.hpp>
#include <gtopt/output_plan.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>

#if GTOPT_USE_ARROW
namespace arrow
{
class Status;
}  // namespace arrow
#endif

namespace gtopt
{

class OutputSceneSink;

namespace detail
{
/// Element uid of a long-form output field name `uid:<digits>`, parsed
/// straight into `Uid` (int32) with `std::from_chars`.  Returns `-1` when
/// the prefix is missing, the suffix is not all decimal digits, or the
/// value does not fit int32 (no int64 intermediate, no truncation); the
/// writer logs a warning and emits such a field with `uid = -1`.
[[nodiscard]] auto parse_uid_suffix(std::string_view fname) noexcept -> Uid;
}  // namespace detail

/// Probe the Arrow/Parquet runtime to determine the best available codec for
/// the requested name.  Uses `arrow::util::Codec::IsAvailable()` — the
/// correct runtime check — rather than `parquet::IsCodecSupported()`, which
/// only validates the enum value and does **not** detect codecs that were
/// absent when the Arrow library was compiled.
///
/// Falls back (with a WARN log) to `"gzip"`, then to `""` (uncompressed) when
/// the requested codec is unavailable.
///
/// **Call once at program startup** (e.g. in `gtopt_main()` after loading
/// options) and store the result in `planning.options.output_compression` so
/// that every downstream write uses the same pre-validated codec without
/// re-probing on each file.
[[nodiscard]] std::string probe_parquet_codec(std::string_view requested);

/// Write @p table exactly like every element output: `<stem>.parquet`
/// for @p format `"parquet"` (codec @p compression, run-manifest footer
/// key), else `<stem>.csv` (`.csv.zst` / `.csv.gz` with a codec) through
/// `arrow::csv::WriteCSV`.  Sandboxed (the parent directory is created),
/// hashed for the output certificate, sealed with `encrypt_outputs`.
/// Pass `options.output_format()` / `options.output_compression()`.
/// @p confidential: in confidential market mode the file is sealed
/// (`<file>.gtseal`) or omitted (`confidential_audit = omit`) whatever
/// its name; outside that mode it is written plain.  @p encoding: the
/// Parquet encoding knobs (`options.output_encoding()`); the default is
/// the former writer.
#if GTOPT_USE_ARROW
[[nodiscard]] arrow::Status write_output_table(
#else
[[nodiscard]] std::expected<void, std::string> write_output_table(
#endif
    std::string_view format,
    const std::filesystem::path& stem,
    const ArrowTable& table,
    std::string_view compression,
    bool confidential = false,
    const OutputEncoding& encoding = {});

namespace detail
{
/// True when @p T is a per-block inner map (the `mapped_type` of an
/// STB-style holder's outer map): it exposes `mapped_type` and is not
/// itself the scalar index value.  Used by `OutputContext::first_index_of`
/// to decide whether the outer map's value is a nested block map (STB) or
/// the index value directly (ST / T / GSTB).
template<typename T, typename = void>
inline constexpr bool is_nested_block_map_v = false;
template<typename T>
inline constexpr bool is_nested_block_map_v<
    T,
    std::void_t<typename std::remove_cvref_t<T>::mapped_type,
                decltype(std::declval<std::remove_cvref_t<T>>().begin())>> =
    true;

/// The LP-index value type stored in an index holder
/// (`ColIndex` / `RowIndex`).  For STB-style nested holders this is the
/// inner block map's `mapped_type`; for ST / T / GSTB it is the outer
/// map's `mapped_type` directly.
template<typename IndexHolder, typename = void>
struct holder_index_value
{
  using type = typename std::remove_cvref_t<IndexHolder>::mapped_type;
};
template<typename IndexHolder>
struct holder_index_value<
    IndexHolder,
    std::void_t<typename std::remove_cvref_t<
        typename std::remove_cvref_t<IndexHolder>::mapped_type>::mapped_type>>
{
  using type = typename std::remove_cvref_t<
      typename std::remove_cvref_t<IndexHolder>::mapped_type>::mapped_type;
};
template<typename IndexHolder>
using holder_index_value_t = typename holder_index_value<IndexHolder>::type;
}  // namespace detail

class OutputContext
{
public:
  /// Row-label lookup for the long-form output emission: the grid-slot
  /// index of a sparse field entry indexes these vectors to recover the
  /// row's (scenario, stage, block) uids.  One instance per holder
  /// layout (STB / ST / T) is built at construction from the FlatHelper
  /// uid grids; ST leaves `block_uids` empty and T leaves
  /// `scenario_uids` + `block_uids` empty — absent axes emit 0 in the
  /// long table, matching the historical writer.
  struct PreludeUids
  {
    std::vector<Uid> scenario_uids;
    std::vector<Uid> stage_uids;  ///< always populated; defines row count
    std::vector<Uid> block_uids;
  };

  /// One element's output stream under a `(class, field, suffix)` key:
  /// sparse `(grid-slot, value)` entries ascending by slot — exactly
  /// the holder's own samples, no dense-grid intermediate (the former
  /// wide layout scanned scenarios × blocks slots per stream at write
  /// time).  Explicit zero values are always kept here; the writer drops
  /// them only when `dense` is false, which preserves the
  /// post-collection integer-snapping hook (`add_col_sol_integer`).
  /// `dense` follows `options.output_dense_integer` for the `_sol` stream
  /// of an integer / binary column and `options.output_dense_continuous`
  /// for every other `_sol` / `_cost` stream (both default true): a zero
  /// is an explicit 0 row, and only a cell the element has no value for
  /// is missing.
  struct FieldEntry
  {
    /// The element uid written in the `uid` column: the element's own
    /// uid whatever `use_uid_fname` says, -1 only for a
    /// negative uid.  Resolved once at collection time — no per-field
    /// label string is built and parsed back.
    Uid uid {-1};
    SparseEntries entries;
    const PreludeUids* prelude {nullptr};
    bool dense {false};  ///< write the zeros too (see above)
    /// Field label (`uid:-3` / `<name>:42`), kept ONLY when `uid` is -1,
    /// for the writer's one-line "written with uid = -1" warning.
    Name name {};
  };

  using FieldVector = std::vector<FieldEntry>;

  /// Map key for `field_vector_map`: (cname, fname, sname).
  /// All three are static `string_view` literals (class_name / field-name
  /// constants / fixed suffix tag), so this is a zero-allocation key —
  /// replaces the former `pair<string_view, Name>` whose `Name` (std::string)
  /// was freshly heap-allocated via `as_label(fname, sname)` on every call.
  using ClassFieldName = std::array<std::string_view, 3>;
  struct ClassFieldNameHash
  {
    [[nodiscard]] std::size_t operator()(const ClassFieldName& k) const noexcept
    {
      // Mix three string_view hashes with golden-ratio constants.  Keys
      // are short (≤ 2 dozen chars each) and the population is tiny
      // (a few dozen per OutputContext) so a plain combine is fine.
      constexpr std::uint64_t kMix = 0x9e3779b97f4a7c15ULL;
      const std::uint64_t h0 = std::hash<std::string_view> {}(k[0]);
      const std::uint64_t h1 = std::hash<std::string_view> {}(k[1]);
      const std::uint64_t h2 = std::hash<std::string_view> {}(k[2]);
      std::uint64_t h = h0;
      h ^= h1 + kMix + (h << 6U) + (h >> 2U);
      h ^= h2 + kMix + (h << 6U) + (h >> 2U);
      return static_cast<std::size_t>(h);
    }
  };
  using FieldVectorMap =
      std::unordered_map<ClassFieldName, FieldVector, ClassFieldNameHash>;

  explicit OutputContext(const SystemContext& psc,
                         LinearInterface& linear_interface,
                         SceneUid scene_uid = make_uid<Scene>(0),
                         PhaseUid phase_uid = make_uid<Phase>(0),
                         bool is_continuous_phase = false);

  /// Capturing context (`output_plan = capture`): every emit is recorded
  /// into @p plan instead of collected, nothing reads the (not yet
  /// solved) LP values.  Used once per cell right after its first build.
  /// The LP-dependent choices (factor family, integer-dense test) are
  /// recorded as references and resolved again at replay.
  OutputContext(const SystemContext& psc,
                LinearInterface& linear_interface,
                SceneUid scene_uid,
                PhaseUid phase_uid,
                bool is_continuous_phase,
                OutputPlan& plan);

  // ── Output plan support ──────────────────────────────────────────

  /// True while capturing an output plan.
  [[nodiscard]] constexpr bool capturing() const noexcept
  {
    return m_capture_ != nullptr;
  }

  /// An emit since the last `reset_plan_taint()` read solution values,
  /// the simulation registries, or used an emit the plan cannot express:
  /// the element type cannot be replayed from a plan.
  [[nodiscard]] constexpr bool plan_read_taint() const noexcept
  {
    return m_read_taint_;
  }

  /// `system_context()` was used since the last `reset_plan_taint()`:
  /// the element may look other collections up, so no collection may be
  /// missing when it runs (whole-cell fallback to `rebuild`).
  [[nodiscard]] constexpr bool plan_ctx_taint() const noexcept
  {
    return m_ctx_taint_;
  }

  constexpr void reset_plan_taint() noexcept
  {
    m_read_taint_ = false;
    m_ctx_taint_ = false;
  }

  /// Replay the recorded streams of element type @p type_index of
  /// @p plan (entry arrays resident) into this context, as the live
  /// `add_to_output` visit of that type would have collected them.
  void replay(const OutputPlan& plan, std::size_t type_index);

  [[nodiscard]] auto&& options() const noexcept { return sc.get().options(); }

  /// Borrow the owning `SystemContext` so output sites can reach the
  /// persistent registries (e.g. `simulation()`, `system()`) that survive
  /// per-cell LP rebuilds under `low_memory = compress`.  Used by
  /// `FutureCostLP::add_to_output` to SELF-FIND its α columns + rebase offset
  /// at write time rather than relying on a per-cell stash.
  [[nodiscard]] const SystemContext& system_context() const noexcept
  {
    m_ctx_taint_ = true;
    return sc.get();
  }

  /// The run's `SimulationLP` (persistent registries: state variables,
  /// α columns, ...), without the cross-collection reach of
  /// `system_context()`.  Its contents may change after the build, so an
  /// element that reads it is visited live, never replayed from a plan.
  [[nodiscard]] const SimulationLP& simulation() const noexcept
  {
    m_read_taint_ = true;
    return sc.get().simulation();
  }

  /// The cell's scene / phase (fixed for the cell's lifetime).
  [[nodiscard]] const SceneLP& cell_scene() const noexcept;
  [[nodiscard]] const PhaseLP& cell_phase() const noexcept;

  /// Physical primal value at the given LP column.  Equivalent to
  /// `linear_interface().get_col_sol()[col]` but reads from the
  /// already-cached `col_sol_span` so callers in `add_to_output`
  /// don't need to re-fetch the LP-solution view.  Used by the
  /// reconstruction sites (e.g. the planned P0 demand-failure
  /// rewrite) that need to read a surviving variable's primal value
  /// in order to compute the substituted variable's output.
  [[nodiscard]] constexpr double primal(ColIndex col) const noexcept
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return 0.0;
    }
    return col_sol_span[col];
  }

  /// Physical LP reduced cost (in `$/[unit]`) at the given LP column.
  /// Counterpart to :func:`primal` that reads the already-cached
  /// `col_cost_span`.  Used by `LineLP::add_to_output` (and any other
  /// reconstruction site) that combines per-direction LP columns into
  /// a single output stem and needs the rc of each piece to choose a
  /// signed combined rc.
  [[nodiscard]] constexpr double cost(ColIndex col) const noexcept
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return 0.0;
    }
    return col_cost_span[col];
  }

  /// Physical row dual at the given LP row.  Row counterpart of
  /// :func:`cost`; used by reconstruction sites that report the reduced
  /// cost of a substituted slack as `-dual` of the row it was folded into
  /// (e.g. the slack-free `GeneratorProfile` form).  Callers MUST check
  /// `has_row_duals()` first.  The value is BEFORE the per-block
  /// cost-factor unfolding (÷ probability · discount · duration) that
  /// `add_row_dual` applies: combine such values linearly and emit them
  /// through `add_dual_derived_values`, which applies the same unfolding.
  /// Bounds-checked: a row outside the published duals (no duals at all,
  /// or a row index past them) returns quiet NaN instead of reading out
  /// of range, so a missed `has_row_duals()` check shows up as NaN in
  /// the output, never as undefined behaviour.
  [[nodiscard]] constexpr double dual(RowIndex row) const noexcept
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return 0.0;
    }
    const auto i = row.value_of();
    if (i < 0 || std::cmp_greater_equal(i, row_dual_span.size())) {
      return std::numeric_limits<double>::quiet_NaN();
    }
    return row_dual_span[row];
  }

  /// (scene, phase) of the cell being written.
  [[nodiscard]] constexpr SceneUid scene_uid() const noexcept
  {
    return m_scene_uid_;
  }
  [[nodiscard]] constexpr PhaseUid phase_uid() const noexcept
  {
    return m_phase_uid_;
  }

  /// True when the solve published reduced costs.  False under the
  /// dual-recovery bail (MIP primal preserved, duals unavailable —
  /// see `fix_mip_and_resolve_duals`): reconstruction sites that read
  /// `cost()` per column MUST check this and skip their `:cost`
  /// streams instead of indexing the empty span (production SIGABRT,
  /// 2026-07-13, span:302 hardening assert).
  [[nodiscard]] constexpr bool has_col_costs() const noexcept
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return false;
    }
    return !col_cost_span.empty();
  }

  /// Row-dual counterpart of `has_col_costs()`.
  [[nodiscard]] constexpr bool has_row_duals() const noexcept
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return false;
    }
    return !row_dual_span.empty();
  }

  /// Emit `<col_name>_sol` values derived from row duals (see `dual`):
  /// the holder carries linear combinations of folded duals and receives
  /// the Power-family inverse cost factors, so the written value is on
  /// the same $/MW(h) scale as the plane / bus duals.
  constexpr void add_dual_derived_values(std::string_view cname,
                                         std::string_view col_name,
                                         const Id& id,
                                         const STBIndexHolder<double>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;  // built from `dual()` reads
      return;
    }
    add_field_values(cname,
                     col_name,
                     "sol",
                     id,
                     holder,
                     &stb_prelude,
                     sc.get().block_icost_factors());
  }

  // ── Value-emit overloads (precomputed `(s,t,b) → double`) ────────
  //
  // Counterpart to the index-emit overloads below.  These take a
  // holder whose values are already physical doubles (rather than
  // LP column / row indices) and emit them directly, applying the
  // same per-block factor pipeline as the index variant so the CSV
  // output is bit-for-bit compatible with the LP-emitted form.
  //
  // Use case: model rewrites that fold an LP variable away via
  // substitution (e.g. the planned P0 demand-failure rewrite
  // `fail = lmax − load`).  The substituted variable no longer
  // exists as an LP column, so its `:sol` / `:cost` outputs must be
  // reconstructed from observable quantities (parameters + the
  // surviving variable's primal/dual values) and emitted directly.
  // The new `add_to_output` site builds an
  // `STBIndexHolder<double>` of reconstructed values and hands it
  // to these methods — same semantics, no LP column lookup.

  constexpr void add_col_sol_values(std::string_view cname,
                                    std::string_view col_name,
                                    const Id& id,
                                    const STBIndexHolder<double>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field_values(cname,
                     col_name,
                     "sol",
                     id,
                     holder,
                     &stb_prelude,
                     block_factor_matrix_t {});
  }

  /// The 0 values of the blocks where `lp_reduction` built no column for
  /// an active element (see `ZeroCells`).  Call it after the emit of the
  /// columns of the same stream; the two sets of blocks are disjoint.
  /// @p binary: status / startup / shutdown stream
  /// (`output_dense_integer`).
  void add_col_sol_zeros(std::string_view cname,
                         std::string_view col_name,
                         const Id& id,
                         const ZeroCells& cells,
                         bool binary = false)
  {
    if (cells.empty() || !emit_solution(cname)) {
      return;
    }
    add_col_sol_values(cname, col_name, id, cells);
    if (binary) {
      mark_last_binary(ClassFieldName {cname, col_name, "sol"});
    }
  }

  /// Extras-gated variant of `add_col_sol_values`.  Same on-disk
  /// shape (`<col_name>_sol.parquet`) and same encoding; gated on
  /// `OutputFlags::extras` instead of `solution` so the caller can
  /// keep the stream around for opt-in audits without bloating the
  /// default footprint.  Used by `GeneratorLP::add_to_output` for
  /// the per-block VOM / fuel cost decomposition (no current consumer
  /// reads these — `srmc_sol` already covers the marginal-cost use
  /// case).
  constexpr void add_col_sol_values_extras(std::string_view cname,
                                           std::string_view col_name,
                                           const Id& id,
                                           const STBIndexHolder<double>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field_values(cname,
                     col_name,
                     "sol",
                     id,
                     holder,
                     &stb_prelude,
                     block_factor_matrix_t {});
  }

  constexpr void add_col_cost_values(std::string_view cname,
                                     std::string_view col_name,
                                     const Id& id,
                                     const STBIndexHolder<double>& holder)
  {
    if (!emit_reduced_cost(cname)) {
      return;
    }
    // Mirrors the `:cost` factor pipeline of `add_col_cost`: applies
    // `block_icost_factors` so the emitted scalar lands on the same
    // physical-cost scale that an LP-derived reduced cost would.
    // Callers that wish to emit values already on physical scale
    // (no further multiplication) should construct the holder so
    // each entry is `physical_value × block_ecost_factor[s,t,b]`.
    add_field_values(cname,
                     col_name,
                     "cost",
                     id,
                     holder,
                     &stb_prelude,
                     sc.get().block_icost_factors());
  }

  /// Extras-gated variant of `add_col_cost_values`.  Same on-disk
  /// shape (`<col_name>_cost.parquet`) and same factor pipeline;
  /// gated on `OutputFlags::extras` instead of `reduced_cost` so the
  /// caller can keep the stream around for opt-in audits without
  /// bloating the default footprint.  Used by `LineLP::add_to_output`
  /// for the inactive-direction reduced cost ``flowe_cost`` that
  /// complements the default-emitted signed combined ``flow_cost``.
  constexpr void add_col_cost_values_extras(
      std::string_view cname,
      std::string_view col_name,
      const Id& id,
      const STBIndexHolder<double>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field_values(cname,
                     col_name,
                     "cost",
                     id,
                     holder,
                     &stb_prelude,
                     sc.get().block_icost_factors());
  }

  constexpr void add_row_dual_values(std::string_view cname,
                                     std::string_view row_name,
                                     const Id& id,
                                     const STBIndexHolder<double>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    add_field_values(cname,
                     row_name,
                     "dual",
                     id,
                     holder,
                     &stb_prelude,
                     sc.get().block_icost_factors());
  }

  /// Read-only view of the accumulated field map, keyed by
  /// `(class_name, field_name, suffix)`.  Each entry is a `FieldVector`
  /// of sparse `FieldEntry` streams (see above).  Exposed for regression
  /// tests that need to assert on the schema (column presence, naming)
  /// or the collected values without going end-to-end through the
  /// Parquet writer.  Not part of the production code path — `write`
  /// consumes the map directly.
  [[nodiscard]] constexpr const auto& fields() const noexcept
  {
    return field_vector_map;
  }

  // ── STB/GSTB block-indexed overloads ─────────────────────────────

  constexpr void add_col_sol(std::string_view cname,
                             std::string_view col_name,
                             const Id& id,
                             const GSTBIndexHolder<ColIndex>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "sol",
              id,
              holder,
              col_sol_span,
              &stb_prelude,
              block_factor_matrix_t {});
  }

  constexpr void add_col_sol(std::string_view cname,
                             std::string_view col_name,
                             const Id& id,
                             const STBIndexHolder<ColIndex>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "sol",
              id,
              holder,
              col_sol_span,
              &stb_prelude,
              block_factor_matrix_t {});
  }

  /// Integer-snapping variant of ``add_col_sol`` for binary / integer
  /// LP columns (commitment ``status`` / ``startup`` / ``shutdown``).
  /// The MIP solver returns these within a small feasibility tolerance
  /// (~1e-6) of 0 or 1, but in practice the float32 grid + per-column
  /// decimal rounding leaves a small tail of fractional reports
  /// (e.g. 0.058, 0.629) even on a MIP solved to a zero gap.  Snap each value
  /// to ``int(round(v))`` after the standard ``add_field`` collection so the
  /// output parquet carries clean 0/1 integers, matching the LP variable's
  /// declared type.  Calling site for ``CommitmentLP``.
  ///
  /// LP-relax gate: when the phase is solved as a continuous LP (via
  /// ``model_options.continuous_phases`` or per-phase ``continuous:
  /// true``), the binary variable is genuinely fractional and the
  /// fractional reading is the meaningful output — snapping would
  /// corrupt it.  The dual-extraction pass also re-solves
  /// LP-relaxed, but with the binaries fixed at their MIP 0/1
  /// values, so col_sol is already integer-valued there and snapping
  /// would be a no-op; we still skip it to keep the policy "snap iff
  /// the solver was asked to enforce integrality on this phase".
  ///
  /// Element-level relax gate: @p relaxed is the element's own LP-relax
  /// flag (`Commitment.relax`,
  /// `LineCommitment.relax`).  A relaxed element's columns are continuous
  /// in `[0, 1]` even in a MIP phase, so its fractional LP value IS the
  /// solution and is written unrounded (rounding would, e.g., report a
  /// unit at u = 0.6 as fully on).
  constexpr void add_col_sol_integer(std::string_view cname,
                                     std::string_view col_name,
                                     const Id& id,
                                     const STBIndexHolder<ColIndex>& holder,
                                     bool relaxed = false)
  {
    if (!emit_solution(cname)) {
      return;
    }
    // Nothing appended (empty holder / span / samples): the last entry
    // under this key, if any, is ANOTHER element's, so neither mark nor
    // snap it (a relaxed element's fractional values would be rounded).
    if (!add_field(cname,
                   col_name,
                   "sol",
                   id,
                   holder,
                   col_sol_span,
                   &stb_prelude,
                   block_factor_matrix_t {}))
    {
      return;
    }
    // A relaxed element / continuous phase builds these columns
    // continuous, so `add_field`'s integrality test does not mark them;
    // they are still the binary-domain stream (status, startup, ...)
    // and follow `output_dense_integer` just the same.
    mark_last_binary(ClassFieldName {cname, col_name, "sol"});
    if (m_is_continuous_phase_ || relaxed) {
      return;
    }
    if (m_capture_ != nullptr) [[unlikely]] {
      m_capture_->streams.back().snap = true;
      return;
    }
    // Post-process: snap the just-appended entry's values to the
    // nearest integer.  Values snapped to exactly 0 are written unless
    // ``output_dense_integer = false``.
    const ClassFieldName key {cname, col_name, "sol"};
    auto it = field_vector_map.find(key);
    if (it == field_vector_map.end() || it->second.empty()) {
      return;
    }
    auto& field = it->second.back();
    for (auto& entry : field.entries) {
      entry.second = std::round(entry.second);
    }
  }

  /// Integer output of a commitment start / stop pair (v, w) whose
  /// columns may be continuous (`transition_integrality = continuous` or
  /// `selective`).  With a binary status, the logic row
  /// `u − u₋₁ = v − w` and `v + w ≤ 1` leave only the tie v = w = x ≤ ½
  /// fractional; lowering both by their common part min(v, w) keeps the
  /// logic row and every tie-safe row satisfied (see
  /// transition_integrality.hpp), so each pair is written as
  /// round(v − m), round(w − m) with m = max(0, min(v, w)), never as the
  /// 1 / 1 that `std::round(½)` would give.  A pair whose partner is
  /// missing is snapped as is.  Relaxed elements, continuous phases and
  /// plan capture fall back to `add_col_sol_integer` (raw values /
  /// recorded streams; capture marks the type as reading values).
  void add_transition_sol_integer(std::string_view cname,
                                  std::string_view startup_name,
                                  std::string_view shutdown_name,
                                  const Id& id,
                                  const STBIndexHolder<ColIndex>& startup,
                                  const STBIndexHolder<ColIndex>& shutdown,
                                  bool relaxed = false)
  {
    if (m_capture_ != nullptr || m_is_continuous_phase_ || relaxed) {
      if (m_capture_ != nullptr) {
        m_read_taint_ = true;
      }
      add_col_sol_integer(cname, startup_name, id, startup, relaxed);
      add_col_sol_integer(cname, shutdown_name, id, shutdown, relaxed);
      return;
    }
    if (!emit_solution(cname)) {
      return;
    }
    const auto untied =
        [&](const STBIndexHolder<ColIndex>& own,
            const STBIndexHolder<ColIndex>& partner) -> STBIndexHolder<double>
    {
      STBIndexHolder<double> values;
      for (const auto& [st_key, cols] : own) {
        const auto pit = partner.find(st_key);
        auto& out_cols = values[st_key];
        for (const auto& [buid, col] : cols) {
          const double x = col_sol_span[col];
          double common = 0.0;
          if (pit != partner.end()) {
            if (const auto it = pit->second.find(buid); it != pit->second.end())
            {
              common = std::max(0.0, std::min(x, col_sol_span[it->second]));
            }
          }
          out_cols[buid] = std::round(x - common);
        }
      }
      return values;
    };
    const auto emit =
        [&](std::string_view name, const STBIndexHolder<double>& values)
    {
      const ClassFieldName key {cname, name, "sol"};
      const auto before = [&]
      {
        const auto it = field_vector_map.find(key);
        return it == field_vector_map.end() ? std::size_t {0}
                                            : it->second.size();
      }();
      add_field_values(cname,
                       name,
                       "sol",
                       id,
                       values,
                       &stb_prelude,
                       block_factor_matrix_t {});
      const auto it = field_vector_map.find(key);
      if (it != field_vector_map.end() && it->second.size() > before) {
        mark_last_binary(key);
      }
    };
    emit(startup_name, untied(startup, shutdown));
    emit(shutdown_name, untied(shutdown, startup));
  }

  /// Extras-gated variant of `add_col_sol(..., STBIndexHolder<ColIndex>)`.
  /// File name stays `<col_name>_sol.parquet`; only the gate moves to
  /// `OutputFlags::extras`.  Used by LineLP for piecewise-segment
  /// slices, line losses, and overload slacks — none of which any
  /// current consumer reads.
  constexpr void add_col_sol_extras(std::string_view cname,
                                    std::string_view col_name,
                                    const Id& id,
                                    const STBIndexHolder<ColIndex>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "sol",
              id,
              holder,
              col_sol_span,
              &stb_prelude,
              block_factor_matrix_t {});
  }

  /// Sum-of-cols solution overload: writes Σ col_sol[col] for each
  /// block.  Used by `piecewise_direct` line-loss mode to emit
  /// `Line.flowp:sol` / `Line.flown:sol` as the per-block segment-sum
  /// even though no aggregator LP column was created.  The output
  /// scalar is the same value the AMPL resolver computes for
  /// `line.flowp` via the multi-col registration (see
  /// `AmplVariable::block_cols_sum` and `LineLP::add_to_lp`), so
  /// downstream consumers — solution.csv, the `line.flow` derivation,
  /// PAMPL user-constraints — see a consistent flow scalar across LP /
  /// AMPL / output regardless of whether the line is aggregator-mode or
  /// direct-mode.
  constexpr void add_col_sol(
      std::string_view cname,
      std::string_view col_name,
      const Id& id,
      const STBIndexHolder<std::vector<ColIndex>>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field_sum(cname,
                  col_name,
                  "sol",
                  id,
                  holder,
                  col_sol_span,
                  &stb_prelude,
                  block_factor_matrix_t {});
  }

  /// Extras-gated variant of
  /// `add_col_sol(..., STBIndexHolder<std::vector<ColIndex>>)`.
  /// Used by `LineLP` to publish the consolidated
  /// ``Line/loss_sol.parquet`` from a merged ``lossp ∪ lossn`` holder:
  /// per-(line, scenario, stage, block) value is
  /// ``Σ col_sol[col_k]`` over whichever direction-specific loss
  /// columns were populated on that cell (at most one of A→B / B→A
  /// has loss at any block; merging gives one schema-stable file
  /// instead of paired direction parquets).  Empty-skip semantics
  /// mirror the non-extras overload.
  constexpr void add_col_sol_extras(
      std::string_view cname,
      std::string_view col_name,
      const Id& id,
      const STBIndexHolder<std::vector<ColIndex>>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field_sum(cname,
                  col_name,
                  "sol",
                  id,
                  holder,
                  col_sol_span,
                  &stb_prelude,
                  block_factor_matrix_t {});
  }

  constexpr void add_col_cost(std::string_view cname,
                              std::string_view col_name,
                              const Id& id,
                              const GSTBIndexHolder<ColIndex>& holder)
  {
    if (!emit_reduced_cost(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "cost",
              id,
              holder,
              col_cost_span,
              &stb_prelude,
              block_factor_for(col_scale_type_of(holder)));
  }

  constexpr void add_col_cost(std::string_view cname,
                              std::string_view col_name,
                              const Id& id,
                              const STBIndexHolder<ColIndex>& holder)
  {
    if (!emit_reduced_cost(cname)) {
      return;
    }
    // The inverse cost-factor family is chosen per element from the
    // column's stored `cost_scale_type`: a STOCK column (e.g. storage
    // energy state, Energy) reads back $/stored-unit WITHOUT the per-block
    // 1/duration term that a power column ($/MWh, Power default) carries.
    add_field(cname,
              col_name,
              "cost",
              id,
              holder,
              col_cost_span,
              &stb_prelude,
              block_factor_for(col_scale_type_of(holder)));
  }

  /// Extras-gated variant of `add_col_cost(..., STBIndexHolder<ColIndex>)`.
  /// Used by GeneratorLP for heat-rate slack reduced costs and by
  /// LineLP for overload-slack reduced costs.  Both streams are
  /// retained for future audit use but read by no current consumer.
  constexpr void add_col_cost_extras(std::string_view cname,
                                     std::string_view col_name,
                                     const Id& id,
                                     const STBIndexHolder<ColIndex>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "cost",
              id,
              holder,
              col_cost_span,
              &stb_prelude,
              sc.get().block_icost_factors());
  }

  constexpr void add_row_dual(std::string_view cname,
                              std::string_view row_name,
                              const Id& id,
                              const GSTBIndexHolder<RowIndex>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &stb_prelude,
              block_factor_for(row_scale_type_of(holder)));
  }

  constexpr void add_row_dual(std::string_view cname,
                              std::string_view row_name,
                              const Id& id,
                              const STBIndexHolder<RowIndex>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    // The inverse cost-factor family is chosen per element from the row's
    // stored `cost_scale_type`: stock / commodity duals (storage energy
    // balance → water value $/CMD, fuel-offtake $/fuel-unit; Energy) are
    // duration-independent and read back WITHOUT the 1/duration term that
    // per-block power duals (LMP, Power default) need.
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &stb_prelude,
              block_factor_for(row_scale_type_of(holder)));
  }

  /// Extras-gated variant of `add_row_dual(..., STBIndexHolder<RowIndex>)`.
  /// Used by GeneratorLP for the capacity-row dual.  The dual is the
  /// shadow price on the per-block `gen <= pmax` constraint —
  /// informative for capacity-expansion studies, but unused by the
  /// dispatch / marginal-unit pipelines.
  constexpr void add_row_dual_extras(std::string_view cname,
                                     std::string_view row_name,
                                     const Id& id,
                                     const STBIndexHolder<RowIndex>& holder)
  {
    if (!emit_extras(cname)) {
      return;
    }
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &stb_prelude,
              sc.get().block_icost_factors());
  }

  /// add_row_dual with an additional per-(scenario,stage) back-scale factor.
  /// Used by StorageLP::add_to_output for daily-cycle dual correction.
  constexpr void add_row_dual(std::string_view cname,
                              std::string_view row_name,
                              const Id& id,
                              const STBIndexHolder<RowIndex>& holder,
                              const STIndexHolder<double>& st_scale)
  {
    if (!emit_dual(cname)) {
      return;
    }
    // Per-element inverse cost-factor family (Power / Energy / Raw) selected
    // from the row's stored `cost_scale_type`, composed with the extra
    // per-(scenario,stage) back-scale `st_scale` (daily-cycle correction).
    add_field_st_scaled(cname,
                        row_name,
                        "dual",
                        id,
                        holder,
                        row_dual_span,
                        st_scale,
                        block_factor_for(row_scale_type_of(holder)));
  }

  /// add_row_dual using discount-only scaling (`scale_obj / discount[t]`).
  constexpr void add_row_dual_raw(std::string_view cname,
                                  std::string_view row_name,
                                  const Id& id,
                                  const STBIndexHolder<RowIndex>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &stb_prelude,
              sc.get().block_discount_icost_factors());
  }

  // ── ST scenario-stage-indexed overloads ──────────────────────────

  /// Values per (scenario, stage) that are not LP columns, as `:sol`.
  void add_stage_sol_values(std::string_view cname,
                            std::string_view col_name,
                            const Id& id,
                            const STIndexHolder<double>& holder)
  {
    if (!emit_solution(cname) || holder.empty()) {
      return;
    }
    auto entries = sc.get().flat_sparse(
        holder, [](double v) { return v; }, scenario_stage_factor_matrix_t {});
    if (!entries.empty()) {
      field_vector_map[ClassFieldName {cname, col_name, "sol"}].emplace_back(
          make_field_entry(id, std::move(entries), &st_prelude));
    }
  }

  constexpr void add_col_sol(std::string_view cname,
                             std::string_view col_name,
                             const Id& id,
                             const STIndexHolder<ColIndex>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "sol",
              id,
              holder,
              col_sol_span,
              &st_prelude,
              scenario_stage_factor_matrix_t {});
  }

  constexpr void add_col_cost(std::string_view cname,
                              std::string_view col_name,
                              const Id& id,
                              const STIndexHolder<ColIndex>& holder)
  {
    if (!emit_reduced_cost(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "cost",
              id,
              holder,
              col_cost_span,
              &st_prelude,
              ss_factor_for(col_scale_type_of(holder)));
  }

  constexpr void add_row_dual(std::string_view cname,
                              std::string_view row_name,
                              const Id& id,
                              const STIndexHolder<RowIndex>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    // Per-element inverse cost-factor family from the row's stored
    // `cost_scale_type`: a per-stage STOCK / commodity dual ($/stored-unit,
    // $/fuel-unit, $/tonne; Energy) gets the duration-free back-scale,
    // unlike per-stage power/energy-flow duals (Power default).
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &st_prelude,
              ss_factor_for(row_scale_type_of(holder)));
  }

  // ── T stage-indexed overloads ────────────────────────────────────

  constexpr void add_col_sol(std::string_view cname,
                             std::string_view col_name,
                             const Id& id,
                             const TIndexHolder<ColIndex>& holder)
  {
    if (!emit_solution(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "sol",
              id,
              holder,
              col_sol_span,
              &t_prelude,
              stage_factor_matrix_t {});
  }

  constexpr void add_col_cost(std::string_view cname,
                              std::string_view col_name,
                              const Id& id,
                              const TIndexHolder<ColIndex>& holder)
  {
    if (!emit_reduced_cost(cname)) {
      return;
    }
    add_field(cname,
              col_name,
              "cost",
              id,
              holder,
              col_cost_span,
              &t_prelude,
              stage_factor_for(col_scale_type_of(holder)));
  }

  constexpr void add_row_dual(std::string_view cname,
                              std::string_view row_name,
                              const Id& id,
                              const TIndexHolder<RowIndex>& holder)
  {
    if (!emit_dual(cname)) {
      return;
    }
    add_field(cname,
              row_name,
              "dual",
              id,
              holder,
              row_dual_span,
              &t_prelude,
              stage_factor_for(row_scale_type_of(holder)));
  }

  /// Which output fields were requested for this context.
  [[nodiscard]] auto output_flags() const noexcept -> OutputFlags
  {
    return m_output_selection_.atoms;
  }
  [[nodiscard]] auto output_selection() const noexcept -> const OutputSelection&
  {
    return m_output_selection_;
  }

  // Per-(atom, cname) gating.  The `cname` is the element-class
  // string each `*LP::add_to_output` passes as the first argument to
  // `add_col_sol` / `add_col_cost` / `add_row_dual` — i.e. the same
  // top-level directory name the parquet output uses (`Generator`,
  // `Bus`, `Line`, …).  When the user supplies a per-atom class
  // allow-list (e.g. `--write-out rc:Generator,Line`), only those
  // cnames pass the gate.  When no scope is configured for an atom,
  // every cname passes.

  [[nodiscard]] auto emit_solution(std::string_view cname) const noexcept
      -> bool
  {
    return m_output_selection_.emits(OutputFlags::solution, cname);
  }
  [[nodiscard]] auto emit_dual(std::string_view cname) const noexcept -> bool
  {
    return m_output_selection_.emits(OutputFlags::dual, cname);
  }
  [[nodiscard]] auto emit_reduced_cost(std::string_view cname) const noexcept
      -> bool
  {
    // Confidential market mode: the reduced cost of a reserve column is
    // its offer cost minus public duals, i.e. it reveals the bid price.
    // The reserve-market audit carries the bidder terms' reduced costs
    // (sealed); the public ReserveProvision `:cost` files are not written.
    if (cname == "ReserveProvision" && confidential_mode_active()) {
      return false;
    }
    return m_output_selection_.emits(OutputFlags::reduced_cost, cname);
  }
  /// Opt-in gate for streams that no current consumer reads (heat-rate
  /// slacks, per-block cost decomposition, line piecewise / loss /
  /// overload slack columns, capacity row duals).  `*LP::add_to_output`
  /// routes those calls through `add_*_extras` overloads which check
  /// this gate instead of the default sol/dual/rc gate.
  [[nodiscard]] auto emit_extras(std::string_view cname) const noexcept -> bool
  {
    return m_output_selection_.emits(OutputFlags::extras, cname);
  }

  /// Write the cell's tables.  @p sink: the run's per-scene writer, used
  /// when `output_partition = per_scene`; without one the cell is written
  /// in the `per_phase` layout (a direct `SystemLP::write_out()` call).
  void write(OutputSceneSink* sink = nullptr) const;

  /// Record a run-failing check (e.g. `battery_spill_check = error`) found
  /// while emitting output.  The element keeps emitting (so the streams
  /// that explain the failure reach the disk); `SystemLP::write_out`
  /// raises the recorded errors after `write()`.
  void add_deferred_error(std::string msg)
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_read_taint_ = true;
      return;
    }
    m_deferred_errors_.push_back(std::move(msg));
  }

  [[nodiscard]] constexpr const std::vector<std::string>& deferred_errors()
      const noexcept
  {
    return m_deferred_errors_;
  }

private:
  std::reference_wrapper<const SystemContext> sc;
  std::vector<std::string> m_deferred_errors_ {};

  SceneUid m_scene_uid_;
  PhaseUid m_phase_uid_;
  bool m_is_continuous_phase_ {false};

  OutputSelection m_output_selection_ {OutputFlags::all};

  ScaledView col_sol_span;
  ScaledView col_cost_span;
  ScaledView row_dual_span;

  /// Columns declared integer at LP build (sorted), borrowed from the
  /// LinearInterface — see `integer_sol`.  The OutputContext must
  /// not outlive a `load_flat` / `set_integer` on that LinearInterface:
  /// either may reallocate the vector this span views.
  std::span<const Index> m_declared_integer_cols_;

  /// Per-column / per-row objective time-basis (Power / Energy / Raw),
  /// borrowed from the LinearInterface (frozen after flatten).  Drives the
  /// per-element inverse cost-factor selection in `cost_factor_for_col` /
  /// `dual_factor_for_row`.  Out-of-range (post-flatten) indices default to
  /// `Power` via `LinearInterface::*_cost_scale_type_at`-equivalent logic
  /// inlined in those helpers.
  std::span<const ConstraintScaleType> col_cost_scale_types;
  std::span<const ConstraintScaleType> row_cost_scale_types;

  PreludeUids stb_prelude;
  PreludeUids st_prelude;
  PreludeUids t_prelude;

  /// Inverse cost factors of the stage-level (T) columns and rows,
  /// `1 / (scene probability · discount [· duration])`.  These are the
  /// capacity columns (`CapacityObjectBase`), built once per scene with
  /// their cost weighted by `SceneLP::probability_factor()`: without the
  /// probability here `capainst_dual` of a scene came out multiplied by
  /// it.  A zero-probability scene has a zero objective: weight 1.
  stage_factor_matrix_t m_stage_factors_;
  stage_factor_matrix_t m_stage_factors_no_duration_;

  FieldVectorMap field_vector_map;

  // ── Output plan capture (null outside capture) ───────────────────
  OutputPlan* m_capture_ {nullptr};
  mutable bool m_read_taint_ {false};
  mutable bool m_ctx_taint_ {false};
  /// Scale-type reference of the factor family requested by the
  /// `*_scale_type_of` call that precedes an emit (capture only).
  struct PendingScaleRef
  {
    Index index {-1};
    bool is_col {true};
  };
  mutable std::optional<PendingScaleRef> m_pending_scale_ref_ {};
  /// Capture-time key interning: (class, field, kind) -> `keys` index.
  std::unordered_map<ClassFieldName, std::uint32_t, ClassFieldNameHash>
      m_capture_keys_ {};

  // ── cost-factor selection by per-element time-basis ──────────────
  //
  // Within a single `add_*` call the holder addresses exactly one
  // element instance, so every column / row it references shares the
  // same `cost_scale_type` (set at the element's `add_to_lp` site).
  // We therefore read the time-basis of the holder's first stored
  // index once and pick the inverse cost-factor family accordingly,
  // rather than branching per cell.  Selection (readback is the
  // inverse of the objective fold, per element):
  //   Power  → block_icost_factors            (÷ prob·disc·duration)
  //   Energy → block_icost_factors_no_duration(÷ prob·disc)
  //   Raw    → empty matrix                    (÷ 1; only scale_objective,
  //                                             applied in get_col_cost)

  /// Representative `cost_scale_type` of the column referenced by an
  /// index holder.  Reads the first stored ColIndex; defaults to
  /// `Power` for empty holders or out-of-range (post-flatten) indices.
  template<typename IndexHolder>
  [[nodiscard]] ConstraintScaleType col_scale_type_of(
      const IndexHolder& holder) const noexcept
  {
    const auto col = first_index_of(holder);
    if (m_capture_ != nullptr) [[unlikely]] {
      m_pending_scale_ref_ = PendingScaleRef {
          .index = col ? Index {col->value_of()} : Index {-1},
          .is_col = true,
      };
      return ConstraintScaleType::Power;
    }
    if (!col) {
      return ConstraintScaleType::Power;
    }
    return cost_scale_type_at(col_cost_scale_types, *col);
  }

  /// Representative `cost_scale_type` of the row referenced by an index
  /// holder.  See `col_scale_type_of`.
  template<typename IndexHolder>
  [[nodiscard]] ConstraintScaleType row_scale_type_of(
      const IndexHolder& holder) const noexcept
  {
    const auto row = first_index_of(holder);
    if (m_capture_ != nullptr) [[unlikely]] {
      m_pending_scale_ref_ = PendingScaleRef {
          .index = row ? Index {row->value_of()} : Index {-1},
          .is_col = false,
      };
      return ConstraintScaleType::Power;
    }
    if (!row) {
      return ConstraintScaleType::Power;
    }
    return cost_scale_type_at(row_cost_scale_types, *row);
  }

  /// Block-level inverse cost-factor matrix for a per-block (STB / GSTB)
  /// readback, chosen by the element's @p type.  Power → with-duration,
  /// Energy → duration-free, Raw → empty (no per-cell descale).
  [[nodiscard]] const block_factor_matrix_t& block_factor_for(
      ConstraintScaleType type) const
  {
    static const block_factor_matrix_t kEmpty {};
    switch (type) {
      case ConstraintScaleType::Energy:
        return sc.get().block_icost_factors_no_duration();
      case ConstraintScaleType::Raw:
        return kEmpty;
      case ConstraintScaleType::Power:
        break;
    }
    return sc.get().block_icost_factors();
  }

  /// Per-(scenario, stage) inverse cost-factor matrix for an ST readback,
  /// chosen by the element's @p type.  See `block_factor_for`.
  [[nodiscard]] const scenario_stage_factor_matrix_t& ss_factor_for(
      ConstraintScaleType type) const
  {
    static const scenario_stage_factor_matrix_t kEmpty {};
    switch (type) {
      case ConstraintScaleType::Energy:
        return sc.get().scenario_stage_icost_factors_no_duration();
      case ConstraintScaleType::Raw:
        return kEmpty;
      case ConstraintScaleType::Power:
        break;
    }
    return sc.get().scenario_stage_icost_factors();
  }

  /// Per-stage inverse cost-factor matrix for a T readback, chosen by the
  /// element's @p type.  See `block_factor_for`.  Includes the scene
  /// probability (see `m_stage_factors_`).
  [[nodiscard]] const stage_factor_matrix_t& stage_factor_for(
      ConstraintScaleType type) const
  {
    static const stage_factor_matrix_t kEmpty {};
    switch (type) {
      case ConstraintScaleType::Energy:
        return m_stage_factors_no_duration_;
      case ConstraintScaleType::Raw:
        return kEmpty;
      case ConstraintScaleType::Power:
        break;
    }
    return m_stage_factors_;
  }

  /// Extract the first stored index value from any STB / ST / T / GSTB
  /// index holder (nested or flat map).  Returns `std::nullopt` when the
  /// holder is empty or the (nested) inner map has no entries.  The inner
  /// value type is the LP column / row index (`ColIndex` / `RowIndex`).
  template<typename IndexHolder>
  [[nodiscard]] static constexpr auto first_index_of(
      const IndexHolder& holder) noexcept
      -> std::optional<typename detail::holder_index_value_t<IndexHolder>>
  {
    using Value = typename detail::holder_index_value_t<IndexHolder>;
    if (holder.empty()) {
      return std::nullopt;
    }
    const auto& front = holder.begin()->second;
    if constexpr (detail::is_nested_block_map_v<decltype(front)>) {
      // STB-style: outer (scenario,stage) → inner block → index.
      if (front.empty()) {
        return std::nullopt;
      }
      return Value {front.begin()->second};
    } else {
      // ST / T / GSTB-style: value is the index directly.
      return Value {front};
    }
  }

  // ── private helpers ──────────────────────────────────────────────

  /// Whether a stream is written with its zero rows: the integer option
  /// for an integer `_sol` stream, the continuous one for everything
  /// else (dual files keep their zeros whatever this says).
  [[nodiscard]] bool stream_dense(bool integer) const
  {
    return integer ? options().output_dense_integer()
                   : options().output_dense_continuous();
  }

  /// True when @p holder is a `_sol` stream of an integer LP column: it
  /// was declared integer when the LP was built (`LinearInterface::
  /// declared_integer_cols`, which outlives the post-MIP relaxation of
  /// the dual-recovery pass).  Keyed on the column, not on the element
  /// class, so every integer column follows automatically.  One holder
  /// is one element field: its first column stands for all of them.
  template<typename IndexHolder>
  [[nodiscard]] bool integer_sol(std::string_view sname,
                                 const IndexHolder& holder) const
  {
    using Value = detail::holder_index_value_t<IndexHolder>;
    if constexpr (!std::same_as<std::remove_cvref_t<Value>, ColIndex>) {
      return false;
    } else {
      if (sname != "sol" || m_declared_integer_cols_.empty()) {
        return false;
      }
      const auto col = first_index_of(holder);
      return col.has_value()
          && std::ranges::binary_search(m_declared_integer_cols_,
                                        col->value_of());
    }
  }

  /// Mark the last field appended under @p key as a binary-domain
  /// stream, whatever its columns' declared integrality: its zeros
  /// follow `output_dense_integer`.  Call it only right after an
  /// `add_field` that returned true: otherwise the last field is another
  /// element's.
  void mark_last_binary(const ClassFieldName& key)
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      m_capture_->streams.back().binary_domain = true;
      return;
    }
    const auto it = field_vector_map.find(key);
    if (it != field_vector_map.end() && !it->second.empty()) {
      it->second.back().dense = stream_dense(/*integer=*/true);
    }
  }

  // ── Output plan capture helpers ──────────────────────────────────

  [[nodiscard]] OutputPlan::Source source_of(
      const ScaledView& span) const noexcept
  {
    if (&span == &col_sol_span) {
      return OutputPlan::Source::col_sol;
    }
    if (&span == &col_cost_span) {
      return OutputPlan::Source::col_cost;
    }
    return OutputPlan::Source::row_dual;
  }

  [[nodiscard]] OutputPlan::Prelude prelude_kind_of(
      const PreludeUids* prelude) const noexcept
  {
    if (prelude == &st_prelude) {
      return OutputPlan::Prelude::st;
    }
    if (prelude == &t_prelude) {
      return OutputPlan::Prelude::t;
    }
    return OutputPlan::Prelude::stb;
  }

  [[nodiscard]] const PreludeUids* prelude_of(
      OutputPlan::Prelude kind) const noexcept
  {
    switch (kind) {
      case OutputPlan::Prelude::st:
        return &st_prelude;
      case OutputPlan::Prelude::t:
        return &t_prelude;
      case OutputPlan::Prelude::stb:
        break;
    }
    return &stb_prelude;
  }

  /// Interned key index of (cname, fname, sname) in the capture plan.
  std::uint32_t capture_key(std::string_view cname,
                            std::string_view fname,
                            std::string_view sname);

  /// Fill the uid / label fields of a new capture stream (same rules as
  /// `make_field_entry`).
  void capture_identity(OutputPlan::Stream& stream, const Id& id);

  /// Record a precomputed (constant) stream.
  void capture_constant(std::string_view cname,
                        std::string_view fname,
                        std::string_view sname,
                        const Id& id,
                        const SparseEntries& entries,
                        const PreludeUids* prelude);

  /// The factor family of an index emit, from the `*_scale_type_of`
  /// reference set just before it, or from the matrix identity.
  /// Returns false when the factor cannot be expressed (taints).
  template<typename Factor>
  bool capture_factor(const Factor& factor, OutputPlan::Stream& stream)
  {
    const auto pending = std::exchange(m_pending_scale_ref_, std::nullopt);
    if (pending.has_value()) {
      stream.scale_ref = pending->index;
      stream.scale_ref_is_col = pending->is_col;
      if constexpr (std::same_as<Factor, block_factor_matrix_t>) {
        stream.factor_mode = OutputPlan::FactorMode::family_block;
        return true;
      } else if constexpr (std::same_as<Factor, scenario_stage_factor_matrix_t>)
      {
        stream.factor_mode = OutputPlan::FactorMode::family_ss;
        return true;
      } else if constexpr (std::same_as<Factor, stage_factor_matrix_t>) {
        stream.factor_mode = OutputPlan::FactorMode::family_stage;
        return true;
      } else {
        return false;
      }
    }
    if (factor.empty()) {
      stream.factor_mode = OutputPlan::FactorMode::none;
      return true;
    }
    if constexpr (std::same_as<Factor, block_factor_matrix_t>) {
      if (&factor == &sc.get().block_icost_factors()) {
        stream.factor_mode = OutputPlan::FactorMode::block_power;
        return true;
      }
      if (&factor == &sc.get().block_discount_icost_factors()) {
        stream.factor_mode = OutputPlan::FactorMode::block_discount;
        return true;
      }
    }
    return false;
  }

  /// Record an index (`sum = false`) or column-list sum (`sum = true`)
  /// emit.  The grid slots come from `flat_sparse` with a projection that
  /// returns the call ordinal, so the recorded LP index of every slot is
  /// exact whatever order `flat_sparse` sorts the slots into.  The span
  /// emptiness test of `add_field` is deferred to replay (the LP is not
  /// solved yet).  Returns true when a stream was recorded.
  template<typename IndexHolder, typename Factor>
  bool capture_field(std::string_view cname,
                     std::string_view fname,
                     std::string_view sname,
                     const Id& id,
                     const IndexHolder& holder,
                     OutputPlan::Source source,
                     const PreludeUids* prelude,
                     const Factor& factor,
                     bool sum)
  {
    OutputPlan::Stream stream {};
    if (!capture_factor(factor, stream)) {
      m_read_taint_ = true;
      return false;
    }
    if (holder.empty()) {
      return false;
    }
    auto& plan = *m_capture_;
    std::vector<std::int32_t> ords;  // ordinal -> LP index / list start
    std::vector<std::int32_t> list_cols;
    std::vector<std::uint32_t> list_ends;
    const auto to_i32 = [](const auto& i)
    { return static_cast<std::int32_t>(static_cast<std::size_t>(i)); };
    auto by_ord = [&]
    {
      if constexpr (requires(const typename detail::holder_index_value_t<
                             IndexHolder>& v) { v.size(); })
      {
        return sc.get().flat_sparse(
            holder,
            [&](const auto& cols)
            {
              ords.push_back(static_cast<std::int32_t>(list_cols.size()));
              for (const auto& c : cols) {
                list_cols.push_back(to_i32(c));
              }
              list_ends.push_back(static_cast<std::uint32_t>(list_cols.size()));
              return static_cast<double>(ords.size() - 1);
            },
            Factor {});
      } else {
        return sc.get().flat_sparse(
            holder,
            [&](const auto& i)
            {
              ords.push_back(to_i32(i));
              return static_cast<double>(ords.size() - 1);
            },
            Factor {});
      }
    }();
    if (by_ord.empty()) {
      return false;
    }
    if (sum != !list_ends.empty()) [[unlikely]] {
      m_read_taint_ = true;  // holder shape not the expected one
      return false;
    }

    stream.key = capture_key(cname, fname, sname);
    capture_identity(stream, id);
    stream.source = source;
    stream.prelude = prelude_kind_of(prelude);
    stream.sum = sum;
    stream.begin = static_cast<std::uint32_t>(plan.slots.size());
    stream.aux_begin = static_cast<std::uint32_t>(plan.refs.size());
    if (!sum && sname == "sol") {
      using Value = detail::holder_index_value_t<IndexHolder>;
      if constexpr (std::same_as<std::remove_cvref_t<Value>, ColIndex>) {
        if (const auto col = first_index_of(holder)) {
          stream.dense_ref = static_cast<std::int32_t>(col->value_of());
        }
      }
    }
    for (const auto& [slot, ord_value] : by_ord) {
      const auto ord = static_cast<std::size_t>(ord_value);
      plan.slots.push_back(slot);
      if (sum) {
        const auto start = static_cast<std::size_t>(ords[ord]);
        const auto stop = static_cast<std::size_t>(list_ends[ord]);
        plan.refs.push_back(static_cast<std::int32_t>(plan.sum_cols.size()));
        plan.sum_cols.insert(
            plan.sum_cols.end(),
            list_cols.begin() + static_cast<std::ptrdiff_t>(start),
            list_cols.begin() + static_cast<std::ptrdiff_t>(stop));
      } else {
        plan.refs.push_back(ords[ord]);
      }
    }
    stream.end = static_cast<std::uint32_t>(plan.slots.size());
    stream.sum_end = static_cast<std::uint32_t>(plan.sum_cols.size());
    plan.streams.push_back(stream);
    return true;
  }

  /// Build the `FieldEntry` of one element stream.  The uid column value
  /// is `get_uid(id)` when non-negative, else -1, whatever
  /// `use_uid_fname` says (`false` used to give -1 on
  /// every row); the label (`uid:<n>` / `<name>:<n>`) is only
  /// materialised for the -1 case (warning text).
  [[nodiscard]] FieldEntry make_field_entry(const Id& id,
                                            SparseEntries&& entries,
                                            const PreludeUids* prelude,
                                            bool integer = false) const
  {
    const Uid uid = get_uid(id);
    FieldEntry entry {
        .uid = Uid {-1},
        .entries = std::move(entries),
        .prelude = prelude,
        .dense = stream_dense(integer),
    };
    if (uid >= 0) {
      entry.uid = uid;
    } else if (options().use_uid_fname()) {
      entry.name = as_label<':'>("uid", uid);
    } else {
      entry.name = as_label<':'>(get_name(id), uid);
    }
    return entry;
  }

  /// Collects one element's field stream as sparse long-form entries.
  /// `FlatHelper::flat_sparse` visits only the holder's own samples and
  /// returns `(grid-slot, value)` pairs in the dense scan's slot order,
  /// so the written long tables are bit-identical to the former
  /// dense-intermediate pipeline while skipping the O(active grid)
  /// fill + rescan per stream (the per-cell write-out hot path).
  /// Returns true when an entry was appended (false: empty holder,
  /// span or sample set, nothing stored).
  template<typename IndexHolder,
           typename Span,
           typename Factor = std::span<double>>
  bool add_field(std::string_view cname,
                 std::string_view fname,
                 std::string_view sname,
                 const Id& id,
                 const IndexHolder& holder,
                 const Span& value_span,
                 const PreludeUids* prelude,
                 const Factor& factor)
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      return capture_field(cname,
                           fname,
                           sname,
                           id,
                           holder,
                           source_of(value_span),
                           prelude,
                           factor,
                           /*sum=*/false);
    }
    if (holder.empty() || value_span.empty()) {
      return false;
    }

    auto entries = sc.get().flat_sparse(
        holder, [&](auto i) { return value_span[i]; }, factor);

    if (entries.empty()) {
      return false;
    }

    field_vector_map[ClassFieldName {cname, fname, sname}].emplace_back(
        make_field_entry(
            id, std::move(entries), prelude, integer_sol(sname, holder)));
    return true;
  }

  /// add_field variant that **emits precomputed values directly** —
  /// no LP-side index lookup.  `IndexHolder` is expected to be
  /// `STBIndexHolder<double>` whose per-block values are already in
  /// the desired physical scale.  The same `factor` pipeline as
  /// `add_field` is applied (block-level scale on each value) so the
  /// CSV output is byte-compatible with the LP-emitted form when
  /// the caller has prepared values that match the LP would have
  /// produced.  Backs the `add_col_sol_values` / `add_col_cost_values`
  /// / `add_row_dual_values` public overloads, used by model rewrites
  /// that fold an LP variable away via algebraic substitution (e.g.
  /// the planned P0 demand-failure `fail = lmax − load`).
  template<typename Factor = std::span<double>>
  void add_field_values(std::string_view cname,
                        std::string_view fname,
                        std::string_view sname,
                        const Id& id,
                        const STBIndexHolder<double>& holder,
                        const PreludeUids* prelude,
                        const Factor& factor)
  {
    if (holder.empty()) {
      return;
    }

    // Identity projection: the holder already carries doubles, so
    // pass each one through unchanged into the standard sparse
    // pipeline.  `factor` still applies post-projection — matching
    // the index-based `add_field` so block scaling stays uniform.
    auto entries =
        sc.get().flat_sparse(holder, [](double v) { return v; }, factor);

    if (entries.empty()) {
      return;
    }
    if (m_capture_ != nullptr) [[unlikely]] {
      // The values are final (element data / schedules, fixed factor):
      // record them as constants.
      capture_constant(cname, fname, sname, id, entries, prelude);
      return;
    }

    field_vector_map[ClassFieldName {cname, fname, sname}].emplace_back(
        make_field_entry(id, std::move(entries), prelude));
  }

  /// add_field variant for **sum-of-cols** holders.  `IndexHolder` is
  /// expected to be `STBIndexHolder<std::vector<ColIndex>>` (a per-
  /// block list of cols).  Each block's projection is
  /// `Σ value_span[c]` over the cols in the list, then optionally
  /// multiplied by the per-block factor like the single-col variant.
  /// Used to emit `flowp` / `flown` solution and reduced-cost columns
  /// for `piecewise_direct` line-loss mode where no aggregator LP col
  /// exists.
  template<typename IndexHolder,
           typename Span,
           typename Factor = std::span<double>>
  void add_field_sum(std::string_view cname,
                     std::string_view fname,
                     std::string_view sname,
                     const Id& id,
                     const IndexHolder& holder,
                     const Span& value_span,
                     const PreludeUids* prelude,
                     const Factor& factor)
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      (void)capture_field(cname,
                          fname,
                          sname,
                          id,
                          holder,
                          source_of(value_span),
                          prelude,
                          factor,
                          /*sum=*/true);
      return;
    }
    if (holder.empty() || value_span.empty()) {
      return;
    }

    auto sum_proj = [&](const auto& cols)
    {
      double s = 0.0;
      for (const auto& c : cols) {
        s += value_span[c];
      }
      return s;
    };
    auto entries = sc.get().flat_sparse(holder, std::move(sum_proj), factor);

    if (entries.empty()) {
      return;
    }

    field_vector_map[ClassFieldName {cname, fname, sname}].emplace_back(
        make_field_entry(id, std::move(entries), prelude));
  }

  /// add_field variant with additional per-(scenario,stage) back-scale.
  /// @p factor is the per-element-selected block-level inverse cost-factor
  /// matrix (Power → with-duration, Energy → duration-free, Raw → empty),
  /// composed with the per-(scenario,stage) @p st_scale.
  template<typename IndexHolder, typename Span>
  void add_field_st_scaled(std::string_view cname,
                           std::string_view fname,
                           std::string_view sname,
                           const Id& id,
                           const IndexHolder& holder,
                           const Span& value_span,
                           const STIndexHolder<double>& st_scale,
                           const block_factor_matrix_t& factor)
  {
    if (m_capture_ != nullptr) [[unlikely]] {
      // Not expressible in a plan (extra per-(scenario, stage) scale):
      // the element type is visited live.
      m_pending_scale_ref_.reset();
      m_read_taint_ = true;
      return;
    }
    if (holder.empty() || value_span.empty()) {
      return;
    }

    auto entries = sc.get().flat_sparse(
        holder, [&](auto i) { return value_span[i]; }, factor, st_scale);

    if (entries.empty()) {
      return;
    }

    field_vector_map[ClassFieldName {cname, fname, sname}].emplace_back(
        make_field_entry(id, std::move(entries), &stb_prelude));
  }
};

}  // namespace gtopt
