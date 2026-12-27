/**
 * @file      planning_options_lp.hpp
 * @brief     Wrapper for PlanningOptions with default value handling
 * @date      Tue Apr 22 03:21:03 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the PlanningOptionsLP class, which wraps the
 * PlanningOptions structure and provides accessors with default values for
 * optional parameters. This allows consistent and easy access to option values
 * throughout the linear programming (LP) optimization processes.
 */

#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/datacenter_priority.hpp>
#include <gtopt/demand_emin_mode.hpp>
#include <gtopt/emin_ramp.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/generator_enums.hpp>
#include <gtopt/kappa_mode.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/output_encoding.hpp>
#include <gtopt/phase_range_set.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/seepage_check_enums.hpp>
#include <gtopt/solver_scaling_policy.hpp>
#include <gtopt/storage_integration.hpp>
#include <gtopt/transition_integrality.hpp>
#include <gtopt/units.hpp>
#include <gtopt/variable_scale.hpp>

namespace gtopt
{

/**
 * @brief Wrapper for PlanningOptions with default value handling
 *
 * PlanningOptionsLP wraps a PlanningOptions structure and provides accessor
 * methods that automatically apply default values when options are not
 * explicitly set. This ensures consistent behavior throughout the optimization
 * code by defining system-wide defaults in one place.
 */
class PlanningOptionsLP
{
public:
  // Default values for input settings
  /** @brief Default input directory path */
  static constexpr DefaultRef<std::string> default_input_directory {
      "planning",
      "input-directory",
  };
  /** @brief Default input file format */
  static constexpr DefaultRef<DataFormat> default_input_format {
      "planning",
      "input-format",
  };

  // Default values for optimization parameters
  /** @brief Default setting for line loss modeling (deprecated) */
  static constexpr DefaultRef<Bool> default_use_line_losses {
      "model",
      "use-line-losses",
  };
  /** @brief Default line losses mode */
  static constexpr DefaultRef<LineLossesMode> default_line_losses_mode {
      "model",
      "line-losses-mode",
  };
  /** @brief Default for `line_losses_override`: per-line loss values win
   *  over the global ones (`false`). */
  static constexpr DefaultRef<Bool> default_line_losses_override {
      "model",
      "line-losses-override",
  };
  /** @brief Default number of flow segments per line (1 = linear model,
   * &gt;1 = piecewise-linear quadratic approximation of P_loss = R·f²/V²).
   *
   * 4 now (value in share/gtopt/gtopt-defaults.conf).  The single secant
   * (1) books `R·fmax·|f|/V²`, the chord of the loss parabola from 0 to the
   * rating: at the usual loadings it is 2-3× the AC loss of the dispatch (IEEE
   * 14 / 118 / 300 with tmax ≈ 2·|f| + 10: 3.3× / 2.5× / 2.0×), and on unrated
   * networks its LMPs were further from the AC-OPF ones than the lossless
   * model's. Four uniform segments bring the loss to 1.0-1.2× AC and the LMP
   * error to 0.2-1.1 % (MAPE) for about 3 rows and 9 columns per
   * line-block more than the secant
   * (`docs/methods/line-loss-accuracy.md`).  `loss_segments = 1`
   * (= @ref legacy_loss_segments) restores the single secant. */
  static constexpr DefaultRef<Int> default_loss_segments {
      "model",
      "loss-segments",
  };
  /** @brief Earlier default of `loss_segments`: one secant at the
   * rating (`lossfactor = R·fmax/V²`). */
  static constexpr Int legacy_loss_segments = 1;
  /** @brief Default per-MWh cost ($/MWh) on the loss columns
   * (``model_options.loss_thermal_cost``).  0.1 strictly breaks the LP-relax
   * bidirectional-flow degeneracy and the tangent_signed_flow |f|-aux
   * slack while keeping the LMP distortion negligible (measured on a
   * CEN 5-year SDDP: small negative LMPs shrink ~8x vs eps = 1, same
   * total losses).  Inert for modes without a loss column (``none``,
   * ``linear``, ``piecewise_direct``).  Set ``loss_thermal_cost = 0``
   * explicitly to disable. */
  static constexpr DefaultRef<Real> default_loss_thermal_cost {
      "model",
      "loss-thermal-cost",
  };
  /** @brief Default spill operation & maintenance cost [USD/hm³] of every
   * reservoir without its own `Reservoir.spill_om_cost`
   * (``model_options.spill_om_cost``; defaults-file line
   * `[model] spill-om-cost`, 1 USD/hm³).  Breaks spill-degenerate SDDP
   * faces; capped per reservoir at `Reservoir::spill_om_max_energy_cost`
   * USD/MWh of energy equivalent.  `0` disables (byte-identical LP). */
  static constexpr DefaultRef<Real> default_spill_om_cost {
      "model",
      "spill-om-cost",
  };
  /** @brief Pre-option internal value of the abs-flow pin ($/MWh).
   * Setting ``loss_flow_abs_cost = legacy_loss_flow_abs_cost`` (opt-in)
   * reproduces the pre-option LP exactly (1e-9 in the LP after
   * ``scale_objective = 1000``: below solver dual tolerances). */
  static constexpr Real legacy_loss_flow_abs_cost = 1e-6;
  /** @brief Default line thermal-limit mode: the limit bounds the flow
   * variable only (``flow``, no extra constraint). */
  static constexpr DefaultRef<LineThermalLimitMode>
      default_line_thermal_limit_mode {
          "model",
          "line-thermal-limit-mode",
      };
  /** @brief Default loss model of an unlimited line (no ``tmax`` or a
   * placeholder cap): ``none`` (lossless). */
  static constexpr DefaultRef<UnlimitedLineLosses>
      default_unlimited_line_losses {
          "model",
          "unlimited-line-losses",
      };
  /** @brief Default PWL shape of the ``tangent_signed_flow`` loss rows:
   * the K tangents (``tangent``, the historical LP). */
  static constexpr DefaultRef<LineLossPwl> default_line_losses_pwl {
      "model",
      "line-losses-pwl",
  };
  /** @brief Default tangent points of ``tangent_signed_flow``:
   * ``midpoint`` (the historical LP). */
  static constexpr DefaultRef<LineLossTangentPoints>
      default_line_losses_tangent_points {
          "model",
          "line-losses-tangent-points",
      };
  /** @brief Default breakpoints of the ``tangent_signed_flow``
   * secant-family pieces: ``uniform`` (the historical LP). */
  static constexpr DefaultRef<LineLossSecantNodes>
      default_line_losses_secant_nodes {
          "model",
          "line-losses-secant-nodes",
      };
  static constexpr DefaultRef<Sos2Fallback> default_sos2_fallback {
      "model",
      "sos2-fallback",
  };
  /** @brief Default radial-line detection mode (``off``: no detection,
   * the LP is unchanged). */
  static constexpr DefaultRef<LineDirectionMode> default_line_direction_mode {
      "model",
      "line-direction-mode",
  };
  /** @brief Default ``<attr>_prev`` stage-boundary link: the previous
   * stage's last block when it is in the same phase (``stage``). */
  static constexpr DefaultRef<PrevStageLink> default_prev_stage_link {
      "model",
      "prev-stage-link",
  };
  /** @brief Default setting for Kirchhoff constraints */
  static constexpr DefaultRef<Bool> default_use_kirchhoff {
      "model",
      "use-kirchhoff",
  };
  /** @brief Default Kirchhoff Voltage Law formulation.
   *
   *  ``node_angle`` (B–θ form) is the default: one KVL row per line
   *  with bus angles.  Line switching, candidate lines and per-stage
   *  topology changes only touch the row of their own line, so their
   *  big-M stays local (shortest existing path) and the rows stay
   *  sparse.  ``cycle_basis`` (loop-flow form, PyPSA-style) is still
   *  selectable: it has fewer rows on fixed meshed grids
   *  (``|L| − |B| + #islands`` instead of ``|L|``) but every row spans
   *  a whole cycle.
   */
  static constexpr DefaultRef<KirchhoffMode> default_kirchhoff_mode {
      "model",
      "kirchhoff-mode",
  };
  /** @brief Default setting for single-bus modeling */
  static constexpr DefaultRef<Bool> default_use_single_bus {
      "model",
      "use-single-bus",
  };
  /** @brief Default setting for strict per-stage volume floor (`emin`)
   *  enforcement on `reservoir_sini` and the last-block `efin` column.
   *  `true` (default): both columns get `lowb = stage_emin`, so the per-stage
   *  volume floor is a HARD constraint at the inter-stage handoff state.
   *  Opt out with `model_options.strict_storage_emin = false` for the PLP-
   *  style relaxation (`lowb = 0`) when iter-0 of an SDDP cascade needs the
   *  floor relaxed to stay feasible. */
  static constexpr DefaultRef<Bool> default_strict_storage_emin {
      "model",
      "strict-storage-emin",
  };
  /** @brief Default of the hydro flow-ramp switch
   *  (`model_options.use_flow_ramp`, default true): the `flow_ramp`
   *  rows of Waterway / Turbine are built where the data sets a limit. */
  static constexpr DefaultRef<Bool> default_use_flow_ramp {
      "model",
      "use-flow-ramp",
  };
  /** @brief Default of the global Waterway travel-time switch
   *  (`model_options.use_water_travel_time`, default false): `true`
   *  applies the hydro links' travel times on chronological stages of
   *  monolithic solves and on periodic stages under every method
   *  (`periodic_water_travel`); `false` keeps every link
   *  instantaneous. */
  static constexpr DefaultRef<Bool> default_use_water_travel_time {
      "model",
      "use-water-travel-time",
  };
  /** @brief Default of `model_options.periodic_water_travel` (default
   *  false: the travel times are unvalidated, own calculations only):
   *  `true` = travel times wrap around the period of a periodic stage
   *  (typical day / week), under every method; `false` = legacy rules
   *  (monolithic chain, nothing under SDDP / cascade). */
  static constexpr DefaultRef<Bool> default_periodic_water_travel {
      "model",
      "periodic-water-travel",
  };
  /** @brief Default `emin_ramp` of reservoirs (emin_ramp.hpp): `none`
   *  or `from_eini`. */
  static constexpr DefaultRef<EminRamp> default_emin_ramp {
      "model",
      "emin-ramp",
  };
  /** @brief Default threshold for Kirchhoff constraints */
  static constexpr DefaultRef<Real> default_kirchhoff_threshold {
      "model",
      "kirchhoff-threshold",
  };
  /** @brief Default per-unit reactance floor for zero-impedance ties.
   *
   *  Lines whose effective per-unit susceptance term `|x_pu| = |X/V²|`
   *  falls below this value lose their flow term in the Kirchhoff
   *  assembler — zero-impedance tie under `tiny_reactance_mode = tie`
   *  (default), DC line (`X` rewritten to 0 by
   *  `PlanningLP::validate_line_reactance`) under `dc` — eliminating
   *  outlier `x_τ` coefficients that blow up CPLEX/HiGHS kappa.
   *
   *  `1e-6` is conservative: real transmission `x_pu ≥ 1e-3` (4 OOM
   *  above), real distribution `x_pu ≥ 1e-4` (2 OOM above), and real EHV
   *  lines in physical units (e.g. 220 kV, X=0.1 Ω → `x_pu ≈ 2e-6`) are
   *  never falsely promoted — a 1e-5 floor WOULD wrongly catch them.
   *  V-vs-kV unit-typo lines (`x_pu ≈ 1e-7…1e-9`) and HVDC/phase-shifters
   *  (`X = 0`) are caught.
   *  The effective floor is `max(this, tiny_reactance_rel_threshold ×
   *  median |X/V²|)`; set both to `0.0` to disable promotion entirely. */
  static constexpr DefaultRef<Real> default_dc_line_reactance_threshold {
      "model",
      "dc-line-reactance-threshold",
  };
  /** @brief Default treatment of nonzero sub-threshold reactances.
   *
   *  `tie`: a line with `X = 0` or `|X/V²| < dc_line_reactance_threshold`
   *  is a zero-impedance tie (KVL row without the flow term), the
   *  physical limit of a near-zero-impedance AC branch.  The legacy `dc`
   *  treatment let the LP use such lines as free phase shifters. */
  static constexpr DefaultRef<TinyReactanceMode> default_tiny_reactance_mode {
      "model",
      "tiny-reactance-mode",
  };
  /** @brief Default big-M rule of the disjunctive cycle KVL rows. */
  static constexpr DefaultRef<KvlBigMMode> default_kvl_big_m_mode {
      "model",
      "kvl-big-m-mode",
  };
  /** @brief Default relative tie floor (`tiny_reactance_rel_threshold`).
   *
   *  A line with `|X/V²| < 0.01 · median(|X/V²|)` is a zero-impedance
   *  tie.  Tying such a line changes the flow split of any parallel
   *  path of median impedance by at most ~1 %, while its KVL flow
   *  coefficient would sit two or more decades below the rest of the
   *  network.  CEN PCP 2026-11-09: median 2.3e-4 → floor 2.3e-6, ties
   *  the 42 PLEXOS `X = 1e-4` p.u. generator-connection placeholders
   *  (`x = 1e-6`, exactly the absolute floor) that the absolute
   *  `1e-6` floor misses (44 ties instead of 1); x_τ spread 1.6e4 →
   *  3.3e3. */
  static constexpr DefaultRef<Real> default_tiny_reactance_rel_threshold {
      "model",
      "tiny-reactance-rel-threshold",
  };
  /** @brief Default median population of the relative tie floor
   *  (`tiny_reactance_rel_scope`): `voltage_level`, one median per line
   *  voltage level.  A pooled median is driven by the most numerous
   *  class: on a SMART-DS feeder the LV service drops (|X/V²| ~ 4e-2)
   *  raise the floor to 3.6e-4 and tie real 12.47 kV sections (AC
   *  losses 189 kW instead of 387 kW).  CEN/PLP, COES, PET: same ties. */
  static constexpr DefaultRef<TinyReactanceRelScope>
      default_tiny_reactance_rel_scope {
          "model",
          "tiny-reactance-rel-scope",
      };
  /** @brief Default handling of zero-impedance tie cycles
   *  (`tie_cycle_mode`): `split`, one row per tie cycle and block, so a
   *  pair of parallel ties cannot carry a free circulating flow
   *  (#1035: up to 9,999 MW each way on a double tie). */
  static constexpr DefaultRef<TieCycleMode> default_tie_cycle_mode {
      "model",
      "tie-cycle-mode",
  };
  /** @brief Default for `tie_line_losses`: ties are lossless. */
  static constexpr DefaultRef<Bool> default_tie_line_losses {
      "model",
      "tie-line-losses",
  };
  /** @brief Default per-unit resistance floor for lossless auto-promotion.
   *
   *  Lines whose per-unit loss term `|R/V²|` falls below this value are
   *  rewritten to `R = 0` by `PlanningLP::validate_line_resistance` and
   *  skipped by the loss assembler — eliminating the outlier `line_loss*_link`
   *  coefficients (`∝ 1/(R/V²)`) that very-low-R lines inject as the largest
   *  matrix entries and that blow up `--no-scale` CPLEX/HiGHS kappa.
   *
   *  The loss-link coefficient is driven by `R/V²` (X is irrelevant), so the
   *  dimensionally-correct test is `|R/V²|`, not `|R|` or the `R·X` product
   *  (which misses low-R / normal-X lines).  The threshold is `1e-7` — one
   *  decade BELOW the reactance floor (`1e-6`), because real lines run lower in
   *  `R/V²` than in `X/V²` (EHV lines have `R ≪ X`): a real 220 kV line with
   *  `R = 0.01 Ω` sits at `R/V² = 2e-7`, so a `1e-6` resistance floor would
   *  wrongly strip its losses, whereas `1e-7` spares it while still catching
   *  V-vs-kV unit-typo / busbar lines (e.g. `R/V² ≈ 5e-8`).  Set to `0.0` via
   *  `--set model_options.dc_line_resistance_threshold=0` to disable. */
  static constexpr DefaultRef<Real> default_dc_line_resistance_threshold {
      "model",
      "dc-line-resistance-threshold",
  };
  /** @brief Default Battery self-discharge [p.u./year] applied when a
   *  `Battery` leaves `annual_standing_loss` unset.
   *
   *  `0.24` = 2 %/month × 12 in gtopt's linear convention (hourly drain
   *  `annual_standing_loss / 8760` ≈ 2.74e-5/h; a 730 h month loses exactly 2 %
   *  of the stored energy in a single block).  It is the self-discharge of
   *  the lithium-ion CELL: 1–2 %/month after the first day (Battery
   *  University BU-802b), 2–3 %/month (Wikipedia "Self-discharge").  The
   *  ≈ 3 %/month BU-802b adds for the protection circuit of a small pack
   *  and the auxiliary consumption of a plant are not included.  The
   *  positive drain also breaks the LP
   *  degeneracy that otherwise admits cost-free charge/discharge
   *  zig-zag.  Override planning-wide with
   *  `model_options.battery_annual_standing_loss` (`0` restores the legacy
   *  lossless default). */
  static constexpr DefaultRef<Real> default_battery_annual_standing_loss {
      "model",
      "battery-annual-standing-loss",
  };
  /** @brief Default battery throughput cost ε_b ($/MWh) on both the
   *  charge and the discharge column (`model_options.battery_cost_eps`).
   *  0 (off) by default; 0.1 (as `default_loss_thermal_cost`) is
   *  recommended to suppress simultaneous charge/discharge under
   *  negative prices: the cycle is unprofitable while the bus price
   *  stays above `−ε_b·(1+η_rt)/(1−η_rt)`. */
  static constexpr DefaultRef<Real> default_battery_cost_eps {
      "model",
      "battery-cost-eps",
  };
  /** @brief Default voltage-angle bound (`θ ∈ [−2π, +2π]`) used as
   *  fallback when `auto_scale_theta` did not run (e.g.
   *  `auto_scale=false`).  When auto-scaling is enabled the bound is
   *  replaced by `Σ_l tmax_l · x_τ_l` so flows can reach their full
   *  capacity. */
  static constexpr DefaultRef<Real> default_theta_max {
      "model",
      "theta-max",
  };
  /** @brief Default objective function scaling factor, for ALL methods
   *  (monolithic, SDDP, cascade).
   *
   * Objective coefficients are divided by this factor when the LP is
   * assembled.  ``scale_objective()`` returns it whenever
   * ``model_options.scale_objective`` is unset; a user value always
   * wins (``scale_objective = 1`` turns the division off).
   *
   * History: from 2026-05-10 (commit 63b36e677) to 2026-11-29 SDDP and
   * cascade defaulted to ``1.0``.  That came from a 2026-05 benchmark
   * on a large PLP-derived case (iter 15 of a 16-scene, 51-phase,
   * 7,431-cut
   * hot-start), basis kappa:
   *
   *   - ``scale_objective=1000`` : kappa = 1.27e+08
   *   - ``scale_objective=1``    : kappa = 3.97e+07 (3.2x lower)
   *   - All layers off (``--no-scale``) : kappa = 2.01e+07 (6.3x lower)
   *
   * with gap, LB and UB identical in every configuration.  On
   * 2026-11-29 the owner restored ``1000`` as the uniform default so
   * the three methods build the same LP from the same input;
   * ``scale_objective = 1`` remains available as an option for
   * anyone who wants the May-2026 SDDP behaviour.
   *
   * See also: ``equilibration_method()``.
   */
  static constexpr DefaultRef<Real> default_scale_objective {
      "model",
      "scale-objective",
  };

  // Default values for output settings
  /** @brief Default output directory path */
  static constexpr DefaultRef<std::string> default_output_directory {
      "planning",
      "output-directory",
  };
  /** @brief Default output file format: Parquet, or CSV in a build
   * without Arrow (`GTOPT_USE_ARROW=OFF`), which cannot write Parquet.
   * An explicit `parquet` there stays an error. */
#if GTOPT_USE_ARROW
  static constexpr DefaultRef<DataFormat> default_output_format {
      "planning",
      "output-format",
  };
#else
  static constexpr DataFormat default_output_format = DataFormat::csv;
#endif
  /** @brief Default compression codec for Parquet output files.
   *
   *  `zstd` since 2026-05-19 — empirically the best ratio × decode-speed
   *  combo for the dense long-form value column produced by the long-only
   *  output writer.  On the 2-year case `zstd + long + BYTE_STREAM_SPLIT +
   *  round8` lands at ~298 MB vs ~1 GB for the legacy `snappy + wide`
   *  combination.  All modern parquet readers
   *  (Arrow ≥ 1.8, pandas, polars, duckdb, R `arrow`) read it natively.
   *
   *  Use `output_compression: snappy` when faster encode-side latency
   *  matters more than archival ratio, or `output_compression: lz4`
   *  when downstream consumers prefer the LZ4 frame format.
   *
   *  History: between 2026-05-18 and 2026-05-19 the default was
   *  briefly flipped to `lz4`, but `resolve_parquet_codec` was missing
   *  the `lz4` mapping — every column was silently written
   *  UNCOMPRESSED.  The codec table was fixed; default flipped from
   *  `snappy` to `zstd` once long-form + BYTE_STREAM_SPLIT made the
   *  ratio win unambiguous.
   *
   *  `lp_compression` (LP debug files) is independent of this default:
   *  unset writes the `.lp` / `.mps` files uncompressed; a codec is
   *  applied only when `lp_compression` (`--lp-compression`) names one.
   */
  static constexpr DefaultRef<CompressionCodec> default_output_compression {
      "planning",
      "output-compression",
  };
  /** @brief Default setting for using UIDs in filenames */
  static constexpr DefaultRef<Bool> default_use_uid_fname {
      "planning",
      "use-uid-fname",
  };
  /** @brief Default annual discount rate for multi-year planning */
  static constexpr DefaultRef<Real> default_annual_discount_rate {
      "planning",
      "annual-discount-rate",
  };
  /**
   * @brief Default penalty for unserved demand [$/MWh] (value of lost load)
   *
   * Applied when `model_options.demand_fail_cost` is unset.  A per-demand
   * `Demand.fcost` always overrides it.  An explicit `demand_fail_cost: 0`
   * keeps its literal meaning (unpenalized, freely sheddable load); a hard,
   * non-sheddable demand is requested per element with `Demand.forced`.
   */
  static constexpr DefaultRef<Real> default_demand_fail_cost {
      "model",
      "demand-fail-cost",
  };

  /** @brief Default ``model_options.storage_cap_margin`` [hm³]
   * (defaults-file line `[model] storage-cap-margin`): 0 = off. */
  static constexpr DefaultRef<Real> default_storage_cap_margin {
      "model",
      "storage-cap-margin",
  };

  // Built-in defaults that had no named constant earlier.
  static constexpr DefaultRef<Bool> default_auto_scale {
      "model",
      "auto-scale",
  };
  static constexpr DefaultRef<Bool> default_auto_scale_batteries {
      "model",
      "auto-scale-batteries",
  };
  static constexpr DefaultRef<Bool> default_auto_scale_storage {
      "model",
      "auto-scale-storage",
  };
  /// `[model] energy-scale-mode`: `energy` or `magnitude`.
  static constexpr DefaultRef<std::string> default_energy_scale_mode {
      "model",
      "energy-scale-mode",
  };
  /// `[model] elastic-cost-model`: `penalty` (default) or `energy`.
  static constexpr DefaultRef<std::string> default_elastic_cost_model {
      "model",
      "elastic-cost-model",
  };
  static constexpr DefaultRef<Name> default_reserve_coupling {
      "model",
      "reserve-coupling",
  };
  /// `[model] uc-nonchronological-data`: `warn` (default), `error` or
  /// `ignore` (#1159).
  static constexpr DefaultRef<Name> default_uc_nonchronological_data {
      "model",
      "uc-nonchronological-data",
  };
  static constexpr DefaultRef<Bool> default_ldf_radiality {
      "model",
      "ldf-radiality",
  };
  static constexpr DefaultRef<Real> default_ldf_vmin_margin {
      "model",
      "ldf-vmin-margin",
  };
  static constexpr DefaultRef<Real> default_ldf_vmax_margin {
      "model",
      "ldf-vmax-margin",
  };
  static constexpr DefaultRef<Bool> default_mva_polygon_inscribed {
      "model",
      "mva-polygon-inscribed",
  };
  static constexpr DefaultRef<Real> default_ldf_boundary_pf {
      "model",
      "ldf-boundary-pf",
  };
  static constexpr DefaultRef<Real> default_ldf_boundary_q_cost {
      "model",
      "ldf-boundary-q-cost",
  };
  static constexpr DefaultRef<Bool> default_ldf_boundary_export_guard {
      "model",
      "ldf-boundary-export-guard",
  };
  /// Default of ``model_options.process_max_modes``: ``[model]
  /// process-max-modes`` (8, the earlier fixed cap of hand-written
  /// CarrierProcess modes).
  static constexpr DefaultRef<Int> default_process_max_modes {
      "model",
      "process-max-modes",
  };
  static constexpr DefaultRef<Int> default_ldf_q_loss_segments {
      "model",
      "ldf-q-loss-segments",
  };
  static constexpr DefaultRef<Bool> default_ldf_q_loss_guard {
      "model",
      "ldf-q-loss-guard",
  };
  static constexpr DefaultRef<Bool> default_demand_fail_rhs_shift {
      "model",
      "demand-fail-rhs-shift",
  };
  static constexpr DefaultRef<Bool> default_lp_reduction {
      "model",
      "lp-reduction",
  };
  static constexpr DefaultRef<Bool> default_allow_oversupply {
      "model",
      "allow-oversupply",
  };
  static constexpr DefaultRef<Bool> default_ramp_wrap {
      "model",
      "ramp-wrap",
  };
  static constexpr DefaultRef<Bool> default_commitment_cross_stage {
      "model",
      "commitment-cross-stage",
  };
  static constexpr DefaultRef<Bool> default_use_prohibited_zones {
      "model",
      "use-prohibited-zones",
  };
  static constexpr DefaultRef<Bool> default_battery_power_envelope {
      "model",
      "battery-power-envelope",
  };
  static constexpr DefaultRef<Real> default_scale_theta {
      "model",
      "scale-theta",
  };
  static constexpr DefaultRef<Real> default_scale_loss_link {
      "model",
      "scale-loss-link",
  };
  static constexpr DefaultRef<Bool> default_use_line_dlr {
      "model",
      "use-line-dlr",
  };
  static constexpr DefaultRef<Int> default_loss_secant_segments {
      "model",
      "loss-secant-segments",
  };
  static constexpr DefaultRef<Bool> default_loss_use_sos2 {
      "model",
      "loss-use-sos2",
  };
  static constexpr DefaultRef<Bool> default_loss_segment_bound {
      "model",
      "loss-segment-bound",
  };
  static constexpr DefaultRef<Bool> default_candidate_line_kvl_disjunctive {
      "model",
      "candidate-line-kvl-disjunctive",
  };
  /** @brief Default finite bound of an unbounded expansion line. */
  static constexpr DefaultRef<ExpansionCapacityBoundMode>
      default_expansion_capacity_bound_mode {
          "model",
          "expansion-capacity-bound-mode",
      };
  /** @brief Default fixed / no-kV fallback expansion bound [MW]. */
  static constexpr DefaultRef<Real> default_default_expansion_capacity_bound {
      "model",
      "default-expansion-capacity-bound",
  };
  /** @brief Default of `model_options.regulation_ponds` (`off`). */
  static constexpr DefaultRef<Name> default_regulation_ponds {
      "model",
      "regulation-ponds",
  };
  /** @brief Default pond energy threshold [MWh] (0.5). */
  static constexpr DefaultRef<Real> default_regulation_pond_min_mwh {
      "model",
      "regulation-pond-min-mwh",
  };
  static constexpr DefaultRef<Name> default_ramp_formula {
      "model",
      "ramp-formula",
  };
  static constexpr DefaultRef<Name> default_uc_formulation {
      "model",
      "uc-formulation",
  };
  static constexpr DefaultRef<Name> default_storage_integration {
      "model",
      "storage-integration",
  };
  static constexpr DefaultRef<Name> default_reservoir_storage_integration {
      "model",
      "reservoir-storage-integration",
  };
  /** @brief Default `Reservoir.spill_mode` ("free"; "overflow" = the
   *  drain is an uncontrolled overflow spillway at `spill_crest`). */
  static constexpr DefaultRef<Name> default_reservoir_spill_mode {
      "model",
      "reservoir-spill-mode",
  };
  /** @brief Default `Reservoir.spill_profile` ("auto" = one spill flow
   *  per non-chronological stage, free by block otherwise). */
  static constexpr DefaultRef<Name> default_reservoir_spill_profile {
      "model",
      "reservoir-spill-profile",
  };
  /** @brief Default `model_options.reservoir_periodic_bounds`
   *  ("last" = the volume limits hold on the last cycle of a periodic
   *  stage and on the stage end). */
  static constexpr DefaultRef<Name> default_reservoir_periodic_bounds {
      "model",
      "reservoir-periodic-bounds",
  };
  static constexpr DefaultRef<Name> default_battery_storage_integration {
      "model",
      "battery-storage-integration",
  };
  static constexpr DefaultRef<Name> default_battery_commitment_model {
      "model",
      "battery-commitment-model",
  };
  static constexpr DefaultRef<Bool> default_battery_commitment_synthetic {
      "model",
      "battery-commitment-synthetic",
  };
  static constexpr DefaultRef<NetworkModel> default_network_model {
      "model",
      "network-model",
  };
  static constexpr DefaultRef<LdfLoopRows> default_ldf_loop_rows {
      "model",
      "ldf-loop-rows",
  };
  static constexpr DefaultRef<LdfQflowBound> default_ldf_qflow_bound {
      "model",
      "ldf-qflow-bound",
  };
  static constexpr DefaultRef<LdfMeshForm> default_ldf_mesh_form {
      "model",
      "ldf-mesh-form",
  };
  static constexpr DefaultRef<LdfBoundaryQ> default_ldf_boundary_q {
      "model",
      "ldf-boundary-q",
  };
  static constexpr DefaultRef<LdfBoundaryExportQ>
      default_ldf_boundary_export_q {
          "model",
          "ldf-boundary-export-q",
      };
  static constexpr DefaultRef<LdfPhaseModel> default_ldf_phase_model {
      "model",
      "ldf-phase-model",
  };
  static constexpr DefaultRef<LdfBigM> default_ldf_big_m {
      "model",
      "ldf-big-m",
  };
  /// Default `ldf_isolated_bus_mode`: `drop` (an island without a
  /// voltage source gets no LinDistFlow voltage rows).
  static constexpr DefaultRef<LdfIsolatedBusMode>
      default_ldf_isolated_bus_mode {
          "model",
          "ldf-isolated-bus-mode",
      };
  static constexpr DefaultRef<LdfRadialityForm> default_ldf_radiality_form {
      "model",
      "ldf-radiality-form",
  };
  static constexpr DefaultRef<ReliabilityMode> default_reliability_mode {
      "model",
      "reliability-mode",
  };
  static constexpr DefaultRef<ReliabilityUpstreamForm>
      default_reliability_upstream_form {
          "model",
          "reliability-upstream-form",
      };
  static constexpr DefaultRef<LdfDisjunction> default_ldf_disjunction {
      "model",
      "ldf-disjunction",
  };
  static constexpr DefaultRef<LdfTieFloor> default_ldf_tie_floor {
      "model",
      "ldf-tie-floor",
  };
  static constexpr DefaultRef<OutageReserveMode> default_outage_reserve_mode {
      "model",
      "outage-reserve-mode",
  };
  static constexpr DefaultRef<PricingMode> default_pricing_mode {
      "model",
      "pricing-mode",
  };
  static constexpr DefaultRef<RiskMeasure> default_risk_measure {
      "model",
      "risk-measure",
  };
  static constexpr DefaultRef<RiskRankBy> default_risk_rank_by {
      "model",
      "risk-rank-by",
  };
  static constexpr DefaultRef<RiskTail> default_risk_tail {
      "model",
      "risk-tail",
  };
  static constexpr DefaultRef<DataCenterPriority> default_datacenter_priority {
      "model",
      "datacenter-priority",
  };
  static constexpr DefaultRef<TransitionIntegrality>
      default_transition_integrality {
          "model",
          "transition-integrality",
      };
  static constexpr DefaultRef<StartupTierIntegrality>
      default_startup_tier_integrality {
          "model",
          "startup-tier-integrality",
      };
  static constexpr DefaultRef<LineOverloadSlackBound>
      default_overload_slack_bound {
          "model",
          "overload-slack-bound",
      };

  // ── Fallback helpers ─────────────────────────────────────────────────
  // Three-tier resolution: flat → model_options → compiled default.

  template<typename T>
  [[nodiscard]] static constexpr auto fallback_3(const std::optional<T>& flat,
                                                 const std::optional<T>& model,
                                                 const T& def) noexcept -> T
  {
    if (flat.has_value()) {
      return *flat;
    }
    return model.value_or(def);
  }

