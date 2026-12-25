/**
 * @file      planning.hpp
 * @brief     Linear programming planning for power system optimization
 * @author    marcelo
 * @date      Sun Apr  6 18:18:54 2025
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides functionality for creating, solving, and analyzing
 * linear programming models for power system planning.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/error.hpp>
#include <gtopt/lp_name_spill.hpp>  // complete type: unique_ptr member + inline ctor
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/strong_index_vector.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

class OutputSceneSink;

/// Resident bytes per item, summed over all cells (shared payloads
/// amortised over their holders).  `bases`, `bases_raw` and
/// `aperture_data` belong to the SDDP method (`LpMemoryExtras`).
struct LpMemoryBreakdown
{
  std::size_t cells {0};
  std::size_t cells_collections_resident {0};
  std::size_t cells_flat_resident {0};
  std::size_t cells_aperture_packed {0};
  std::uint64_t compressed_lp {0};
  std::uint64_t solution_cache {0};
  std::uint64_t cache_bounds {0};
  std::uint64_t scales {0};
  std::uint64_t labels {0};
  /// Aperture state: packed bytes in RAM, or the live index maps of the
  /// aperture-resident elements under `memory`.
  std::uint64_t aperture_state {0};
  /// Flat-LP snapshot outside its compressed buffer (decompressed
  /// arrays, and the SOS2 / fast-start / cost-scale-type / name side
  /// arrays the codec never packs).
  std::uint64_t flat_lp {0};
  std::uint64_t replay {0};  ///< cut replay journal + pending updates
  /// Resident element collections other than the aperture types: the
  /// objects plus the heap their `approx_heap_bytes` hook reports.
  std::uint64_t collections {0};
  /// The SimulationLP state-variable registry of the cells (keys,
  /// entries, dependent-variable lists).
  std::uint64_t state_vars {0};
  std::uint64_t fingerprint {0};  ///< the cells' LP fingerprints
  std::uint64_t active_cuts {0};  ///< a count, not bytes
  std::size_t cells_backend_live {0};  ///< cells with a loaded solver
  std::uint64_t bases {0};  ///< saved SDDP bases as held
  std::uint64_t bases_raw {0};  ///< the same as plain `Basis`
  std::uint64_t aperture_data {0};  ///< `ApertureDataCache`
  /// `collections` per element class, summed over the cells, largest
  /// first.
  std::vector<SystemLP::CollectionBytes> collection_types {};

  /// Sum of the byte items (everything but the cut count and
  /// `bases_raw`, which is a reference size).
  [[nodiscard]] constexpr std::uint64_t accounted() const noexcept
  {
    return compressed_lp + solution_cache + cache_bounds + scales + labels
        + aperture_state + flat_lp + replay + collections + state_vars
        + fingerprint + bases + aperture_data;
  }
};

/// The SDDP-owned items of `LpMemoryBreakdown`.
struct LpMemoryExtras
{
  std::uint64_t bases {0};
  std::uint64_t bases_raw {0};
  std::uint64_t aperture_data {0};
};

/**
 * @class PlanningLP
 * @brief Linear programming model for power system planning
 *
 * Encapsulates a linear programming formulation of a power system planning
 * problem, including system configurations, simulation scenarios, and solver
 * options.
 */

class PlanningLP
{
public:
  using phase_systems_t = StrongIndexVector<PhaseIndex, SystemLP>;
  using scene_phase_systems_t = StrongIndexVector<SceneIndex, phase_systems_t>;

  /// Sparse store for the SDDP backward-pass aperture systems: a cell is
  /// empty unless an `aperture_system_file` resolves for that phase.  Each
  /// present cell is a `SystemLP` built with `SystemKind::aperture` from the
  /// (path-cached) reduced system, sharing the same `SimulationLP`.
  using phase_ap_systems_t =
      StrongIndexVector<PhaseIndex, std::optional<SystemLP>>;
  using scene_phase_ap_t = StrongIndexVector<SceneIndex, phase_ap_systems_t>;

  /// Tag of the deferred-cells constructor (see `cells_deferred()`).
  struct DeferCells
  {
    explicit DeferCells() = default;
  };

private:
  static auto create_systems(System& system,
                             SimulationLP& simulation,
                             const PlanningOptionsLP& options,
                             const LpMatrixOptions& flat_opts,
                             LpNameSpillStore* name_store,
                             SpillStore* spill_store = nullptr)
      -> scene_phase_systems_t;

  /// The run-lifetime spill store of the `disk` resident storages
  /// (`output_plan_storage` / `aperture_resident_storage`), or nullptr when
  /// neither is `disk` or the method is monolithic.  Rooted at a fresh
  /// `.gtopt-spill-<pid>-<n>` directory under the output directory,
  /// removed when the PlanningLP goes away (success, exception or a
  /// tracked forced exit).
  [[nodiscard]] static auto make_spill_store(const LpMatrixOptions& flat_opts,
                                             const PlanningOptionsLP& options)
      -> std::unique_ptr<SpillStore>;

  /// Construct the run-lifetime async label-metadata spill store, or return
  /// nullptr when spilling is disabled (names not kept, or monolithic — which
  /// keeps a single resident LP whose label metadata is cheap).  Rooted at a
  /// temp dir under `options.log_directory()`.  Defined out-of-line because
  /// `LpNameSpillStore` is only forward-declared here.
  [[nodiscard]] static auto make_name_store(const LpMatrixOptions& flat_opts,
                                            const PlanningOptionsLP& options)
      -> std::unique_ptr<LpNameSpillStore>;

  /// Build the aperture systems (if any) into `m_aperture_systems_`, owning
  /// the loaded reduced `System`s in `m_aperture_owned_systems_`.  Resolves
  /// each phase's file via `resolve_aperture_system_file` (Phase override →
  /// global `sddp_options`); no-op (leaves the store empty) when no file
  /// resolves or the method is monolithic.  Called from the constructor
  /// body, after `m_systems_` is built.
  void build_aperture_systems(const LpMatrixOptions& flat_opts);

  /// `sddp_options.aperture_order = auto`: rank each phase's apertures
  /// wettest → driest (`compute_aperture_wet_orders`) and install the
  /// per-phase index on the `PhaseLP`s — the aperture lists and data are
  /// not touched.  One INFO line names how many phases were re-ranked.
  /// No-op for `given` and for non-SDDP methods.  Called from the
  /// constructor body.
  void install_aperture_wet_orders();