  /**
   * @brief Constructs a PlanningOptionsLP wrapper around a PlanningOptions
   * object
   * @param poptions The PlanningOptions object to wrap (defaults to empty)
   */
  explicit PlanningOptionsLP(PlanningOptions poptions = {})
      : m_options_(drop_user_advanced_basis(std::move(poptions)))
      , m_variable_scale_map_(populate_variable_scales(m_options_))
  {
  }

  /**
   * @brief Constructs the options of a case whose demands carry their own
   * curtailment prices.
   * @param poptions The PlanningOptions object to wrap
   * @param demand_fcost_max The largest finite positive per-demand
   *        curtailment price of the system [USD/MWh]
   *        (`System::max_demand_fail_price`; 0 = none).  Read by
   *        `system_voll()` only when the global `demand_fail_cost` is not
   *        positive.
   */
  PlanningOptionsLP(PlanningOptions poptions, double demand_fcost_max)
      : PlanningOptionsLP(std::move(poptions))
  {
    m_demand_fcost_max_ =
        (std::isfinite(demand_fcost_max) && demand_fcost_max > 0.0)
        ? demand_fcost_max
        : 0.0;
  }

  /**
   * @brief Gets the input directory path, using default if not set
   * @return The input directory path
   */
  [[nodiscard]] constexpr auto input_directory() const
  {
    return m_options_.input_directory.value_or(default_input_directory);
  }

  /**
   * @brief Gets the input file format, using default if not set
   * @return The input file format as a string name
   */
  [[nodiscard]] auto input_format() const -> std::string_view
  {
    return enum_name(m_options_.input_format.value_or(default_input_format));
  }

  /**
   * @brief Gets the input file format as a typed enum
   * @return The input DataFormat enum value
   */
  [[nodiscard]] constexpr auto input_format_enum() const -> DataFormat
  {
    return m_options_.input_format.value_or(default_input_format);
  }

  /// @brief Gets the demand failure cost [$/MWh] from model_options,
  /// falling back to `default_demand_fail_cost` (1000 $/MWh) when unset.
  [[nodiscard]] constexpr auto demand_fail_cost() const noexcept -> Real
  {
    return m_options_.model_options.demand_fail_cost.value_or(
        default_demand_fail_cost);
  }

  /// @brief The system VOLL [USD/MWh]: the reference price of one MWh
  /// of unserved energy, the base of every price derived from VOLL (the
  /// SDDP elastic slacks and the accepted elastic repair through
  /// `elastic_voll()`, `loss_overflow_cost()`, the AC reserve
  /// calibration, the `lman` emin price, the AC-OPF shed price).
  ///
  /// A positive global `demand_fail_cost()` (unset = 1000 USD/MWh) is the
  /// VOLL.  When it is not positive (`demand_fail_cost: 0`, e.g. cases
  /// where every demand carries its own `Demand.fcost`) the VOLL is the
  /// largest finite positive per-demand curtailment price: the
  /// `Demand.fcost` / `Demand.fail_segments` costs of the system (set at
  /// construction, see the two-argument constructor) and the global
  /// `model_options.demand_fail_segments` costs.  0 = the system has no
  /// VOLL at all (every curtailment price is 0 or the demand is hard);
  /// each consumer applies its own fallback then.  Per-demand schedules
  /// read from files do not enter (not loaded at this point).
  [[nodiscard]] constexpr double system_voll() const noexcept
  {
    if (const double dfc = demand_fail_cost(); dfc > 0.0) {
      return dfc;
    }
    double voll = m_demand_fcost_max_;
    for (const auto& seg : demand_fail_segments()) {
      if (seg.cost && std::isfinite(*seg.cost) && *seg.cost > voll) {
        voll = *seg.cost;
      }
    }
    return voll;
  }

  /// @brief Global default stepwise demand-failure curve (empty span
  /// when unset).  See ``ModelOptions::demand_fail_segments``.
  [[nodiscard]] constexpr std::span<const ScalarFailSegment>
  demand_fail_segments() const noexcept
  {
    const auto& segs = m_options_.model_options.demand_fail_segments;
    return segs ? std::span<const ScalarFailSegment> {*segs}
                : std::span<const ScalarFailSegment> {};
  }

  /// Default of ``model_options.seepage_mode``: ``[model] seepage-mode``.
  /// Default of ``model_options.power_scale_mode``: ``[model]
  /// power-scale-mode``.
  static constexpr DefaultRef<PowerScaleMode> default_power_scale_mode {
      "model",
      "power-scale-mode",
  };
  static constexpr DefaultRef<SeepageMode> default_seepage_mode {
      "model",
      "seepage-mode",
  };
  /// Default of ``model_options.production_factor_mode``: ``[model]
  /// production-factor-mode`` (``iterative``).
  static constexpr DefaultRef<ProductionFactorMode>
      default_production_factor_mode {
          "model",
          "production-factor-mode",
      };

  /// Default of ``model_options.units_mode``: ``[model] units-mode``.
  static constexpr DefaultRef<units::UnitMode> default_units_mode {
      "model",
      "units-mode",
  };

  /// @brief Strictness for unit strings read from files
  /// (``model_options.units_mode``): ``default_units_mode``
  /// (``strict``) unless the option says otherwise.  `validate_planning`
  /// rejects any other value, so the fallback never hides a typo.
  [[nodiscard]] units::UnitMode units_mode() const noexcept
  {
    const auto& m = m_options_.model_options.units_mode;
    return m.has_value()
        ? units::parse_unit_mode(*m).value_or(default_units_mode)
        : default_units_mode.value();
  }

  /// Default of ``model_options.lp_label_style`` (issue #508): ``[model]
  /// lp-label-style`` (``compact``: the UID labels, byte-identical to the
  /// pre-#508 LP files).
  static constexpr DefaultRef<LpLabelStyle> default_lp_label_style {
      "model",
      "lp-label-style",
  };

  /// @brief Render style of LP column / row labels
  /// (``model_options.lp_label_style``): ``compact`` (default) or
  /// ``extended`` (ASCII-fied element names).  `validate_planning`
  /// rejects any other value, so the fallback never hides a typo.
  [[nodiscard]] constexpr LpLabelStyle lp_label_style() const
  {
    const auto& m = m_options_.model_options.lp_label_style;
    if (!m) {
      return default_lp_label_style;
    }
    return enum_from_name<LpLabelStyle>(*m).value_or(default_lp_label_style);
  }

  /// @brief True when ``model_options.objective_mode = "emissions"`` —
  /// the LP should minimize Σ (emission_rate × generation) instead of
  /// dispatch cost.  See ``ModelOptions::objective_mode`` (issue #519).
  [[nodiscard]] constexpr bool is_emissions_objective() const
  {
    const auto& m = m_options_.model_options.objective_mode;
    if (!m.has_value()) {
      return false;
    }
    const auto& s = *m;
    return s == "emissions" || s == "emission";
  }

  /// @brief ``model_options.emission_slack_zone``: the
  /// reference zone of the emissions objective; unset = automatic
  /// (the only zone), ``"none"`` = the earlier absolute-price
  /// objective.  See ``ModelOptions::emission_slack_zone``.
  [[nodiscard]] constexpr const OptName& emission_slack_zone() const noexcept
  {
    return m_options_.model_options.emission_slack_zone;
  }

  /// @brief True for ``objective_mode = "emissions"`` with
  /// ``emission_slack_zone = "none"``: every zone charges its absolute
  /// ``price`` and the piecewise heat-rate fuel cost stays in the
  /// objective (the earlier emissions objective).
  [[nodiscard]] constexpr bool is_legacy_emissions_objective() const
  {
    const auto& z = emission_slack_zone();
    return is_emissions_objective() && z.has_value() && *z == "none";
  }

  /// @brief Gets the hydro spill cost from model_options.
  /// Renamed from `hydro_fail_cost` per §11.10; legacy spelling
  /// still accepted as a JSON alias via the naming-dialects
  /// registry.
  ///
  /// **UNIT**: returned in `[$/m³]` (per-volume), matching the
  /// documentation on `ModelOptions::hydro_spill_cost`.  Callers
  /// pricing a flow column `[m³/s]` via `CostHelper::block_ecost(...)`
  /// (which multiplies by block duration `[h]`) MUST lift the value
  /// by `× 3600` to convert to `[$/(m³/s)/h]` — see
  /// `flow_right_lp.cpp:396` for the reference pattern.  Direct
  /// volume-based costs (`$/m³ × m³`) need no conversion.
  [[nodiscard]] constexpr auto hydro_spill_cost() const
  {
    return m_options_.model_options.hydro_spill_cost;
  }

  /// @brief Gets the hydro use value (benefit per m³) from model_options.
  ///
  /// **UNIT**: returned in `[$/m³]` (per-volume, like
  /// `hydro_spill_cost`).  Same `× 3600` lift required when used as
  /// a fallback for a flow-column benefit `[$/(m³/s)/h]` — see
  /// `flow_right_lp.cpp:471` and the parallel comment on
  /// `hydro_spill_cost()` above.
  [[nodiscard]] constexpr auto hydro_use_value() const
  {
    return m_options_.model_options.hydro_use_value;
  }

  /// @brief Volume cap margin inside a stage [hm³]
  /// (``model_options.storage_cap_margin``; default 0 = off).
  [[nodiscard]] constexpr Real storage_cap_margin() const
  {
    return m_options_.model_options.storage_cap_margin.value_or(
        default_storage_cap_margin);
  }

  /// @brief Resolved global spill O&M cost [USD/hm³]
  /// (``model_options.spill_om_cost``, else `default_spill_om_cost`).
  /// Per-reservoir `Reservoir.spill_om_cost` overrides it; `0` disables.
  [[nodiscard]] constexpr auto spill_om_cost() const
  {
    return m_options_.model_options.spill_om_cost.value_or(
        default_spill_om_cost);
  }

  /// @brief Gets the reserve shortage cost from model_options.
  /// Renamed from `reserve_fail_cost` per §11.10; legacy spelling
  /// still accepted as a JSON alias via the naming-dialects registry.
  [[nodiscard]] constexpr auto reserve_shortage_cost() const
  {
    return m_options_.model_options.reserve_shortage_cost;
  }

  /// Fallback price [USD/MWh]: the price floor used when VOLL is absent
  /// or below 1 USD/MWh and the model mathematically needs a price (the
  /// SDDP elastic slacks, the `lman` emin price, the AC-OPF shed
  /// columns).  E.g. hard demand (`Demand.forced`) with
  /// `demand_fail_cost: 0`: the elastic slacks still need a price, so
  /// the 1 USD/MWh fallback applies.  Not a default of any option
  /// (`demand_fail_cost` keeps its own); a price floor, not a roundoff
  /// floor.
  static constexpr double voll_fallback_price = 1.0;

  /// VOLL [USD/MWh] of the elastic slack price and of the accepted
  /// elastic repair (`SDDPOptions::forward_accept_price`):
  /// `max(voll_fallback_price, system_voll())`.  `system_voll()` is the
  /// global `demand_fail_cost` when positive, else the largest per-demand
  /// curtailment price (`Demand.fcost`, e.g. 467.2 USD/MWh in a case with
  /// `demand_fail_cost: 0` and per-demand `fcost`).  Only when the system
  /// has no VOLL at all, or it is below 1 USD/MWh (e.g. hard demand with
  /// `demand_fail_cost: 0` and no `fcost`) the 1 USD/MWh fallback price
  /// applies, so the elastic cuts never lose their cost; validation
  /// reports it once (`check_elastic_voll`).  Every
  /// elastic slack, in every elastic filter (Phase-1 filters, state-violation
  /// slacks, the elastic value cut of `aperture_failure_value = elastic`, the
  /// `elastic_cost_model = energy` weights), is priced as energy valued
  /// at this VOLL: `elastic_voll × energy_equivalent_factor ×
  /// cost_factor` per physical unit (`StateVarLink::value_cost`).
  /// Demand curtailment is NOT affected: it reads `demand_fail_cost()`
  /// and `Demand.fcost`.
  [[nodiscard]] constexpr double elastic_voll() const noexcept
  {
    return std::max(voll_fallback_price, system_voll());
  }

  /// `model_options.elastic_cost_model` is `"energy"`; false = the
  /// flat `"penalty"` pricing (default).
  [[nodiscard]] bool elastic_cost_model_is_energy() const
  {
    return m_options_.model_options.elastic_cost_model.value_or(
               std::string {default_elastic_cost_model})
        != "penalty";
  }

  /// @brief Whether a given phase should use continuous LP relaxation.
  /// Parses the `continuous_phases` string from model_options using
  /// PhaseRangeSet.
  [[nodiscard]] bool is_phase_continuous(int phase_index) const
  {
    const auto& cp = m_options_.model_options.continuous_phases;
    if (!cp.has_value()) {
      return false;
    }
    return PhaseRangeSet(*cp).contains(phase_index);
  }

  /// @brief Gets the line losses mode, with backward-compat fallback.
  ///
  /// Priority: model_options.use_line_losses = false (an explicit
  ///           off wins: `none`) →
  ///           model_options.line_losses_mode (string) →
  ///           model_options.use_line_losses = true (deprecated) →
  ///           default_line_losses_mode (adaptive).
  [[nodiscard]] constexpr LineLossesMode line_losses_mode() const
  {
    return line_losses_mode_of(m_options_.model_options);
  }

  /// @brief `line_losses_mode()` of a bare `ModelOptions` (same
  /// priority), for passes that run before a PlanningOptionsLP exists.
  [[nodiscard]] static constexpr LineLossesMode line_losses_mode_of(
      const ModelOptions& mo)
  {
    if (mo.lossless.value_or(DefaultRef<Bool> {"model", "lossless"})) {
      return LineLossesMode::none;
    }
    if (!mo.use_line_losses.value_or(default_use_line_losses)) {
      return LineLossesMode::none;
    }
    if (mo.line_losses_mode.has_value()) {
      return enum_from_name<LineLossesMode>(*mo.line_losses_mode)
          .value_or(default_line_losses_mode);
    }
    if (mo.use_line_losses.has_value()) {
      return *mo.use_line_losses ? default_line_losses_mode
                                 : LineLossesMode::none;
    }
    return default_use_line_losses ? default_line_losses_mode.value()
                                   : LineLossesMode::none;
  }

  /// @brief Whether the global `use_line_losses` / `line_losses_mode`
  /// beat every per-line value (`model_options.line_losses_override`,
  /// default `false`: per-line values win).
  [[nodiscard]] constexpr bool line_losses_override() const
  {
    const auto& mo = m_options_.model_options;
    return mo.lossless.value_or(DefaultRef<Bool> {"model", "lossless"})
        || mo.line_losses_override.value_or(default_line_losses_override);
  }

  /// @brief Lossless verification mode (`model_options.lossless`):
  /// batteries, the other storages, pumps, fuel routes and gas
  /// compressors convert at 100 % and their flow pairs become one signed
  /// flow; the standing loss of batteries and of the other non-water
  /// storages (CarrierStorage family, LngTerminal boil-off) is off.  Water
  /// losses stay.  Unset: on when the line losses are forced off on every line
  /// (`--no-line-losses`).
  [[nodiscard]] constexpr bool lossless() const
  {
    return lossless_of(m_options_.model_options);
  }

  /// @brief `lossless()` of a bare `ModelOptions`.
  [[nodiscard]] static constexpr bool lossless_of(const ModelOptions& mo)
  {
    if (mo.lossless.has_value()) {
      return *mo.lossless;
    }
    const bool global_set =
        mo.use_line_losses.has_value() || mo.line_losses_mode.has_value();
    return global_set
        && mo.line_losses_override.value_or(default_line_losses_override)
        && line_losses_mode_of(mo) == LineLossesMode::none;
  }

  /// @brief Gets the line loss modeling flag from model_options.
  /// @deprecated Use line_losses_mode() instead.
  [[nodiscard]] constexpr auto use_line_losses() const
  {
    return line_losses_mode() != LineLossesMode::none;
  }

  /// @brief Gets the number of piecewise-linear loss segments.
  [[nodiscard]] constexpr auto loss_segments() const
  {
    return m_options_.model_options.loss_segments.value_or(
        default_loss_segments);
  }

  /// @brief Gets the Kirchhoff constraints flag.
  /// The DC Kirchhoff (B–θ / cycle-basis) rows.  Off under
  /// `network_model = "lindistflow"`, whose voltage-drop rows replace
  /// them.
  [[nodiscard]] constexpr auto use_kirchhoff() const
  {
    return m_options_.model_options.use_kirchhoff.value_or(
               default_use_kirchhoff)
        && (network_model() != NetworkModel::lindistflow || ldf_mixed());
  }

  /// @brief Network power-flow model (`model_options.network_model`).
  ///
  /// Unset or unknown → `dc` (today's LP).
  [[nodiscard]] constexpr NetworkModel network_model() const
  {
    if (const auto& m = m_options_.model_options.network_model) {
      return enum_from_name<NetworkModel>(*m).value_or(default_network_model);
    }
    return default_network_model;
  }

  static constexpr DefaultRef<int> default_mva_polygon_sides {
      "model",
      "mva-polygon-sides",
  };

  /// Sides of the line MVA polygon under LinDistFlow (0 = none).
  [[nodiscard]] constexpr int mva_polygon_sides() const
  {
    return std::max(
        0,
        static_cast<int>(m_options_.model_options.mva_polygon_sides.value_or(
            default_mva_polygon_sides)));
  }

  /// LinDistFlow radiality rows (spanning forest of in-service lines).
  [[nodiscard]] constexpr bool ldf_radiality() const
  {
    return m_options_.model_options.ldf_radiality.value_or(
        default_ldf_radiality);
  }

  /// Margin [p.u.] added to every bus `vmin_pu` under LinDistFlow.
  /// ``model_options.ldf_loop_rows`` (``LdfLoopRows``; default
  /// ``off``).  An unknown name falls back to ``off``.
  [[nodiscard]] constexpr LdfLoopRows ldf_loop_rows() const
  {
    if (const auto& m = m_options_.model_options.ldf_loop_rows) {
      return enum_from_name<LdfLoopRows>(*m).value_or(default_ldf_loop_rows);
    }
    return default_ldf_loop_rows;
  }

  /// ``model_options.ldf_qflow_bound`` (``LdfQflowBound``; default
  /// ``free``).  An unknown name falls back to ``free``.
  [[nodiscard]] constexpr LdfQflowBound ldf_qflow_bound() const
  {
    if (const auto& m = m_options_.model_options.ldf_qflow_bound) {
      return enum_from_name<LdfQflowBound>(*m).value_or(
          default_ldf_qflow_bound);
    }
    return default_ldf_qflow_bound;
  }

  /// ``model_options.ldf_mesh_form`` (``LdfMeshForm``; default
  /// ``angle``).  An unknown name falls back to ``angle``.
  [[nodiscard]] constexpr LdfMeshForm ldf_mesh_form() const
  {
    if (const auto& m = m_options_.model_options.ldf_mesh_form) {
      return enum_from_name<LdfMeshForm>(*m).value_or(default_ldf_mesh_form);
    }
    return default_ldf_mesh_form;
  }

  [[nodiscard]] constexpr double ldf_vmin_margin() const
  {
    return m_options_.model_options.ldf_vmin_margin.value_or(
        default_ldf_vmin_margin);
  }

  /// Margin [p.u.] subtracted from every bus `vmax_pu` under LinDistFlow.
  [[nodiscard]] constexpr double ldf_vmax_margin() const
  {
    return m_options_.model_options.ldf_vmax_margin.value_or(
        default_ldf_vmax_margin);
  }

  /// Radius factor of an `n`-sided MVA polygon: cos(π/n) when
  /// `mva_polygon_inscribed` (the polygon lies inside the circle), else
  /// 1 (circumscribed, the historical default).
  [[nodiscard]] double mva_polygon_radius_factor(int nsides) const
  {
    const bool inscribed =
        m_options_.model_options.mva_polygon_inscribed.value_or(
            default_mva_polygon_inscribed);
    return inscribed && nsides >= 3
        ? std::cos(std::numbers::pi / static_cast<double>(nsides))
        : 1.0;
  }

  /// Mixed per-zone model threshold [kV] (`model_options.ldf_voltage_max`).
  [[nodiscard]] constexpr OptReal ldf_voltage_max() const
  {
    return m_options_.model_options.ldf_voltage_max;
  }

  /// True under `network_model = "lindistflow"` with `ldf_voltage_max`
  /// set: DC above the threshold, LinDistFlow below.
  [[nodiscard]] constexpr bool ldf_mixed() const
  {
    return network_model() == NetworkModel::lindistflow
        && !m_options_.model_options.use_single_bus.value_or(
            default_use_single_bus)
        && ldf_voltage_max().has_value();
  }

  /// ``model_options.power_scale_mode`` (default ``off``).
  [[nodiscard]] constexpr PowerScaleMode power_scale_mode() const
  {
    if (const auto& m = m_options_.model_options.power_scale_mode) {
      return enum_from_name<PowerScaleMode>(*m).value_or(
          default_power_scale_mode);
    }
    return default_power_scale_mode;
  }

  /// Whether a bus is in the LinDistFlow zone (always under the plain
  /// LinDistFlow model; by `Bus.network_model`, else the voltage
  /// threshold, under the mixed model).
  [[nodiscard]] constexpr bool ldf_zone(const Bus& bus) const
  {
    if (!ldf_mixed()) {
      return network_model() == NetworkModel::lindistflow;
    }
    if (const auto& m = bus.network_model) {
      return enum_from_name<NetworkModel>(*m).value_or(
                 NetworkModel::lindistflow)
          == NetworkModel::lindistflow;
    }
    return bus.voltage.value_or(0.0) <= ldf_voltage_max().value_or(0.0);
  }

  /// ``model_options.ldf_boundary_q`` (default ``pf_band``).
  [[nodiscard]] constexpr LdfBoundaryQ ldf_boundary_q() const
  {
    if (const auto& m = m_options_.model_options.ldf_boundary_q) {
      return enum_from_name<LdfBoundaryQ>(*m).value_or(default_ldf_boundary_q);
    }
    return default_ldf_boundary_q;
  }

  /// ``model_options.ldf_phase_model`` (default ``balanced``).
  [[nodiscard]] constexpr LdfPhaseModel ldf_phase_model() const
  {
    if (const auto& m = m_options_.model_options.ldf_phase_model) {
      return enum_from_name<LdfPhaseModel>(*m).value_or(
          default_ldf_phase_model);
    }
    return default_ldf_phase_model;
  }

  /// True under `network_model = lindistflow` with
  /// `ldf_phase_model = coupled` (three-phase LinDistFlow).
  [[nodiscard]] constexpr bool use_ldf_coupled() const
  {
    return use_lindistflow() && ldf_phase_model() == LdfPhaseModel::coupled;
  }

  [[nodiscard]] constexpr double ldf_boundary_pf() const
  {
    return m_options_.model_options.ldf_boundary_pf.value_or(
        default_ldf_boundary_pf);
  }

  [[nodiscard]] constexpr double ldf_boundary_q_cost() const
  {
    return m_options_.model_options.ldf_boundary_q_cost.value_or(
        default_ldf_boundary_q_cost);
  }

  /// ``model_options.ldf_boundary_export_q`` (default ``free``).
  [[nodiscard]] constexpr LdfBoundaryExportQ ldf_boundary_export_q() const
  {
    if (const auto& m = m_options_.model_options.ldf_boundary_export_q) {
      return enum_from_name<LdfBoundaryExportQ>(*m).value_or(
          default_ldf_boundary_export_q);
    }
    return default_ldf_boundary_export_q;
  }

  /// ``model_options.ldf_boundary_pf_ind`` (unset: ``ldf_boundary_pf``).
  [[nodiscard]] constexpr double ldf_boundary_pf_ind() const
  {
    return m_options_.model_options.ldf_boundary_pf_ind.value_or(
        ldf_boundary_pf());
  }

  /// ``model_options.ldf_boundary_pf_cap`` (unset: ``ldf_boundary_pf``).
  [[nodiscard]] constexpr double ldf_boundary_pf_cap() const
  {
    return m_options_.model_options.ldf_boundary_pf_cap.value_or(
        ldf_boundary_pf());
  }

  /// ``model_options.ldf_boundary_export_guard`` (default true).
  [[nodiscard]] constexpr bool ldf_boundary_export_guard() const
  {
    return m_options_.model_options.ldf_boundary_export_guard.value_or(
        default_ldf_boundary_export_guard);
  }

  /// ``model_options.ldf_big_m`` (default ``bounds``).
  [[nodiscard]] constexpr LdfBigM ldf_big_m() const
  {
    if (const auto& m = m_options_.model_options.ldf_big_m) {
      return enum_from_name<LdfBigM>(*m).value_or(default_ldf_big_m);
    }
    return default_ldf_big_m;
  }

  /// ``model_options.ldf_isolated_bus_mode`` (default ``drop``).
  [[nodiscard]] constexpr LdfIsolatedBusMode ldf_isolated_bus_mode() const
  {
    if (const auto& m = m_options_.model_options.ldf_isolated_bus_mode) {
      return enum_from_name<LdfIsolatedBusMode>(*m).value_or(
          default_ldf_isolated_bus_mode);
    }
    return default_ldf_isolated_bus_mode;
  }

  /// ``model_options.process_max_modes`` (default 8), clamped to
  /// [1, CarrierProcess::max_modes].
  [[nodiscard]] constexpr int process_max_modes() const
  {
    constexpr int ceiling = 4096;  // CarrierProcess::max_modes
    return std::clamp(m_options_.model_options.process_max_modes.value_or(
                          default_process_max_modes),
                      1,
                      ceiling);
  }

  /// ``model_options.operating_map_mode``: the global formulation
  /// override of every OperatingMap (unset: each map's own).
  [[nodiscard]] constexpr const OptName& operating_map_mode() const noexcept
  {
    return m_options_.model_options.operating_map_mode;
  }

  /// ``model_options.ldf_q_loss_segments`` (default 0: off).
  [[nodiscard]] constexpr int ldf_q_loss_segments() const
  {
    return std::max(0,
                    m_options_.model_options.ldf_q_loss_segments.value_or(
                        default_ldf_q_loss_segments));
  }

  /// ``model_options.ldf_q_loss_guard`` (default false).
  [[nodiscard]] constexpr bool ldf_q_loss_guard() const
  {
    return m_options_.model_options.ldf_q_loss_guard.value_or(
        default_ldf_q_loss_guard);
  }

  /// ``model_options.ldf_radiality_form`` (default ``scf``; ``st_scf``
  /// when unset and ``reliability_mode`` is on, whose rows hang on the
  /// spanning-tree parent binaries).
  [[nodiscard]] constexpr LdfRadialityForm ldf_radiality_form() const
  {
    if (const auto& m = m_options_.model_options.ldf_radiality_form) {
      return enum_from_name<LdfRadialityForm>(*m).value_or(
          default_ldf_radiality_form);
    }
    if (reliability_mode() != ReliabilityMode::none) {
      return LdfRadialityForm::st_scf;
    }
    return default_ldf_radiality_form;
  }

  /// ``model_options.reliability_mode`` (default ``none``).
  [[nodiscard]] constexpr ReliabilityMode reliability_mode() const
  {
    if (const auto& m = m_options_.model_options.reliability_mode) {
      return enum_from_name<ReliabilityMode>(*m).value_or(
          default_reliability_mode);
    }
    return default_reliability_mode;
  }

  /// ``model_options.reliability_upstream_form`` (default
  /// ``feeder_label``).
  [[nodiscard]] constexpr ReliabilityUpstreamForm reliability_upstream_form()
      const
  {
    if (const auto& m = m_options_.model_options.reliability_upstream_form) {
      return enum_from_name<ReliabilityUpstreamForm>(*m).value_or(
          default_reliability_upstream_form);
    }
    return default_reliability_upstream_form;
  }

  /// ``model_options.ldf_tie_floor`` (default ``absolute``).
  [[nodiscard]] constexpr LdfTieFloor ldf_tie_floor() const
  {
    if (const auto& m = m_options_.model_options.ldf_tie_floor) {
      return enum_from_name<LdfTieFloor>(*m).value_or(default_ldf_tie_floor);
    }
    return default_ldf_tie_floor;
  }

  /// ``model_options.ldf_disjunction`` (default ``big_m``).
  [[nodiscard]] constexpr LdfDisjunction ldf_disjunction() const
  {
    if (const auto& m = m_options_.model_options.ldf_disjunction) {
      return enum_from_name<LdfDisjunction>(*m).value_or(
          default_ldf_disjunction);
    }
    return default_ldf_disjunction;
  }

  /// The raw model options (the `ldf_ac_*` / `ldf_slp_*` knobs of the
  /// in-process AC check, parsed by `LdfAcConfig`).
  /// Record what the next cascade level's `demand_loss_estimate` needs
  /// (`PlanningOptions::capture_demand_losses`; unset: this is the LP of
  /// cascade level 0, whose successor decides).
  [[nodiscard]] bool capture_demand_losses() const
  {
    return m_options_.capture_demand_losses.value_or(
        method_type_enum() == MethodType::cascade
        && successor_wants_demand_loss_estimate(
            m_options_.cascade_options.level_array, 0));
  }
  /// Analytic network losses added to the demands' loss factors of a
  /// cascade level (null: none).  See `DemandLossEstimate`.
  [[nodiscard]] const std::shared_ptr<const DemandLossEstimate>&
  demand_loss_estimate() const noexcept
  {
    return m_options_.demand_loss_estimate;
  }
  [[nodiscard]] constexpr const ModelOptions& model_options() const noexcept
  {
    return m_options_.model_options;
  }

  /// @brief Gets the Kirchhoff Voltage Law formulation.
  ///
  /// Priority: model_options.kirchhoff_mode (string) →
  ///           node_angle under the mixed LinDistFlow model →
  ///           default_kirchhoff_mode.
  /// An unrecognised string falls back to the default.
  [[nodiscard]] constexpr KirchhoffMode kirchhoff_mode() const
  {
    if (m_options_.model_options.kirchhoff_mode.has_value()) {
      return enum_from_name<KirchhoffMode>(
                 *m_options_.model_options.kirchhoff_mode)
          .value_or(default_kirchhoff_mode);
    }
    // Mixed per-zone LinDistFlow model: the angle-form loop rows that
    // cross the zones need the DC angle columns.
    if (ldf_mixed()) {
      return KirchhoffMode::node_angle;
    }
    return default_kirchhoff_mode;
  }

  /// @brief Gets the single-bus modeling flag.
  [[nodiscard]] constexpr auto use_single_bus() const
  {
    return m_options_.model_options.use_single_bus.value_or(
        default_use_single_bus);
  }
  /// True under `network_model = "lindistflow"` on a multi-bus network.
  [[nodiscard]] constexpr bool use_lindistflow() const
  {
    return network_model() == NetworkModel::lindistflow && !use_single_bus();
  }

  /// @brief Whether to enforce the per-stage `emin` floor as a HARD lower
  /// bound on the storage `sini` and last-block `efin` columns.
  ///
  /// When `true` (default), both columns get `lowb = stage_emin` — the
  /// strictest per-stage volume-constraint enforcement.  Set to `false` for
  /// the PLP-style relaxation (`lowb = 0`) when the LP needs to dip below
  /// the floor at iter-0 of an SDDP cascade without becoming infeasible.
  [[nodiscard]] constexpr auto strict_storage_emin() const
  {
    return m_options_.model_options.strict_storage_emin.value_or(
        default_strict_storage_emin);
  }

  /// Whether the hydro flow ramps are built
  /// (`model_options.use_flow_ramp`, default true).
  [[nodiscard]] constexpr auto use_flow_ramp() const
  {
    return m_options_.model_options.use_flow_ramp.value_or(
        default_use_flow_ramp);
  }

  /// Whether Waterway travel times are honoured
  /// (`model_options.use_water_travel_time`, default false).
  [[nodiscard]] constexpr auto use_water_travel_time() const
  {
    return m_options_.model_options.use_water_travel_time.value_or(
        default_use_water_travel_time);
  }

  /// Whether travel times wrap around the period of periodic stages
  /// (`model_options.periodic_water_travel`, default false).
  [[nodiscard]] constexpr auto periodic_water_travel() const
  {
    return m_options_.model_options.periodic_water_travel.value_or(
        default_periodic_water_travel);
  }

  /// Pond energy threshold [MWh] of `regulation_ponds = cyclic`.
  [[nodiscard]] Real regulation_pond_min_mwh() const
  {
    return m_options_.model_options.regulation_pond_min_mwh.value_or(
        default_regulation_pond_min_mwh);
  }

  /// emin ramp of a storage element (emin_ramp.hpp): the element's own
  /// `emin_ramp`, else `model_options.emin_ramp`, else the default
  /// (`none`).  An unknown name reads as `none` (validate_planning
  /// rejects it before the LP is built).
  [[nodiscard]] EminRamp emin_ramp(const OptName& element) const
  {
    const auto& global = m_options_.model_options.emin_ramp;
    const auto& name = element.has_value() ? element : global;
    if (name.has_value()) {
      return enum_from_name<EminRamp>(*name).value_or(EminRamp::none);
    }
    return default_emin_ramp.value();
  }

  /// Demand-failure substitution with RHS shift (Option C — renamed
  /// from `demand_option_c` per §11.10 of
  /// `docs/analysis/naming-conventions.md`).  Default false
  /// (Option A: obj_constant baseline).  See
  /// `ModelOptions::demand_fail_rhs_shift` for the full rationale.
  [[nodiscard]] constexpr bool demand_fail_rhs_shift() const
  {
    return m_options_.model_options.demand_fail_rhs_shift.value_or(
        default_demand_fail_rhs_shift);
  }

  /// @brief Whether the elements build the reduced LP: no provably-zero
  /// column or row, single-variable rows as column bounds.  Default
  /// `true`; `--no-lp-reduction` builds the full LP.
  /// See `ModelOptions::lp_reduction`.
  [[nodiscard]] constexpr bool lp_reduction() const
  {
    return m_options_.model_options.lp_reduction.value_or(default_lp_reduction);
  }

  /// @brief `lp_reduction` for a constant that an SDDP aperture or a
  /// sampled forward pass rewrites (inflows, profiles): only the
  /// monolithic method solves the LP with the data it was built with.
  ///
  /// The method must be STATED: code that builds a `PlanningLP` without
  /// `options.method` may solve it with `SDDPMethod`, and folded inflows
  /// would then keep the base hydrology in every aperture (invalid cuts).
  /// `gtopt` always states it (`build_solve_and_output`).
  [[nodiscard]] constexpr bool lp_reduction_of_scenario_data() const
  {
    return lp_reduction() && m_options_.method == MethodType::monolithic;
  }

  /// @brief Whether the per-bus power balance is relaxed from `=` to `≥`
  /// (`generation ≥ demand`, free disposal of surplus).  Default `false`
  /// (strict balance).  See `ModelOptions::allow_oversupply`.
  [[nodiscard]] constexpr bool allow_oversupply() const
  {
    return m_options_.model_options.allow_oversupply.value_or(
        default_allow_oversupply);
  }

  /// @brief Ramp discretisation: true for `ramp_formula = "central2"`
  /// (opt-in, second-order non-uniform derivative), false for the
  /// default `"backward"` interval slope (block and point stages alike).
  /// See `ModelOptions::ramp_formula`.
  [[nodiscard]] bool ramp_central2() const
  {
    return m_options_.model_options.ramp_formula.value_or(default_ramp_formula)
        == "central2";
  }

  /// @brief Global UC formulation is `"power_based"` (default
  /// `"energy_block"`).  See `ModelOptions::uc_formulation`.
  [[nodiscard]] bool uc_power_based() const
  {
    return m_options_.model_options.uc_formulation.value_or(
               default_uc_formulation)
        == "power_based";
  }

  /// @brief `central2` ramps wrap cyclically over the stage period.
  [[nodiscard]] constexpr bool ramp_wrap() const
  {
    return m_options_.model_options.ramp_wrap.value_or(default_ramp_wrap);
  }

  /// @brief Commitment state carried across consecutive stages of the
  /// same phase (default true).  See
  /// `ModelOptions::commitment_cross_stage`.
  [[nodiscard]] constexpr bool commitment_cross_stage() const
  {
    return m_options_.model_options.commitment_cross_stage.value_or(
        default_commitment_cross_stage);
  }

  /// @brief Prohibited operating zones of the commitments are emitted
  /// (default true).  See `ModelOptions::use_prohibited_zones`.
  [[nodiscard]] constexpr bool use_prohibited_zones() const
  {
    return m_options_.model_options.use_prohibited_zones.value_or(
        default_use_prohibited_zones);
  }

  /// @brief Global storage-balance integration rule
  /// (`storage_integration`) of a POINT-sampled stage (block stages
  /// always use the block recursion): `block` by default.
  [[nodiscard]] StorageIntegration storage_integration() const
  {
    return StorageIntegration::parse(
        m_options_.model_options.storage_integration.value_or(
            default_storage_integration));
  }

  /// @brief Point-stage integration rule of one storage element:
  /// element value → per-type option (`reservoir_storage_integration` /
  /// `battery_storage_integration`) → global `storage_integration` →
  /// built-in per-type default (`lg4_pos` for reservoirs, `block`).
  [[nodiscard]] StorageIntegration storage_integration(const OptName& element,
                                                       bool reservoir) const
  {
    const auto& mo = m_options_.model_options;
    if (element) {
      return StorageIntegration::parse(*element);
    }
    if (const auto& per_type = reservoir ? mo.reservoir_storage_integration
                                         : mo.battery_storage_integration)
    {
      return StorageIntegration::parse(*per_type);
    }
    if (mo.storage_integration) {
      return StorageIntegration::parse(*mo.storage_integration);
    }
    return StorageIntegration::parse(
        reservoir ? default_reservoir_storage_integration.value()
                  : default_battery_storage_integration.value());
  }

  /// @brief Spill mode of one reservoir: element value →
  /// `model_options.reservoir_spill_mode` → built-in default (`free`).
  /// An unknown name (rejected by validate_planning) falls back to `free`.
  [[nodiscard]] SpillMode reservoir_spill_mode(const OptName& element) const
  {
    if (element) {
      return enum_from_name<SpillMode>(*element).value_or(SpillMode::free);
    }
    if (const auto& mo = m_options_.model_options.reservoir_spill_mode) {
      return enum_from_name<SpillMode>(*mo).value_or(SpillMode::free);
    }
    return enum_from_name<SpillMode>(default_reservoir_spill_mode.value())
        .value_or(SpillMode::free);
  }

  /// @brief Spill profile of one reservoir: element value →
  /// `model_options.reservoir_spill_profile` → built-in default (`auto`).
  /// An unknown name (rejected by validate_planning) falls back to `auto`.
  [[nodiscard]] SpillProfile reservoir_spill_profile(
      std::optional<SpillProfile> element) const
  {
    if (element) {
      return *element;
    }
    if (const auto& mo = m_options_.model_options.reservoir_spill_profile) {
      return enum_from_name<SpillProfile>(*mo).value_or(
          SpillProfile::automatic);
    }
    return enum_from_name<SpillProfile>(default_reservoir_spill_profile.value())
        .value_or(SpillProfile::automatic);
  }

  /// @brief `model_options.reservoir_periodic_bounds` → built-in default
  /// (`last`).  An unknown name (rejected by validate_planning) falls
  /// back to `last`.
  [[nodiscard]] PeriodicBounds reservoir_periodic_bounds() const
  {
    const auto& mo = m_options_.model_options.reservoir_periodic_bounds;
    return enum_from_name<PeriodicBounds>(
               mo ? *mo : Name {default_reservoir_periodic_bounds.value()})
        .value_or(PeriodicBounds::last);
  }

  /// @brief Planning default of `Commitment.commitment_breaks` (the
  ///        daily commitment grid; unset: none)
  [[nodiscard]] const std::optional<std::vector<Real>>& commitment_breaks()
      const noexcept
  {
    return m_options_.model_options.commitment_breaks;
  }

  /// @brief Planning default of `Commitment.long_transition` (unset:
  /// undeclared long cyclic units are a validation error).
  [[nodiscard]] const OptName& long_transition() const noexcept
  {
    return m_options_.model_options.long_transition;
  }

  /// @brief `battery_commitment_model = "commitment"`: `Battery.commitment`
  /// expands to two mode Commitments (default `"converter"`: the legacy
  /// Converter `u_charge` binary).
  [[nodiscard]] bool battery_commitment_uniform() const noexcept
  {
    return m_options_.model_options.battery_commitment_model.value_or(
               default_battery_commitment_model)
        == "commitment";
  }

  /// @brief `model_options.battery_commitment_synthetic` as written
  /// (default false): the legacy always-on relaxed `uc_<bat>_gen`.
  [[nodiscard]] bool battery_commitment_synthetic_requested() const
  {
    return m_options_.model_options.battery_commitment_synthetic.value_or(
        default_battery_commitment_synthetic);
  }

  /// @brief Effective legacy always-on battery commitment: requested AND
  /// `method = monolithic`.  Under `sddp` / `cascade` it is never
  /// synthesised (PlanningLP warns once that the option is ignored).
  [[nodiscard]] bool battery_commitment_synthetic() const
  {
    return battery_commitment_synthetic_requested()
        && method_type_enum() == MethodType::monolithic;
  }

  /// @brief Gets the objective function scaling factor.
  ///
  /// ``model_options.scale_objective`` when set, else
  /// ``default_scale_objective`` (``1000``) for every planning method.
  [[nodiscard]] constexpr auto scale_objective() const
  {
    return m_options_.model_options.scale_objective.value_or(
        default_scale_objective);
  }

  /// @brief Gets the Kirchhoff threshold.
  [[nodiscard]] constexpr auto kirchhoff_threshold() const
  {
    return m_options_.model_options.kirchhoff_threshold.value_or(
        default_kirchhoff_threshold);
  }

  /// @brief Gets the per-unit reactance floor for zero-impedance ties.
  ///
  /// Returns the resolved threshold below which a line's `|X/V²|` loses
  /// its KVL flow term: a zero-impedance tie under `tiny_reactance_mode
  /// = tie`, a DC link (X rewritten to 0 by
  /// `PlanningLP::validate_line_reactance`) under `dc`.
  [[nodiscard]] constexpr auto dc_line_reactance_threshold() const
  {
    return m_options_.model_options.dc_line_reactance_threshold.value_or(
        default_dc_line_reactance_threshold);
  }

  /// @brief Gets the treatment of nonzero sub-threshold reactances.
  ///
  /// Priority: model_options.tiny_reactance_mode (string) →
  ///           default_tiny_reactance_mode (tie).
  /// An unrecognised string falls back to the default.
  /// @brief Relative tie floor (see `default_tiny_reactance_rel_threshold`).
  [[nodiscard]] constexpr auto tiny_reactance_rel_threshold() const
  {
    return m_options_.model_options.tiny_reactance_rel_threshold.value_or(
        default_tiny_reactance_rel_threshold);
  }

  /// @brief Whether zero-impedance ties keep their loss model.
  [[nodiscard]] constexpr auto tie_line_losses() const
  {
    return m_options_.model_options.tie_line_losses.value_or(
        default_tie_line_losses);
  }

  /// Declared line impedance convention (`model_options.
  /// line_impedance_units`), nullopt when unset (historical per-line
  /// rule) or not a valid name (validation rejects that).
  [[nodiscard]] constexpr std::optional<LineImpedanceUnits>
  line_impedance_units() const
  {
    const auto& v = m_options_.model_options.line_impedance_units;
    if (!v.has_value()) {
      return std::nullopt;
    }
    return enum_from_name<LineImpedanceUnits>(*v);
  }

  [[nodiscard]] constexpr TinyReactanceMode tiny_reactance_mode() const
  {
    if (m_options_.model_options.tiny_reactance_mode.has_value()) {
      return enum_from_name<TinyReactanceMode>(
                 *m_options_.model_options.tiny_reactance_mode)
          .value_or(default_tiny_reactance_mode);
    }
    return default_tiny_reactance_mode;
  }

  /// @brief `model_options.kvl_big_m_mode` (default `per_cycle`).
  [[nodiscard]] constexpr KvlBigMMode kvl_big_m_mode() const
  {
    if (m_options_.model_options.kvl_big_m_mode.has_value()) {
      return enum_from_name<KvlBigMMode>(
                 *m_options_.model_options.kvl_big_m_mode)
          .value_or(default_kvl_big_m_mode);
    }
    return default_kvl_big_m_mode;
  }

  /// @brief Classify a line's stage reactance for KVL assembly
  /// (`dc` / zero-impedance `tie` / regular `ac`).
  [[nodiscard]] constexpr LineKvlKind classify_line_reactance(
      std::optional<double> reactance, double voltage) const
  {
    return gtopt::classify_line_reactance(
        reactance, voltage, tie_floor(voltage), tiny_reactance_mode());
  }

  /// Zero-impedance floor on `|X/V²|` of a line at voltage @p voltage:
  /// the per-level floor (`tiny_reactance_rel_scope = voltage_level`,
  /// `ModelOptions::tie_floor_levels`), else the scalar
  /// `dc_line_reactance_threshold`.
  [[nodiscard]] constexpr double tie_floor(double voltage) const
  {
    return tie_floor_at(m_options_.model_options.tie_floor_levels,
                        voltage,
                        dc_line_reactance_threshold());
  }

  /// A LinDistFlow branch: a line under `network_model = "lindistflow"`
  /// (multi-bus) that is not between two DC-zone buses of the mixed
  /// per-zone model.  Such a line gets the LinDistFlow rows
  /// (`LineLP::add_lindistflow`) and never a θ / KVL row.
  [[nodiscard]] constexpr bool ldf_branch(const Bus& bus_a,
                                          const Bus& bus_b) const
  {
    return use_lindistflow()
        && (!ldf_mixed() || ldf_zone(bus_a) || ldf_zone(bus_b));
  }

  /// Voltage [kV] the LinDistFlow tie floors classify a line with: the
  /// line voltage, else @p bus_voltage (the receiving bus).  Under
  /// `line_impedance_units = "pu"` a line without voltage has R / X in
  /// p.u., so it is 1, as in the Kirchhoff classification.
  [[nodiscard]] constexpr double ldf_class_voltage(
      std::optional<double> line_voltage, double bus_voltage) const
  {
    const bool per_unit = line_impedance_units() == LineImpedanceUnits::pu;
    return line_voltage.value_or(per_unit ? 1.0 : bus_voltage);
  }

  /// LinDistFlow zero-impedance tie: under `tiny_reactance_mode = tie`
  /// a LinDistFlow line whose `|R|/V²` AND `|X|/V²` are both zero or
  /// below `dc_line_reactance_threshold`.  V [kV] is the voltage the
  /// LinDistFlow rows stamp `2R/V²`, `2X/V²` with: the line voltage,
  /// else @p bus_voltage (the receiving bus); 1 on a per-unit line
  /// (`ldf_class_voltage`).  `|Z/V²|` is the measure
  /// of the Kirchhoff tie (`classify_line_reactance`: p.u. on a 1 MVA
  /// base, the coefficient the rows stamp), so the one threshold means
  /// the same in both models.  The Kirchhoff per-level floors are
  /// medians of the θ lines and do not apply; `ldf_tie_floor = level`
  /// uses the LinDistFlow lines' own per-level floors
  /// (`ldf_tie_floor_levels`) instead.  The resistance is held to the same
  /// floor
  /// (`dc_line_resistance_threshold` is a loss-model cutoff, not a tie
  /// criterion).  Always false under `dc` (legacy).
  [[nodiscard]] constexpr bool ldf_tie(std::optional<double> resistance,
                                       std::optional<double> reactance,
                                       std::optional<double> line_voltage,
                                       double bus_voltage) const
  {
    if (tiny_reactance_mode() != TinyReactanceMode::tie) {
      return false;
    }
    const double vkv = ldf_class_voltage(line_voltage, bus_voltage);
    const double v2 = vkv > 0.0 ? vkv * vkv : 1.0;
    // `ldf_tie_floor = level`: the floor of the line's voltage level
    // (`ldf_tie_floor_levels`, empty → the absolute floor).
    const double floor = ldf_tie_floor() == LdfTieFloor::level
        ? tie_floor_at(m_options_.model_options.ldf_tie_floor_levels,
                       vkv > 0.0 ? vkv : 1.0,
                       dc_line_reactance_threshold())
        : dc_line_reactance_threshold();
    const auto tiny = [&](std::optional<double> z)
    {
      const double a = std::abs(z.value_or(0.0));
      return a == 0.0 || (floor > 0.0 && a / v2 < floor);
    };
    return tiny(resistance) && tiny(reactance);
  }

  /// @brief `model_options.tie_cycle_mode` (default `split`).
  [[nodiscard]] constexpr TieCycleMode tie_cycle_mode() const
  {
    if (const auto& m = m_options_.model_options.tie_cycle_mode) {
      return enum_from_name<TieCycleMode>(*m).value_or(default_tie_cycle_mode);
    }
    return default_tie_cycle_mode;
  }

  /// @brief `model_options.tiny_reactance_rel_scope` (default
  /// `voltage_level`).
  [[nodiscard]] constexpr TinyReactanceRelScope tiny_reactance_rel_scope() const
  {
    if (const auto& m = m_options_.model_options.tiny_reactance_rel_scope) {
      return enum_from_name<TinyReactanceRelScope>(*m).value_or(
          default_tiny_reactance_rel_scope);
    }
    return default_tiny_reactance_rel_scope;
  }

  /// Resolved default self-discharge [p.u./year] for batteries whose
  /// own `annual_standing_loss` is unset.  See
  /// `default_battery_annual_standing_loss`.
  [[nodiscard]] constexpr auto battery_annual_standing_loss() const
  {
    return m_options_.model_options.battery_annual_standing_loss.value_or(
        default_battery_annual_standing_loss);
  }

  /// Resolved planning-wide battery throughput cost ε_b [$/MWh] for
  /// batteries whose own `cost_eps` is unset.  See
  /// `default_battery_cost_eps`.
  [[nodiscard]] constexpr auto battery_cost_eps() const
  {
    return m_options_.model_options.battery_cost_eps.value_or(
        default_battery_cost_eps);
  }

  /// Whether battery converters emit the power-envelope valid inequality
  /// `p_c/Pc_max + p_d/Pd_max ≤ 1` per block.  Default `true`.  See
  /// `ModelOptions::battery_power_envelope`.
  [[nodiscard]] constexpr bool battery_power_envelope() const
  {
    return m_options_.model_options.battery_power_envelope.value_or(
        default_battery_power_envelope);
  }

  /// Whether batteries emit the single-period convex-hull facets
  /// (`Battery/envelope_up|dn`).  Default `false`.  See
  /// `ModelOptions::battery_energy_envelope`.
  [[nodiscard]] constexpr bool battery_energy_envelope() const
  {
    return m_options_.model_options.battery_energy_envelope.value_or(
        DefaultRef<Bool> {"model", "battery-energy-envelope"});
  }

  /// Default tolerance [MW] of the battery simultaneity check.
  static constexpr DefaultRef<double> default_battery_simultaneity_tol {
      "model",
      "battery-simultaneity-tol",
  };

  /// Whether the post-solve battery simultaneity check runs.  Default
  /// `true`.  See `ModelOptions::battery_simultaneity_check`.
  [[nodiscard]] constexpr bool battery_simultaneity_check() const
  {
    return m_options_.model_options.battery_simultaneity_check.value_or(
        DefaultRef<Bool> {"model", "battery-simultaneity-check"});
  }

  /// Whether battery converters without their own `mode_binary` get the
  /// single charge/discharge mode binary.  Default `false`.  See
  /// `ModelOptions::battery_mode_binary`.
  [[nodiscard]] constexpr bool battery_mode_binary() const
  {
    return m_options_.model_options.battery_mode_binary.value_or(
        DefaultRef<Bool> {"model", "battery-mode-binary"});
  }

  /// Tolerance [MW] of the simultaneity check (default 1e-4).
  [[nodiscard]] constexpr double battery_simultaneity_tol() const
  {
    return m_options_.model_options.battery_simultaneity_tol.value_or(
        default_battery_simultaneity_tol);
  }

  /// Default relative tolerance of the battery spill check.
  static constexpr DefaultRef<double> default_battery_spill_tol {
      "model",
      "battery-spill-tol",
  };

  /// Effective flow formulation of a battery with element value
  /// @p element (`Battery.flow_mode`): element → `battery_flow_mode` →
  /// `split`.  See battery_flow_mode.hpp.
  [[nodiscard]] constexpr BatteryFlowMode battery_flow_mode(
      const OptName& element) const noexcept
  {
    const auto& global = m_options_.model_options.battery_flow_mode;
    return resolve_battery_flow_mode(
        element ? std::optional<std::string_view> {*element} : std::nullopt,
        global ? std::optional<std::string_view> {*global} : std::nullopt);
  }

  /// Effective `emin` formulation of a demand with element value
  /// @p element (`Demand.emin_mode`) and @p has_period (`emin_period`
  /// set): element → `served` (period set) → `demand_emin_mode` →
  /// `served`.  See demand_emin_mode.hpp.
  [[nodiscard]] constexpr DemandEminMode demand_emin_mode(
      const OptName& element, bool has_period) const noexcept
  {
    const auto& global = m_options_.model_options.demand_emin_mode;
    return resolve_demand_emin_mode(
        element ? std::optional<std::string_view> {*element} : std::nullopt,
        has_period,
        global ? std::optional<std::string_view> {*global} : std::nullopt);
  }

  /// Post-solve spill check of single-flow batteries (`warn` default;
  /// an unknown name resolves to `warn`, validate_planning rejects it).
  [[nodiscard]] constexpr BatterySpillCheck battery_spill_check() const noexcept
  {
    const auto& m = m_options_.model_options.battery_spill_check;
    const std::string name = m
        ? *m
        : DefaultRef<std::string> {"model", "battery-spill-check"}.value();
    return parse_battery_spill_check(name).value_or(BatterySpillCheck::warn);
  }

  /// Relative tolerance of the spill check (default 1e-6).
  [[nodiscard]] constexpr double battery_spill_tol() const noexcept
  {
    return m_options_.model_options.battery_spill_tol.value_or(
        default_battery_spill_tol);
  }

  /// Reserve reaction to `Generator.outage_fraction`
  /// (`model_options.outage_reserve_mode`); unset / unknown = `none`.
  [[nodiscard]] constexpr OutageReserveMode outage_reserve_mode() const
  {
    const auto& m = m_options_.model_options.outage_reserve_mode;
    if (!m) {
      return default_outage_reserve_mode;
    }
    return enum_from_name<OutageReserveMode>(*m).value_or(
        default_outage_reserve_mode);
  }

  /// Post-MIP pricing method: `model_options.pricing_mode` when set, else
  /// the mode of `model_options.price_convention`, else the configured
  /// default (`fixed`).  An unrecognised name falls through to the next
  /// source (validation rejects unknown names up front).
  [[nodiscard]] constexpr PricingMode pricing_mode() const
  {
    const auto& mo = m_options_.model_options;
    if (mo.pricing_mode.has_value()) {
      if (const auto m = enum_from_name<PricingMode>(*mo.pricing_mode)) {
        return *m;
      }
    }
    return convention_pricing_mode(price_convention(), default_pricing_mode);
  }

  /// Market price convention (`model_options.price_convention`); unset or
  /// unknown = `PriceConvention::standard`.
  [[nodiscard]] constexpr PriceConvention price_convention() const
  {
    const auto& c = m_options_.model_options.price_convention;
    if (!c.has_value()) {
      return PriceConvention::standard;
    }
    return enum_from_name<PriceConvention>(*c).value_or(
        PriceConvention::standard);
  }

  /// Risk measure of the scenario costs (`model_options.risk_measure`).
  /// Unset or unknown → `RiskMeasure::expected` (validation rejects
  /// unknown names up front).
  [[nodiscard]] constexpr RiskMeasure risk_measure() const
  {
    const auto& m = m_options_.model_options.risk_measure;
    if (!m.has_value()) {
      return default_risk_measure;
    }
    return enum_from_name<RiskMeasure>(*m).value_or(default_risk_measure);
  }

  /// CVaR tail level α (`model_options.cvar_alpha`, default 0.95).
  [[nodiscard]] constexpr double cvar_alpha() const
  {
    return m_options_.model_options.cvar_alpha.value_or(default_cvar_alpha);
  }

  /// Tail ranking of the risk measure (`model_options.risk_rank_by`,
  /// default `cost`).
  [[nodiscard]] constexpr RiskRankBy risk_rank_by() const
  {
    const auto& m = m_options_.model_options.risk_rank_by;
    return m ? enum_from_name<RiskRankBy>(*m).value_or(default_risk_rank_by)
             : default_risk_rank_by;
  }

  /// Tail side of the risk measure (`model_options.risk_tail`, default
  /// `upper`).
  [[nodiscard]] constexpr RiskTail risk_tail() const
  {
    const auto& m = m_options_.model_options.risk_tail;
    return m ? enum_from_name<RiskTail>(*m).value_or(default_risk_tail)
             : default_risk_tail;
  }

  /// Priority of data-center load against public demand
  /// (`model_options.datacenter_priority`, default `below_public`;
  /// validation rejects unknown names up front).
  [[nodiscard]] constexpr DataCenterPriority datacenter_priority() const
  {
    const auto& m = m_options_.model_options.datacenter_priority;
    return m ? enum_from_name<DataCenterPriority>(*m).value_or(
                   default_datacenter_priority)
             : default_datacenter_priority;
  }

  /// CVaR weight λ (`model_options.cvar_weight`, default 0.5).
  [[nodiscard]] constexpr double cvar_weight() const
  {
    return m_options_.model_options.cvar_weight.value_or(default_cvar_weight);
  }

  /// Auto-rule threshold [h] for fast-start commitments
  /// (`model_options.fast_start_max_hours`, default 1 h).
  [[nodiscard]] constexpr double fast_start_max_hours() const
  {
    return m_options_.model_options.fast_start_max_hours.value_or(
        default_fast_start_max_hours);
  }

  /// Default integrality of the commitment startup / shutdown columns
  /// (`model_options.transition_integrality`).  Unset or unknown →
  /// `TransitionIntegrality::automatic` (validation rejects unknown
  /// names up front).
  [[nodiscard]] constexpr TransitionIntegrality transition_integrality() const
  {
    const auto& m = m_options_.model_options.transition_integrality;
    if (!m.has_value()) {
      return default_transition_integrality;
    }
    return enum_from_name<TransitionIntegrality>(*m).value_or(
        default_transition_integrality);
  }

  /// Default integrality of the startup-tier selectors
  /// (`model_options.startup_tier_integrality`).  Unset or unknown →
  /// `StartupTierIntegrality::continuous`.
  [[nodiscard]] constexpr StartupTierIntegrality startup_tier_integrality()
      const
  {
    const auto& m = m_options_.model_options.startup_tier_integrality;
    if (!m.has_value()) {
      return default_startup_tier_integrality;
    }
    return enum_from_name<StartupTierIntegrality>(*m).value_or(
        default_startup_tier_integrality);
  }

  /// Returns the resolved threshold used by
  /// `PlanningLP::validate_line_resistance` when deciding whether a
  /// line's `|R/V²|` is small enough to warrant rewriting `R` to `0`
  /// (and thus dropping the line's quadratic loss model).
  [[nodiscard]] constexpr auto dc_line_resistance_threshold() const
  {
    return m_options_.model_options.dc_line_resistance_threshold.value_or(
        default_dc_line_resistance_threshold);
  }

  /// @brief Gets the voltage-angle enlargement factor.
  ///
  /// θ_LP = scale_theta · θ (rad): `1` = radians, `1000` = milliradians.
  /// Auto (when unset and `auto_scale`) = 1 / (3 · median(X/V²)).  The
  /// `Bus.theta` VariableScale entry is its reciprocal.
  [[nodiscard]] constexpr auto scale_theta() const
  {
    return m_options_.model_options.scale_theta.value_or(default_scale_theta);
  }

  /// @brief Post-equilibration factor `c` for a node-angle KVL row of a line
  /// with `x_tau = X/V^2` (see `LpMatrixOptions::kvl_row_scale`).  1 when the
  /// option is off or no reference is available.
  /// `lp_matrix_options.kvl_theta_row_scale`: the node_angle KVL rows
  /// carry the row scale `1/scale_theta`.  Unset: on only under
  /// `line_impedance_units = "pu"`, whose per-unit rows have x_τ =
  /// X/S_base; else off, the historical natural row,
  /// so undeclared cases keep their LP (and their degenerate vertex).
  [[nodiscard]] constexpr bool kvl_theta_row_scale() const
  {
    return m_options_.lp_matrix_options.kvl_theta_row_scale.value_or(
        line_impedance_units() == LineImpedanceUnits::pu);
  }

  [[nodiscard]] double kvl_row_factor(double x_tau) const
  {
    const auto& lm = m_options_.lp_matrix_options;
    if (!(lm.kvl_row_scale.value_or(
              DefaultRef<Bool> {"lp-matrix", "kvl-row-scale"})
          || lm.kvl_x_ref.has_value())
        || !lm.kvl_x_ref || !(x_tau > 0.0))
    {
      return 1.0;
    }
    const double k = LpMatrixOptions::effective_row_clamp(
        lm.kvl_row_clamp, LpMatrixOptions::default_kvl_row_clamp);
    const double ratio = *lm.kvl_x_ref / x_tau;
    if (!std::isfinite(ratio) || !(ratio > 0.0)) {
      return 1.0;
    }
    return std::clamp(ratio, 1.0 / k, k);
  }

  /// @brief Gets the row-scale factor for the line-loss linking row.
  ///
  /// Returns the resolved factor used by `line_losses` to multiply both
  /// `lossrow[loss_col]` and `lossrow[seg_col]` so the smallest segment
  /// coefficient `seg_width · R · 1 / V²` is lifted into a numerically
  /// tractable range.  When `auto_scale=true` (default) and the option is
  /// unset, `PlanningLP::auto_scale_loss_link` computes a power-of-10
  /// multiplier from `median(R/V²)`; otherwise the fallback is `1.0`
  /// (no scaling).
  [[nodiscard]] constexpr auto scale_loss_link() const
  {
    return m_options_.model_options.scale_loss_link.value_or(
        default_scale_loss_link);
  }

  /// @brief Gets the per-MWh cost on the per-direction loss columns.
  ///
  /// Returns the resolved global ``loss_thermal_cost`` ($/MWh) applied to
  /// every PWL/bidirectional line's ``loss_p``/``loss_n`` column to
  /// strictly break the LP-relax bidirectional-flow degeneracy.  When
  /// unset, returns ``default_loss_thermal_cost`` (0.1 $/MWh); an explicit
  /// ``0`` disables it.  Per-line ``Line.loss_thermal_cost`` overrides this
  /// value when present.
  [[nodiscard]] constexpr auto loss_thermal_cost() const
  {
    return m_options_.model_options.loss_thermal_cost.value_or(
        default_loss_thermal_cost);
  }

  /// @brief Gets the opt-in ``tangent_signed_flow`` abs-flow proxy cost.
  ///
  /// Returns ``model_options.loss_flow_abs_cost`` ($/MWh) as set; there
  /// is NO default: unset (the default) means no |f| proxy ``v`` on any
  /// line, a set value (0 allowed) builds ``v`` with that cost on
  /// ``Σ v``.  Per-line ``Line.loss_flow_abs_cost`` overrides.
  [[nodiscard]] constexpr OptReal loss_flow_abs_cost() const
  {
    return m_options_.model_options.loss_flow_abs_cost;
  }

  /// SOS2 fallback for backends without native SOS2.
  ///
  /// Priority: ``model_options.sos2_fallback`` (string) →
  /// ``default_sos2_fallback`` (``error``).  An unknown name falls back
  /// to the default ``error`` (so a typo still fails loudly on a backend
  /// without SOS2).  See ``Sos2Fallback`` (line_enums.hpp).
  [[nodiscard]] constexpr Sos2Fallback sos2_fallback() const
  {
    if (const auto& m = m_options_.model_options.sos2_fallback) {
      return enum_from_name<Sos2Fallback>(*m).value_or(default_sos2_fallback);
    }
    return default_sos2_fallback;
  }

  /// Global default loss allocation (``model_options.loss_allocation_mode``),
  /// or ``nullopt`` when unset (or not a known name).  ``nullopt`` lets
  /// each line follow its losses mode: ``split`` for
  /// ``tangent_signed_flow``, ``receiver`` otherwise (see ``LineLP``).
  /// Per-line ``Line.loss_allocation_mode`` overrides this value.
  [[nodiscard]] constexpr std::optional<LossAllocationMode>
  loss_allocation_mode() const
  {
    if (const auto& m = m_options_.model_options.loss_allocation_mode) {
      return enum_from_name<LossAllocationMode>(*m);
    }
    return std::nullopt;
  }

  /// @brief Gets the global line thermal-limit mode.
  ///
  /// Priority: ``model_options.line_thermal_limit_mode`` (string) →
  /// ``default_line_thermal_limit_mode`` (``flow``).  An unknown name
  /// also resolves to the default.  Per-line
  /// ``Line.line_thermal_limit_mode`` overrides this value.
  [[nodiscard]] constexpr LineThermalLimitMode line_thermal_limit_mode() const
  {
    if (const auto& m = m_options_.model_options.line_thermal_limit_mode) {
      return enum_from_name<LineThermalLimitMode>(*m).value_or(
          default_line_thermal_limit_mode);
    }
    return default_line_thermal_limit_mode;
  }