  /// Resolve the deferred state-variable links recorded by every phase
  /// in `phase_systems` during its `add_to_lp` pass.  Each
  /// `PendingStateLink` names a producer `StateVariable` from a previous
  /// phase (via `prev_key`) and a dependent column added to a later
  /// phase; this pass looks the producer up in `simulation`'s registry
  /// and calls `add_dependent_variable` on it.
  ///
  /// Runs after a scene's parallel phase build joins.  Within a single
  /// scene the producer's `StateVariable` is guaranteed to exist by the
  /// time tightening starts (all phases are built), so the lookup is
  /// race-free.  Different scenes touch disjoint `StateVariable`s, so
  /// multiple scene tasks may run their tightening pass concurrently.
  ///
  /// Drains each system's `pending_state_links()` vector as it goes.
  static void tighten_scene_phase_links(phase_systems_t& phase_systems,
                                        SimulationLP& simulation);

public:
  /// Compute adaptive scale_theta from median line reactance when not
  /// explicitly set.  Mutates `planning.options.scale_theta` in-place so
  /// that PlanningOptionsLP picks up the computed value.  Public so tests
  /// can check the auto step without building the LP.
  static void auto_scale_theta(Planning& planning);

private:
  /// State variable I/O uses the StateVariable map (ColIndex-based)
  /// directly — no column name strings are needed.  This method is
  /// kept for API compatibility but is now a pass-through.
  [[nodiscard]] static constexpr auto enforce_names_for_method(
      const LpMatrixOptions& opts,
      const PlanningOptionsLP& /*plp_opts*/,
      const Planning& /*planning*/) noexcept -> LpMatrixOptions
  {
    return opts;
  }

public:
  /// `model_options.power_scale_mode = "area"`: per-area power base for
  /// LinDistFlow zones.  Injects per-element `variable_scales` entries
  /// (`s_a = 1 / median(|kr| + |kx|)`, power of two, clamped to
  /// [1e-4, 1e3]) for the power columns of each LinDistFlow area
  /// (boundary lines: `max(s_a, 1)`) and clamps scalar bound sentinels
  /// of the area to 100x its load + finite generation.  No-op when the
  /// mode is `off` (default) or the network model is not LinDistFlow.
  /// O(lines + entries): existing entries are hash-indexed.  Public so
  /// the unit tests can time it on large synthetic feeders.
  static void auto_scale_power_areas(Planning& planning,
                                     double solver_infinity);

  /// Validate zero / tiny line reactances (`tiny_reactance_mode`).
  ///
  /// Flags every line whose reactance is `0` or whose per-unit
  /// susceptance term `|x_pu| = |X/V²|` falls below the effective floor
  /// `effective_tiny_reactance_threshold` = max(
  /// `model_options.dc_line_reactance_threshold` (default `1e-6`),
  /// `tiny_reactance_rel_threshold` (default `0.01`) × median `|X/V²|`):
  /// per line voltage level (`tiny_reactance_rel_scope =
  /// voltage_level`, default; stored in
  /// `model_options.tie_floor_levels`) or one median over every line
  /// (`global`, written back into `dc_line_reactance_threshold`).  Tie
  /// lines lose
  /// their resistance / lossfactor unless `tie_line_losses = true`.  The
  /// check is dimensionally correct (susceptance, not raw `X`) so it
  /// handles per-unit and physical-unit (kV / Ω) inputs and catches
  /// V-vs-kV unit-typo lines that a raw-`|X|` cutoff misses.
  ///
  /// * `tiny_reactance_mode = tie` (default): the value is kept and the
  ///   KVL assemblers emit a zero-impedance tie (`−θ_a + θ_b = −φ`, no
  ///   flow term), warning once per line (aggregated past 20) that the
  ///   two bus angles are forced equal.  A tie between buses whose
  ///   `reference_theta` pins it cannot satisfy falls back to a DC link
  ///   (reactance reset) with a warning.
  /// * `tiny_reactance_mode = dc` (legacy): sub-threshold reactances are
  ///   rewritten to `0.0`; `X = 0` lines are DC links (no KVL row).
  ///
  /// Lines without `reactance` (HVDC, PLP DC lines) are DC links in both
  /// modes and are not touched.  Static so it can be exercised by unit
  /// tests without standing up a full PlanningLP.
  static void validate_line_reactance(Planning& planning);

  /// One info line on the LinDistFlow zero-impedance ties
  /// (`PlanningOptionsLP::ldf_tie`, `tiny_reactance_mode = tie`): how many
  /// LinDistFlow lines collapse to `w_a/t² = w_b` and the `|Z|/V²` range
  /// of the others (first-stage values).  Silent unless
  /// `network_model = "lindistflow"`.
  static void report_ldf_ties(const Planning& planning);

  /// `model_options.ldf_tie_floor = "level"`: the LinDistFlow tie floor
  /// per line voltage level, `max(dc_line_reactance_threshold,
  /// tiny_reactance_rel_threshold × median |Z|/V²)` over the LinDistFlow
  /// lines of the level (V = line voltage, else the receiving bus's),
  /// written to `model_options.ldf_tie_floor_levels` and logged.  Clears
  /// it otherwise (`absolute`, `dc`, not LinDistFlow).
  static void ldf_tie_level_floors(Planning& planning);

  /**
   * @brief Pick `node_angle` when `cycle_basis` cannot carry the
   *        disjunctive KVL of every candidate line exactly.
   *
   * With `candidate_line_kvl_disjunctive = true` (default false) and
   * `kirchhoff_mode = cycle_basis`, a candidate line whose end buses
   * are NOT joined by firm existing lines (always active, no
   * `in_service` schedule, no `LineCommitment`, installed capacity > 0)
   * — e.g. a new bus reached only through candidates — lies in several
   * fundamental cycles; relaxing them while it is unbuilt would also
   * drop a loop closed only by built candidates.  Likewise a switchable
   * line (`LineCommitment`) that lies in more than one fundamental
   * cycle of the static basis (firm lines first): opening it would
   * relax loops of the remaining network.  The angle form is exact for
   * every build and switching pattern, so this pass sets
   * `model_options.kirchhoff_mode = node_angle` (with a warning naming
   * the lines).  Under the default (false) candidates keep the plain KVL
   * equality — an unbuilt candidate ties its end angles and blocks any
   * parallel existing circuit (`validate_planning` warns unless the
   * option is set explicitly) — and this pass only handles
   * `LineCommitment` lines.
   */
  static void resolve_candidate_kirchhoff_mode(Planning& planning);

  /// Median of the per-unit reactance `|X/V²|` over every line with a
  /// nonzero reactance (scalar or first nonzero vector entry; file-backed
  /// schedules are skipped).  `std::nullopt` when no line qualifies.
  [[nodiscard]] static std::optional<double> median_line_reactance_pu(
      const Planning& planning);

  /// Effective scalar zero-impedance floor on `|X/V²|`:
  /// `max(dc_line_reactance_threshold, tiny_reactance_rel_threshold ×
  /// median_line_reactance_pu)`; just `dc_line_reactance_threshold`
  /// when per-level floors apply (`tiny_reactance_level_floors`
  /// non-empty).  `validate_line_reactance` writes it
  /// back into `model_options.dc_line_reactance_threshold` so every later
  /// consumer (KVL assemblers, island detection, `auto_scale_theta`)
  /// classifies lines against the same floor.
  [[nodiscard]] static double effective_tiny_reactance_threshold(
      const Planning& planning);