  /// @brief Loss model of an unlimited line (``UnlimitedLineLosses``).
  ///
  /// Priority: ``model_options.unlimited_line_losses`` (string) →
  /// ``default_unlimited_line_losses`` (``none``: lossless).  An unknown
  /// name also resolves to the default.
  [[nodiscard]] constexpr UnlimitedLineLosses unlimited_line_losses() const
  {
    if (const auto& m = m_options_.model_options.unlimited_line_losses) {
      return enum_from_name<UnlimitedLineLosses>(*m).value_or(
          default_unlimited_line_losses);
    }
    return default_unlimited_line_losses;
  }

  /// @brief Gets the global ``tangent_signed_flow`` loss-row PWL shape.
  ///
  /// Priority: ``model_options.line_losses_pwl`` (string) →
  /// ``default_line_losses_pwl`` (``tangent``).  An unknown name
  /// also resolves to the default.  Per-line
  /// ``Line.line_losses_pwl`` overrides this value.
  [[nodiscard]] constexpr LineLossPwl line_losses_pwl() const
  {
    if (const auto& m = m_options_.model_options.line_losses_pwl) {
      return enum_from_name<LineLossPwl>(*m).value_or(default_line_losses_pwl);
    }
    return default_line_losses_pwl;
  }

  /// @brief Gets the global ``tangent_signed_flow`` tangent points.
  ///
  /// Priority: ``model_options.line_losses_tangent_points`` (string) →
  /// ``default_line_losses_tangent_points`` (``midpoint``).  An unknown
  /// name also resolves to the default.  Per-line
  /// ``Line.line_losses_tangent_points`` overrides this value.
  [[nodiscard]] constexpr LineLossTangentPoints line_losses_tangent_points()
      const
  {
    if (const auto& m = m_options_.model_options.line_losses_tangent_points) {
      return enum_from_name<LineLossTangentPoints>(*m).value_or(
          default_line_losses_tangent_points);
    }
    return default_line_losses_tangent_points;
  }

  /// @brief Gets the global breakpoints of the ``tangent_signed_flow``
  /// secant-family pieces.
  ///
  /// Priority: ``model_options.line_losses_secant_nodes`` (string) →
  /// ``default_line_losses_secant_nodes`` (``uniform``).  An unknown
  /// name also resolves to the default.  Per-line
  /// ``Line.line_losses_secant_nodes`` overrides this value.
  [[nodiscard]] constexpr LineLossSecantNodes line_losses_secant_nodes() const
  {
    if (const auto& m = m_options_.model_options.line_losses_secant_nodes) {
      return enum_from_name<LineLossSecantNodes>(*m).value_or(
          default_line_losses_secant_nodes);
    }
    return default_line_losses_secant_nodes;
  }

  /// @brief Radial-line detection mode (``LineDirectionMode``).
  ///
  /// Priority: ``model_options.line_direction_mode`` (string) →
  /// ``default_line_direction_mode`` (``off``).  An unknown name falls
  /// back to the default.  Per-line ``Line.flow_direction`` overrides it.
  [[nodiscard]] constexpr LineDirectionMode line_direction_mode() const
  {
    if (const auto& m = m_options_.model_options.line_direction_mode) {
      return enum_from_name<LineDirectionMode>(*m).value_or(
          default_line_direction_mode);
    }
    return default_line_direction_mode;
  }

  /// @brief Piecewise seepage formulation (``SeepageMode``).
  ///
  /// Priority: ``model_options.seepage_mode`` (string) →
  /// ``default_seepage_mode`` (``max_of_lines``).  An unknown name falls
  /// back to the default.
  [[nodiscard]] constexpr SeepageMode seepage_mode() const
  {
    if (const auto& m = m_options_.model_options.seepage_mode) {
      return enum_from_name<SeepageMode>(*m).value_or(default_seepage_mode);
    }
    return default_seepage_mode;
  }
  /// @brief How a ``ReservoirProductionFactor`` curve enters the turbine
  /// conversion row (``ProductionFactorMode``).
  ///
  /// Priority: ``model_options.production_factor_mode`` (string) →
  /// ``default_production_factor_mode`` (``iterative``).  An unknown name
  /// falls back to the default (``validate_planning`` reports it).
  [[nodiscard]] constexpr ProductionFactorMode production_factor_mode() const
  {
    if (const auto& m = m_options_.model_options.production_factor_mode) {
      return enum_from_name<ProductionFactorMode>(*m).value_or(
          default_production_factor_mode);
    }
    return default_production_factor_mode;
  }

  /// ``model_options.use_line_dlr`` (default ``true``): when ``false``
  /// every ``Line.dlr`` block is ignored and the static ``tmax`` applies.
  [[nodiscard]] constexpr bool use_line_dlr() const noexcept
  {
    return m_options_.model_options.use_line_dlr.value_or(default_use_line_dlr);
  }
  /// ``model_options.candidate_line_kvl_disjunctive`` (default
  /// ``false``: the plain equality, under which an unbuilt candidate
  /// ties its end angles): big-M disjunctive KVL rows for candidate
  /// lines (see ``kirchhoff_candidate.hpp``).
  [[nodiscard]] constexpr bool candidate_line_kvl_disjunctive() const noexcept
  {
    return m_options_.model_options.candidate_line_kvl_disjunctive.value_or(
        default_candidate_line_kvl_disjunctive);
  }
  /// ``model_options.candidate_line_kvl_indicator`` (default
  /// ``fraction``; unknown names are rejected by ``validate_planning``).
  [[nodiscard]] constexpr CandidateKvlIndicator candidate_line_kvl_indicator()
      const
  {
    if (const auto& m = m_options_.model_options.candidate_line_kvl_indicator) {
      return enum_from_name<CandidateKvlIndicator>(*m).value_or(
          DefaultRef<CandidateKvlIndicator> {"model",
                                             "candidate-line-kvl-indicator"});
    }
    return DefaultRef<CandidateKvlIndicator> {"model",
                                              "candidate-line-kvl-indicator"};
  }

  /// ``model_options.expansion_capacity_bound_mode`` (default
  /// ``by_voltage``; unknown names are rejected by ``validate_planning``).
  [[nodiscard]] constexpr ExpansionCapacityBoundMode
  expansion_capacity_bound_mode() const
  {
    if (const auto& m = m_options_.model_options.expansion_capacity_bound_mode)
    {
      return enum_from_name<ExpansionCapacityBoundMode>(*m).value_or(
          default_expansion_capacity_bound_mode);
    }
    return default_expansion_capacity_bound_mode;
  }

  /// ``model_options.default_expansion_capacity_bound`` [MW] (default
  /// 5000).
  [[nodiscard]] constexpr double default_expansion_capacity_bound() const
  {
    return m_options_.model_options.default_expansion_capacity_bound.value_or(
        default_default_expansion_capacity_bound);
  }

  /// ``model_options.dlr_limit_mode``: how a ``Line.dlr`` rating
  /// combines with the static limits.  nullopt when unset (each line then
  /// picks ``replace`` with a ``conductor_rating_*``, else ``min``).
  /// Unknown names are rejected by ``validate_planning``.
  [[nodiscard]] constexpr std::optional<LineDlrLimitMode> dlr_limit_mode() const
  {
    if (const auto& m = m_options_.model_options.dlr_limit_mode) {
      return enum_from_name<LineDlrLimitMode>(*m);
    }
    return std::nullopt;
  }

  /// @brief Gets the ``<attr>_prev`` stage-boundary link.
  ///
  /// Priority: ``model_options.prev_stage_link`` (string) →
  /// ``default_prev_stage_link`` (``stage``).  Unknown names are
  /// rejected by ``validate_planning``.
  [[nodiscard]] constexpr PrevStageLink prev_stage_link() const
  {
    if (const auto& m = m_options_.model_options.prev_stage_link) {
      return enum_from_name<PrevStageLink>(*m).value_or(
          default_prev_stage_link);
    }
    return default_prev_stage_link;
  }

  static constexpr DefaultRef<double> default_max_overload_ratio {
      "model",
      "max-overload-ratio",
  };

  /// ``model_options.overload_slack_bound`` (default ``thermal``).
  [[nodiscard]] constexpr LineOverloadSlackBound overload_slack_bound()
      const noexcept
  {
    if (const auto& m = m_options_.model_options.overload_slack_bound) {
      return enum_from_name<LineOverloadSlackBound>(*m).value_or(
          default_overload_slack_bound);
    }
    return default_overload_slack_bound;
  }

  /// ``model_options.max_overload_ratio`` (default 1.5).
  [[nodiscard]] constexpr double max_overload_ratio() const noexcept
  {
    return m_options_.model_options.max_overload_ratio.value_or(
        default_max_overload_ratio);
  }

  static constexpr DefaultRef<Bool> default_periodic_storage {
      "model",
      "periodic-storage",
  };

  /// ``model_options.periodic_storage`` (default false): storages wrap /
  /// run one real cycle on periodic stages (see ModelOptions).
  [[nodiscard]] constexpr bool periodic_storage() const noexcept
  {
    return m_options_.model_options.periodic_storage.value_or(
        default_periodic_storage);
  }

  static constexpr DefaultRef<Bool> default_auto_relax_unchargeable_close {
      "model",
      "auto-relax-unchargeable-close",
  };

  /// ``model_options.auto_relax_unchargeable_close`` (default false):
  /// close a battery stage with no charging capability and ``eini > 0``
  /// with ``efin <= eini`` instead of ``efin == eini`` (see ModelOptions).
  [[nodiscard]] constexpr bool auto_relax_unchargeable_close() const noexcept
  {
    return m_options_.model_options.auto_relax_unchargeable_close.value_or(
        default_auto_relax_unchargeable_close);
  }

  /// @brief Gets the price ($/MWh) on the loss carried by the overflow
  /// tier of a decoupled ``loss_envelope``.
  ///
  /// Resolution: an explicit ``model_options.loss_overflow_cost``
  /// (``0`` disables the guard) wins; unset → the case's own global
  /// ``system_voll()`` (burning a MWh in the tier is then never
  /// cheaper than shedding one — e.g. the PLEXOS VoLL 467.19 $/MWh in
  /// CEN PCP cases; ``default_demand_fail_cost`` = 1000 $/MWh when
  /// ``model_options.demand_fail_cost`` is unset; with an explicit
  /// ``demand_fail_cost: 0`` the largest per-demand ``Demand.fcost``); if
  /// the system has no VOLL at all → ``default_demand_fail_cost``
  /// (1000 $/MWh; see ``loss_overflow_cost_is_fallback``).  A positive
  /// global value is the case's reference VoLL: per-demand overrides then
  /// do not enter (the price belongs to a line, not to any one demand).
  /// Per-line ``Line.loss_overflow_cost`` overrides.
  [[nodiscard]] constexpr double loss_overflow_cost() const
  {
    if (const auto& v = m_options_.model_options.loss_overflow_cost) {
      return *v;
    }
    if (const double voll = system_voll(); voll > 0.0) {
      return voll;
    }
    return default_demand_fail_cost;
  }

  /// @brief True when ``loss_overflow_cost()`` resolves to the 1000 $/MWh
  /// fallback (no explicit value and no positive ``system_voll()``: an
  /// explicit ``demand_fail_cost: 0`` and no priced demand).
  [[nodiscard]] constexpr bool loss_overflow_cost_is_fallback() const
  {
    return !m_options_.model_options.loss_overflow_cost.has_value()
        && !(system_voll() > 0.0);
  }

  /// @brief Gets the global default for ``Line.loss_secant_segments``
  /// (issue #504 L-secant chord — number of segment columns
  /// per (line, block) emitted by ``tangent_signed_flow`` when the
  /// SOS2 L-secant chord is active).  Per-line override beats this
  /// value; ``1`` (single-secant chord) preserves pre-#504 behaviour.
  [[nodiscard]] constexpr auto loss_secant_segments() const
  {
    return m_options_.model_options.loss_secant_segments.value_or(
        default_loss_secant_segments);
  }

  /// @brief Gets the global default for ``Line.loss_use_sos2``
  /// (issue #504 — SOS2 enforcement on the L-secant segment columns).
  /// Per-line override beats this value; ``false`` preserves pre-#504
  /// behaviour (no SOS2 declared even when ``loss_secant_segments > 1``).
  [[nodiscard]] constexpr auto loss_use_sos2() const
  {
    return m_options_.model_options.loss_use_sos2.value_or(
        default_loss_use_sos2);
  }

  /// @brief Ordered-fill cap on PWL loss segments
  /// (`model_options.loss_segment_bound`, default `true`).
  [[nodiscard]] constexpr auto loss_segment_bound() const
  {
    return m_options_.model_options.loss_segment_bound.value_or(
        default_loss_segment_bound);
  }

  /// @brief Base power [MVA] of per-unit lines (no `Line.voltage`):
  /// `model_options.ac_check_base_mva`, default 100 (the MATPOWER base).
  /// The DC LP and the AC check read per-unit R / X on the same base.
  [[nodiscard]] constexpr double pu_base_mva() const
  {
    const double v = m_options_.model_options.ac_check_base_mva.value_or(
        DefaultRef<Real> {"model", "ac-check-base-mva"});
    return v > 0.0 ? v : 100.0;
  }

  /// @brief Impedance base V² [MVA] of a line without `voltage` in the
  /// DC LP: `pu_base_mva()` when
  /// `model_options.line_impedance_units = "pu"` declares R / X in p.u.
  /// on the system base, so `x_τ = X/S_base` and θ, `phase_shift_deg`
  /// and `angle_max_deg` are in rad; else 1 (the historical V = 1 rule:
  /// `x_τ = X` [rad/MW], a 1 MVA base), so undeclared cases keep their
  /// LP.  Lines with `voltage` always use kV².
  [[nodiscard]] constexpr double line_pu_base_mva() const
  {
    return line_impedance_units() == LineImpedanceUnits::pu ? pu_base_mva()
                                                            : 1.0;
  }

  /// @brief Gets the bound for voltage-angle variables (`θ ∈
  /// [−theta_max, +theta_max]`).
  ///
  /// Priority: model_options.theta_max (explicit) →
  /// `default_theta_max` (`2π`).  `PlanningLP::auto_scale_theta`
  /// computes a topology-aware override (`Σ_l tmax_l · x_τ_l`) and
  /// stores it on `model_options.theta_max` before LP build, so the
  /// `2π` fallback only applies under `auto_scale=false`.  Avoids the
  /// historical `±2π` artifact that secretly capped flows below
  /// `tmax` whenever `tmax · x_τ > 2π` (e.g., on IEEE 9-bus where
  /// `250 MW · 0.0576 = 14.4 rad ≫ 2π`).
  [[nodiscard]] constexpr auto theta_max() const
  {
    return m_options_.model_options.theta_max.value_or(default_theta_max);
  }

  /**
   * @brief Gets the UID filename usage flag, using default if not set
   * @return Whether to use UIDs in filenames
   */
  [[nodiscard]] constexpr auto use_uid_fname() const
  {
    return m_options_.use_uid_fname.value_or(default_use_uid_fname);
  }

  /**
   * @brief Gets the output directory path, using default if not set
   * @return The output directory path
   */
  [[nodiscard]] constexpr auto output_directory() const
  {
    return m_options_.output_directory.value_or(default_output_directory);
  }

  /**
   * @brief Gets the output file format as a string name
   * @return The output file format name
   */
  [[nodiscard]] auto output_format() const -> std::string_view
  {
    return enum_name(m_options_.output_format.value_or(default_output_format));
  }

  /**
   * @brief Gets the output file format as a typed enum
   * @return The output DataFormat enum value
   */
  [[nodiscard]] constexpr auto output_format_enum() const -> DataFormat
  {
    return m_options_.output_format.value_or(default_output_format);
  }

  /// Solution output is long-only — a 6-column non-zero-only shape
  /// `(scenario, stage, block, uid, value)` with `int32_t` (`Uid`) keys and a
  /// `BYTE_STREAM_SPLIT`-encoded value column.  Combined with the matching
  /// `zstd` compression default, this produces a 3-7× smaller on-disk
  /// footprint on the typical 0.1 %-dense gtopt output (e.g. 1 GB → 298 MB on
  /// the 2-year case).  The legacy wide (`uid:N` column-per-element) layout
  /// was removed; convert long files to wide externally if ever needed, e.g.
  /// `df.pivot_table(index=["scenario","stage","block"], columns="uid",
  /// values="value", fill_value=0.0)`.

  /// Decimal places to keep on the on-disk value columns.
  ///
  /// Default `7` (since 2026-05-19) — triggers the **float32**
  /// specialization in `make_field_arrays_long`.  Float32 has ~7
  /// significant decimal digits, so rounding the double to 7
  /// decimals first and then casting to float32 produces a lossless
  /// (within float32 precision) representation that halves the raw
  /// value-column byte budget.  Combined with `BYTE_STREAM_SPLIT +
  /// zstd` this lands the 2-year case at ~265 MB (vs 305 MB at
  /// double + d=8 + zstd; vs ~1 GB at the legacy wide + snappy
  /// default).
  ///
  /// Values `1..7` → float32 storage.  Value `≥ 8` → double storage
  /// with explicit `round_to_digits` (the "I need more than 7 decimal
  /// digits" path).  Value `≤ 0` → no rounding, double storage (the
  /// "verify all 15+ digits" opt-out).
  ///
  /// Bound to JSON `output_round_decimals` and CLI
  /// `--output-round-decimals`.
  static constexpr DefaultRef<int> default_output_round_decimals {
      "planning",
      "output-round-decimals",
  };

  /// ``options.output_usage_metrics`` (default false): emit the per-block
  /// usage-accounting streams (``Generator/usage_on``,
  /// ``Generator/usage_ramp``, ``Commitment/usage_pmin``,
  /// ``Commitment/usage_at_pmin``).  Output only; the LP is unchanged.
  [[nodiscard]] constexpr auto output_usage_metrics() const noexcept -> bool
  {
    return m_options_.output_usage_metrics.value_or(
        DefaultRef<Bool> {"planning", "output-usage-metrics"});
  }

  /// Default of ``options.output_dense_integer``.
  static constexpr DefaultRef<bool> default_output_dense_integer {
      "planning",
      "output-dense-integer",
  };

  /// ``options.output_dense_integer`` (default true): write the ``_sol``
  /// streams of integer / binary columns dense (explicit 0 rows) instead
  /// of dropping exact zeros.
  [[nodiscard]] constexpr auto output_dense_integer() const noexcept -> bool
  {
    return m_options_.output_dense_integer.value_or(
        default_output_dense_integer);
  }

  /// Default of ``options.output_dense_continuous``.
  static constexpr DefaultRef<bool> default_output_dense_continuous {
      "planning", "output-dense-continuous"};

  /// ``options.output_dense_continuous`` (default true): write the
  /// ``_sol`` streams of continuous columns and every ``_cost`` stream
  /// dense (explicit 0 rows).  ``false`` = the former sparse output.
  [[nodiscard]] constexpr auto output_dense_continuous() const noexcept -> bool
  {
    return m_options_.output_dense_continuous.value_or(
        default_output_dense_continuous);
  }
  [[nodiscard]] constexpr auto output_round_decimals() const noexcept -> int
  {
    return m_options_.output_round_decimals.value_or(
        default_output_round_decimals);
  }

  /// Default `output_mantissa_bits` (`output_precision = bits`): 24, the
  /// precision of float32 (relative error <= 2^-24 ~ 6e-8, below the
  /// solver's 1e-6 feasibility / optimality tolerances) with the float64
  /// range, so `bits` at the default is float32 without the underflow /
  /// overflow and a drop-in for it.  20 bits (9.5e-7) is the smallest
  /// still inside the solver tolerance.
  static constexpr DefaultRef<int> default_output_mantissa_bits {
      "planning",
      "output-mantissa-bits",
  };

  /// `options.output_mantissa_bits`, clamped to [1, 53].
  [[nodiscard]] constexpr auto output_mantissa_bits() const noexcept -> int
  {
    return std::clamp(
        m_options_.output_mantissa_bits.value_or(default_output_mantissa_bits),
        1,
        53);
  }

  /// Default of `options.output_write_empty`: true, every stream gets
  /// its file (downstream tools expect it, even without rows).
  static constexpr DefaultRef<bool> default_output_write_empty {
      "planning",
      "output-write-empty",
  };

  /// `options.output_write_empty` (default true; false = no footer-only
  /// files, opt-in).
  [[nodiscard]] constexpr auto output_write_empty() const noexcept -> bool
  {
    return m_options_.output_write_empty.value_or(default_output_write_empty);
  }

  /// Default of `options.output_drop_rounded_zeros`.
  static constexpr DefaultRef<bool> default_output_drop_rounded_zeros {
      "planning",
      "output-drop-rounded-zeros",
  };

  /// `options.output_drop_rounded_zeros` (default true): a sparse stream
  /// drops a row whose stored value is 0 after rounding / narrowing.
  [[nodiscard]] constexpr auto output_drop_rounded_zeros() const noexcept
      -> bool
  {
    return m_options_.output_drop_rounded_zeros.value_or(
        default_output_drop_rounded_zeros);
  }

  /// The value rule of the result streams (rounding, storage type,
  /// sparse-row drop).
  [[nodiscard]] constexpr auto output_value_rule() const noexcept
      -> OutputValueRule
  {
    return OutputValueRule {
        .round_digits = output_round_decimals(),
        .drop_rounded_zeros = output_drop_rounded_zeros(),
        .precision = m_options_.output_precision,
        .mantissa_bits = output_mantissa_bits(),
    };
  }

  /**
   * @brief Gets the output compression codec as a string name
   * @return The compression codec name for output files
   */
  /// Default on-disk layout of the result streams: `per_scene` (one file
  /// per stream and scene) since 2026-12; `per_phase` was the default
  /// before (`--set output_partition=per_phase` keeps it).
  static constexpr DefaultRef<OutputPartition> default_output_partition {
      "planning",
      "output-partition",
  };

  /// On-disk layout of the result streams (JSON `output_partition`).
  [[nodiscard]] constexpr auto output_partition() const noexcept
      -> OutputPartition
  {
    return m_options_.output_partition.value_or(default_output_partition);
  }

  /// Default `output_buffer_cells` (unset or `<= 0`): 512 cells.  The
  /// former default, `2 x` physical cores (at least 4), made the
  /// dispatcher wait at the cap on a 2-year national case; set it explicitly to
  /// restore.
  static constexpr DefaultRef<int> default_output_buffer_cells {
      "planning",
      "output-buffer-cells",
  };

  /// `options.output_buffer_cells`: most (scene, phase) cells pending at
  /// once in a `per_scene` write-out; 0 = auto (unset or `<= 0`; resolved
  /// by `PlanningLP::write_out` to `default_output_buffer_cells`).
  [[nodiscard]] constexpr auto output_buffer_cells() const noexcept -> int
  {
    const auto v = m_options_.output_buffer_cells.value_or(0);
    return v > 0 ? v : 0;
  }

  /// Default `output_row_group_rows`: 65536 rows.  On a 2-year national case
  /// (about 1.7k rows per stream, scene and phase) one row group per phase
  /// spent more bytes on per-row-group dictionaries, page headers and footer
  /// entries than on the values; merging whole phases up to 64k rows
  /// halved the files (docs/usage.md, "Output file layout and
  /// precision").
  static constexpr DefaultRef<int> default_output_row_group_rows {
      "planning",
      "output-row-group-rows",
  };

  /// `options.output_row_group_rows`: rows of a `per_scene` row group
  /// (whole phases, closed once this many rows are in it); 0 = one row
  /// group per phase (unset = `default_output_row_group_rows`; `<= 0`
  /// = 0).
  [[nodiscard]] constexpr auto output_row_group_rows() const noexcept -> int
  {
    const auto v = m_options_.output_row_group_rows.value_or(
        default_output_row_group_rows);
    return v > 0 ? v : 0;
  }

  /// Default `output_key_encoding`: `delta` (DELTA_BINARY_PACKED).
  static constexpr DefaultRef<OutputKeyEncoding> default_output_key_encoding {
      "planning",
      "output-key-encoding",
  };

  /// `options.output_key_encoding`: Parquet encoding of the key columns.
  [[nodiscard]] constexpr auto output_key_encoding() const noexcept
      -> OutputKeyEncoding
  {
    return m_options_.output_key_encoding.value_or(default_output_key_encoding);
  }

  /// Default `output_value_encoding`: `auto` (plain for float32,
  /// byte_stream_split for float64).
  static constexpr DefaultRef<OutputValueEncoding>
      default_output_value_encoding {
          "planning",
          "output-value-encoding",
      };

  /// `options.output_value_encoding`: Parquet encoding of `value`.
  [[nodiscard]] constexpr auto output_value_encoding() const noexcept
      -> OutputValueEncoding
  {
    return m_options_.output_value_encoding.value_or(
        default_output_value_encoding);
  }

  /// Default `output_compression_level` with zstd: 3 (Arrow's zstd
  /// default is 1).  On a 2-year national case level 3 was 5 % smaller at the
  /// same write time; level 19 12 % smaller at 2.6x the time.
  static constexpr DefaultRef<int> default_output_zstd_level {
      "planning",
      "output-compression-level",
  };

  /// `options.output_compression_level`: the explicit value, else
  /// `default_output_zstd_level` for zstd and 0 (= the codec's default)
  /// for any other codec.
  [[nodiscard]] constexpr auto output_compression_level() const noexcept -> int
  {
    if (m_options_.output_compression_level.has_value()) {
      return *m_options_.output_compression_level;
    }
    return output_compression_enum() == CompressionCodec::zstd
        ? default_output_zstd_level
        : 0;
  }

  /// The writer-side encoding of the result-stream files.
  [[nodiscard]] constexpr auto output_encoding() const noexcept
      -> OutputEncoding
  {
    return OutputEncoding {
        .row_group_rows = output_row_group_rows(),
        .key_encoding = output_key_encoding(),
        .value_encoding = output_value_encoding(),
        .compression_level = output_compression_level(),
        .write_empty = output_write_empty(),
        .float64_bits = m_options_.output_precision == OutputPrecision::bits
            ? output_mantissa_bits()
            : 53,
    };
  }

  /// `options.output_probe_overlap` (default true): a `per_scene`
  /// write-out dispatches its first cells together with the probe cells.
  [[nodiscard]] constexpr auto output_probe_overlap() const noexcept -> bool
  {
    return m_options_.output_probe_overlap.value_or(
        DefaultRef<Bool> {"planning", "output-probe-overlap"});
  }

  /// `options.output_flush_parallel` (default false): a `per_scene`
  /// write-out writes its ready files as parallel pool tasks.
  [[nodiscard]] constexpr auto output_flush_parallel() const noexcept -> bool
  {
    return m_options_.output_flush_parallel.value_or(
        DefaultRef<Bool> {"planning", "output-flush-parallel"});
  }

  /// Default fsync policy of the output files (`critical`).
  static constexpr DefaultRef<OutputFsync> default_output_fsync {
      "planning",
      "output-fsync",
  };

  /// `options.output_fsync` (default `critical`).
  [[nodiscard]] constexpr auto output_fsync() const noexcept -> OutputFsync
  {
    return m_options_.output_fsync.value_or(default_output_fsync);
  }

  /// `options.output_preflight` (default true).
  [[nodiscard]] constexpr auto output_preflight() const noexcept -> bool
  {
    return m_options_.output_preflight.value_or(
        DefaultRef<Bool> {"planning", "output-preflight"});
  }

  /// Default free-space warning threshold of the pre-flight (MiB).
  static constexpr DefaultRef<int> default_output_min_free_mb {
      "planning",
      "output-min-free-mb",
  };

  /// `options.output_min_free_mb` (default 1024; `<= 0` = no warning).
  [[nodiscard]] constexpr auto output_min_free_mb() const noexcept -> int
  {
    return m_options_.output_min_free_mb.value_or(default_output_min_free_mb);
  }

  /// `options.keep_partial_outputs` (default false).
  [[nodiscard]] constexpr auto keep_partial_outputs() const noexcept -> bool
  {
    return m_options_.keep_partial_outputs.value_or(
        DefaultRef<Bool> {"planning", "keep-partial-outputs"});
  }

  /// `options.output_anonymous_staging` (default false; confidential mode
  /// forces it on).
  [[nodiscard]] constexpr auto output_anonymous_staging() const noexcept -> bool
  {
    return m_options_.output_anonymous_staging.value_or(
        DefaultRef<Bool> {"planning", "output-anonymous-staging"});
  }

  /// Default signal handling of the standalone binary (`graceful`).
  static constexpr DefaultRef<SignalHandling> default_signal_handling {
      "planning",
      "signal-handling",
  };

  /// Signal handling (JSON `signal_handling`).
  [[nodiscard]] constexpr auto signal_handling() const noexcept
      -> SignalHandling
  {
    return m_options_.signal_handling.value_or(default_signal_handling);
  }

  /// Default: gtopt's own time-limit budgets exclude suspended time.
  static constexpr DefaultRef<bool> default_time_limits_count_suspended {
      "planning",
      "time-limits-count-suspended",
  };

  /// JSON `time_limits_count_suspended`.
  [[nodiscard]] constexpr auto time_limits_count_suspended() const noexcept
      -> bool
  {
    return m_options_.time_limits_count_suspended.value_or(
        default_time_limits_count_suspended);
  }

  [[nodiscard]] auto output_compression() const -> std::string_view
  {
    return enum_name(
        m_options_.output_compression.value_or(default_output_compression));
  }

  /**
   * @brief Gets the output compression codec as a typed enum
   * @return The CompressionCodec enum value
   */
  [[nodiscard]] constexpr auto output_compression_enum() const
      -> CompressionCodec
  {
    return m_options_.output_compression.value_or(default_output_compression);
  }

  /**
   * @brief Gets the annual discount rate, using default if not set
   * @return The annual discount rate for multi-year planning
   */
  /// @brief Gets the annual discount rate (deprecated flat field fallback).
  /// Canonical location is simulation.annual_discount_rate.
  [[nodiscard]] constexpr auto annual_discount_rate() const
  {
    return m_options_.annual_discount_rate.value_or(
        default_annual_discount_rate);
  }

  /**
   * @brief Gets the global LP solver options sub-object.
   *
   * Returns the @c SolverOptions sub-object embedded in the planning JSON
   * @c options block.
   *
   * @return Const reference to the @c SolverOptions from the wrapped
   * PlanningOptions
   */
  [[nodiscard]] constexpr const SolverOptions& solver_options() const noexcept
  {
    return m_options_.solver_options;
  }

  /**
   * @brief Gets the LP debug flag, using default if not set
   * @return Whether to save debug LP files to the log directory
   */
  [[nodiscard]] constexpr auto lp_debug() const
  {
    return m_options_.lp_debug.value_or(
        DefaultRef<Bool> {"planning", "lp-debug"});
  }

  /// When true, write an error LP file on cell infeasibility and keep the
  /// name metadata needed for it (independent of `lp_debug`).
  [[nodiscard]] constexpr auto lp_error() const
  {
    return m_options_.lp_error.value_or(
        DefaultRef<Bool> {"planning", "lp-error"});
  }

  /// Minimum scene UID for selective LP debug saving (nullopt = no filter).
  [[nodiscard]] constexpr auto lp_debug_scene_min() const -> OptInt
  {
    return m_options_.lp_debug_scene_min;
  }
  /// Maximum scene UID for selective LP debug saving (nullopt = no filter).
  [[nodiscard]] constexpr auto lp_debug_scene_max() const -> OptInt
  {
    return m_options_.lp_debug_scene_max;
  }
  /// Minimum phase UID for selective LP debug saving (nullopt = no filter).
  [[nodiscard]] constexpr auto lp_debug_phase_min() const -> OptInt
  {
    return m_options_.lp_debug_phase_min;
  }
  /// Maximum phase UID for selective LP debug saving (nullopt = no filter).
  [[nodiscard]] constexpr auto lp_debug_phase_max() const -> OptInt
  {
    return m_options_.lp_debug_phase_max;
  }

  /**
   * @brief Gets the LP compression codec for debug LP files as a string.
   *
   * Returns the codec name when set, or an empty string (the default):
   * the LP files are then written uncompressed.  `output_compression`
   * does not apply to them; `"uncompressed"` is the explicit off.
   *
   * @return Compression codec string (empty = uncompressed)
   */
  [[nodiscard]] auto lp_compression() const -> std::string_view
  {
    if (m_options_.lp_compression.has_value()) {
      return enum_name(*m_options_.lp_compression);
    }
    return "";
  }

  /**
   * @brief Gets the LP compression codec as a typed enum (nullopt =
   *        uncompressed)
   * @return The CompressionCodec enum value, or nullopt
   */
  [[nodiscard]] constexpr auto lp_compression_enum() const
      -> std::optional<CompressionCodec>
  {
    return m_options_.lp_compression;
  }