  /// Per-level zero-impedance floors under `tiny_reactance_rel_scope =
  /// voltage_level`: `(level [kV], max(dc_line_reactance_threshold,
  /// tiny_reactance_rel_threshold × median |X/V²| of the level))`
  /// ascending.  A level is a line voltage (`line_repr_voltage`, 1 when
  /// unset) rounded to 1e-6 kV.  Empty under `global`, with
  /// `tiny_reactance_rel_threshold = 0`, or with fewer than two levels
  /// (one level: the global rule gives the same floor); the scalar
  /// `effective_tiny_reactance_threshold` then applies.
  [[nodiscard]] static std::vector<std::pair<double, double>>
  tiny_reactance_level_floors(const Planning& planning);

  /// Zero-impedance floor on `|X/V²|` of @p line under the options of
  /// @p planning, as `validate_line_reactance` and the KVL assemblers
  /// apply it (per level or global).
  [[nodiscard]] static double tiny_reactance_floor(const Planning& planning,
                                                   const Line& line);

  /// Validate line resistance values and clamp tiny ones to zero.
  ///
  /// Promotes any line whose per-unit loss term `|r_pu| = |R/V²|` falls below
  /// `model_options.dc_line_resistance_threshold` (default `1e-6`) to a
  /// lossless line by rewriting its resistance schedule to scalar `0.0`.  The
  /// loss assembler in `line_losses` then takes its `R ≤ 0 → lossless` path and
  /// omits the loss-PWL (both the loss-pricing AND the `line_loss*_link` rows).
  ///
  /// The line loss-link coefficient is `∝ 1/(R/V²)`, so a very-low-R line
  /// injects the matrix's largest coefficient (e.g. 64102 for `R/V² = 5e-8`)
  /// for a negligible physical loss.  The dimensionally-correct check is
  /// `|R/V²|` (X is irrelevant — the `R·X` product would miss low-R/normal-X
  /// lines), mirroring `validate_line_reactance` on `|X/V²|`.  Catches data
  /// V-vs-kV typos, lossless connectors (`R = 0`), and transformer/busbar
  /// segments whose copper loss is below solver tolerance.
  ///
  /// Set `model_options.dc_line_resistance_threshold = 0` to disable.  Static
  /// so it can be exercised by unit tests without a full PlanningLP.
  static void validate_line_resistance(Planning& planning);

  /// Validate generator power bounds and clamp tiny ones to zero.
  ///
  /// Rewrites any `Generator::pmax` / `Generator::pmin` whose raw MW value is
  /// nonzero but below `1e-4` MW to scalar `0.0` (clamping offending entries
  /// inside 2-D vector schedules in place; `FileSched` schedules are skipped —
  /// they can't be validated statically).  Making such a degenerate bound
  /// *exactly* zero lets the LP-assembly zero-column skip eliminate the dead
  /// generation column cleanly.
  ///
  /// Unlike `validate_line_reactance` / `validate_line_resistance` the MW
  /// threshold is a fixed compile-time constant (no voltage to divide by, no
  /// model_options knob).  Static so it can be exercised by unit tests without
  /// standing up a full PlanningLP.
  static void validate_power_bounds(Planning& planning);

  /// Validate line transmission bounds and clamp tiny ones to zero.
  ///
  /// Rewrites any `Line::tmax_ab` / `Line::tmax_ba` whose raw MW value is
  /// nonzero but below `1e-4` MW to scalar `0.0` (same scalar / 2-D-vector /
  /// FileSched handling as `validate_power_bounds`).  Making the degenerate
  /// transfer limit *exactly* zero lets the LP-assembly zero-row/column skip
  /// eliminate the dead flow column / capacity row cleanly.
  ///
  /// Static so it can be exercised by unit tests without standing up a full
  /// PlanningLP.
  static void validate_line_transmission(Planning& planning);

  /// Global loss switch vs per-line values
  /// (`line_losses::check_precedence`): one INFO line with the lines
  /// overridden by `model_options.line_losses_override = true`, or one
  /// warn-once line counting the lines whose own `use_line_losses` /
  /// `line_losses_mode` still enable losses while the global switch is
  /// off.  O(lines), read-only.  Static so unit tests can exercise it.
  static void check_line_losses_precedence(const Planning& planning);

  /// Count the batteries whose `annual_standing_loss` is unset (and therefore
  /// get the planning-wide self-discharge default
  /// `PlanningOptionsLP::battery_annual_standing_loss()`, 0.24 p.u./year =
  /// 2 %/month unless `model_options.battery_annual_standing_loss` overrides
  /// it) and log the count once at INFO.  Read-only: the default itself is
  /// applied inside `BatteryLP` via
  /// `StorageOptions::default_annual_standing_loss` so every construction path
  /// (PlanningLP, bare SystemLP) agrees. Returns the count.  Static so unit
  /// tests can exercise it.
  static std::size_t log_battery_annual_standing_loss_default(
      const Planning& planning);

  /// Compute adaptive `scale_loss_link` from `median(R/V²)` when not
  /// explicitly set.  Picks a power-of-10 multiplier `s = 10^round(
  /// −log10(median(R/V²)))` so the smallest segment coefficient
  /// `loss_1 = seg_width · R / V²` is lifted into the O(seg_width · 1)
  /// range in the loss-link row.  Mutates
  /// `planning.options.model_options.scale_loss_link` in-place.
  ///
  /// Static so unit tests can exercise it without standing up a full
  /// PlanningLP, mirroring `validate_line_reactance`.
  static void auto_scale_loss_link(Planning& planning);

  /// Compute adaptive energy scales for reservoirs from emax
  /// (`storage_energy_scale`, `StorageScaleBand::upper_only`).
  /// Injects VariableScale entries into `planning.options.variable_scales`
  /// for reservoirs that don't already have an explicit entry (per element
  /// or class-wide).
  /// @p solver_infinity is queried from `SolverBackend::infinity()` so
  /// sentinel values like `emax=1e30` (meaning "no bound") are not folded
  /// into col_scale; otherwise they would propagate into Benders cut
  /// numerics and produce LB compounding (a regression of
  /// 2026-04-30).  Static so unit tests can exercise it without standing up
  /// a full PlanningLP.
  static void auto_scale_reservoirs(Planning& planning, double solver_infinity);

  /// Compute adaptive energy scales for LNG terminals from emax.
  /// Same rule and `solver_infinity` semantics as `auto_scale_reservoirs`.
  /// Static so unit tests can exercise it without standing up a
  /// full PlanningLP.
  static void auto_scale_lng_terminals(Planning& planning,
                                       double solver_infinity);

  /// Band rule of the storage energy auto-scale
  /// (`storage_energy_scale`).
  enum class StorageScaleBand : std::uint8_t
  {
    /// Scale only storages larger than `storage_scale_band_hi`
    /// (reservoirs, LNG terminals: the historical rule).
    upper_only,
    /// Scale storages above `storage_scale_band_hi` down AND below
    /// `storage_scale_band_lo` up, clamped to
    /// [`storage_scale_min`, `storage_scale_max`] (batteries and the
    /// other storages).
    symmetric,
  };

  /// Upper edge of the "no scaling" band: the reservoir `/1000` divisor.
  /// A storage of magnitude E > 1000 gets s = 10^ceil(log10(E / 1000)),
  /// so its LP energy E / s lies in (100, 1000].
  static constexpr double storage_scale_band_hi = 1000.0;
  /// Lower edge of the band (symmetric rule only): a storage of magnitude
  /// E < 1 gets s = 10^floor(log10(E)), so its LP energy lies in [1, 10).
  static constexpr double storage_scale_band_lo = 1.0;
  /// Clamp of the symmetric rule.
  static constexpr double storage_scale_min = 1.0e-3;
  static constexpr double storage_scale_max = 1.0e6;

  /// Power-of-ten energy scale (`physical = LP × scale`) for a storage of
  /// physical size @p magnitude (emax, else capacity, ...).  Returns 1.0
  /// for a non-finite, non-positive or sentinel-infinite magnitude
  /// (`is_infinity(magnitude, solver_infinity)`) and inside the band
  /// [`storage_scale_band_lo`, `storage_scale_band_hi`].
  [[nodiscard]] static double storage_energy_scale(
      double magnitude, double solver_infinity, StorageScaleBand band) noexcept;

  /// How the storage energy scale is chosen
  /// (`model_options.energy_scale_mode`).
  enum class EnergyScaleMode : std::uint8_t
  {
    /// Power of ten nearest to 1 / energy_equivalent_factor: one LP unit
    /// ≈ one MWh (effective factor in [0.316, 3.16]).  Default.
    energy,
    /// The size rule (`magnitude`) clamped so the effective factor
    /// `energy_equivalent_factor × scale` stays in
    /// [`energy_factor_band_lo`, `energy_factor_band_hi`].
    band,
    /// The historical size rule only (`storage_energy_scale`).
    magnitude,
  };

  /// Allowed range of the effective factor `energy_equivalent_factor ×
  /// col_scale` [MWh per LP unit]; outside it validation warns.
  static constexpr double energy_factor_band_lo = 0.1;
  static constexpr double energy_factor_band_hi = 100.0;

  /// `model_options.energy_scale_mode` of @p planning (default `energy`;
  /// an unknown name is rejected by validation and read as `energy`).
  [[nodiscard]] static EnergyScaleMode energy_scale_mode(
      const Planning& planning);

  /// Energy scale of one storage under @p mode from its energy factor
  /// @p eef [MWh per physical unit] and the size-rule scale
  /// @p magnitude_scale.  A non-positive or non-finite @p eef keeps
  /// @p magnitude_scale.  Result clamped to [1e-6, 1e6].
  [[nodiscard]] static double energy_factor_scale(
      double eef, double magnitude_scale, EnergyScaleMode mode) noexcept;

  /// Warnings for every energy state whose effective factor
  /// `energy_equivalent_factor × energy col_scale` (the explicit or
  /// automatic `variable_scales` energy entry, else 1) falls outside
  /// [`energy_factor_band_lo`, `energy_factor_band_hi`], each also
  /// logged as a warning.  Cheap: one pass over the storages; run by the
  /// PlanningLP constructor after the auto-scale passes.
  [[nodiscard]] static std::vector<std::string> check_energy_scale_band(
      const Planning& planning);

  /// Energy auto-scale of batteries (`model_options.auto_scale_batteries`)
  /// and of the other StorageLP-based storages — ThermalStorage,
  /// HydrogenStorage, AmmoniaStorage, AllowancePool
  /// (`model_options.auto_scale_storage`).  Symmetric rule
  /// (`StorageScaleBand::symmetric`) on emax, else capacity, else capmax.
  /// Skips elements with an explicit `variable_scales` energy entry
  /// (per element or class-wide) and does nothing under
  /// `auto_scale = false`.  Static so unit tests can exercise it without
  /// standing up a full PlanningLP.
  static void auto_scale_storage(Planning& planning, double solver_infinity);

  /// Renormalise ``Scenario::probability_factor`` so that the sum
  /// over scenarios contained in *active* scenes (and themselves
  /// active) equals 1.0.  Implements the long-standing contract
  /// documented on ``Scenario`` itself ("when probability_factor
  /// values across all scenarios do not sum to 1, the solver
  /// normalises them internally").
  ///
  /// Called from the ``PlanningLP`` constructor's ``auto_scale_*``
  /// block, *before* any LP cost coefficient is computed via
  /// ``CostHelper::block_ecost``.  Mutates
  /// ``planning.simulation.scenario_array`` in-place: only the
  /// scenarios that are part of the active subproblem (active flag
  /// AND parent scene active) are rescaled.  Scenarios in inactive
  /// scenes keep their original (unused) probability_factor.
  ///
  /// Idempotent: a second call after the first leaves total
  /// probability at 1.0 and is a no-op.  Skipped silently when the
  /// total mass is already within ``1e-12`` of 1.0.  Logs INFO when
  /// a non-trivial rescale happens; WARN when every active scenario
  /// has zero / missing probability_factor (degenerate input).
  ///
  /// Static so unit tests can exercise it without standing up a
  /// full PlanningLP — mirrors ``auto_scale_*``.
  static void renormalize_scenario_probabilities(Planning& planning);