  /**
   * @brief Gets the lp_only flag, using default if not set.
   *
   * When true, the solver builds all scene×phase LP matrices but skips
   * solving entirely.  Applies uniformly to both the monolithic solver and
   * the SDDP solver: exit right after LP assembly with no solve at all.
   * Combine with lp_debug=true to save every scene/phase LP file to disk.
   *
   * @return Whether to stop after LP building
   */
  [[nodiscard]] constexpr auto lp_only() const
  {
    return m_options_.lp_only.value_or(
        DefaultRef<Bool> {"planning", "lp-only"});
  }

  /**
   * @brief Gets the lp_fingerprint flag, using default if not set.
   *
   * When true, write LP fingerprint JSON to the output directory after
   * LP assembly.  The fingerprint captures the structural template
   * (which types of variables/constraints exist) for regression detection.
   *
   * @return Whether to write LP fingerprint files
   */
  [[nodiscard]] constexpr auto lp_fingerprint() const
  {
    return fingerprint_level() >= 1;
  }

  /// Effective LP fingerprint level (0 = off, 1..4, see IntegrityOptions):
  /// `integrity_options.fingerprint_level`, at least 1 when
  /// `options.lp_fingerprint` is on.
  [[nodiscard]] constexpr Int fingerprint_level() const
  {
    const bool legacy = m_options_.lp_fingerprint.value_or(
        DefaultRef<Bool> {"planning", "lp-fingerprint"});
    const Int level =
        m_options_.integrity_options.effective_fingerprint_level(legacy);
    return legacy ? std::max<Int>(level, 1) : level;
  }

  /// Run-integrity options (`options.integrity_options`).
  [[nodiscard]] constexpr const IntegrityOptions& integrity_options() const
  {
    return m_options_.integrity_options;
  }

  /// Write the run manifest (`integrity_options.manifest`, or
  /// deterministic mode).
  [[nodiscard]] constexpr bool run_manifest() const
  {
    return m_options_.integrity_options.effective_manifest();
  }

  /// Deterministic re-run mode (`integrity_options.deterministic`).
  [[nodiscard]] constexpr bool deterministic() const
  {
    return m_options_.integrity_options.effective_deterministic();
  }

  /**
   * @brief Gets the lp_scales level, using default (none) if not set.
   *
   * When true, every LP file written via `--lp-file` is accompanied by a
   * JSON sidecar (`<stem>.scales.json`) with its objective scale, block
   * weights and scaled columns/rows.
   *
   * @return Content of the LP scales sidecars (none = not written)
   */
  [[nodiscard]] constexpr auto lp_scales() const
  {
    return m_options_.lp_scales.value_or(
        DefaultRef<LpScalesLevel> {"planning", "lp-scales"});
  }

  /// Network-level gas properties (``options.gas_options``).
  [[nodiscard]] constexpr auto gas_options() const noexcept -> const GasOptions&
  {
    return m_options_.gas_options;
  }

  /// Reserve-market engine options (``options.reserve_market_options``).
  [[nodiscard]] constexpr auto reserve_market_options() const noexcept
      -> const ReserveMarketOptions&
  {
    return m_options_.reserve_market_options;
  }

  /// Opt-in size limits (``options.resource_limits``); unset = unlimited.
  [[nodiscard]] constexpr auto resource_limits() const noexcept
      -> const ResourceLimits&
  {
    return m_options_.resource_limits;
  }

  /// How input tables are read (``options.input_options``); strict by
  /// default.  See input_options.hpp.
  [[nodiscard]] constexpr auto input_options() const noexcept
      -> const InputOptions&
  {
    return m_options_.input_options;
  }

  /// Solver backend pinned at the planning level via
  /// ``options.lp_matrix_options.solver_name`` (programmatic API — the
  /// field is not JSON-mapped).  Empty = no pin; callers fall through to
  /// ``SolverRegistry::default_solver()`` (GTOPT_SOLVER env / priority).
  [[nodiscard]] constexpr auto lp_solver_name() const noexcept
      -> const std::string&
  {
    return m_options_.lp_matrix_options.solver_name;
  }

  /**
   * @brief Gets the LP coefficient ratio threshold for conditioning
   * diagnostics.
   * @return The threshold above which per-scene/phase LP stats are shown
   *         (default 1e7).
   */
  [[nodiscard]] constexpr auto lp_coeff_ratio_threshold() const
  {
    static constexpr DefaultRef<double> default_lp_coeff_ratio_threshold {
        "lp-matrix",
        "lp-coeff-ratio-threshold",
    };
    return m_options_.lp_matrix_options.lp_coeff_ratio_threshold.value_or(
        default_lp_coeff_ratio_threshold);
  }

  /// The matrix equilibration method to use — the single source of the
  /// default, shared by the production runner (`gtopt_lp_runner.cpp`) and
  /// every directly constructed `PlanningLP` / `SystemLP` (via
  /// `resolve_lp_matrix_options`).
  ///
  /// User-supplied JSON ``options.lp_matrix_options.equilibration_method``
  /// = ``"ruiz" | "row_max" | "none"`` always takes precedence.  When
  /// unset the default depends on network topology:
  ///   - Multi-bus Kirchhoff → ``ruiz`` (heterogeneous reactance × tmax
  ///     ratios across lines create wide row/column magnitude spread
  ///     that ruiz iteration tames).
  ///   - Single-bus or copper-plate → ``row_max``.
  ///
  /// Note: commit 63b36e677 (2026-05) switched the single-bus default of
  /// this accessor to ``none`` after a large hydrothermal kappa benchmark
  /// (iter-15 kappa 1.27e8 → 8.10e7), but the accessor was never called —
  /// production kept its own ``row_max`` copy of the policy.  The
  /// production behaviour (``row_max``) is what is resolved here; set
  /// ``equilibration_method: none`` explicitly for the benchmarked
  /// single-bus configuration.
  [[nodiscard]] constexpr auto equilibration_method() const noexcept
  {
    if (m_options_.lp_matrix_options.equilibration_method.has_value()) {
      return *m_options_.lp_matrix_options.equilibration_method;
    }
    const bool kirchhoff_multi_bus = use_kirchhoff() && !use_single_bus();
    return kirchhoff_multi_bus ? LpEquilibrationMethod::ruiz
                               : LpEquilibrationMethod::row_max;
  }

  /// Resolve the effective `LpMatrixOptions` for an LP build.
  ///
  /// Every user-facing optional field left unset in @p explicit_opts
  /// (equilibration_method, fast_sqrt_method, ruiz_max_iterations,
  /// ruiz_tolerance, compute_stats, lp_coeff_ratio_threshold, validation)
  /// is filled from ``options.lp_matrix_options``; an explicit field wins
  /// only when set.  ``options.lp_fingerprint`` turns on
  /// `compute_fingerprint`.  A still-unset `equilibration_method` then takes
  /// the topology default of `equilibration_method()`.  Applied by
  /// `SystemLP::create_lp`, so production (`gtopt_lp_runner`), cascade
  /// levels, aperture systems and directly constructed `PlanningLP` /
  /// `SystemLP` (unit tests) all build with the same options.
  [[nodiscard]] auto resolve_lp_matrix_options(
      LpMatrixOptions explicit_opts) const -> LpMatrixOptions
  {
    explicit_opts.fill_unset_from(m_options_.lp_matrix_options);
    if (!explicit_opts.equilibration_method.has_value()) {
      explicit_opts.equilibration_method = equilibration_method();
    }
    // `options.lp_fingerprint` needs the structural fingerprint captured
    // at the build-time flatten (the only point where the per-column /
    // per-row class metadata still exists); without this the written
    // `lp_fingerprint_*.json` carried an empty hash.
    if (lp_fingerprint()) {
      explicit_opts.compute_fingerprint = true;
      explicit_opts.fingerprint_level = static_cast<int>(fingerprint_level());
    }
    return explicit_opts;
  }

  /// `lp_matrix_options.drop_element_collections` (default true): SDDP /
  /// cascade under `low_memory = off` drop the disposable element
  /// collections after the build and rebuild them for `write_out`.
  [[nodiscard]] constexpr bool drop_element_collections() const noexcept
  {
    return m_options_.lp_matrix_options.drop_element_collections.value_or(
        DefaultRef<Bool> {"lp-matrix", "drop-element-collections"});
  }

  /// `lp_matrix_options.output_plan` (default `capture`): how write-out
  /// gets the output of a cell whose collections were dropped.
  /// `rebuild` (re-flatten at write-out) stays selectable.
  [[nodiscard]] constexpr OutputPlanMode output_plan() const noexcept
  {
    return m_options_.lp_matrix_options.output_plan.value_or(
        OutputPlanMode::capture);
  }

  /// `lp_matrix_options.output_plan` under the resolved @p low_memory
  /// mode and snapshot @p codec: unset = `rebuild` under `compress` (a
  /// captured cell keeps the types its plan cannot replay -- generators,
  /// lines, demands, batteries, ... -- resident until write-out, ~12 MB
  /// per CEN cell), `capture` otherwise.  `low_memory = off` with
  /// `release_backends` resolves to `compress` with an `uncompressed`
  /// snapshot: still `off` for the user, so it keeps `capture` (as
  /// `resident_storage_default`).  An explicit value always wins.
  [[nodiscard]] constexpr OutputPlanMode output_plan(
      LowMemoryMode low_memory,
      CompressionCodec codec = CompressionCodec::auto_select) const noexcept
  {
    return m_options_.lp_matrix_options.output_plan.value_or(
        low_memory == LowMemoryMode::compress
                && codec != CompressionCodec::uncompressed
            ? OutputPlanMode::rebuild
            : OutputPlanMode::capture);
  }

  /// `lp_matrix_options.lp_build_threads` as set in the planning JSON
  /// (unset = auto, resolved by `PlanningLP::create_systems`).
  [[nodiscard]] constexpr OptInt lp_build_threads() const noexcept
  {
    return m_options_.lp_matrix_options.lp_build_threads;
  }

  /// Default of `lp_matrix_options.output_plan_max_cells`.
  static constexpr DefaultRef<int> default_output_plan_max_cells {
      "lp-matrix",
      "output-plan-max-cells",
  };

  /// `lp_matrix_options.output_plan_max_cells` (default 1024; 0 = no
  /// cap): `output_plan = capture` applies only to runs with at most this
  /// many (scene, phase) cells, `rebuild` above it.
  [[nodiscard]] constexpr int output_plan_max_cells() const noexcept
  {
    return m_options_.lp_matrix_options.output_plan_max_cells.value_or(
        default_output_plan_max_cells);
  }

  /// Defaults of the resident storages the mode does not decide are in the
  /// defaults file (`[lp-matrix]`); the other three depend on
  /// `low_memory`, so the file documents them as unset. (see
  /// `ResidentStorage`). `default_aperture_resident_storage` /
  /// `default_solution_cache_storage` are the defaults under `low_memory =
  /// off`; under `low_memory = compress` both follow
  /// `default_compress_resident_storage`
  /// (`resident_storage_default`).
  static constexpr DefaultRef<ResidentStorage> default_output_plan_storage {
      "lp-matrix",
      "output-plan-storage",
  };
  static constexpr ResidentStorage default_aperture_resident_storage =
      ResidentStorage::memory;
  static constexpr ResidentStorage default_solution_cache_storage =
      ResidentStorage::memory;
  /// Default of the per-cell resident storages (aperture state, solution
  /// cache, saved simplex bases) under `low_memory = compress`: the
  /// mode's purpose is to keep nothing big unpacked between solves.
  static constexpr ResidentStorage default_compress_resident_storage =
      ResidentStorage::compressed;

  /// Default of a per-cell resident storage under the RESOLVED
  /// @p low_memory mode and snapshot @p codec: `compressed` under
  /// `compress`, @p off_default otherwise.  `low_memory = off` with
  /// `release_backends` resolves to `compress` with an `uncompressed`
  /// snapshot: that is still `off` for the user, so it keeps
  /// @p off_default.  An explicit user setting always wins over it.
  [[nodiscard]] static constexpr ResidentStorage resident_storage_default(
      LowMemoryMode low_memory,
      ResidentStorage off_default,
      CompressionCodec codec = CompressionCodec::auto_select) noexcept
  {
    return low_memory == LowMemoryMode::compress
            && codec != CompressionCodec::uncompressed
        ? default_compress_resident_storage
        : off_default;
  }

  /// `lp_matrix_options.solution_cache_storage` (unset = the default
  /// under `low_memory = off`, `memory`).
  [[nodiscard]] constexpr ResidentStorage solution_cache_storage()
      const noexcept
  {
    return m_options_.lp_matrix_options.solution_cache_storage.value_or(
        default_solution_cache_storage);
  }

  /// `lp_matrix_options.solution_cache_storage` under the resolved
  /// @p low_memory mode: unset = `compressed` under `compress`, `memory`
  /// otherwise; an explicit value (`memory` included) always wins.
  [[nodiscard]] constexpr ResidentStorage solution_cache_storage(
      LowMemoryMode low_memory,
      CompressionCodec codec = CompressionCodec::auto_select) const noexcept
  {
    return m_options_.lp_matrix_options.solution_cache_storage.value_or(
        resident_storage_default(
            low_memory, default_solution_cache_storage, codec));
  }

  /// `lp_matrix_options.output_plan_storage`.
  [[nodiscard]] constexpr ResidentStorage output_plan_storage() const noexcept
  {
    return m_options_.lp_matrix_options.output_plan_storage.value_or(
        default_output_plan_storage);
  }

  /// `lp_matrix_options.aperture_resident_storage` (unset = the default
  /// under `low_memory = off`, `memory`).
  [[nodiscard]] constexpr ResidentStorage aperture_resident_storage()
      const noexcept
  {
    return m_options_.lp_matrix_options.aperture_resident_storage.value_or(
        default_aperture_resident_storage);
  }

  /// `lp_matrix_options.aperture_resident_storage` under the resolved
  /// @p low_memory mode: unset = `compressed` under `compress`, `memory`
  /// otherwise; an explicit value (`memory` included) always wins.
  [[nodiscard]] constexpr ResidentStorage aperture_resident_storage(
      LowMemoryMode low_memory,
      CompressionCodec codec = CompressionCodec::auto_select) const noexcept
  {
    return m_options_.lp_matrix_options.aperture_resident_storage.value_or(
        resident_storage_default(
            low_memory, default_aperture_resident_storage, codec));
  }

  /// `lp_matrix_options.basis_storage` under the resolved @p low_memory
  /// mode: unset = `compressed` under `compress`, `memory` otherwise; an
  /// explicit value (`memory` included) always wins.
  [[nodiscard]] constexpr ResidentStorage basis_storage(
      LowMemoryMode low_memory,
      CompressionCodec codec = CompressionCodec::auto_select) const noexcept
  {
    return m_options_.lp_matrix_options.basis_storage.value_or(
        resident_storage_default(low_memory, ResidentStorage::memory, codec));
  }

  /// `lp_matrix_options.aperture_resident_collections` (default true):
  /// the aperture-updatable element types stay resident when the
  /// disposable collections are dropped (no aperture-step rebuild).
  [[nodiscard]] constexpr bool aperture_resident_collections() const noexcept
  {
    return m_options_.lp_matrix_options.aperture_resident_collections.value_or(
        DefaultRef<Bool> {"lp-matrix", "aperture-resident-collections"});
  }

  /// Controls error handling for user constraint resolution.
  /// Default is `strict` — fail on any unresolved reference.
  [[nodiscard]] constexpr auto constraint_mode() const noexcept
  {
    return m_options_.constraint_mode.value_or(
        DefaultRef<ConstraintMode> {"planning", "constraint-mode"});
  }

  /// Which output fields `OutputContext` should emit.  Default is
  /// `OutputFlags::all` — primal solutions, row duals, and reduced
  /// costs, all unscoped (every element class included).  The
  /// reduced-cost streams are needed by `gtopt_marginal_units` to
  /// identify the marginal unit at each (bus, scene, stage, block) —
  /// without them the attribution must fall back to the static
  /// `gcost` from the planning JSON, which silently fails for
  /// piecewise generators and for hydro / battery units whose true MC
  /// is a reservoir / battery shadow price.  Users who want a leaner
  /// output footprint can pass any of:
  ///
  ///   - `--write-out sol`                  primal only
  ///   - `--write-out sol,dual`             primal + LMPs
  ///   - `--write-out sol,dual,rc:Generator`   primal + duals everywhere,
  ///                                           rc only on Generator
  ///
  /// Bound to CLI `--write-out` and JSON `write_out`.
  [[nodiscard]] auto write_out() const noexcept -> OutputSelection
  {
    // Default emits every primal solution + every dual everywhere, and
    // reduced costs ONLY on Generator and Line — the union of what
    // every current consumer reads:
    //   * `gtopt_marginal_units` → Generator/generation_cost.
    //   * `gtopt_check_output`   → since the rc-based cost-breakdown
    //                              bug was fixed, no rc stream is
    //                              needed; sol × coefficient suffices.
    //   * `gtopt_results_summary` → Generator/generation_cost.
    //   * `gtopt_compare`         → sol only.
    // Line is included in the rc scope because the marginal-units
    // pipeline documents it as part of the recommended recipe (kept
    // forward-compat for any future congestion-rent analysis that may
    // want flowp_cost / flown_cost — both currently emit only when the
    // line has overload slacks, so cost is near-zero on typical cases).
    // Extras (heat-rate slacks, vom/fuel decomposition, line losses,
    // overload slacks, capacity duals) stay off by default; opt in via
    // `--write-out all` or `--write-out ...,extras` /
    // `...,extras:Generator`.
    if (m_options_.write_out.has_value()) {
      return *m_options_.write_out;
    }
    OutputSelection sel;
    sel.atoms =
        OutputFlags::solution | OutputFlags::dual | OutputFlags::reduced_cost;
    sel.rc_classes = {"Generator", "Line"};
    return sel;
  }

  /**
   * @brief Gets the effective SDDP forward-pass solver options.
   *
   * Merges the per-pass forward solver options (if set) with the global
   * solver_options.  Forward-pass-specific options take precedence.
   *
   * @return Resolved SolverOptions for SDDP forward pass
   */
  [[nodiscard]] auto sddp_forward_solver_options() const -> SolverOptions
  {
    auto opts = m_options_.solver_options;
    if (m_options_.sddp_options.forward_solver_options.has_value()) {
      opts.merge_pass(*m_options_.sddp_options.forward_solver_options);
    }
    opts.max_fallbacks = m_options_.sddp_options.forward_max_fallbacks.value_or(
        opts.max_fallbacks);
    apply_sddp_pass_defaults(opts);
    return opts;
  }

  /**
   * @brief Whether kappa is queried and reported at all.
   *
   * False only when every solve's `kappa_mode` resolves to `off`
   * (`solver_options`, the SDDP forward / backward and the monolithic
   * pass options; unset falls back to `$GTOPT_KAPPA_MODE`, then the
   * compiled default).  Then no kappa column is written to
   * `solution.csv`, and no kappa appears in logs or stats.
   */
  [[nodiscard]] bool kappa_enabled() const
  {
    const auto on = [](const SolverOptions& o)
    { return resolve_kappa_mode(o.kappa_mode) != KappaMode::off; };
    return on(m_options_.solver_options) || on(sddp_forward_solver_options())
        || on(sddp_backward_solver_options())
        || on(monolithic_solver_options());
  }

  /**
   * @brief Gets the effective SDDP backward-pass solver options.
   *
   * Merges the per-pass backward solver options (if set) with the global
   * solver_options.  Backward-pass-specific options take precedence.
   * Applies backward_max_fallbacks (default: 0).
   *
   * @return Resolved SolverOptions for SDDP backward pass
   */
  [[nodiscard]] auto sddp_backward_solver_options() const -> SolverOptions
  {
    auto opts = m_options_.solver_options;
    if (m_options_.sddp_options.backward_solver_options.has_value()) {
      opts.merge_pass(*m_options_.sddp_options.backward_solver_options);
    }
    opts.max_fallbacks =
        m_options_.sddp_options.backward_max_fallbacks.value_or(
            default_sddp_backward_max_fallbacks);
    apply_sddp_pass_defaults(opts);
    return opts;
  }

private:
  /// SDDP-pass-specific solver defaults applied to the merged
  /// forward/backward options when the user hasn't overridden them
  /// (struct-default sentinels still present after merge).  Both
  /// passes solve thousands of small-to-medium LPs in parallel via
  /// the SDDP work pool; leaving the CPLEX backend at its own
  /// default (algorithm picked per LP, threads = min(32, ncores))
  /// catastrophically oversubscribes a multi-core host when
  /// multiple cells are in flight.  Pin barrier + a small per-LP
  /// thread count so the WorkPool's scene-level parallelism wins
  /// the CPU budget.
  ///
  /// Defaults only fire on the struct sentinels.  Any explicit
  /// user value (top-level `solver_options` JSON block, per-pass
  /// override, or CLI `--threads`/`--set solver_options.threads=N`)
  /// survives.  Omitted fields of the planning JSON stay at their
  /// sentinels (the top-level block is parsed with the per-pass
  /// constructor), so they get these pass defaults.
  ///
  /// **Default `threads = 1` (changed from 4 on 2026-05-15)**:
  /// at the SDDP scale the LPs are small enough that a solver's per-LP
  /// thread-coordination overhead outweighs intra-LP parallelism, and the
  /// work pool can fit more concurrent LP solves without oversubscribing the
  /// host (parallelism comes from the pool, not from each LP).
  static constexpr void apply_sddp_pass_defaults(SolverOptions& opts) noexcept
  {
    if (opts.algorithm == LPAlgo::default_algo) {
      opts.algorithm = DefaultRef<LPAlgo> {"sddp", "pass-algorithm"};
    }
    if (opts.threads == 0) {
      opts.threads = DefaultRef<int> {"sddp", "pass-threads"};
    }
    // Pin scaling=automatic explicitly (instead of relying on
    // CPLEX's own automatic default).  Functionally identical
    // today — the CPLEX default for `CPX_PARAM_SCAIND` is 0
    // (equilibration scaling; 1 is the aggressive variant) which
    // matches our
    // `SolverScaling::automatic` enum — but making the choice
    // explicit at the gtopt level keeps the value visible in
    // `cplex_*.log` parameter dumps alongside threads/algorithm
    // for post-mortem reading, and locks us in if CPLEX ever
    // shifts its default.  `scaling` is `OptSolverScaling`
    // (std::optional) so `has_value()` is the sentinel.  The default
    // `auto_equilibrated` resolves to `automatic` here too: SDDP / cascade
    // phase LPs carry cut and pin_scale rows gtopt does not equilibrate,
    // where the solver's own scaling still pays (HiGHS 15 % slower and
    // CPLEX kappa 1e8 -> 1e13 with it off; solver_scaling_policy.hpp).
    if (is_auto_solver_scaling(opts.scaling)) {
      opts.scaling = DefaultRef<SolverScaling> {"sddp", "pass-scaling"}.value();
    }
  }

public:
  /** @brief Aperture LP timeout in seconds.
   * @return Aperture timeout in seconds (default 30 s; 0 = no limit)
   */
  [[nodiscard]] constexpr auto sddp_aperture_timeout() const
  {
    return m_options_.sddp_options.aperture_timeout.value_or(
        default_sddp_aperture_timeout);
  }

  /// `SddpOptions::aperture_timeout_barrier_factor` (default 0 = off).
  [[nodiscard]] constexpr auto sddp_aperture_timeout_barrier_factor()
      const noexcept
  {
    return m_options_.sddp_options.aperture_timeout_barrier_factor.value_or(
        default_sddp_aperture_timeout_barrier_factor);
  }

  /// `SddpOptions::aperture_barrier_after_timeouts` (default 0 = off).
  [[nodiscard]] constexpr auto sddp_aperture_barrier_after_timeouts()
      const noexcept
  {
    return m_options_.sddp_options.aperture_barrier_after_timeouts.value_or(
        default_sddp_aperture_barrier_after_timeouts);
  }

  /// `SddpOptions::aperture_timeout_floor` (default 2 s).
  [[nodiscard]] constexpr auto sddp_aperture_timeout_floor() const noexcept
  {
    return m_options_.sddp_options.aperture_timeout_floor.value_or(
        default_sddp_aperture_timeout_floor);
  }

  /// `SddpOptions::aperture_barrier_reset` (default true).
  [[nodiscard]] constexpr auto sddp_aperture_barrier_reset() const noexcept
  {
    return m_options_.sddp_options.aperture_barrier_reset.value_or(
        default_sddp_aperture_barrier_reset);
  }

  /** @brief Whether to save LP files for infeasible apertures.
   * @return false by default (disabled).
   */
  [[nodiscard]] constexpr auto sddp_save_aperture_lp() const
  {
    return m_options_.sddp_options.save_aperture_lp.value_or(
        default_sddp_save_aperture_lp);
  }

  /** @brief Comma-separated SDDP passes whose LP-debug dump is active
   *         when `lp_debug=true`.  Empty / unset defaults to
   *         `"forward,aperture"` (legacy).
   *  @return empty string by default.
   */
  [[nodiscard]] constexpr auto sddp_lp_debug_passes() const -> std::string_view
  {
    if (m_options_.sddp_options.lp_debug_passes.has_value()) {
      return *m_options_.sddp_options.lp_debug_passes;
    }
    return {};
  }

  /** @brief Whether aperture clones bypass the backend's native `clone()`
   *         and are built via `LinearInterface::clone_from_flat()` instead
   *         (manual route, no global mutex).
   *
   * @return ``true`` by default — measured ~2-3× speed-up on the
   *         the large hydrothermal case aperture phase by escaping the global
   *         ``s_global_clone_mutex`` that serialises ``CPXcloneprob``
   *         calls across the SDDP work pool.  Safe under all
   *         ``LowMemoryMode`` settings: the call site falls back to
   *         the native ``clone()`` route automatically when the source
   *         has no snapshot (``has_snapshot_data() == false``), which
   *         is the only condition where the manual route cannot run.
   *         Set to ``false`` to restore the legacy native-clone path.
   */
  /// `sddp_options.release_after_alpha` (default true). Release each low-memory
  /// backend right after alpha registration (false: keep it live until the
  /// post-initialisation sweep, the previous behaviour).
  [[nodiscard]] constexpr bool sddp_release_after_alpha() const noexcept
  {
    return m_options_.sddp_options.release_after_alpha.value_or(
        default_sddp_release_after_alpha);
  }

  /// `sddp_options.share_cell_scales` (default true). Under low_memory =
  /// compress, share the cells' scale metadata between the scenes of a phase
  /// (false: one private copy per cell, the previous behaviour).
  [[nodiscard]] constexpr bool sddp_share_cell_scales() const noexcept
  {
    return m_options_.sddp_options.share_cell_scales.value_or(
        default_sddp_share_cell_scales);
  }

  /// `sddp_options.free_solver_scratch` (default true). Free the CPLEX / Gurobi
  /// / MindOpt copy-out getter scratch after each solve under low_memory = off
  /// (false: keep it, the previous behaviour).
  [[nodiscard]] constexpr bool sddp_free_solver_scratch() const noexcept
  {
    return m_options_.sddp_options.free_solver_scratch.value_or(
        default_sddp_free_solver_scratch);
  }

  /// `sddp_options.setup_honours_stop` (default true).  A stop request
  /// during the SDDP α / state-link setup ends the run before any
  /// iteration (false: the setup, the simulation pass and the output run
  /// first, the previous behaviour).
  [[nodiscard]] constexpr bool sddp_setup_honours_stop() const noexcept
  {
    return m_options_.sddp_options.setup_honours_stop.value_or(
        default_sddp_setup_honours_stop);
  }

  /// `sddp_options.hot_start_cuts_persist` (default true, #768).
  /// The cuts a directory hot start (`--hot-start` / `cut_recovery_mode`
  /// with no `cuts_input_file`) loads enter the SDDP cut store, so the
  /// combined / scene cut files rewritten at the end (`replace`) and the
  /// cascade transition hand-off keep them.  false: the previous behaviour
  /// (installed in the LPs only: dropped from the saved files and from
  /// the next level).
  [[nodiscard]] constexpr bool sddp_hot_start_cuts_persist() const noexcept
  {
    return m_options_.sddp_options.hot_start_cuts_persist.value_or(
        default_sddp_hot_start_cuts_persist);
  }

  /// `sddp_options.release_backends` (default true). Under low_memory_mode =
  /// off, release each solver backend after its solve and rebuild it from an
  /// uncompressed flat-LP snapshot on the next visit, warm-starting from the
  /// saved basis (false: keep every LP live for the whole run, the previous
  /// default). Under compress backends are always released.
  [[nodiscard]] constexpr bool sddp_release_backends() const noexcept
  {
    return m_options_.sddp_options.release_backends.value_or(
        default_sddp_release_backends);
  }

  [[nodiscard]] constexpr auto sddp_aperture_use_manual_clone() const
  {
    return m_options_.sddp_options.aperture_use_manual_clone.value_or(
        default_sddp_aperture_use_manual_clone);
  }

  /// Whether to seed each iteration's first backward aperture from the
  /// previous iteration's first-aperture basis (dual warm start).  Default
  /// false — meaningful for every basis-capable (vertex) mode, i.e. all
  /// `aperture_solve_mode`s except `reduced_cost`.
  [[nodiscard]] constexpr auto sddp_aperture_seed_basis() const
  {
    return m_options_.sddp_options.aperture_seed_basis.value_or(
        default_sddp_aperture_seed_basis);
  }

  /// Whether the warm (basis-resident) aperture re-solves keep solver
  /// presolve on.  Default false (presolve off, the legacy behaviour).
  /// See `SddpOptions::aperture_warm_presolve`.
  [[nodiscard]] constexpr auto sddp_aperture_warm_presolve() const
  {
    return m_options_.sddp_options.aperture_warm_presolve.value_or(
        default_sddp_aperture_warm_presolve);
  }

  /// Whether apertures that give the same LP in a phase are solved once,
  /// with the summed weight.  Default true.  See
  /// `SddpOptions::aperture_dedup`.
  [[nodiscard]] constexpr auto sddp_aperture_dedup() const
  {
    return m_options_.sddp_options.aperture_dedup.value_or(
        default_sddp_aperture_dedup);
  }

  /// Whether the backward pass re-evaluates the volume-dependent LP
  /// coefficients at the forward solution.  Default false (backward uses
  /// the forward LP's coefficients).  See
  /// `SddpOptions::backward_update_lp`.
  [[nodiscard]] constexpr auto sddp_backward_update_lp() const
  {
    return m_options_.sddp_options.backward_update_lp.value_or(
        default_sddp_backward_update_lp);
  }

  /// Handling of a proven-infeasible backward aperture.
  /// Default `feasibility_cut`.  See `SddpOptions::aperture_infeasibility`.
  [[nodiscard]] constexpr auto sddp_aperture_infeasibility() const noexcept
  {
    return m_options_.sddp_options.aperture_infeasibility.value_or(
        default_aperture_infeasibility_mode);
  }

  /// Install aperture feasibility cuts on every scene.  Default false.
  /// See `SddpOptions::aperture_fcut_sharing`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_sharing() const
  {
    return m_options_.sddp_options.aperture_fcut_sharing.value_or(
        default_sddp_aperture_fcut_sharing);
  }

  /// Proven-infeasible drops of an aperture before it switches to
  /// feasibility cuts.  Default 0.  See
  /// `SddpOptions::aperture_fcut_after_drops`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_after_drops() const noexcept
      -> int
  {
    return m_options_.sddp_options.aperture_fcut_after_drops.value_or(
        default_aperture_fcut_after_drops);
  }

  /// Expected cut of a cell with dropped apertures.  Default
  /// `lower_bound`.  See `SddpOptions::aperture_drop_weighting`.
  [[nodiscard]] constexpr auto sddp_aperture_drop_weighting() const noexcept
      -> ApertureDropWeighting
  {
    return m_options_.sddp_options.aperture_drop_weighting.value_or(
        default_aperture_drop_weighting);
  }

  /// Which failed backward apertures get their LP dumped.  Default
  /// `no_cut`.  See `SddpOptions::aperture_failure_dump`.
  [[nodiscard]] constexpr auto sddp_aperture_failure_dump() const noexcept
  {
    return m_options_.sddp_options.aperture_failure_dump.value_or(
        default_aperture_failure_dump);
  }

  /// Aperture-failure dump cap per run.  Default 20.  See
  /// `SddpOptions::aperture_failure_dump_max`.
  [[nodiscard]] constexpr auto sddp_aperture_failure_dump_max() const noexcept
      -> int
  {
    return m_options_.sddp_options.aperture_failure_dump_max.value_or(
        default_aperture_failure_dump_max);
  }

  /// Cuts the forward-infeasibility rollback deletes.  Default `all`.
  [[nodiscard]] constexpr auto sddp_forward_infeas_rollback_scope()
      const noexcept
  {
    return m_options_.sddp_options.forward_infeas_rollback_scope.value_or(
        default_forward_infeas_rollback_scope);
  }

  /// Optimality cut of a cell with feasibility cuts.  Default
  /// Value of an aperture that stays failed.  See
  /// `SddpOptions::aperture_failure_value`.
  [[nodiscard]] constexpr auto sddp_aperture_failure_value() const noexcept
      -> ApertureFailureValue
  {
    return m_options_.sddp_options.aperture_failure_value.value_or(
        default_aperture_failure_value);
  }