  /**
   * @brief Constructs a PlanningLP instance from planning data
   * @param planning The power system planning data
   * @param flat_opts Configuration options (default empty)
   * @param shared_index_cache Optional Arrow input-index cache shared
   *        with other builds of the same inputs; a fresh one is created
   *        by SimulationLP when empty
   */
  template<typename PlanningT>
    requires std::same_as<std::remove_cvref_t<PlanningT>, gtopt::Planning>
  explicit PlanningLP(PlanningT&& planning,
                      const LpMatrixOptions& flat_opts = {},
                      std::shared_ptr<ArrowIndexCache> shared_index_cache = {})
      : m_planning_(
            [&]() -> decltype(auto)
            {
              if constexpr (!std::is_const_v<
                                std::remove_reference_t<PlanningT>>) {
                validate_line_reactance(planning);
                validate_line_resistance(planning);
                ldf_tie_level_floors(planning);
                report_ldf_ties(planning);
                validate_power_bounds(planning);
                validate_line_transmission(planning);
                resolve_candidate_kirchhoff_mode(planning);
                // Validation fills `energy_equivalent_factor`; repeat the
                // (idempotent) fill here so a Planning that skipped
                // validation (direct construction) never reaches the LP
                // with the factor unset.  Before auto_scale_*: the energy
                // scale mode reads the factor.
                std::ignore = fill_energy_equivalent_factors(planning.system);
                auto_scale_theta(planning);
                auto_scale_loss_link(planning);
                // Query the default solver's `+infinity` value from the
                // registry — fast path uses the plugin-level
                // `gtopt_solver_infinity` entry (no backend allocated);
                // older plugins without that entry fall back to a
                // throwaway instance.  auto_scale_* need this BEFORE
                // any LP is built to skip sentinel-valued bounds (e.g.
                // `Reservoir.fmax = 1e30` meaning "no flow bound")
                // that would otherwise be folded into `col_scale =
                // 1e30` and break Benders cut numerics.  See
                // the large hydrothermal case regression diagnosis 2026-04-30
                // (LB compounded ~10x per iter to 1.1B vs UB ~155M).
                //
                // Query the solver the LP will be built with (same chain
                // as the build: flat_opts pin, then planning pin, then the
                // process default), not always the default: with
                // `--solver highs` and HiGHS refused, the default lookup
                // reported "No solver plugins found" instead of
                // "Solver 'highs' not available." and its refusal.
                auto& reg = SolverRegistry::instance();
                const std::string solver_name = !flat_opts.solver_name.empty()
                    ? flat_opts.solver_name
                    : planning.options.lp_matrix_options.solver_name;
                const double solver_infinity = [&]
                {
                  if (auto v = reg.plugin_infinity(solver_name);
                      v.has_value()) {
                    return *v;
                  }
                  // Fallback: older plugin without `gtopt_solver_infinity`
                  // entry (or a requested solver that is not available,
                  // which create() reports) — instantiate a throwaway
                  // backend and query.
                  auto backend = reg.create(
                      solver_name.empty() ? reg.default_solver() : solver_name);
                  return backend->infinity();
                }();
                auto_scale_reservoirs(planning, solver_infinity);
                auto_scale_lng_terminals(planning, solver_infinity);
                auto_scale_storage(planning, solver_infinity);
                std::ignore = check_energy_scale_band(planning);
                auto_scale_power_areas(planning, solver_infinity);
                // Honour the long-standing contract from Scenario.hpp:
                // "when probability_factor values across all scenarios do
                // not sum to 1, the solver normalises them internally."
                // Runs after the auto_scale_* block so the rescale is
                // computed from final scenario data; runs *before*
                // ``SimulationLP`` construction so the per-cell LP cost
                // coefficients (built via ``CostHelper::block_ecost``)
                // see the renormalised probabilities directly — both
                // ``SimulationLP::m_scenario_array_`` and each
                // ``SceneLP::m_scenarios_`` copy from the same
                // ``planning.simulation.scenario_array`` we mutate here.
                renormalize_scenario_probabilities(planning);
              }
              log_battery_annual_standing_loss_default(planning);
              check_line_losses_precedence(planning);
              return std::forward<PlanningT>(planning);
            }())
      , m_options_(m_planning_.options,
                   m_planning_.system.max_demand_fail_price())
      , m_simulation_(m_planning_.simulation,
                      m_options_,
                      std::move(shared_index_cache),
                      plan_nonanticipative_scene_merge(m_planning_))
      , m_flat_opts_(inheritable_flat_options(flat_opts))
      , m_name_store_(make_name_store(flat_opts, m_options_))
      , m_spill_store_(make_spill_store(flat_opts, m_options_))
      , m_systems_(create_systems(
            m_planning_.system,
            m_simulation_,
            m_options_,
            enforce_names_for_method(flat_opts, m_options_, m_planning_),
            m_name_store_.get(),
            m_spill_store_.get()))
  {
    // Build the optional SDDP backward-pass aperture systems after the
    // forward systems exist (they share m_simulation_ and register into the
    // parallel SystemKind::aperture registry).  No-op when no
    // aperture_system_file resolves.
    build_aperture_systems(
        enforce_names_for_method(flat_opts, m_options_, m_planning_));
    install_aperture_wet_orders();
  }

  /**
   * @brief Constructs a PlanningLP shell whose cells are never built.
   *
   * Holds the planning data, its options and the simulation (scenario
   * probabilities renormalised, scene merge planned) but runs none of the
   * system validations / auto-scales and builds no (scene, phase) LP:
   * `systems()` is empty from the start, as after `release_cells()`.
   * Used by `build_solve_and_output()` for a cascade whose first level
   * never reuses the caller's LP (`cascade_options.lazy_base_build`): each
   * level clones `planning()` and builds (and validates) its own system,
   * so a level that swaps in a `system_file` never pays for, nor warns
   * about, the full system it does not solve.
   */
  template<typename PlanningT>
    requires std::same_as<std::remove_cvref_t<PlanningT>, gtopt::Planning>
  PlanningLP(DeferCells /*tag*/,
             PlanningT&& planning,
             const LpMatrixOptions& flat_opts = {})
      : m_planning_(
            [&]() -> decltype(auto)
            {
              if constexpr (!std::is_const_v<
                                std::remove_reference_t<PlanningT>>) {
                renormalize_scenario_probabilities(planning);
              }
              return std::forward<PlanningT>(planning);
            }())
      , m_options_(m_planning_.options,
                   m_planning_.system.max_demand_fail_price())
      , m_simulation_(m_planning_.simulation,
                      m_options_,
                      {},
                      plan_nonanticipative_scene_merge(m_planning_))
      , m_flat_opts_(inheritable_flat_options(flat_opts))
      , m_cells_deferred_(true)
  {
  }

  /// True for a shell built with the `DeferCells` constructor: it never
  /// had cells, so a cascade must build every level's LP itself.
  [[nodiscard]] constexpr bool cells_deferred() const noexcept
  {
    return m_cells_deferred_;
  }

  /// True once the monolithic boundary-cut FCF (α columns + cut rows) was
  /// installed (`install_monolithic_boundary_cuts`): it runs once, either
  /// before a `--lp-file` dump or at the start of the monolithic solve.
  [[nodiscard]] constexpr bool boundary_cuts_installed() const noexcept
  {
    return m_boundary_cuts_installed_;
  }
  constexpr void mark_boundary_cuts_installed() noexcept
  {
    m_boundary_cuts_installed_ = true;
  }

  /// Model options a cascade level builds on: the run's own options
  /// (top-level `model_options` ⊕ `cascade_options.model_options`)
  /// BEFORE the caller pre-merged level 0's overrides into
  /// `planning().options` to build the level-0 LP.  Unset: the caller
  /// did not pre-merge, `planning().options.model_options` is the base.
  /// Without it every later level inherited level 0's overrides (a
  /// lossless first level made a lossy later level lossless).
  void set_cascade_base_model_options(ModelOptions opts)
  {
    m_cascade_base_model_options_ = std::move(opts);
  }
  [[nodiscard]] constexpr auto cascade_base_model_options() const noexcept
      -> const std::optional<ModelOptions>&
  {
    return m_cascade_base_model_options_;
  }

  /**
   * @brief The explicit `LpMatrixOptions` this PlanningLP was built with.
   *
   * The caller's options (solver, `eps`, LP names for `lp_file` /
   * `lp_debug` / `lp_error`, `compute_stats`, equilibration, …) minus the
   * per-instance build carriers (`name_store`, `dedup_registry`, the
   * `flatten_*_uid` cell tags), which each PlanningLP sets up itself.
   * Cascade levels that rebuild their LP inherit these, so a level does
   * not silently fall back to `LpMatrixOptions{}`.
   */
  [[nodiscard]] constexpr const LpMatrixOptions& flat_options() const noexcept
  {
    return m_flat_opts_;
  }

  /// Strip the per-instance build carriers from @p opts (see
  /// `flat_options()`).
  [[nodiscard]] static LpMatrixOptions inheritable_flat_options(
      LpMatrixOptions opts)
  {
    opts.name_store = nullptr;
    opts.spill_store = nullptr;
    opts.dedup_registry.reset();
    opts.flatten_scene_uid.reset();
    opts.flatten_phase_uid.reset();
    return opts;
  }

  /**
   * @brief Gets the LP options configuration
   * @return Const reference to PlanningOptionsLP
   */
  [[nodiscard]] constexpr const PlanningOptionsLP& options() const noexcept
  {
    return m_options_;
  }

  /**
   * @brief Redirect all subsequent output (per-cell sim-pass emission,
   *        `write_out()`) to @p dir.
   *
   * The systems read `output_directory()` through a reference to this
   * object at write time, so the change takes effect immediately.  Used
   * by the cascade method (`cascade_options.write_level_outputs`) to give
   * each intermediate level its own output subdirectory.  Must not be
   * called while a solve or write-out is in flight.
   */
  void set_output_directory(std::string dir)
  {
    m_options_.set_output_directory(std::move(dir));
  }

  /**
   * @brief Gets the underlying planning data
   * @return Const reference to Planning
   */
  [[nodiscard]] constexpr const Planning& planning() const noexcept
  {
    return m_planning_;
  }

  /**
   * @brief Gets the system LP representations
   * @return Const reference to vector of SystemLP
   */
  template<typename Self>
  [[nodiscard]] constexpr auto&& systems(this Self&& self) noexcept
  {
    return std::forward<Self>(self).m_systems_;
  }

  /**
   * @brief Gets the simulation LP model (const or non-const via deducing this).
   * @return Reference to SimulationLP
   */
  template<typename Self>
  [[nodiscard]] constexpr auto&& simulation(this Self&& self) noexcept
  {
    return std::forward<Self>(self).m_simulation_;
  }

  /**
   * @brief Solves the linear programming problem
   * @param lp_opts Solver options (default empty)
   * @return Expected with solution status or error message
   */
  [[nodiscard]] std::expected<int, Error> resolve(
      const SolverOptions& lp_opts = {});

  /**
   * @brief Writes the LP formulation to file
   * @param filename Output file path; a trailing `.lp` / `.mps` is stripped
   *                 (a `.mps` extension selects MPS regardless of `format`)
   * @param format   Requested format (default LP)
   * @param fallback `strict` (default): fail when the backend cannot write
   *                 `format`; `other_format`: write the other format.
   * @param requested_output true (default): a file the user asked for
   *                 (`--lp-file`), whose file-system failure is recorded as
   *                 an output write failure (exit 7); false: a diagnostic
   *                 dump, only logged.
   * @return false (after logging an error) when the file could not be written
   *
   * The file is compressed with `lp_compression` (unset = zstd:
   * `<stem>.lp.zst`; `none` = plain `<stem>.lp`).
   *
   * Every cell's backend must be loaded: a cell whose backend is not
   * (low_memory deferred load / released) fails with an error.  The
   * non-const overload builds such cells for the write.
   */
  [[nodiscard]] bool write_lp(
      const std::string& filename,
      LpFileFormat format = LpFileFormat::lp,
      LpFormatFallback fallback = LpFormatFallback::strict,
      bool requested_output = true) const;

  /**
   * @brief Writes the LP formulation to file, building unloaded cells.
   *
   * Same as the const overload, but under a non-`off` low_memory mode
   * (the SDDP / cascade default) a cell's backend is not loaded until
   * its first use (`defer_initial_load`).  Such a cell is built from its
   * snapshot for the write (`ensure_lp_built`), one cell at a time, and
   * its backend released again afterwards, so a solve that follows sees
   * the same released state as without the dump (`--lp-file` without
   * `--lp-only`).
   */
  [[nodiscard]] bool write_lp(
      const std::string& filename,
      LpFileFormat format = LpFileFormat::lp,
      LpFormatFallback fallback = LpFormatFallback::strict,
      bool requested_output = true);

  /**
   * @brief Eagerly build every (scene, phase) LP matrix in parallel.
   *
   * Under `LowMemoryMode::compress` this reconstructs each cell from
   * its snapshot.  Under `off` it is a no-op (every backend is already
   * live from construction).
   *
   * Intended use: the `--lp-only` CLI path validates that the whole
   * planning horizon can be built, and optionally dumps every cell via
   * `--lp-file`, without ever running the SDDP iterations.  Completely
   * independent of any `SDDPMethod` instance.
   */
  void build_all_lps_eagerly();

  /**
   * @brief Writes solution output (implementation-defined destination).
   *
   * When a write-out delegate has been installed via
   * `set_output_delegate()` (used by the cascade solver to hand back
   * the final level's LP), this call is forwarded to the delegate and
   * writes the delegate's systems, not this instance's.  Without the
   * delegate, the cascade's mid-loop `release_cells()` would leave
   * the caller PlanningLP with an empty system grid and the final
   * level's LP would die unused.
   */
  void write_out();

  /**
   * @brief Emit output for a single (scene, phase) cell.
   *
   * Contains the fast-path dispatch logic that was previously the
   * `emit_cell` lambda inside `write_out()`:
   *   0. output_skipped → no-op
   *   A. output_written → drop snapshot, no re-write
   *   B. low_memory != off + backend released + optimal → write from
   *      cached solution vectors without re-solve
   *   generic → ensure_lp_built, write_out, release_backend
   *
   * Exposed as a public static method so unit tests can verify each
   * fast path in isolation without constructing a full PlanningLP
   * grid.
   */
  /// @p sink: the per-scene writer of `output_partition = per_scene`; the
  /// cell is marked done there on every path (written or skipped).
  /// @p retire: drop the cell's snapshot / collections after writing
  /// (default); false keeps them so the cell can be written again (the
  /// probe cell of a `per_scene` write-out that falls back to
  /// `per_phase`).
  static void write_out_cell(SystemLP& system,
                             OutputSceneSink* sink = nullptr,
                             bool retire = true);

  /// End-of-life drop of a written cell: its flat-LP snapshot, the
  /// collections, the replay journal and the cached primal / dual.
  static void retire_cell(SystemLP& system);