  /// `lower_bound`.  See `SddpOptions::aperture_fcut_cell_cut`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_cell_cut() const noexcept
  {
    return m_options_.sddp_options.aperture_fcut_cell_cut.value_or(
        default_aperture_fcut_cell_cut);
  }

  /// `alpha_min` as the per-aperture floor of the probability-preserving
  /// cut.  Default false.  See `SddpOptions::aperture_drop_floor_alpha_min`.
  [[nodiscard]] constexpr auto sddp_aperture_drop_floor_alpha_min()
      const noexcept -> bool
  {
    return m_options_.sddp_options.aperture_drop_floor_alpha_min.value_or(
        default_aperture_drop_floor_alpha_min);
  }

  /// Margin step of repeated aperture feasibility cuts (0 = off).  See
  /// `SddpOptions::aperture_fcut_eps`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_eps() const noexcept -> double
  {
    return m_options_.sddp_options.aperture_fcut_eps.value_or(
        default_aperture_fcut_eps);
  }

  /// Feasibility cuts per aperture under `aperture_fcut_eps > 0`
  /// (-1 = auto = 2·(state variables)).  See
  /// `SddpOptions::aperture_fcut_max_repeats`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_max_repeats() const noexcept
      -> int
  {
    return m_options_.sddp_options.aperture_fcut_max_repeats.value_or(
        default_aperture_fcut_max_repeats);
  }

  /// Repeat tolerance of aperture feasibility cuts.  See
  /// `SddpOptions::aperture_fcut_repeat_tol`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_repeat_tol() const noexcept
      -> double
  {
    return m_options_.sddp_options.aperture_fcut_repeat_tol.value_or(
        default_aperture_fcut_repeat_tol);
  }

  /// Repeat count from which an aperture is dumped (-1 = auto =
  /// floor(state variables / 2) + 1, 0 = off).  See
  /// `SddpOptions::aperture_fcut_dump_after`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_dump_after() const noexcept
      -> int
  {
    return m_options_.sddp_options.aperture_fcut_dump_after.value_or(
        default_aperture_fcut_dump_after);
  }

  /// Infeasible aperture share accepted by the convergence stop (0 =
  /// strict).  See `SddpOptions::aperture_drop_tolerance`.
  [[nodiscard]] constexpr auto sddp_aperture_drop_tolerance() const noexcept
      -> double
  {
    return m_options_.sddp_options.aperture_drop_tolerance.value_or(
        default_aperture_drop_tolerance);
  }

  /// Retry of an abandoned / non-optimal aperture.  Default `numerics`.
  /// See `SddpOptions::aperture_rescue`.
  [[nodiscard]] constexpr auto sddp_aperture_rescue() const noexcept
  {
    return m_options_.sddp_options.aperture_rescue.value_or(
        default_aperture_rescue_mode);
  }

  /// Handling of a timed-out aperture.  Default `elastic`.
  /// See `SddpOptions::aperture_timeout_retry`.
  [[nodiscard]] constexpr auto sddp_aperture_timeout_retry() const noexcept
  {
    return m_options_.sddp_options.aperture_timeout_retry.value_or(
        default_aperture_timeout_retry);
  }

  /// Infeasibility-loop dump threshold (-1 = auto, 0 = off, N > 0 =
  /// explicit).  Default auto.  See `SddpOptions::infeasibility_dump_after`.
  [[nodiscard]] constexpr auto sddp_infeasibility_dump_after() const noexcept
      -> int
  {
    return m_options_.sddp_options.infeasibility_dump_after.value_or(
        default_infeasibility_dump_after);
  }

  /// k of the auto loop threshold ceil(k·M).  Default 1.0.
  [[nodiscard]] constexpr auto sddp_infeasibility_dump_factor() const noexcept
      -> double
  {
    return m_options_.sddp_options.infeasibility_dump_factor.value_or(
        default_infeasibility_dump_factor);
  }

  /// Loop dumps kept per key (first + latest K-1).  Default 3.
  [[nodiscard]] constexpr auto sddp_infeasibility_dump_keep() const noexcept
      -> int
  {
    return m_options_.sddp_options.infeasibility_dump_keep.value_or(
        default_infeasibility_dump_keep);
  }

  /// Size cap of all loop dumps of a run, MiB.  Default 2048.
  [[nodiscard]] constexpr auto sddp_infeasibility_dump_max_mb() const noexcept
      -> int
  {
    return m_options_.sddp_options.infeasibility_dump_max_mb.value_or(
        default_infeasibility_dump_max_mb);
  }

  /// Conflict refiner output in infeasibility-loop dumps.  Default true.
  /// See `SddpOptions::infeasibility_dump_iis`.
  [[nodiscard]] constexpr auto sddp_infeasibility_dump_iis() const noexcept
      -> bool
  {
    return m_options_.sddp_options.infeasibility_dump_iis.value_or(
        default_infeasibility_dump_iis);
  }

  /// Iterations whose aperture re-forward covers phases s-1..s only
  /// (`feasibility_cut_reforward`, PLP DualFactIter).  Default 10.  See
  /// `SddpOptions::aperture_fcut_reduced_iterations`.
  [[nodiscard]] constexpr auto sddp_aperture_fcut_reduced_iterations()
      const noexcept -> int
  {
    return m_options_.sddp_options.aperture_fcut_reduced_iterations.value_or(
        default_aperture_fcut_reduced_iterations);
  }

  /// State links kept in the aggregated forward-pass feasibility cut.
  /// Default `all`.  See
  /// `SddpOptions::feasibility_cut_links`.
  [[nodiscard]] constexpr auto sddp_feasibility_cut_links() const noexcept
      -> FeasibilityCutLinks
  {
    return m_options_.sddp_options.feasibility_cut_links.value_or(
        default_feasibility_cut_links);
  }

  /// Aperture task grouping as configured (`nullopt` = not set; the
  /// default `per_scene` — or the mode implied by the legacy integer
  /// `aperture_chunk_size` — is resolved at SDDPMethod setup by
  /// `resolve_aperture_chunk()`).  See `SddpOptions::aperture_chunk_mode`.
  [[nodiscard]] constexpr auto sddp_aperture_chunk_mode() const noexcept
      -> std::optional<ApertureChunkMode>
  {
    return m_options_.sddp_options.aperture_chunk_mode;
  }

  /// Apertures per task for `aperture_chunk_mode = chunked` (`0` = unset).
  /// When the mode is unset the legacy integer encoding still selects it
  /// (`-1` → per_scene, `1` → per_aperture, `K > 1` → chunked K; `0` →
  /// default per_scene).  See `SddpOptions::aperture_chunk_size`.
  [[nodiscard]] constexpr auto sddp_aperture_chunk_size() const noexcept
  {
    return m_options_.sddp_options.aperture_chunk_size.value_or(
        default_sddp_aperture_chunk_size);
  }

  /// Aperture solve / cut-recovery mode.  Default `warm` (within-chunk
  /// dual-simplex warm chain off the resident basis; with the default
  /// `basis_cross_mode = off` below, the chunk's first aperture is a cold
  /// barrier + crossover anchor).  plp2gtopt also
  /// emits `warm` explicitly.  See `SddpOptions::aperture_solve_mode`.
  [[nodiscard]] constexpr auto sddp_aperture_solve_mode() const noexcept
  {
    return m_options_.sddp_options.aperture_solve_mode.value_or(
        default_sddp_aperture_solve_mode);
  }

  /// Number of dual-shared aperture cuts re-solved exactly under
  /// `aperture_solve_mode = screened` (picked by largest |intercept
  /// correction|).  Ignored by every other mode.  Default
  /// `default_sddp_aperture_screen_count` (2, `sddp_enums.hpp` — the
  /// single source).  See `SddpOptions::aperture_screen_count`.
  [[nodiscard]] constexpr auto sddp_aperture_screen_count() const noexcept
  {
    return m_options_.sddp_options.aperture_screen_count.value_or(
        default_sddp_aperture_screen_count);
  }

  /// Cross-pass simplex-basis warm-start reuse mode.  Default `off`
  /// (changed from `full_cross`, 2026-12): the forward pass is barrier
  /// without crossover and each aperture chain starts from a barrier +
  /// crossover anchor.  Measured on a 2-year national case (CPLEX,
  /// 2 iterations): the `off` default roughly halved the wall time and the
  /// forward solve per iteration; the forward-basis seed of the first
  /// aperture cost ~7.8k (iteration 1) / ~2.6k (iteration 2) dual pivots.
  /// `full_cross` and the other modes stay
  /// selectable.  Convergence-safe either way (cuts are valid vertex duals).
  /// HiGHS exception (perf/highs-hotstart, issue #1076): `build_sddp_options`
  /// upgrades an UNSET value to `full_cross` when the backend is HiGHS —
  /// without a seed HiGHS re-solves every pass cold (`choose` →
  /// IPM+crossover, ~2 s per phase cell on guatemala sddp_plp), so the
  /// cross-pass seed pays off (measured -30..-32 % solver time, identical
  /// convergence); an explicit value, even `off`, always wins.  CPLEX
  /// joined it on 2026-12-19 (perf/sddp-cplex-forward-full-cross): with the
  /// backward chain start seeded from the forward basis under any mode
  /// (`backward_seed_source = auto`), the mode only decides the forward
  /// solve, and the warm dual forward off the backward basis beats the cold
  /// barrier + crossover one with the same bounds
  /// (`solver_defaults_to_full_cross`).
  /// See `SddpOptions::basis_cross_mode` / `BasisCrossMode`.
  [[nodiscard]] constexpr auto sddp_basis_cross_mode() const noexcept
  {
    return m_options_.sddp_options.basis_cross_mode.value_or(
        default_sddp_basis_cross_mode);
  }

  /// Raw (unresolved) ``sddp_options.basis_cross_mode``: distinguishes an
  /// explicit user value — even `off` — from "unset, take the default".
  /// Used by the backend-conditional default of `build_sddp_options`
  /// (HiGHS and CPLEX, `solver_defaults_to_full_cross`); everywhere else
  /// prefer
  /// `sddp_basis_cross_mode()`.
  [[nodiscard]] constexpr auto sddp_basis_cross_mode_raw() const noexcept
      -> const std::optional<BasisCrossMode>&
  {
    return m_options_.sddp_options.basis_cross_mode;
  }

  /// Solver parameter profile of a seeded forward solve (default `warm`:
  /// dual simplex off the seed basis).  See
  /// `SddpOptions::forward_param_profile` / `ForwardParamProfile`.
  [[nodiscard]] constexpr auto sddp_forward_param_profile() const noexcept
  {
    return m_options_.sddp_options.forward_param_profile.value_or(
        default_sddp_forward_param_profile);
  }

  /// `SddpOptions::forward_warm_fallback_ratio`.
  [[nodiscard]] constexpr auto sddp_forward_warm_fallback_ratio() const noexcept
  {
    return m_options_.sddp_options.forward_warm_fallback_ratio.value_or(
        default_sddp_forward_warm_fallback_ratio);
  }

  /// `SddpOptions::backward_seed_source` (default `auto`).
  [[nodiscard]] constexpr auto sddp_backward_seed_source() const noexcept
  {
    return m_options_.sddp_options.backward_seed_source.value_or(
        default_sddp_backward_seed_source);
  }

  /// `SddpOptions::backward_warm_fallback_ratio` (default 0 = off).
  [[nodiscard]] constexpr auto sddp_backward_warm_fallback_ratio()
      const noexcept
  {
    return m_options_.sddp_options.backward_warm_fallback_ratio.value_or(
        default_sddp_backward_warm_fallback_ratio);
  }

  /// Whether the training forward pass crosses over because a (vertex)
  /// simulation pass follows.  Default true; false = interior unless a
  /// vertex is consumed.  See `SddpOptions::forward_crossover_with_simulation`.
  [[nodiscard]] constexpr auto sddp_forward_crossover_with_simulation() const
  {
    return m_options_.sddp_options.forward_crossover_with_simulation.value_or(
        default_sddp_forward_crossover_with_simulation);
  }

  /// Training iteration (per run / per cascade level) from which both
  /// SDDP passes solve with `sddp_algorithm_after_switch()` warm-started
  /// from the saved bases (0 = off, default).  See
  /// `SddpOptions::algorithm_switch_iteration`.
  [[nodiscard]] constexpr auto sddp_algorithm_switch_iteration() const noexcept
      -> int
  {
    return m_options_.sddp_options.algorithm_switch_iteration.value_or(
        default_sddp_algorithm_switch_iteration);
  }

  /// LP algorithm after the switch (default `dual`).  See
  /// `SddpOptions::algorithm_after_switch`.
  [[nodiscard]] constexpr auto sddp_algorithm_after_switch() const noexcept
      -> LPAlgo
  {
    return m_options_.sddp_options.algorithm_after_switch.value_or(
        default_sddp_algorithm_after_switch);
  }

  /// Simulation-vs-training upper bound check (default
  /// `warn_and_unconverge`).  See `SddpOptions::simulation_ub_check`.
  [[nodiscard]] constexpr auto sddp_simulation_ub_check() const noexcept
  {
    return m_options_.sddp_options.simulation_ub_check.value_or(
        default_sddp_simulation_ub_check);
  }

  /**
   * @brief Gets the effective monolithic solver options.
   *
   * Merges the per-method monolithic solver options (if set) with the global
   * solver_options.  Per-method options override the global ones.
   *
   * `barrier_solver` unset or `auto` becomes `hipo` here: the monolithic
   * LPs are the large ones, where the parallel HiPO beats the serial IPX.
   * The SDDP and cascade passes keep `auto` = IPX (#1111).
   *
   * @return Resolved SolverOptions for the monolithic solver
   */
  [[nodiscard]] auto monolithic_solver_options() const -> SolverOptions
  {
    auto opts = m_options_.solver_options;
    if (m_options_.monolithic_options.solver_options.has_value()) {
      opts.merge_pass(*m_options_.monolithic_options.solver_options);
    }
    if (opts.barrier_solver.value_or(
            DefaultRef<BarrierSolver> {"solver", "barrier-solver"})
        == BarrierSolver::automatic)
    {
      opts.barrier_solver = default_monolithic_barrier_solver;
    }
    return opts;
  }

  // ── Monolithic solver accessors ─────────────────────────────────────────

  // Boundary (future-cost) cut settings live on the FutureCost element
  // (`system.future_cost_array`), not here — see `future_cost.hpp`.

  /// Initial-MIP-solution (warm-start) options for the monolithic solver.
  /// Returns the configured `MipStartOptions` or a default (all-unset, i.e.
  /// the feature off) when none was supplied.
  [[nodiscard]] auto mip_start_options() const -> MipStartOptions
  {
    return m_options_.monolithic_options.mip_start.value_or(MipStartOptions {});
  }

  /** @brief IPM of a monolithic solve when `barrier_solver` is `auto` */
  static constexpr DefaultRef<BarrierSolver> default_monolithic_barrier_solver {
      "monolithic",
      "barrier-solver",
  };

  // Default values for SDDP solver settings
  /** @brief Default solver type */
  static constexpr DefaultRef<MethodType> default_method_type {
      "planning",
      "method",
  };
  /** @brief Default cut sharing mode for SDDP */
  static constexpr DefaultRef<CutSharingMode> default_sddp_cut_sharing_mode {
      "sddp",
      "cut-sharing-mode",
  };
  /** @brief Default forward-pass sampling mode (persistent per-scene
   * paths — the historical behaviour; `resampled` opts into the
   * per-phase-boundary probability-weighted re-draw that matches the
   * multicut LB's stagewise-resampled process) */
  static constexpr DefaultRef<ForwardSamplingMode>
      default_sddp_forward_sampling_mode {
          "sddp",
          "forward-sampling-mode",
      };
  /** @brief Default α floor mode after a cut (`auto`: `max(0, box min)`
   * when the future cost is provably ≥ 0) */
  static constexpr DefaultRef<AlphaFloorMode> default_sddp_alpha_floor_mode {
      "sddp",
      "alpha-floor-mode",
  };
  /** @brief Default reported lower bound (`best`: running maximum of the
   * master values) */
  static constexpr DefaultRef<LowerBoundMode> default_sddp_lower_bound_mode {
      "sddp",
      "lower-bound-mode",
  };
  /** @brief Default integer-cut mode (legacy: no strengthening; the
   * `strengthened` mode is the opt-in one-MIP Lagrangian intercept for
   * integer-bearing backward cells — see `IntegerCutsMode`) */
  static constexpr DefaultRef<IntegerCutsMode> default_sddp_integer_cuts_mode {
      "sddp",
      "integer-cuts-mode",
  };
  /** @brief Default async cut-drain mode (symmetric, deterministic) */
  static constexpr DefaultRef<CutDrainMode> default_sddp_cut_drain_mode {
      "sddp",
      "cut-drain-mode",
  };
  /** @brief Default simulation pass after a graceful stop */
  static constexpr DefaultRef<StopSimulationMode>
      default_sddp_stop_simulation_mode {
          "sddp",
          "stop-simulation-mode",
      };
  /** @brief Default handling of a problem without state variables */
  static constexpr DefaultRef<StatelessMode> default_sddp_stateless_mode {
      "sddp",
      "stateless-mode",
  };
  /** @brief Default of the backward-cut dedup */
  static constexpr DefaultRef<CutDedupMode> default_sddp_cut_dedup {
      "sddp",
      "cut-dedup",
  };
  /** @brief Default trust policy of the stop / sentinel files */
  static constexpr DefaultRef<ApiStopAuth> default_sddp_api_stop_auth {
      "sddp",
      "api-stop-auth",
  };
  /** @brief Default file mode of solver_status.json */
  static constexpr DefaultRef<ApiStatusMode> default_sddp_api_status_mode {
      "sddp",
      "api-status-mode",
  };
  /** @brief Default directory for Benders cut files */
  static constexpr DefaultRef<Name> default_sddp_cut_directory {
      "sddp",
      "cut-directory",
  };
  /** @brief Log/trace directory name under `output_directory`, used by
   *         `log_directory()` when `log_directory` is unset */
  static constexpr std::string_view default_log_subdirectory = "logs";
  /** @brief Default for SDDP monitoring API (enabled by default) */
  static constexpr DefaultRef<Bool> default_sddp_api_enabled {
      "sddp",
      "api-enabled",
  };
  /** @brief Default iterations to skip between update_lp dispatches (0 = every
   * iteration, matching PLP behaviour) */
  static constexpr DefaultRef<Int> default_sddp_update_lp_skip {
      "sddp",
      "update-lp-skip",
  };
  /** @brief Default maximum SDDP iterations */
  static constexpr DefaultRef<Int> default_sddp_max_iterations {
      "sddp",
      "max-iterations",
  };
  /** @brief Default maximum SDDP iterations of cascade level 0.
   *
   * Level 0 of a cascade builds the global lower bound from scratch;
   * with no per-level cap and no global iteration budget it needs a
   * larger budget than the plain per-level default.  Applies only when
   * neither ``CascadeLevelMethod::max_iterations`` nor
   * ``CascadeOptions::sddp_options.max_iterations`` is set; any
   * explicit cap wins (#1080). */
  static constexpr DefaultRef<Int> default_sddp_max_iterations_level0 {
      "sddp",
      "max-iterations-level0",
  };
  /** @brief Default minimum iterations before declaring convergence.
   *
   * 1 iteration is the minimum that still lets the convergence check
   * fire on the first solved iter.  Pure SDDP runs that want the
   * 3-iter bootstrap guard (against declaring convergence on iter 0's
   * placeholder LB or iter 1's barely-moved LB) can set
   * ``min_iterations`` higher explicitly; cascade level 0 still does
   * so via ``plp2gtopt`` since the 1-aperture face-value bound there
   * is genuinely noisy.  L1+ inherit a converged envelope and may
   * legitimately exit on their first qualifying iter — leaving the
   * default at 3 forced uninodal to grind two redundant iters past
   * the first time |gap| dropped inside the ceiling (observed on
   * the large hydrothermal case, 2026-05-14). */
  static constexpr DefaultRef<Int> default_sddp_min_iterations {
      "sddp",
      "min-iterations",
  };
  /** @brief Default relative convergence tolerance.
   *
   * 1 % is the industry-standard SDDP/Benders gap target.  Tighter
   * (0.1 % or 0.01 %) is rarely achievable on production hydro/thermal
   * problems and tends to leave the solver running to
   * ``max_iterations``; looser (5 %) is fine for early prototyping. */
  static constexpr DefaultRef<Real> default_sddp_convergence_tol {
      "sddp",
      "convergence-tol",
  };
  /** @brief Default elastic slack penalty (per physical unit, scaled
   *         by `var_scale` per link inside `relax_fixed_state_variable`).
   *
   *         Reduced from 1e3 → 1e2: with the Chinneck IIS filter the
   *         penalty no longer needs to dominate natural generation costs
   *         (~50 $/MWh).  Smaller penalties keep the LP matrix
   *         well-conditioned and reduce `rescale_benders_cut` warnings.
   *         Override via `--set sddp_options.elastic_penalty=<p>` or
   *         the `sddp_options.elastic_penalty` JSON field if a particular
   *         case needs a stronger forcing term. */
  // PLP parity: slack obj = 1.0 flat (osicallsc.cpp:658, objs passed as 0
  // → default 1.0 for every slack).  gtopt's elastic_filter_solve zeroes
  // the clone's original obj and prices slacks at this penalty, so 1.0
  // reproduces PLP's pure Chinneck Phase-1 feasibility LP.
  static constexpr DefaultRef<Real> default_sddp_elastic_penalty {
      "sddp",
      "elastic-penalty",
  };
  // α is a free LP variable (no explicit bounds) — see
  // `sddp_method.cpp::initialize_alpha_variables`.  The
  // `default_sddp_alpha_min` / `default_sddp_alpha_max` constants were
  // removed when the bounds were dropped.
  /** @brief Default cut coefficient epsilon for filtering tiny coefficients.
   *
   * PLP parity: PLP's `FactEPS = 1e-8` (getopts.f:231) is the single
   * tolerance used both as the ray-zero threshold and the dx-filter
   * scale in `osi_lp_get_feasible_cut` (osicallsc.cpp:723,727).  We
   * use the same value as `cut_coeff_eps` — the tighter 1e-8 lets
   * weakly-coupled links survive the filter (1e-6 would drop them
   * silently on large-trial-value cases).  Academic / toy fixtures
   * can raise this via JSON if they need the looser legacy 1e-6.
   */
  static constexpr DefaultRef<Real> default_sddp_cut_coeff_eps {
      "sddp",
      "cut-coeff-eps",
  };
  /** @brief Default elastic filter mode.
   *
   *  Set to `elastic_recursive` — the canonical SDDP feasibility cut
   *  (Van Slyke & Wets 1969 L-shaped; Füllner & Rebennack 2025 §17.1
   *  recursive multistage extension).  Built from this LP's OWN
   *  elastic Phase-1 duals (elastic-filter certificates) — no solver
   *  infeasibility-ray API — so the cut is a provably valid supporting
   * hyperplane of the feasibility region (removes only infeasible states, never
   *  a feasible one), which is the property that guarantees SDDP
   *  convergence.  On the 2-yr Maule/Laja parity case it is the
   *  fastest of the working modes by deterministic ticks (8.44M vs
   *  chinneck/iis 12.5M, −32%) at equal solution quality
   *  (see `test_elastic_recursive_cuts.cpp`).
   *
   *  Other modes remain available explicitly:
   *  `state_repair` (alias `plp`) — PLP AgrElastici single-variable
   *  cuts, for bit-faithful PLP replication; `chinneck` (alias `iis`)
   *  — Chinneck IIS elastic filter, marginally tighter cuts at higher
   *  cost.  `single_cut` / `multi_cut` are the legacy row-dual modes
   *  and are NOT recommended (they did not converge on the parity
   *  cascade). */
  static constexpr DefaultRef<ElasticFilterMode> default_sddp_elastic_mode {
      "sddp",
      "elastic-mode",
  };
  /** @brief Default PLP FactEPS tolerance for `elastic_mode =
   *         state_repair` (alias plp) and `elastic_recursive`.
   *
   *  Mirrors PLP's `FactEPS` compiled default (getopts.f:231 = 1e-8;
   *  the CEN production runs override it to 1e-10 via PLP_FACTEPS).
   *  Consumed by the PLP-exact feasibility-cut builder
   *  (`build_plp_feasibility_cuts`) and by the recursive builder
   *  (`build_elastic_recursive_cut`). */
  static constexpr DefaultRef<Real> default_sddp_fact_eps {
      "sddp",
      "fact-eps",
  };
  /** @brief Default PLP FactMXC solve-cycle cap for `elastic_mode =
   *         state_repair` (alias plp) and `elastic_recursive`.
   *
   *  500 matches the CEN production runs' PLP_FACTMXC setting (PLP's
   *  compiled default is 5000).  Caps solve cycles per (scene, phase)
   *  LP within one forward pass; exceeding it declares the scene
   *  infeasible for the iteration. */
  static constexpr DefaultRef<Int> default_sddp_fact_max_cycles {
      "sddp",
      "fact-max-cycles",
  };
  /** @brief Default multi_cut threshold (auto-switch after this many
   *         cumulative forward-pass infeasibilities at a phase).
   *
   *         Counter is persistent across iterations (no reset on
   *         successful solves), so the threshold counts *total* fcut
   *         events at a (scene, phase), not consecutive ones.  Reduced
   *         Default: 100.  Under `ElasticFilterMode::chinneck` (the
   *         gtopt default), the IIS-filtered fcut alone is usually
   *         enough to cut off the bad trial over subsequent
   *         iterations.  `build_multi_cuts` can install
   *         `source_col {<=,>=} dep_val_phys` bound cuts whose RHS
   *         (`dep_val_phys` from the Chinneck Phase-1 LP) may exceed
   *         the source phase's physically reachable set, making the
   *         master LP infeasible (observed on the large hydrothermal case:
   *         reservoir mcut required end-of-phase energy ≥ 330.33 with
   *         a physical cap of ~207.78 + limited inflow).  Raising the
   *         threshold defers the risky bound cuts until many
   *         infeasibility events have accumulated at the same (scene,
   *         phase), signalling that the fcut alone is not sufficient. */
  static constexpr DefaultRef<int> default_sddp_multi_cut_threshold {
      "sddp",
      "multi-cut-threshold",
  };
  /** @brief Default stationary-gap tolerance.
   *
   * "Gap stopped moving" threshold — gap_change < tol means the gap is
   * stationary.  Tighter than ``convergence_tol`` (0.5 % vs 1 %) so
   * the safety net only fires when the gap has *clearly* stalled, not
   * while it is still trending. */
  static constexpr DefaultRef<Real> default_sddp_stationary_tol {
      "sddp",
      "stationary-tol",
  };
  /** @brief Default look-back window for stationary gap check (one
   * season). */
  static constexpr DefaultRef<Int> default_sddp_stationary_window {
      "sddp",
      "stationary-window",
  };
  /** @brief Default confidence level for statistical convergence.
   *
   * 0.0 (DISABLED) — the statistical CI test (PLP-style ``UB - LB <=
   * z·σ``) is opt-in.  Under heterogeneous-scene scatter (σ ≈ 50 % of
   * mean on Maule-type large cases) z·σ trivially exceeds the absolute gap at
   * 25 % relative, declaring premature convergence.  Set to 0.95 to
   * enable the standard 95 % CI test, or 0.50 for a tighter narrow-CI
   * variant. */
  static constexpr DefaultRef<Real> default_sddp_convergence_confidence {
      "sddp",
      "convergence-confidence",
  };
  /** @brief Default LB stall tolerance of the ``ub_lb`` stationary
   * stop: the current UB must stop moving (``stationary_tol``) while the
   * LB need only be moderately stationary (``lb_change < max(
   * stationary_tol, stationary_lb_tol)``, default 2 %).  The UB-LB gap
   * is not a stop criterion. */
  static constexpr DefaultRef<Real> default_sddp_stationary_lb_tol {
      "sddp",
      "stationary-lb-tol",
  };
  /** @brief Default of ``stationary_stop_with_fcuts``: aperture
   * feasibility cuts of the iteration do not refuse a stationary stop. */
  static constexpr DefaultRef<Bool> default_sddp_stationary_stop_with_fcuts {
      "sddp",
      "stationary-stop-with-fcuts",
  };
  /** @brief Default signed gap floor for the stationary stop (-1e30 =
   * off: a negative gap is expected with cuts from a different system).  -0.05
   * refuses a ΔUB-stationary stop with LB more than 5 % above UB (cuts that
   * overestimate this system's future cost, e.g. a hot start from a base
   * without a new unit). */
  static constexpr DefaultRef<Real> default_sddp_stationary_gap_floor {
      "sddp",
      "stationary-gap-floor",
  };
  /** @brief Default signal watched by the stationary stop: ``ub_lb``
   * (stop when the current UB stops moving AND the LB is moderately
   * stationary, ``stationary_lb_tol``); ``ub_best_lb`` / ``ub_best`` /
   * ``ub`` keep the earlier rules. */
  static constexpr DefaultRef<StationaryBound> default_sddp_stationary_bound {
      "sddp",
      "stationary-bound",
  };
  /** @brief Default best-UB eligibility filter: ``none`` (raw minimum
   * over every iteration); ``clean`` skips outlier iterations (#975). */
  static constexpr DefaultRef<UbBestFilter>
      default_sddp_stationary_ub_best_filter {
          "sddp",
          "stationary-ub-best-filter",
      };
  /** @brief Default largest effective gap of a best-UB eligible
   * iteration under ``stationary_ub_best_filter = clean`` (0.10). */
  static constexpr DefaultRef<Real> default_sddp_stationary_ub_best_max_gap {
      "sddp",
      "stationary-ub-best-max-gap",
  };
  /** @brief Default stationary-window scope of a cascade level:
   * ``cumulative`` (seeded previous-level iterations count). */
  static constexpr DefaultRef<StationaryWindowScope>
      default_sddp_stationary_window_scope {
          "sddp",
          "stationary-window-scope",
      };
  /** @brief Default of ``cut_sharing_sync``: ``barrier``. */
  static constexpr DefaultRef<CutSharingSync> default_sddp_cut_sharing_sync {
      "sddp",
      "cut-sharing-sync",
  };
  /** @brief Default of ``exchangeability_check``: ``input``. */
  static constexpr DefaultRef<ExchangeabilityCheck>
      default_sddp_exchangeability_check {
          "sddp",
          "exchangeability-check",
      };
  /** @brief Default of ``shared_root_phase``: ``off``. */
  static constexpr DefaultRef<SharedRootPhase> default_sddp_shared_root_phase {
      "sddp",
      "shared-root-phase",
  };
  /** @brief Default of the cut-validity oracle: ``off``. */
  static constexpr DefaultRef<CutAuditOracleMode>
      default_sddp_cut_audit_oracle {
          "sddp",
          "cut-audit-oracle",
      };
  /** @brief Default consecutive-structural-failures threshold before a
   * scene is marked terminal.  See
   * ``SDDPMethod::SceneRetryState::terminal`` and
   * ``SDDPOptions::terminal_failure_threshold`` for the full story. */
  static constexpr DefaultRef<Int> default_sddp_terminal_failure_threshold {
      "sddp",
      "terminal-failure-threshold",
  };
  /** @brief Default for the scene-level fail-stop forward pass.
   *
   *  true (the new default) — when an infeasible phase emits an fcut
   *  on its predecessor, stop the scene's forward pass for the
   *  current iteration.  The next iteration restarts from p1 with
   *  the freshly accumulated cuts.
   *
   *  false — restore the legacy PLP-style backtracking cascade:
   *  decrement `phase_idx` after installing the fcut and re-solve
   *  p-1 in the same forward pass, recursing back through phases
   *  until a feasible point is reached or `forward_max_attempts`
   *  is exhausted. */
  // Default flipped 2026-04-29: every cascade-style test in the suite
  // had to override the prior `true` default with `false`, indicating
  // the option's `true` semantics ("install one fcut + exit scene
  // for this iteration") was at odds with users' intuitive expectation
  // that ``forward_fail_stop = true`` should mean "give up only when
  // the scene is *truly* unrecoverable" — i.e., when the cascade
  // reaches phase 0 / 1 with no recovery, or the elastic filter
  // returns no cuts.  Defaulting to `false` (PLP-style backtracking
  // cascade) aligns the most common use case with the natural
  // intuition.  Production callers that wanted the per-iteration
  // accumulation strategy can still opt in by setting
  // ``forward_fail_stop = true`` explicitly.
  static constexpr DefaultRef<Bool> default_sddp_forward_fail_stop {
      "sddp",
      "forward-fail-stop",
  };

  /// No-progress stop of the backtracking forward pass — see
  /// `SDDPOptions::forward_no_progress_stop` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_forward_no_progress_stop {
      "sddp",
      "forward-no-progress-stop",
  };