  /// True when the last `write_out()` stopped early on a fast stop (a
  /// second SIGTERM during the write-out): the remaining cells were not
  /// written; a `per_scene` file cut short is closed but kept under its
  /// hidden staging name.
  [[nodiscard]] bool output_interrupted() const noexcept
  {
    return m_output_delegate_ ? m_output_delegate_->output_interrupted()
                              : m_output_interrupted_;
  }

  /// The layout `write_out()` actually wrote: the `output_partition`
  /// option, or `per_phase` after the open-file fallback of `per_scene`
  /// (recorded in the run manifest).
  [[nodiscard]] OutputPartition output_partition_effective() const noexcept
  {
    return m_output_delegate_ ? m_output_delegate_->output_partition_effective()
                              : m_output_partition_effective_;
  }

  /// See `gtopt::LpMemoryBreakdown` / `gtopt::LpMemoryExtras`.
  using LpMemoryBreakdown = gtopt::LpMemoryBreakdown;
  using LpMemoryExtras = gtopt::LpMemoryExtras;

  /// Compute the per-item breakdown (always; `log_lp_memory_breakdown`
  /// is the env-gated printer).  Read-only, not thread-safe against a
  /// concurrent solve.
  [[nodiscard]] LpMemoryBreakdown lp_memory_breakdown(
      const LpMemoryExtras& extras = {}) const;

  /// `GTOPT_LOG_LP_MEMORY` is set (the breakdown is printed).
  [[nodiscard]] static bool lp_memory_logging_enabled() noexcept;

  /**
   * @brief Diagnostic: log the resident-memory breakdown across all cells.
   *
   * Read-only.  Sums the per-cell LP retainers — compressed flat-LP
   * snapshots, cached solution vectors, accumulated cuts — and counts how
   * many cells currently hold their XLP collection wrappers
   * (`SystemLP::collections_resident()`), printed alongside the live
   * process RSS.  Lets us attribute the resident floor (compressed LP vs
   * cache vs collection wrappers) without guessing.  Only invoked when the
   * env var `GTOPT_LOG_LP_MEMORY` is set, so normal runs are unaffected.
   *
   * @param label  short context tag (e.g. "post-build", "post-forward").
   */
  void log_lp_memory_breakdown(std::string_view label,
                               const LpMemoryExtras& extras = {}) const;

  /**
   * @brief Install a surrogate PlanningLP whose systems provide the
   *        solution data for `write_out()`.
   *
   * Intended for the cascade solver: the final-level LP lives in the
   * `CascadePlanningMethod` owned-LPs vector, which is destroyed when
   * `PlanningLP::resolve()` returns.  Before returning, the cascade
   * transfers ownership of the final level's LP here so that its
   * populated systems remain reachable for output writing.
   *
   * The delegate is destroyed when this PlanningLP is destroyed (the
   * destructor is defined out-of-line so the incomplete-type
   * `unique_ptr<PlanningLP>` member compiles cleanly).
   */
  void set_output_delegate(std::unique_ptr<PlanningLP> delegate) noexcept;

  /**
   * @brief Accessor for an installed output delegate.
   *
   * Returns the raw pointer (non-owning) to the LP whose systems are
   * forwarded to by `write_out()` and by the post-solve aggregation
   * helpers in `gtopt_lp_runner.cpp` (the solver-stats summary needs
   * to walk the delegate's grid when this instance was cleared by the
   * cascade level transition).  Returns `nullptr` when no delegate
   * has been installed (the common monolithic / non-cascade case).
   */
  [[nodiscard]] auto output_delegate() const noexcept -> const PlanningLP*
  {
    return m_output_delegate_.get();
  }

  /**
   * @brief Release the per-(scene, phase) LP cells and their solver
   *        backends, freeing the bulk of this object's memory.
   *
   * After this call `systems()` returns an empty container: `write_out()`,
   * `resolve()`, and `aggregate_solver_stats()` become no-ops on this
   * instance.  The `Planning`, `PlanningOptionsLP`, and `SimulationLP`
   * members remain intact so the shell can still be queried for
   * configuration or used as input to a fresh `PlanningLP` built from
   * `planning()`.
   *
   * Intended for multi-level cascade solvers that reused the caller's
   * LP at an early level and want to drop its memory before the next
   * level allocates its own grid of LP matrices.
   */
  void release_cells();

  /**
   * @brief Discard every cell's compressed flat-LP snapshot, keeping
   *        only the Phase-2a cache (col_sol / col_cost / row_dual +
   *        cached scalars) on each `LinearInterface`.
   *
   * Called at the end of `SDDPMethod::simulation_pass`, after Pass 1's
   * retry loop has converged and no further backend reconstruct is
   * possible.  `PlanningLP::write_out` reads solution values from the
   * cache and rebuilds XLP col indices via a flatten of the live
   * `System` element arrays — it does NOT need the snapshot.  Dropping
   * the snapshot here frees tens of MB of compressed LP matrix per
   * cell (hundreds of MB per scene × N scenes), which on CEN-scale
   * runs is a meaningful chunk of RAM headroom for the parallel
   * write_out pool.
   *
   * No-op under `low_memory = off` (no snapshot is installed in that
   * mode).  Safe to call multiple times (idempotent).
   */
  void drop_sim_snapshots() noexcept;

  // ── SDDP solve summary ──────────────────────────────────────────────────

  /**
   * @brief Summary of the last SDDP solve (populated by the SDDP solver).
   *
   * Carries the final-iteration gap metrics so that `write_out()` can emit
   * them as extra columns in `solution.csv`.  For monolithic solves this
   * struct is left at its default (all-zero / false) values.
   */
  struct SddpSummary
  {
    double gap {0.0};  ///< Final primary gap (UB−LB)/max(1,|UB|)
    double gap_change {1.0};  ///< Final stationary gap-change metric
    double lower_bound {0.0};  ///< Final lower bound
    double upper_bound {0.0};  ///< Final upper bound
    double max_kappa {-1.0};  ///< Global max condition number (-1 = unknown)
    int iterations {0};  ///< Number of training iterations completed
    bool converged {false};  ///< True if any convergence criterion was met
    bool stationary_converged {
        false,
    };  ///< True if stationary criterion triggered convergence
    bool statistical_converged {
        false,
    };  ///< True if CI-based statistical criterion triggered convergence
    /// Backward-pass aperture LPs solved / dropped as infeasible /
    /// dropped for another non-optimal status, and the distinct
    /// (scene, phase, aperture) triples still dropped in the last
    /// iteration (all 0 without apertures).
    int aperture_solves {0};
    int aperture_infeasible {0};
    int aperture_failed {0};
    int aperture_dropped_last_iteration {0};
    /// Infeasible apertures replaced by a feasibility cut / that fell
    /// back to drop because the cut could not be built.
    int aperture_fcuts {0};
    int aperture_fcut_fallbacks {0};
    /// Renormalised (possibly invalid) expected cuts installed
    /// (`aperture_drop_weighting = renormalise` with dropped apertures).
    int aperture_renormalised_cuts {0};
  };