  /// Tolerance snap of a no-progress backtrack — see
  /// `SDDPOptions::forward_snap_tol` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_forward_snap_tol {
      "sddp",
      "forward-snap-tol",
  };

  /// Forward tolerance accept, solver-tolerance factor k — see
  /// `SDDPOptions::forward_tolerance_factor` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_forward_tolerance_factor {
      "sddp",
      "forward-tolerance-factor",
  };

  /// Forward tolerance accept, roundoff factor c — see
  /// `SDDPOptions::forward_roundoff_factor` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_forward_roundoff_factor {
      "sddp",
      "forward-roundoff-factor",
  };

  /// Inward safety margin of forward feasibility cuts — see
  /// `SDDPOptions::fcut_inward_margin` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_fcut_inward_margin {
      "sddp",
      "fcut-inward-margin",
  };

  /// Valid per-state multi_cut bounds — see
  /// `SDDPOptions::multi_cut_projection` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_multi_cut_projection {
      "sddp",
      "multi-cut-projection",
  };

  /// Deepest aggregated feasibility cut — see `SDDPOptions::fcut_deepen`
  /// in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_fcut_deepen {
      "sddp",
      "fcut-deepen",
  };

  /// Skip forward fcut rows an installed fcut implies — see
  /// `SDDPOptions::fcut_skip_implied` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_fcut_skip_implied {
      "sddp",
      "fcut-skip-implied",
  };
  /// Cut sign check after each backward pass — see
  /// `SDDPOptions::cut_sign_check` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_cut_sign_check {
      "sddp",
      "cut-sign-check",
  };
  /// Box limit of new fcut rows — see `SDDPOptions::fcut_box_check`.
  static constexpr DefaultRef<FcutBoxMode> default_sddp_fcut_box_check {
      "sddp",
      "fcut-box-check",
  };
  /// Elastic second pass — see `SDDPOptions::elastic_second_pass`.
  static constexpr DefaultRef<ElasticSecondPass>
      default_sddp_elastic_second_pass {
          "sddp",
          "elastic-second-pass",
      };
  /// Forward elastic acceptance — see
  /// `SDDPOptions::forward_accept_elastic`.
  static constexpr DefaultRef<ForwardAcceptElastic>
      default_sddp_forward_accept_elastic {
          "sddp",
          "forward-accept-elastic",
      };
  /// Elastic clone algorithm — see `SDDPOptions::elastic_algorithm`.
  static constexpr DefaultRef<ElasticAlgorithm> default_sddp_elastic_algorithm {
      "sddp",
      "elastic-algorithm",
  };

  /// Energy share of the elastic slack price — see
  /// `SDDPOptions::elastic_energy_alpha` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_elastic_energy_alpha {
      "sddp",
      "elastic-energy-alpha",
  };
  /// Box-edge dual stripping of elastic feasibility cuts — see
  /// `SDDPOptions::fcut_strip_edge_duals` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_fcut_strip_edge_duals {
      "sddp",
      "fcut-strip-edge-duals",
  };
  /// Cost factor of the elastic slacks on installed fcut rows — see
  /// `SDDPOptions::fcut_slack_cost_factor` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_fcut_slack_cost_factor {
      "sddp",
      "fcut-slack-cost-factor",
  };
  /// Consumed edge-nudge shrink — see
  /// `SDDPOptions::fcut_edge_nudge_shrink` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_fcut_edge_nudge_shrink {
      "sddp",
      "fcut-edge-nudge-shrink",
  };
  /// Box-edge dual handling — see `SDDPOptions::fcut_edge_dual_mode`.
  static constexpr DefaultRef<FcutEdgeDualMode>
      default_sddp_fcut_edge_dual_mode {
          "sddp",
          "fcut-edge-dual-mode",
      };
  /// Multicut broadcast onto the source scene too — see
  /// `SDDPOptions::share_cut_own_scene` (#961)
  static constexpr DefaultRef<Bool> default_sddp_share_cut_own_scene {
      "sddp",
      "share-cut-own-scene",
  };

  /// Relative cut-coefficient threshold — see
  /// `SDDPOptions::cut_coeff_rel_eps` in `sddp_types.hpp`.
  static constexpr DefaultRef<Real> default_sddp_cut_coeff_rel_eps {
      "sddp",
      "cut-coeff-rel-eps",
  };

  /// Validity-preserving cut-coefficient drop — see
  /// `SDDPOptions::cut_coeff_safe_drop` in `sddp_types.hpp`.
  static constexpr DefaultRef<Bool> default_sddp_cut_coeff_safe_drop {
      "sddp",
      "cut-coeff-safe-drop",
  };

  /// Per-scene rollback default — see `SDDPOptions::forward_infeas_rollback`
  /// in `sddp_types.hpp` for full semantics.  Flipped to `true`
  /// 2026-04-30 (plan step 6) after one full the large hydrothermal case run
  /// confirmed the feature does not regress legacy paths: every
  /// pre-existing test that doesn't produce a real
  /// `scene_feasible[s] == 0` outcome stays a no-op under the
  /// rollback hook + stall guard, and the stall guard's "no
  /// recovery path" abort only fires when ALL previously-failed
  /// scenes saw zero new cuts since their last failure (a strict
  /// improvement over the legacy "spin until max_iterations" loop).
  /// Callers that want the legacy behaviour can still opt out by
  /// setting `sddp.forward_infeas_rollback: false` in JSON.
  static constexpr DefaultRef<Bool> default_sddp_forward_infeas_rollback {
      "sddp",
      "forward-infeas-rollback",
  };

  /// Re-solve target phase t LP at v̂_{t-1} before extracting cut data.
  /// Default `true` (textbook one-iter-tight SDDP cuts that propagate
  /// through all phases in one pass).  Set `false` per case in JSON to
  /// fall back to the cheaper forward-cached cut data.  See
  /// `SDDPOptions::backward_resolve_target` for the cost trade-off.
  static constexpr DefaultRef<Bool> default_sddp_backward_resolve_target {
      "sddp",
      "backward-resolve-target",
  };

  /// Default for `SddpOptions::aperture_cut_resolve`: skip the post-cut
  /// source re-solve on the aperture path (PLP parity, saves one LP
  /// solve per backward step).
  static constexpr DefaultRef<Bool> default_sddp_aperture_cut_resolve {
      "sddp",
      "aperture-cut-resolve",
  };

  // Built-in defaults that had no named constant earlier.
  static constexpr DefaultRef<Real> default_sddp_aperture_timeout {
      "sddp",
      "aperture-timeout",
  };
  static constexpr DefaultRef<Bool> default_sddp_save_aperture_lp {
      "sddp",
      "save-aperture-lp",
  };
  static constexpr DefaultRef<Bool> default_sddp_release_after_alpha {
      "sddp",
      "release-after-alpha",
  };
  static constexpr DefaultRef<Bool> default_sddp_share_cell_scales {
      "sddp",
      "share-cell-scales",
  };
  static constexpr DefaultRef<Bool> default_sddp_free_solver_scratch {
      "sddp",
      "free-solver-scratch",
  };
  static constexpr DefaultRef<Bool> default_sddp_setup_honours_stop {
      "sddp",
      "setup-honours-stop",
  };
  static constexpr DefaultRef<Bool> default_sddp_hot_start_cuts_persist {
      "sddp",
      "hot-start-cuts-persist",
  };
  static constexpr DefaultRef<Bool> default_sddp_release_backends {
      "sddp",
      "release-backends",
  };
  static constexpr DefaultRef<Bool> default_sddp_aperture_use_manual_clone {
      "sddp",
      "aperture-use-manual-clone",
  };
  static constexpr DefaultRef<Bool> default_sddp_aperture_seed_basis {
      "sddp",
      "aperture-seed-basis",
  };
  static constexpr DefaultRef<Bool> default_sddp_aperture_warm_presolve {
      "sddp",
      "aperture-warm-presolve",
  };
  static constexpr DefaultRef<Bool> default_sddp_aperture_dedup {
      "sddp",
      "aperture-dedup",
  };
  static constexpr DefaultRef<Bool> default_sddp_backward_update_lp {
      "sddp",
      "backward-update-lp",
  };
  static constexpr DefaultRef<Bool> default_sddp_aperture_fcut_sharing {
      "sddp",
      "aperture-fcut-sharing",
  };
  static constexpr DefaultRef<Int> default_sddp_aperture_chunk_size {
      "sddp",
      "aperture-chunk-size",
  };
  static constexpr DefaultRef<ApertureSolveMode>
      default_sddp_aperture_solve_mode {
          "sddp",
          "aperture-solve-mode",
      };
  static constexpr DefaultRef<BasisCrossMode> default_sddp_basis_cross_mode {
      "sddp",
      "basis-cross-mode",
  };
  static constexpr DefaultRef<ForwardParamProfile>
      default_sddp_forward_param_profile {
          "sddp",
          "forward-param-profile",
      };
  static constexpr DefaultRef<BackwardSeedSource>
      default_sddp_backward_seed_source {
          "sddp",
          "backward-seed-source",
      };
  static constexpr DefaultRef<Bool>
      default_sddp_forward_crossover_with_simulation {
          "sddp",
          "forward-crossover-with-simulation",
      };
  static constexpr DefaultRef<int> default_sddp_algorithm_switch_iteration {
      "sddp",
      "algorithm-switch-iteration",
  };
  static constexpr DefaultRef<LPAlgo> default_sddp_algorithm_after_switch {
      "sddp",
      "algorithm-after-switch",
  };
  static constexpr DefaultRef<SimulationUbCheck>
      default_sddp_simulation_ub_check {
          "sddp",
          "simulation-ub-check",
      };
  static constexpr DefaultRef<Int> default_sddp_backward_max_fallbacks {
      "sddp",
      "backward-max-fallbacks",
  };
  static constexpr DefaultRef<Real> default_sddp_scale_alpha {
      "sddp",
      "scale-alpha",
  };
  static constexpr DefaultRef<Bool> default_sddp_save_per_iteration {
      "sddp",
      "save-per-iteration",
  };
  static constexpr DefaultRef<Bool> default_sddp_simulation_mode {
      "sddp",
      "simulation-mode",
  };
  static constexpr DefaultRef<Bool> default_sddp_fcut_log {
      "sddp",
      "fcut-log",
  };
  static constexpr DefaultRef<Int> default_sddp_max_cuts_per_phase {
      "sddp",
      "max-cuts-per-phase",
  };
  static constexpr DefaultRef<Int> default_sddp_cut_prune_interval {
      "sddp",
      "cut-prune-interval",
  };
  static constexpr DefaultRef<Real> default_sddp_prune_dual_threshold {
      "sddp",
      "prune-dual-threshold",
  };
  static constexpr DefaultRef<Bool> default_sddp_single_cut_storage {
      "sddp",
      "single-cut-storage",
  };
  static constexpr DefaultRef<Int> default_sddp_max_stored_cuts {
      "sddp",
      "max-stored-cuts",
  };
  /** @brief Default of the dominated-cut filter (#1077) */
  static constexpr DefaultRef<CutFilterMode> default_sddp_cut_filter_mode {
      "sddp",
      "cut-filter-mode",
  };
  static constexpr DefaultRef<Int> default_sddp_cut_filter_interval {
      "sddp",
      "cut-filter-interval",
  };
  static constexpr DefaultRef<Int> default_sddp_cut_filter_keep_recent_iters {
      "sddp",
      "cut-filter-keep-recent-iters",
  };
  static constexpr DefaultRef<Int> default_sddp_cut_filter_min_cell_cuts {
      "sddp",
      "cut-filter-min-cell-cuts",
  };
  static constexpr DefaultRef<Real> default_sddp_cut_filter_tol {
      "sddp",
      "cut-filter-tol",
  };
  static constexpr DefaultRef<CompressionCodec> default_sddp_memory_codec {
      "sddp",
      "memory-codec",
  };
  static constexpr DefaultRef<Bool> default_sddp_memory_checksum {
      "sddp",
      "memory-checksum",
  };
  static constexpr DefaultRef<Int> default_sddp_max_async_spread {
      "sddp",
      "max-async-spread",
  };
  static constexpr DefaultRef<Real> default_sddp_pool_memory_limit_mb {
      "sddp",
      "pool-memory-limit-mb",
  };
  static constexpr DefaultRef<ConvergenceMode> default_sddp_convergence_mode {
      "sddp",
      "convergence-mode",
  };
  static constexpr DefaultRef<HotStartMode> default_sddp_cut_recovery_mode {
      "sddp",
      "cut-recovery-mode",
  };
  static constexpr DefaultRef<RecoveryMode> default_sddp_recovery_mode {
      "sddp",
      "recovery-mode",
  };
  static constexpr DefaultRef<Real> default_sddp_pool_cpu_factor {
      "sddp",
      "pool-cpu-factor",
  };
  static constexpr DefaultRef<Real> default_build_pool_cpu_factor {
      "sddp",
      "build-pool-cpu-factor",
  };
  static constexpr DefaultRef<ApertureSelectionMode>
      default_sddp_aperture_selection_mode {
          "sddp",
          "aperture-selection-mode",
      };
  static constexpr DefaultRef<ApertureOrder> default_sddp_aperture_order {
      "sddp",
      "aperture-order",
  };
  static constexpr DefaultRef<ApertureSolveOrder>
      default_sddp_aperture_solve_order {
          "sddp",
          "aperture-solve-order",
      };
  static constexpr DefaultRef<DependentHydrologyMode>
      default_sddp_dependent_hydrology_mode {
          "sddp",
          "dependent-hydrology-mode",
      };
  static constexpr DefaultRef<LowMemoryMode> default_sddp_low_memory_mode {
      "sddp",
      "low-memory-mode",
  };
  static constexpr DefaultRef<Bool> default_cascade_write_level_outputs {
      "cascade",
      "write-level-outputs",
  };
  static constexpr DefaultRef<Bool> default_cascade_reenter_changed_levels {
      "cascade",
      "reenter-changed-levels",
  };
  static constexpr DefaultRef<Bool> default_cascade_lazy_base_build {
      "cascade",
      "lazy-base-build",
  };

  /**
   * @brief Gets the SDDP cut sharing mode as a string name
   * @return The cut sharing mode name
   */
  [[nodiscard]] auto sddp_cut_sharing_mode() const -> std::string_view
  {
    return enum_name(sddp_cut_sharing_mode_enum());
  }

  /**
   * @brief Gets the SDDP cut sharing mode as a typed enum
   * @return The CutSharingMode enum value
   */
  [[nodiscard]] constexpr auto sddp_cut_sharing_mode_enum() const
      -> CutSharingMode
  {
    return m_options_.sddp_options.cut_sharing_mode.value_or(
        default_sddp_cut_sharing_mode);
  }

  /// Scene → Markov-state assignment for `cut_sharing_mode = markov`
  /// (`SddpOptions::markov_states`).  Empty when unset.
  /// Strengthened-cut Lagrangian MIP time limit as given (nullopt =
  /// historical default rule, see `SDDPOptions`).
  [[nodiscard]] constexpr auto sddp_strengthened_mip_time_limit() const
      -> OptReal
  {
    return m_options_.sddp_options.strengthened_mip_time_limit;
  }

  [[nodiscard]] auto sddp_markov_states() const -> std::vector<int>
  {
    return m_options_.sddp_options.markov_states.value_or(Array<int> {});
  }

  /// Row-major M×M Markov transition matrix for
  /// `cut_sharing_mode = markov` (`SddpOptions::markov_transition`).
  /// Empty when unset.
  [[nodiscard]] auto sddp_markov_transition() const -> std::vector<double>
  {
    return m_options_.sddp_options.markov_transition.value_or(Array<double> {});
  }

  /**
   * @brief Gets the SDDP integer-cut mode as a typed enum
   * @return The IntegerCutsMode enum value
   */
  [[nodiscard]] constexpr auto sddp_integer_cuts_mode_enum() const
      -> IntegerCutsMode
  {
    return m_options_.sddp_options.integer_cuts_mode.value_or(
        default_sddp_integer_cuts_mode);
  }

  // (The string-form `sddp_forward_sampling_mode()` accessor was
  // removed 2026-07-08 — it had zero callers; use
  // `enum_name(sddp_forward_sampling_mode_enum())` at a use site.)

  /**
   * @brief Gets the SDDP forward sampling mode as a typed enum
   * @return The ForwardSamplingMode enum value
   */
  [[nodiscard]] constexpr auto sddp_forward_sampling_mode_enum() const
      -> ForwardSamplingMode
  {
    return m_options_.sddp_options.forward_sampling_mode.value_or(
        default_sddp_forward_sampling_mode);
  }

  /**
   * @brief Get the resolved cut-drain mode for the async SDDP path.
   *
   * Default is `CutDrainMode::iteration` (symmetric, run-to-run
   * deterministic).  See `CutDrainMode` in `sddp_enums.hpp` for the
   * full rationale and the comparison against `count` (legacy
   * asymmetric) and `all` (no truncation).
   */
  [[nodiscard]] constexpr auto sddp_cut_drain_mode() const -> CutDrainMode
  {
    return m_options_.sddp_options.cut_drain_mode.value_or(
        default_sddp_cut_drain_mode);
  }

  /// Resolved `stop_simulation_mode` (default `no_backtrack`, see
  /// `StopSimulationMode` in `sddp_enums.hpp`).
  [[nodiscard]] constexpr auto sddp_stop_simulation_mode() const
      -> StopSimulationMode
  {
    return m_options_.sddp_options.stop_simulation_mode.value_or(
        default_sddp_stop_simulation_mode);
  }

  /// Resolved `stateless_mode` (default `auto`, see `StatelessMode` in
  /// `sddp_enums.hpp`).
  [[nodiscard]] constexpr auto sddp_stateless_mode() const -> StatelessMode
  {
    return m_options_.sddp_options.stateless_mode.value_or(
        default_sddp_stateless_mode);
  }

  /// Resolved `cut_dedup` (default `stateless`, see `CutDedupMode`).
  [[nodiscard]] constexpr auto sddp_cut_dedup() const -> CutDedupMode
  {
    return m_options_.sddp_options.cut_dedup.value_or(default_sddp_cut_dedup);
  }

  /// Resolved `api_stop_auth` (default `owner`, see `ApiStopAuth`).
  [[nodiscard]] constexpr auto sddp_api_stop_auth() const -> ApiStopAuth
  {
    return m_options_.sddp_options.api_stop_auth.value_or(
        default_sddp_api_stop_auth);
  }

  /// Resolved `api_status_mode` (default `owner`, see `ApiStatusMode`).
  [[nodiscard]] constexpr auto sddp_api_status_mode() const -> ApiStatusMode
  {
    return m_options_.sddp_options.api_status_mode.value_or(
        default_sddp_api_status_mode);
  }

  /**
   * @brief Gets the cut directory for SDDP cut files, using default if not set
   * @return The cut directory path
   */
  [[nodiscard]] constexpr auto sddp_cut_directory() const
  {
    return m_options_.sddp_options.cut_directory.value_or(
        default_sddp_cut_directory);
  }

  /**
   * @brief Gets the log directory for log/trace files.
   *
   * When `log_directory` is explicitly set in the JSON / CLI, that value is
   * used as-is.  Otherwise the default is `output_directory + "/logs"` so
   * that all solver output (results, cuts, logs) is consolidated under a
   * single root directory.
   *
   * @return The log directory path (global — used by both monolithic and SDDP)
   */
  [[nodiscard]] auto log_directory() const -> std::string
  {
    if (m_options_.log_directory.has_value()) {
      return m_options_.log_directory.value();
    }
    return (std::filesystem::path(output_directory())
            / default_log_subdirectory)
        .string();
  }

  /**
   * @brief Gets the SDDP monitoring API enabled flag, using default if not set
   * @return Whether the SDDP monitoring API is enabled (default: true)
   */
  [[nodiscard]] constexpr auto sddp_api_enabled() const
  {
    return m_options_.sddp_options.api_enabled.value_or(
        default_sddp_api_enabled);
  }

  /**
   * @brief Gets the global update_lp skip count
   * @return Number of SDDP iterations to skip between update_lp dispatches
   */
  [[nodiscard]] constexpr auto sddp_update_lp_skip() const
  {
    return m_options_.sddp_options.update_lp_skip.value_or(
        default_sddp_update_lp_skip);
  }

  /**
   * @brief Gets the maximum SDDP iterations
   * @return Maximum number of forward/backward iterations (default: 100)
   */
  [[nodiscard]] constexpr auto sddp_max_iterations() const
  {
    return m_options_.sddp_options.max_iterations.value_or(
        default_sddp_max_iterations);
  }

  /**
   * @brief Gets the minimum SDDP iterations before convergence
   * @return Minimum iterations before convergence (default: 2)
   */
  [[nodiscard]] constexpr auto sddp_min_iterations() const
  {
    return m_options_.sddp_options.min_iterations.value_or(
        default_sddp_min_iterations);
  }

  /**
   * @brief Gets the SDDP convergence tolerance
   * @return Relative gap tolerance for convergence (default: 1e-4)
   */
  [[nodiscard]] constexpr auto sddp_convergence_tol() const
  {
    return m_options_.sddp_options.convergence_tol.value_or(
        default_sddp_convergence_tol);
  }

  /**
   * @brief Gets the elastic slack penalty
   * @return Penalty for elastic slack variables (default: 1e6)
   */
  [[nodiscard]] constexpr auto sddp_elastic_penalty() const
  {
    return m_options_.sddp_options.elastic_penalty.value_or(
        default_sddp_elastic_penalty);
  }

  /**
   * @brief Gets the scale divisor for future cost variable α
   * @return α scale divisor (default: 1000, analogous to PLP varphi scale)
   */
  /// Returns the user-provided scale_alpha, or 0 for auto-scale
  /// (computed at runtime as max state-variable var_scale).
  [[nodiscard]] constexpr auto sddp_scale_alpha() const
  {
    return m_options_.sddp_options.scale_alpha.value_or(
        default_sddp_scale_alpha);
  }

  /// α floor mode after a cut (`sddp_options.alpha_floor_mode`).
  [[nodiscard]] constexpr auto sddp_alpha_floor_mode() const -> AlphaFloorMode
  {
    return m_options_.sddp_options.alpha_floor_mode.value_or(
        default_sddp_alpha_floor_mode);
  }

  /// Reported lower bound mode (`sddp_options.lower_bound_mode`).
  [[nodiscard]] constexpr auto sddp_lower_bound_mode() const -> LowerBoundMode
  {
    return m_options_.sddp_options.lower_bound_mode.value_or(
        default_sddp_lower_bound_mode);
  }

  /// Optional universal α floor (`sddp_options.alpha_min`), unset = none.
  [[nodiscard]] constexpr auto sddp_alpha_min() const -> OptReal
  {
    return m_options_.sddp_options.alpha_min;
  }

  /**
   * @brief Whether to save cuts after each iteration (default: true)
   */
  [[nodiscard]] constexpr auto sddp_save_per_iteration() const
  {
    return m_options_.sddp_options.save_per_iteration.value_or(
        default_sddp_save_per_iteration);
  }

  /**
   * @brief Whether the forward pass fail-stops at the scene level
   *        instead of cascading backward through phases (default: true).
   * @return true if scene-level fail-stop is enabled.
   */
  [[nodiscard]] constexpr auto sddp_forward_fail_stop() const
  {
    return m_options_.sddp_options.forward_fail_stop.value_or(
        default_sddp_forward_fail_stop);
  }

  /**
   * @brief Whether a forward backtrack that makes no progress declares
   *        the scene infeasible (default: true).
   */
  [[nodiscard]] constexpr auto sddp_forward_no_progress_stop() const
  {
    return m_options_.sddp_options.forward_no_progress_stop.value_or(
        default_sddp_forward_no_progress_stop);
  }

  /**
   * @brief Relative state move below which a no-progress forward
   *        backtrack re-solves the phase at the repaired state
   *        (default: 1e-6; 0 disables).
   */
  [[nodiscard]] constexpr auto sddp_forward_snap_tol() const
  {
    return m_options_.sddp_options.forward_snap_tol.value_or(
        default_sddp_forward_snap_tol);
  }

  /**
   * @brief Solver-tolerance factor k of the forward tolerance accept
   *        (default: 10; 0 drops the tolerance part).
   */
  [[nodiscard]] constexpr auto sddp_forward_tolerance_factor() const
  {
    return m_options_.sddp_options.forward_tolerance_factor.value_or(
        default_sddp_forward_tolerance_factor);
  }

  /**
   * @brief Roundoff factor c of the forward tolerance accept
   *        (default: 1000; 0 drops the roundoff part).
   */
  [[nodiscard]] constexpr auto sddp_forward_roundoff_factor() const
  {
    return m_options_.sddp_options.forward_roundoff_factor.value_or(
        default_sddp_forward_roundoff_factor);
  }

  /**
   * @brief Inward safety margin of forward feasibility cuts, in solver
   *        feasibility tolerances (default: 0 = off).
   */
  [[nodiscard]] constexpr auto sddp_fcut_inward_margin() const
  {
    return m_options_.sddp_options.fcut_inward_margin.value_or(
        default_sddp_fcut_inward_margin);
  }

  /**
   * @brief Whether multi_cut per-state bounds are projected to valid
   *        bounds (default: true).
   */
  [[nodiscard]] constexpr auto sddp_multi_cut_projection() const
  {
    return m_options_.sddp_options.multi_cut_projection.value_or(
        default_sddp_multi_cut_projection);
  }

  /**
   * @brief Whether aggregated forward feasibility cuts are deepened to
   *        support the phase's feasible region (default: true).
   */
  [[nodiscard]] constexpr auto sddp_fcut_deepen() const
  {
    return m_options_.sddp_options.fcut_deepen.value_or(
        default_sddp_fcut_deepen);
  }

  /**
   * @brief Whether forward fcut rows an installed fcut already implies
   *        are skipped (default: true).
   */
  [[nodiscard]] constexpr auto sddp_fcut_skip_implied() const
  {
    return m_options_.sddp_options.fcut_skip_implied.value_or(
        default_sddp_fcut_skip_implied);
  }

  /**
   * @brief Whether the SDDP cut sign check runs after each backward pass
   *        (default: true).
   */
  [[nodiscard]] constexpr auto sddp_cut_sign_check() const
  {
    return m_options_.sddp_options.cut_sign_check.value_or(
        default_sddp_cut_sign_check);
  }

  /// Resolved elastic second pass (default dual).
  [[nodiscard]] constexpr auto sddp_elastic_second_pass() const
      -> ElasticSecondPass
  {
    return m_options_.sddp_options.elastic_second_pass.value_or(
        default_sddp_elastic_second_pass);
  }

  /// Resolved forward elastic acceptance (default box_clipped).
  [[nodiscard]] constexpr auto sddp_forward_accept_elastic() const
      -> ForwardAcceptElastic
  {
    return m_options_.sddp_options.forward_accept_elastic.value_or(
        default_sddp_forward_accept_elastic);
  }

  /// Resolved elastic clone algorithm (default inherit).
  [[nodiscard]] constexpr auto sddp_elastic_algorithm() const
      -> ElasticAlgorithm
  {
    return m_options_.sddp_options.elastic_algorithm.value_or(
        default_sddp_elastic_algorithm);
  }

  /// Resolved fcut box limit (default clip).
  [[nodiscard]] constexpr auto sddp_fcut_box_check() const -> FcutBoxMode
  {
    return m_options_.sddp_options.fcut_box_check.value_or(
        default_sddp_fcut_box_check);
  }

  /// Energy share α of the elastic slack price (default 1 = pure energy).
  [[nodiscard]] constexpr auto sddp_elastic_energy_alpha() const
  {
    return m_options_.sddp_options.elastic_energy_alpha.value_or(
        default_sddp_elastic_energy_alpha);
  }

  /// Uniform part of the elastic slack price (unset = the mean energy
  /// weight of the infeasible phase's elastic states).
  [[nodiscard]] const auto& sddp_elastic_base_cost() const noexcept
  {
    return m_options_.sddp_options.elastic_base_cost;
  }

  /**
   * @brief Whether the box-edge normal-cone part of the elastic
   *        fixing-row duals is stripped before feasibility cuts are
   *        built (default: true).
   */
  [[nodiscard]] constexpr auto sddp_fcut_strip_edge_duals() const
  {
    return m_options_.sddp_options.fcut_strip_edge_duals.value_or(
        default_sddp_fcut_strip_edge_duals);
  }

  /// Resolved cost factor of the elastic slacks on installed fcut rows
  /// (default 2; 1 = legacy).
  [[nodiscard]] constexpr auto sddp_fcut_slack_cost_factor() const
  {
    return m_options_.sddp_options.fcut_slack_cost_factor.value_or(
        default_sddp_fcut_slack_cost_factor);
  }

  /// Resolved consumed edge-nudge shrink (default 0.1; 0 = legacy).
  [[nodiscard]] constexpr auto sddp_fcut_edge_nudge_shrink() const
  {
    return m_options_.sddp_options.fcut_edge_nudge_shrink.value_or(
        default_sddp_fcut_edge_nudge_shrink);
  }

  /// Resolved box-edge dual handling (default free_bound).
  [[nodiscard]] constexpr auto sddp_fcut_edge_dual_mode() const
      -> FcutEdgeDualMode
  {
    return m_options_.sddp_options.fcut_edge_dual_mode.value_or(
        default_sddp_fcut_edge_dual_mode);
  }

  /// Resolved `share_cut_own_scene` (default false, #961).
  [[nodiscard]] constexpr auto sddp_share_cut_own_scene() const
  {
    return m_options_.sddp_options.share_cut_own_scene.value_or(
        default_sddp_share_cut_own_scene);
  }

  /// @brief Relative cut-coefficient threshold (default: 1e-9; 0 = off).
  [[nodiscard]] constexpr auto sddp_cut_coeff_rel_eps() const
  {
    return m_options_.sddp_options.cut_coeff_rel_eps.value_or(
        default_sddp_cut_coeff_rel_eps);
  }

  /// @brief Whether dropped cut coefficients relax the row bound
  ///        (default: true).
  [[nodiscard]] constexpr auto sddp_cut_coeff_safe_drop() const
  {
    return m_options_.sddp_options.cut_coeff_safe_drop.value_or(
        default_sddp_cut_coeff_safe_drop);
  }

  /**
   * @brief Whether per-scene infeasibility rollback is enabled.
   * @return true if forward_infeas_rollback is enabled (default: true).
   */
  [[nodiscard]] constexpr auto sddp_forward_infeas_rollback() const
  {
    return m_options_.sddp_options.forward_infeas_rollback.value_or(
        default_sddp_forward_infeas_rollback);
  }

  /**
   * @brief Whether the backward pass re-solves the target phase LP
   *        before extracting cut data.
   * @return true if backward_resolve_target is enabled (default: true).
   */
  [[nodiscard]] constexpr auto sddp_backward_resolve_target() const
  {
    return m_options_.sddp_options.backward_resolve_target.value_or(
        default_sddp_backward_resolve_target);
  }

  /**
   * @brief Whether the aperture backward path re-solves the source LP
   *        after installing its cut (optimality check).
   * @return aperture_cut_resolve (default: false).
   */
  [[nodiscard]] constexpr auto sddp_aperture_cut_resolve() const
  {
    return m_options_.sddp_options.aperture_cut_resolve.value_or(
        default_sddp_aperture_cut_resolve);
  }

  /**
   * @brief Simulation mode: no training iterations, forward-only pass.
   * @return true if simulation mode is enabled (default: false)
   */
  [[nodiscard]] constexpr auto sddp_simulation_mode() const
  {
    return m_options_.sddp_options.simulation_mode.value_or(
        default_sddp_simulation_mode);
  }

  /**
   * @brief Gets the input cut file for SDDP hot-start
   * @return Cut file path or empty string for cold start
   */
  [[nodiscard]] auto sddp_cuts_input_file() const -> Name
  {
    return m_options_.sddp_options.cuts_input_file.value_or("");
  }

  /**
   * @brief Gets the sentinel file path for graceful SDDP stop
   * @return Sentinel file path or empty string (no sentinel)
   */
  [[nodiscard]] auto sddp_sentinel_file() const -> Name
  {
    return m_options_.sddp_options.sentinel_file.value_or("");
  }

  /**
   * @brief Gets the elastic filter mode as a string name
   * @return "chinneck" (default), "single_cut", or "multi_cut"
   */
  [[nodiscard]] auto sddp_elastic_mode() const -> std::string_view
  {
    return enum_name(sddp_elastic_mode_enum());
  }

  /**
   * @brief Gets the elastic filter mode as a typed enum
   * @return The ElasticFilterMode enum value
   */
  [[nodiscard]] constexpr auto sddp_elastic_mode_enum() const
      -> ElasticFilterMode
  {
    return m_options_.sddp_options.elastic_mode.value_or(
        default_sddp_elastic_mode);
  }

  /**
   * @brief Gets the PLP FactEPS tolerance for `elastic_mode =
   *        state_repair` (alias plp) / `elastic_recursive`
   * @return fact_eps (default: 1e-8, PLP FactEPS parity)
   */
  [[nodiscard]] constexpr auto sddp_fact_eps() const -> double
  {
    return m_options_.sddp_options.fact_eps.value_or(default_sddp_fact_eps);
  }

  /**
   * @brief Gets the PLP FactMXC solve-cycle cap for `elastic_mode =
   *        state_repair` (alias plp) / `elastic_recursive`
   * @return fact_max_cycles (default: 500, PLP FactMXC parity)
   */
  [[nodiscard]] constexpr auto sddp_fact_max_cycles() const -> int
  {
    return m_options_.sddp_options.fact_max_cycles.value_or(
        default_sddp_fact_max_cycles);
  }

  /**
   * @brief Gets the PLP-style feasibility-cut debug log flag
   *        (`gtopt_fcut.log` in `log_directory` — the `plpfact.log`
   *        analogue; CLI shorthand `--fcut-log`)
   * @return Whether the fcut debug log is written (default: false)
   */
  [[nodiscard]] constexpr auto sddp_fcut_log() const -> bool
  {
    return m_options_.sddp_options.fcut_log.value_or(default_sddp_fcut_log);
  }

  /**
   * @brief Gets the cut coefficient tolerance for filtering tiny coefficients
   * @return Absolute tolerance (default: 0.0 = no filtering)
   */
  [[nodiscard]] constexpr auto sddp_cut_coeff_eps() const -> double
  {
    return m_options_.sddp_options.cut_coeff_eps.value_or(
        default_sddp_cut_coeff_eps);
  }

  /**
   * @brief Gets the multi_cut threshold
   * @return Forward-pass infeasibility count before auto-switching to
   *         multi_cut (default: 10; 0 = never auto-switch)
   */
  [[nodiscard]] constexpr auto sddp_multi_cut_threshold() const
  {
    return m_options_.sddp_options.multi_cut_threshold.value_or(
        default_sddp_multi_cut_threshold);
  }

  /// Aperture UIDs for the backward pass.
  /// nullopt = use per-phase apertures; empty = no apertures (Benders).
  [[nodiscard]] const auto& sddp_apertures() const noexcept
  {
    return m_options_.sddp_options.apertures;
  }

  /// First-N selector applied to each phase's `Phase::apertures` list.
  /// nullopt = no truncation (use full per-phase list).
  /// See `SddpOptions::num_apertures` for full semantics.
  [[nodiscard]] const auto& sddp_num_apertures() const noexcept
  {
    return m_options_.sddp_options.num_apertures;
  }

  /// Selection rule used by `num_apertures` (strata | head | stride |
  /// tail).  Returns the parsed enum value; defaults to `strata` (gtopt
  /// 1.5.0) when the option is unset.
  [[nodiscard]] auto sddp_aperture_selection_mode() const
      -> ApertureSelectionMode
  {
    const auto& opt = m_options_.sddp_options.aperture_selection_mode;
    if (!opt) {
      return default_sddp_aperture_selection_mode;
    }
    return gtopt::require_enum<ApertureSelectionMode>("aperture_selection_mode",
                                                      *opt);
  }

  /// Selection rule a cascade level inherits when nothing chooses one
  /// (gtopt 1.5.0): `strata`, the same as plain SDDP, so the reduced
  /// levels of a cascade keep subsets never drier than the whole
  /// hydrology.  nullopt when a value is set by hand and therefore wins:
  /// `cascade_options.sddp_options.aperture_selection_mode` /
  /// `aperture_quantile`, or the global `sddp_options` ones (an
  /// explicitly set global value is inherited by the levels; an unset one
  /// is not).  A level's own `aperture_selection_mode` /
  /// `aperture_quantile` always wins over this default.
  [[nodiscard]] auto cascade_default_aperture_selection_mode() const
      -> std::optional<ApertureSelectionMode>
  {
    const auto& cs = m_options_.cascade_options.sddp_options;
    const auto& gs = m_options_.sddp_options;
    if (cs.aperture_selection_mode.has_value()
        || cs.aperture_quantile.has_value()
        || gs.aperture_selection_mode.has_value()
        || gs.aperture_quantile.has_value())
    {
      return std::nullopt;
    }
    return ApertureSelectionMode::strata;
  }

  /// Quantile aperture selection (`SddpOptions::aperture_quantile`):
  /// the exceedance probability `num_apertures` keeps, nullopt = unset
  /// (`aperture_selection_mode` decides).  Throws when set outside
  /// [0, 1] (or not finite).
  [[nodiscard]] auto sddp_aperture_quantile() const -> std::optional<double>
  {
    return checked_aperture_quantile(m_options_.sddp_options.aperture_quantile);
  }

  /// Validate an `aperture_quantile` value (global or per cascade
  /// level): nullopt passes, a value outside [0, 1] throws.
  [[nodiscard]] static auto checked_aperture_quantile(
      const std::optional<double>& q) -> std::optional<double>
  {
    if (q.has_value() && !(*q >= 0.0 && *q <= 1.0)) {
      throw std::invalid_argument(std::format(
          "sddp_options.aperture_quantile = {} must be in [0, 1] (the "
          "exceedance probability of the kept hydrology, 0.10 = P10)",
          *q));
    }
    return q;
  }

  /// Wetness-order safeguard for `num_apertures` sub-selection
  /// (warn | off); defaults to `warn` when the option is unset.
  /// See `ApertureOrderCheck`.
  [[nodiscard]] auto sddp_aperture_order_check() const -> ApertureOrderCheck
  {
    const auto& opt = m_options_.sddp_options.aperture_order_check;
    if (!opt) {
      return ApertureOrderCheck::warn;
    }
    return gtopt::require_enum<ApertureOrderCheck>("aperture_order_check",
                                                   *opt);
  }

  /// Whose wetness order the aperture consumers follow (auto | given);
  /// `auto` when the option is unset.  See `ApertureOrder`.
  [[nodiscard]] auto sddp_aperture_order() const -> ApertureOrder
  {
    const auto& opt = m_options_.sddp_options.aperture_order;
    if (!opt) {
      return default_sddp_aperture_order;
    }
    return gtopt::require_enum<ApertureOrder>("aperture_order", *opt);
  }

  /// Order in which the selected apertures of a (scene, phase) are
  /// solved (given | reverse | uid); `given` when the option is unset.
  [[nodiscard]] auto sddp_aperture_solve_order() const -> ApertureSolveOrder
  {
    const auto& opt = m_options_.sddp_options.aperture_solve_order;
    if (!opt) {
      return default_sddp_aperture_solve_order;
    }
    return gtopt::require_enum<ApertureSolveOrder>("aperture_solve_order",
                                                   *opt);
  }

  /// Treatment of `Stage.dependent_hydrology` stages in the backward
  /// apertures (off | apertures); `apertures` when the option is unset.
  [[nodiscard]] auto sddp_dependent_hydrology_mode() const
      -> DependentHydrologyMode
  {
    const auto& opt = m_options_.sddp_options.dependent_hydrology_mode;
    if (!opt) {
      return default_sddp_dependent_hydrology_mode;
    }
    return gtopt::require_enum<DependentHydrologyMode>(
        "dependent_hydrology_mode", *opt);
  }

  /// Directory for aperture-specific scenario data (empty = use
  /// input_directory)
  [[nodiscard]] auto sddp_aperture_directory() const -> Name
  {
    return m_options_.sddp_options.aperture_directory.value_or(Name {});
  }

  /// Global default aperture-system file (the simplified backward system
  /// solved per aperture).  Empty = no global aperture system; the
  /// per-phase / per-cascade-level overrides still apply.  See
  /// `SddpOptions::aperture_system_file`.
  [[nodiscard]] auto sddp_aperture_system_file() const -> Name
  {
    return m_options_.sddp_options.aperture_system_file.value_or(Name {});
  }

  // ``sddp_named_cuts_file`` accessor retired 2026-05 along with the
  // CSV named-cut path; hot-start cuts come from ``cuts_input_file``
  // (Parquet) only.

  /// Maximum retained cuts per (scene, phase) LP.  0 = unlimited (default).
  [[nodiscard]] constexpr auto sddp_max_cuts_per_phase() const
  {
    return m_options_.sddp_options.max_cuts_per_phase.value_or(
        default_sddp_max_cuts_per_phase);
  }

  /// Iterations between cut pruning passes.  Default: 10.
  [[nodiscard]] constexpr auto sddp_cut_prune_interval() const
  {
    return m_options_.sddp_options.cut_prune_interval.value_or(
        default_sddp_cut_prune_interval);
  }

  /// Dual threshold for inactive cut detection.  Default: 1e-8.
  [[nodiscard]] constexpr auto sddp_prune_dual_threshold() const
  {
    return m_options_.sddp_options.prune_dual_threshold.value_or(
        default_sddp_prune_dual_threshold);
  }

  /// Use single cut storage (per-scene only).  Default: false.
  [[nodiscard]] constexpr auto sddp_single_cut_storage() const
  {
    return m_options_.sddp_options.single_cut_storage.value_or(
        default_sddp_single_cut_storage);
  }

  /// Maximum stored cuts per scene.  Default: 0 (unlimited).
  [[nodiscard]] constexpr auto sddp_max_stored_cuts() const
  {
    return m_options_.sddp_options.max_stored_cuts.value_or(
        default_sddp_max_stored_cuts);
  }

  /// Dominated-cut filter mode (#1077 "fase A", exact):
  /// `off` (default) or `dominance`.  See `CutFilterMode` in
  /// `sddp_enums.hpp` and `gtopt/cut_dominance_filter.hpp`.
  [[nodiscard]] constexpr auto sddp_cut_filter_mode() const -> CutFilterMode
  {
    return m_options_.sddp_options.cut_filter_mode.value_or(
        default_sddp_cut_filter_mode);
  }

  /// Iterations between dominance-filter sweeps.  Default: 10.
  [[nodiscard]] constexpr auto sddp_cut_filter_interval() const
  {
    return m_options_.sddp_options.cut_filter_interval.value_or(
        default_sddp_cut_filter_interval);
  }

  /// Never filter cuts younger than this many iterations.  Default: 10.
  [[nodiscard]] constexpr auto sddp_cut_filter_keep_recent_iters() const
  {
    return m_options_.sddp_options.cut_filter_keep_recent_iters.value_or(
        default_sddp_cut_filter_keep_recent_iters);
  }

  /// Only cells with more than this many stored optimality cuts are
  /// swept.  Default: 50.
  [[nodiscard]] constexpr auto sddp_cut_filter_min_cell_cuts() const
  {
    return m_options_.sddp_options.cut_filter_min_cell_cuts.value_or(
        default_sddp_cut_filter_min_cell_cuts);
  }

  /// Dominance margin tolerance.  Default: 1e-7.
  [[nodiscard]] constexpr auto sddp_cut_filter_tol() const
  {
    return m_options_.sddp_options.cut_filter_tol.value_or(
        default_sddp_cut_filter_tol);
  }

  /// Low memory mode: off or compress (default for SDDP/cascade).
  /// Resolved default is `compress` so SDDP/cascade runs release the solver
  /// backend between solves and keep an in-memory compressed flat-LP
  /// snapshot.  Set explicitly to `LowMemoryMode::off` (or `--memory-saving
  /// off`) to keep the solver backend resident — typically only needed for
  /// debugging the backend across solves.
  ///
  /// Environment override: `GTOPT_MEMORY_MODE=normal|compress` forces the
  /// mode GLOBALLY, taking precedence over the per-run option.  `normal`
  /// (aliases `off`/`uncompress`) keeps the backend resident with an
  /// uncompressed flat LP; `compress` (aliases `snapshot`/`rebuild`)
  /// releases the backend and keeps a compressed flat-LP snapshot between
  /// solves.  Useful for test sweeps / benchmarking the whole suite under
  /// one memory mode.  An unset or unrecognised value falls back to the
  /// per-run option / default.  Defined out-of-line in
  /// `source/planning_options_lp.cpp` (keeps `<cstdlib>` / the env read out
  /// of this header).
  [[nodiscard]] auto sddp_low_memory() const -> LowMemoryMode;

  /// The low_memory mode the run actually uses: `off` for the monolithic
  /// method (one solve sequence per cell — `PlanningLP` forces the mode off
  /// there), `sddp_low_memory()` otherwise.  Post-solve diagnostics must
  /// judge the run against this, not the SDDP default.
  [[nodiscard]] auto effective_low_memory() const -> LowMemoryMode;

  /// In-memory compression codec for low_memory level 2.
  [[nodiscard]] auto sddp_memory_codec() const
  {
    // `low_memory_mode = off` + `release_backends`: released like
    // `compress`, snapshot kept uncompressed.
    if (m_options_.sddp_options.low_memory_mode == LowMemoryMode::off
        && sddp_release_backends())
    {
      return CompressionCodec::uncompressed;
    }
    return m_options_.sddp_options.memory_codec.value_or(
        default_sddp_memory_codec);
  }

  /// `sddp_options.memory_checksum` (default true): XXH3-64 integrity
  /// checksum of the in-memory LP snapshots, verified on every restore.
  [[nodiscard]] constexpr bool sddp_memory_checksum() const noexcept
  {
    return m_options_.sddp_options.memory_checksum.value_or(
        default_sddp_memory_checksum);
  }

  /** @brief Maximum async iteration spread (default: 0 = synchronous).
   *
   * When > 0 and ``cut_sharing == none``, the SDDP solver takes the
   * **async** path (``solve_async``): each scene progresses through its
   * own forward / backward iteration loop as ``SDDPWorkPool`` tasks, the
   * pool's ``SDDPTaskKey`` priority schedules the slowest-iter scenes
   * first, and the spread between the fastest and slowest scene is
   * bounded by this value.
   *
   * Default **0** routes to the synchronous coordinator path instead:
   * one driver thread per scene per pass, lockstep across iterations.
   * Benchmarking on the large hydrothermal case (2026-06) found the
   * coordinator/lockstep path faster at every level (warmup −19 %, uninodal −35
   * %, transport −38 %, bounds identical) because the async path pays an
   * after-convergence overshoot — once a level converges every scene
   * computes and discards a full extra iteration — and funnels all
   * solves through the shared pool's burst-submit dispatch.  In the
   * lockstep path scene-level priority is moot (all scenes share an
   * iteration per pass), so nothing is lost by retiring async as the
   * default.  Set ``> 0`` only when in-flight task heterogeneity (e.g.
   * heavily unbalanced scene complexity) actually justifies overlapping
   * iterations; ``1`` is the tightest non-trivial spread.
   */
  [[nodiscard]] constexpr auto sddp_max_async_spread() const
  {
    return m_options_.sddp_options.max_async_spread.value_or(
        default_sddp_max_async_spread);
  }

  /** @brief SDDP work pool CPU over-commit factor (default: 4.0). */
  [[nodiscard]] constexpr auto sddp_pool_cpu_factor() const
  {
    return m_options_.sddp_options.pool_cpu_factor.value_or(
        default_sddp_pool_cpu_factor);
  }

  /** @brief Whether the user explicitly set the SDDP pool CPU factor.
   *
   * When false, `SDDPMethod` may auto-cap the resolved factor to 1.0 for
   * many-scene runs (the scene×aperture backward tasks already saturate
   * every core, so over-commit only adds scheduler contention).  When
   * true, the resolved value is honored verbatim. */
  [[nodiscard]] constexpr bool sddp_pool_cpu_factor_is_set() const
  {
    return m_options_.sddp_options.pool_cpu_factor.has_value();
  }

  /** @brief LP-build work-pool CPU over-commit factor (default: 2.0).
   *
   * Currently shares the `sddp_options.pool_cpu_factor` field with the
   * SDDP pool so that a single `--cpu-factor` CLI flag controls both
   * pools uniformly.  When the user does **not** set `--cpu-factor`,
   * the LP-build pool falls back to a more conservative 2.0× factor
   * (vs the SDDP pool's 4.0×) — reflecting that LP build is memory-
   * heavy (constructing full SystemLP trees) while SDDP solving is
   * CPU-bound (solver calls).  When the CLI flag is set, both pools
   * pick it up and the user can force a 1-thread serial baseline via
   * `--cpu-factor 0.025` on a typical 20-core box.
   */
  [[nodiscard]] constexpr auto build_pool_cpu_factor() const
  {
    return m_options_.sddp_options.pool_cpu_factor.value_or(
        default_build_pool_cpu_factor);
  }

  /** @brief SDDP work pool memory limit in MB (0 = no limit). */
  [[nodiscard]] constexpr auto sddp_pool_memory_limit_mb() const
  {
    return m_options_.sddp_options.pool_memory_limit_mb.value_or(
        default_sddp_pool_memory_limit_mb);
  }

  static constexpr DefaultRef<Real> default_pool_max_process_swap_mb {
      "sddp",
      "pool-max-process-swap-mb",
  };
  static constexpr DefaultRef<Real> default_pool_swap_growth_mb {
      "sddp",
      "pool-swap-growth-mb",
  };

  /** @brief Work-pool process-VmSwap cap in MB (0 = gate off).
   *
   * The pool throttles dispatch only while VmSwap is at/above this AND
   * growing by more than `pool_swap_growth_mb()` per window. */
  [[nodiscard]] constexpr auto pool_max_process_swap_mb() const
  {
    return std::max(0.0,
                    m_options_.sddp_options.pool_max_process_swap_mb.value_or(
                        default_pool_max_process_swap_mb));
  }

  /** @brief VmSwap growth (MB per window) that counts as active swapping. */
  [[nodiscard]] constexpr auto pool_swap_growth_mb() const
  {
    return std::max(0.0,
                    m_options_.sddp_options.pool_swap_growth_mb.value_or(
                        default_pool_swap_growth_mb));
  }

  /**
   * @brief Gets the SDDP convergence mode.
   * @return ConvergenceMode enum (default: gap_stationary).  The
   *         statistical CI test (``ConvergenceMode::statistical``) is
   *         opt-in — it relies on ``convergence_confidence > 0`` and
   *         is too easily fooled by heterogeneous-scene σ scatter
   *         (Maule-type large cases).  Gap + stationary safety net is the
   *         right default for most users.
   */
  [[nodiscard]] constexpr auto sddp_convergence_mode() const
  {
    return m_options_.sddp_options.convergence_mode.value_or(
        default_sddp_convergence_mode);
  }

  /**
   * @brief Gets the stationary-gap convergence tolerance.
   *
   * When positive, enables the secondary convergence criterion: if the
   * relative change in the gap over the last `stationary_window` iterations
   * falls below this threshold, the solver declares convergence even when the
   * gap exceeds `convergence_tol`.  Default: 0.0 (disabled).
   */
  [[nodiscard]] constexpr auto sddp_stationary_tol() const
  {
    return m_options_.sddp_options.stationary_tol.value_or(
        default_sddp_stationary_tol);
  }

  /**
   * @brief Gets the look-back window for stationary gap detection.
   * @return Number of iterations to look back (default: 10)
   */
  [[nodiscard]] constexpr auto sddp_stationary_window() const
  {
    return m_options_.sddp_options.stationary_window.value_or(
        default_sddp_stationary_window);
  }

  /**
   * @brief Gets the confidence level for statistical convergence.
   * @return Confidence level (0-1), 0.0 = disabled (default)
   */
  [[nodiscard]] constexpr auto sddp_convergence_confidence() const
  {
    return m_options_.sddp_options.convergence_confidence.value_or(
        default_sddp_convergence_confidence);
  }

  /**
   * @brief Gets the LB stall tolerance of the ``ub_lb`` stationary stop.
   * @return Relative LB change tolerance (looser than ``stationary_tol``).
   */
  [[nodiscard]] constexpr auto sddp_stationary_lb_tol() const
  {
    return m_options_.sddp_options.stationary_lb_tol.value_or(
        default_sddp_stationary_lb_tol);
  }

  /**
   * @brief Whether a stationary stop is accepted on an iteration that
   * built aperture feasibility cuts.
   */
  [[nodiscard]] constexpr auto sddp_stationary_stop_with_fcuts() const
  {
    return m_options_.sddp_options.stationary_stop_with_fcuts.value_or(
        default_sddp_stationary_stop_with_fcuts);
  }

  /**
   * @brief Gets the signed gap floor of the stationary convergence stop.
   * @return Floor (negative); <= -1e9 disables the guard.
   */
  [[nodiscard]] constexpr auto sddp_stationary_gap_floor() const
  {
    return m_options_.sddp_options.stationary_gap_floor.value_or(
        default_sddp_stationary_gap_floor);
  }

  /**
   * @brief Gets the bound(s) the stationary convergence stop watches.
   * @return ``ub_lb`` (default), ``ub_best_lb``, ``ub_best``, ``ub``,
   *         ``lb``, ``either``, ``both`` or ``off``.
   */
  [[nodiscard]] constexpr auto sddp_stationary_bound() const
  {
    return m_options_.sddp_options.stationary_bound.value_or(
        default_sddp_stationary_bound);
  }

  /**
   * @brief Gets the best-UB eligibility filter (#975).
   * @return ``none`` (default) or ``clean``.
   */
  [[nodiscard]] constexpr auto sddp_stationary_ub_best_filter() const
  {
    return m_options_.sddp_options.stationary_ub_best_filter.value_or(
        default_sddp_stationary_ub_best_filter);
  }

  /** @brief Whether the user set ``stationary_ub_best_filter`` explicitly.
   *
   * When false, an SDDP solve with a sampled training forward pass uses
   * ``clean`` instead of the default (``SDDPOptions::
   * stationary_ub_best_filter_user_set``). */
  [[nodiscard]] constexpr bool sddp_stationary_ub_best_filter_is_set() const
  {
    return m_options_.sddp_options.stationary_ub_best_filter.has_value();
  }

  /**
   * @brief Gets the largest effective gap of a best-UB eligible iteration.
   * @return Gap (p.u.); <= 0 disables the clause.
   */
  [[nodiscard]] constexpr auto sddp_stationary_ub_best_max_gap() const
  {
    return m_options_.sddp_options.stationary_ub_best_max_gap.value_or(
        default_sddp_stationary_ub_best_max_gap);
  }

  /**
   * @brief Gets which iterations the stationary window counts.
   * @return ``cumulative`` (default) or ``level``.
   */
  [[nodiscard]] constexpr auto sddp_stationary_window_scope() const
  {
    return m_options_.sddp_options.stationary_window_scope.value_or(
        default_sddp_stationary_window_scope);
  }

  /**
   * @brief Gets when shared cuts reach the other scenes.
   * @return ``barrier`` (default) or ``lagged``.
   */
  [[nodiscard]] constexpr auto sddp_cut_sharing_sync() const
  {
    return m_options_.sddp_options.cut_sharing_sync.value_or(
        default_sddp_cut_sharing_sync);
  }

  /**
   * @brief Gets the start-up exchangeability check of one_phi /
   *        exchangeable cut sharing.
   * @return ``full`` (default), ``sample`` or ``off``.
   */
  [[nodiscard]] constexpr auto sddp_exchangeability_check() const
  {
    return m_options_.sddp_options.exchangeability_check.value_or(
        default_sddp_exchangeability_check);
  }

  /**
   * @brief Gets whether the training forward pass solves phase 0 once
   *        for all scenes.
   * @return ``off`` (default) or ``auto``.
   */
  [[nodiscard]] constexpr auto sddp_shared_root_phase() const
  {
    return m_options_.sddp_options.shared_root_phase.value_or(
        default_sddp_shared_root_phase);
  }

  /**
   * @brief Gets the cut-validity oracle mode (diagnostic).
   * @return ``off`` (default), ``sample`` or ``full``.
   */
  [[nodiscard]] constexpr auto sddp_cut_audit_oracle() const
  {
    return m_options_.sddp_options.cut_audit_oracle.value_or(
        default_sddp_cut_audit_oracle);
  }

  /**
   * @brief Gets the consecutive-structural-failure threshold for terminal-skip.
   * @return Iter count; 0 disables the terminal-skip mechanism.
   */
  [[nodiscard]] constexpr auto sddp_terminal_failure_threshold() const
  {
    return m_options_.sddp_options.terminal_failure_threshold.value_or(
        default_sddp_terminal_failure_threshold);
  }

  // ── Sanity options ──────────────────────────────────────────────────────

  /// The `sanity_options` block; read the values with its `effective_*()`.
  [[nodiscard]] constexpr const SanityOptions& sanity_options() const noexcept
  {
    return m_options_.sanity_options;
  }

  /// Mode of the reservoir seepage-line check
  /// (`sanity_options.seepage_check`, default `warn`).
  [[nodiscard]] constexpr auto seepage_check_mode() const noexcept
  {
    return m_options_.sanity_options.effective_seepage_check();
  }

  /// Slack of the seepage-line check
  /// (`sanity_options.seepage_tolerance`, default 1e-3).
  [[nodiscard]] constexpr auto seepage_tolerance() const noexcept
  {
    return m_options_.sanity_options.effective_seepage_tolerance();
  }

  /// Input limits of the PAMPL / user-constraint parsers
  /// (`sanity_options.pampl_limits`; defaults ON, see pampl_limits.hpp).
  [[nodiscard]] constexpr const PamplLimits& pampl_limits() const noexcept
  {
    return m_options_.sanity_options.pampl_limits;
  }

  // ── Cascade options ─────────────────────────────────────────────────────

  /// Cascade level configurations.  Empty → use built-in defaults.
  [[nodiscard]] const auto& cascade_levels() const noexcept
  {
    return m_options_.cascade_options.level_array;
  }

  /// Whether the user specified cascade levels.
  [[nodiscard]] bool has_cascade_levels() const noexcept
  {
    return !m_options_.cascade_options.level_array.empty();
  }

  /// Global cascade SDDP options (serve as defaults for all levels).
  [[nodiscard]] const auto& cascade_sddp_options() const noexcept
  {
    return m_options_.cascade_options.sddp_options;
  }

  /// Whether intermediate cascade levels write their own output set
  /// (`cascade_options.write_level_outputs`, default `false`).
  [[nodiscard]] constexpr auto cascade_write_level_outputs() const noexcept
  {
    return m_options_.cascade_options.write_level_outputs.value_or(
        default_cascade_write_level_outputs);
  }

  /// Whether a restart re-enters a `done` cascade level whose stopping
  /// options changed (`cascade_options.reenter_changed_levels`, default
  /// `true`, #948).
  [[nodiscard]] constexpr auto cascade_reenter_changed_levels() const noexcept
      -> bool
  {
    return m_options_.cascade_options.reenter_changed_levels.value_or(
        default_cascade_reenter_changed_levels);
  }

  /// Redirect every subsequent output write (`write_out`, per-cell
  /// sim-pass emission) to @p dir.  Used by the cascade method to route
  /// an intermediate level's output into its own subdirectory.
  void set_output_directory(std::string dir)
  {
    m_options_.output_directory = std::move(dir);
  }

  // ── Enum-typed accessors ──────────────────────────────────────────────────

  /// Solver type as an enum (MethodType::monolithic or MethodType::sddp).
  [[nodiscard]] constexpr auto method_type_enum() const -> MethodType
  {
    return m_options_.method.value_or(default_method_type);
  }

  /// LP-build mode as an enum.  Defaults to `scene_parallel` — the
  /// pre-00c605d7 per-scene work-pool submission (coarse granularity,
  /// lower pool/malloc-arena contention).  Users may opt into
  /// `full_parallel` via `--build-mode full-parallel` for maximum
  /// concurrency, or `serial` for a genuine in-thread baseline.
  [[nodiscard]] constexpr auto build_mode_enum() const -> BuildMode
  {
    return m_options_.build_mode.value_or(
        DefaultRef<BuildMode> {"planning", "build-mode"});
  }

  /// SDDP cut recovery mode as an enum.
  [[nodiscard]] constexpr auto sddp_cut_recovery_mode_enum() const
      -> HotStartMode
  {
    return m_options_.sddp_options.cut_recovery_mode.value_or(
        default_sddp_cut_recovery_mode);
  }

  /// SDDP recovery mode as an enum.
  [[nodiscard]] constexpr auto sddp_recovery_mode_enum() const -> RecoveryMode
  {
    return m_options_.sddp_options.recovery_mode.value_or(
        default_sddp_recovery_mode);
  }

  /// Monolithic solve mode as an enum.
  [[nodiscard]] constexpr auto monolithic_solve_mode_enum() const -> SolveMode
  {
    return m_options_.monolithic_options.solve_mode.value_or(
        DefaultRef<SolveMode> {"monolithic", "solve-mode"});
  }

  /// Validate all enum-typed option fields and return a list of warnings.
  ///
  /// Since enum fields are now typed (`std::optional<EnumType>`), invalid
  /// JSON strings are silently dropped to `nullopt` during parsing.  This
  /// method detects those cases and reports them.  Callers should log
  /// warnings at an appropriate level (typically WARN).
  [[nodiscard]] static auto validate_enum_options() -> std::vector<std::string>
  {
    // With typed enum fields, validation is no longer needed at this level —
    // invalid JSON strings fail to parse and the optional stays nullopt
    // (which falls back to the default).  Return empty for API compatibility.
    return {};
  }

  /**
   * @brief Gets the variable scale map built from variable_scales entries.
   *
   * The map provides `lookup(class_name, variable, uid)` to resolve scale
   * factors with per-element > per-class > default (1.0) priority.
   *
   * Global scales (`scale_theta`, `scale_alpha`) are auto-injected into
   * this map by `populate_variable_scales()` at construction time.
   * Per-element fields (`Battery::energy_scale`, `Reservoir::energy_scale`)
   * still take precedence over map entries.
   */
  [[nodiscard]] const auto& variable_scale_map() const noexcept
  {
    return m_variable_scale_map_;
  }

private:
  /// @brief Populate variable_scales from dedicated scale options.
  ///
  /// Injects Bus.theta (from scale_theta) and Sddp.alpha (from scale_alpha)
  /// into the variable_scales array unless the user already provided them.
  /// Convention: `physical = LP × scale` for all entries.
  /// `advanced_basis` is an internal per-solve request (the SDDP warm
  /// re-solves set it on their own option copies).  Set in a case's
  /// `solver_options` / per-pass block — e.g. the
  /// `{algorithm: dual, advanced_basis: true}` blocks plp2gtopt wrote
  /// before #926 — it would turn every cold solve of that pass
  /// warm (and skip the coordinated-seed cold anchor), which it never did
  /// before #973 because `overlay` dropped it.  Cleared here with
  /// one warning (planning_options_lp.cpp).
  static auto drop_user_advanced_basis(PlanningOptions opts) -> PlanningOptions;

  static auto populate_variable_scales(PlanningOptions& opts)
      -> std::span<const VariableScale>
  {
    auto has_entry = [&](std::string_view cls, std::string_view var) -> bool
    {
      return std::ranges::any_of(opts.variable_scales,
                                 [&](const VariableScale& vs)
                                 {
                                   return vs.class_name == cls
                                       && vs.variable == var
                                       && vs.uid == unknown_uid;
                                 });
    };

    // Inject Bus.theta.  The `scale_theta` OPTION enlarges the angle
    // (θ_LP = scale_theta · θ_phys; 1000 ⇒ milliradians), so the
    // VariableScale entry — `physical = LP × scale` like every other
    // entry — is its reciprocal.  A non-positive value is ignored (1.0).
    // Post-§11 (2026-05-17): single source is
    // `opts.model_options.scale_theta`.
    if (!has_entry(Bus::class_name, "theta")) {
      const auto st = opts.model_options.scale_theta.value_or(
          DefaultRef<Real> {"model", "scale-theta"});
      opts.variable_scales.push_back(VariableScale {
          .class_name {Bus::class_name.full_name()},
          .variable {"theta"},
          .scale = (st > 0.0) ? 1.0 / st : 1.0,
      });
    }

    // Inject Sddp.alpha — only when user provided an explicit scale_alpha.
    // When scale_alpha is unset (auto-scale), the SDDP method computes
    // it at runtime from max(var_scale) and sets col_scale directly.
    if (!has_entry(sddp_class_name, "alpha")
        && opts.sddp_options.scale_alpha.has_value())
    {
      opts.variable_scales.push_back(VariableScale {
          .class_name {sddp_class_name},
          .variable {"alpha"},
          .scale = *opts.sddp_options.scale_alpha,
      });
    }

    return opts.variable_scales;
  }

  /** @brief The wrapped PlanningOptions object */
  PlanningOptions m_options_;
  /** @brief Variable scale map built from PlanningOptions::variable_scales */
  VariableScaleMap m_variable_scale_map_;
  /** @brief Largest finite positive per-demand curtailment price of the
   *  system [USD/MWh] (0 = none); see `system_voll()`. */
  double m_demand_fcost_max_ {0.0};
};

/// @brief Backward-compatibility alias (deprecated — use PlanningOptionsLP)
using OptionsLP = PlanningOptionsLP;

}  // namespace gtopt