  /** @brief Populate the SDDP summary (called by the SDDP solver). */
  void set_sddp_summary(SddpSummary summary) noexcept
  {
    m_sddp_summary_ = summary;
  }

  /**
   * @brief Record, per phase, whether the cost-to-go of the phases after it
   *        is provably >= 0 (`sddp_options.alpha_floor_mode = auto`, #947).
   *
   * Written once by the SDDP setup (single-threaded, before any cut is
   * installed); read concurrently by `apply_alpha_floor`.  Empty = no
   * proof for any phase (the monolithic path, `box_min`).
   */
  void set_future_cost_nonnegative(std::vector<uint8_t> by_phase) noexcept
  {
    m_future_cost_nonneg_ = std::move(by_phase);
  }

  /** @brief True when the α of @p phase_index may be floored at 0 (#947). */
  [[nodiscard]] bool future_cost_nonnegative(
      PhaseIndex phase_index) const noexcept
  {
    const auto i = to_size(phase_index);
    return i < m_future_cost_nonneg_.size() && m_future_cost_nonneg_[i] != 0;
  }

  /** @brief Read the SDDP summary (populated after a successful SDDP solve). */
  [[nodiscard]] const SddpSummary& sddp_summary() const noexcept
  {
    return m_sddp_summary_;
  }

  template<typename Self>
  [[nodiscard]] constexpr auto&& system(this Self&& self,
                                        SceneIndex scene_index,
                                        PhaseIndex phase_index) noexcept
  {
    return std::forward<Self>(self).m_systems_[scene_index][phase_index];
  }

  /// The aperture (backward-pass) system for a cell, or `nullptr` when this
  /// cell has no aperture system — in which case the backward pass falls
  /// back to the regular forward `system(scene, phase)`.
  [[nodiscard]] auto aperture_system(SceneIndex scene_index,
                                     PhaseIndex phase_index) noexcept
      -> SystemLP*
  {
    if (m_aperture_systems_.empty()) {
      return nullptr;
    }
    auto& cell = m_aperture_systems_[scene_index][phase_index];
    return cell.has_value() ? &*cell : nullptr;
  }

private:
  /// True when the plan has exactly one (scene, phase) cell: its LP file
  /// then carries no `_scene_<s>_phase_<p>` decoration.
  [[nodiscard]] bool single_lp_cell() const noexcept;

  /// Write one cell's LP file (+ the `lp_scales` sidecar); logs and
  /// returns false on failure.  The cell's backend must be loaded.
  [[nodiscard]] bool write_cell_lp(const SystemLP& system,
                                   const std::string& stem,
                                   LpFileFormat format,
                                   LpFormatFallback fallback,
                                   bool requested_output,
                                   bool single_cell) const;
  [[nodiscard]] std::expected<void, Error> resolve_scene_phases(
      SceneIndex scene_index,
      phase_systems_t& phase_systems,
      const SolverOptions& lp_opts);

  friend class MonolithicMethod;

  Planning m_planning_;
  PlanningOptionsLP m_options_;
  SimulationLP m_simulation_;

  /// The caller's explicit LP build options (see `flat_options()`).
  LpMatrixOptions m_flat_opts_;

  /// Run-lifetime async store that holds each cell's spilled label metadata
  /// off-heap (Parquet) when names are kept under low-memory.  Declared BEFORE
  /// `m_systems_` so it is constructed first: `create_systems` spills into it
  /// during `m_systems_`' member-init.  Null when spilling is disabled.  Its
  /// destructor joins the worker and removes the temp dir.
  std::unique_ptr<LpNameSpillStore> m_name_store_;
  /// Declared before `m_systems_`: the cells' spilled blobs are erased
  /// before the store (and its directory) goes away.
  std::unique_ptr<SpillStore> m_spill_store_;

  scene_phase_systems_t m_systems_;

  /// Reduced `System`s loaded from `aperture_system_file`s, owned here so
  /// they outlive the aperture `SystemLP`s in `m_aperture_systems_` (which
  /// hold `const System&` references).  Keyed by resolved file path so a
  /// file shared by several phases is loaded and preprocessed once.
  /// Declared before `m_aperture_systems_` → destroyed after it.
  std::unordered_map<std::string, System> m_aperture_owned_systems_;

  /// Sparse aperture-system store (empty unless an aperture_system_file is
  /// in effect).  Declared after `m_aperture_owned_systems_` so its
  /// `SystemLP`s (which reference those Systems and `m_simulation_`) are
  /// destroyed first.
  scene_phase_ap_t m_aperture_systems_;

  SddpSummary m_sddp_summary_ {};
  /// Per phase: the future cost after it is provably >= 0 (#947).
  std::vector<uint8_t> m_future_cost_nonneg_ {};

  /// Set by the `DeferCells` constructor: see `cells_deferred()`.
  bool m_cells_deferred_ {false};
  /// See `boundary_cuts_installed()`.
  bool m_boundary_cuts_installed_ {false};
  /// See `cascade_base_model_options()`.
  std::optional<ModelOptions> m_cascade_base_model_options_ {};

  /// Set by `write_out()`: see `output_interrupted()`.
  bool m_output_interrupted_ {false};
  /// Set by `write_out()`: see `output_partition_effective()`.
  OutputPartition m_output_partition_effective_ {
      PlanningOptionsLP::default_output_partition};

  /// `write_out()` of the `per_phase` layout: chunked cell-parallel.
  void write_out_cells_per_phase(std::vector<SystemLP*>& cells,
                                 std::atomic<bool>& interrupted);
  /// `write_out()` of the `per_scene` layout; false = this run fell back
  /// to `per_phase` (open-file budget), nothing written yet.
  [[nodiscard]] bool write_out_cells_per_scene(std::atomic<bool>& interrupted);

  /// Surrogate PlanningLP whose systems provide `write_out()` data
  /// when set (see `set_output_delegate`).  nullptr in the common
  /// path; populated by cascade at end of `resolve()` when the final
  /// level built its own LP.  Declared last so it is destroyed first,
  /// before this instance's simulation/options it may reference.
  std::unique_ptr<PlanningLP> m_output_delegate_ {};

public:
  /// Out-of-line to allow `std::unique_ptr<PlanningLP>` as a member
  /// of `PlanningLP` itself — requires the type to be complete at the
  /// definition point of every special member, which is the `.cpp`.
  PlanningLP(const PlanningLP&) = delete;
  PlanningLP& operator=(const PlanningLP&) = delete;
  PlanningLP(PlanningLP&&) = delete;
  PlanningLP& operator=(PlanningLP&&) = delete;
  ~PlanningLP() noexcept;
};

}  // namespace gtopt
