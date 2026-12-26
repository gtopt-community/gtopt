/**
 * @file      model_options.hpp
 * @brief     Power system model configuration for LP construction
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <algorithm>
#include <format>
#include <iterator>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/fail_segment.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/transition_integrality.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/**
 * @brief Power system model configuration for LP construction.
 *
 * Groups all options that affect how the mathematical model is
 * formulated: network topology, Kirchhoff constraints, line losses,
 * scaling factors, penalty costs, and discount rate.
 *
 * Used both as a global sub-object in Options (`model_options`) and
 * as per-level overrides in CascadeLevel (`model_options`).
 * When used in a cascade level, only set fields override the global;
 * absent fields inherit from the global configuration.
 */
struct ModelOptions
{
  /// Collapse the network to a single bus (copper-plate model).
  OptBool use_single_bus {};
  /// Apply DC Kirchhoff voltage-law constraints.
  OptBool use_kirchhoff {};
  /// Kirchhoff Voltage Law formulation: `"node_angle"` (B–θ, default)
  /// or `"cycle_basis"` (loop-flow).  See KirchhoffMode enum.  When
  /// unset, defaults to `"node_angle"`.  `"cycle_basis"` has fewer KVL
  /// rows on fixed meshed grids (no theta column per bus).
  OptName kirchhoff_mode {};
  /// @deprecated Use `line_losses_mode` instead.
  OptBool use_line_losses {};
  /// Line losses model selection.  See LineLossesMode enum for values:
  /// `"none"`, `"linear"`, `"piecewise"`, `"bidirectional"`, `"adaptive"`,
  /// `"dynamic"`.  When unset, defaults to `"adaptive"`.
  OptName line_losses_mode {};
  /// Precedence of the global loss switch over per-line values.
  /// `false` (default): a line's own `use_line_losses` /
  /// `line_losses_mode` win over the global ones (a case may switch the
  /// global off and enable losses on selected lines).  `true`: the
  /// global `use_line_losses` / `line_losses_mode`, when either is set,
  /// is applied to every line and the per-line values are ignored —
  /// `use_line_losses = false` (or mode `none`) turns losses off on
  /// every line.  CLI shortcut: `--no-line-losses`.
  OptBool line_losses_override {};
  /// Lossless verification mode: no element that converts energy may burn
  /// it.  `true`: lines (as `--no-line-losses`), batteries, the other
  /// storages, pumps, opposite carrier conversions, fuel routes and gas
  /// compressors convert without losses, and a charge / discharge (pump /
  /// turbine) pair is one signed flow.  The standing (self-discharge /
  /// boil-off) loss of batteries and of every other non-water storage
  /// (CarrierStorage family, LngTerminal) is off too.  Water losses
  /// always stay: reservoir evaporation / seepage (`annual_standing_loss`,
  /// ReservoirSeepage) and waterway `lossfactor`.  Unset:
  /// follows the forced line switch (`use_line_losses = false` or mode `none`
  /// with `line_losses_override = true`, i.e. `--no-line-losses`).  `false`:
  /// only the lines follow the line switch.
  OptBool lossless {};
  /// Minimum bus voltage [kV] below which Kirchhoff is not applied.
  OptReal kirchhoff_threshold {};
  /// Per-unit reactance floor `|X/V²|` below which a transmission
  /// line's flow term is dropped from the Kirchhoff matrix, capping the
  /// spread of `x_τ = τ·X/V²` coefficients and dropping kappa.  With
  /// `tiny_reactance_mode = "tie"` (default) such a line becomes a
  /// zero-impedance tie (θ_a − θ_b = φ); with `"dc"` (legacy)
  /// `PlanningLP::validate_line_reactance` rewrites its reactance to
  /// `0.0` and the line is a "DC line" (no Kirchhoff coupling).  Default (when
  /// unset): `1e-6` p.u. — conservative enough that real transmission lines
  /// (`x_pu ≥ 1e-3`) and real distribution lines/cables (`x_pu ≥ 1e-4`)
  /// are never falsely promoted, while V-vs-kV unit-typo lines
  /// (`x_pu ≈ 1e-7…1e-9`) and HVDC/phase-shifter sentinels (`X = 0`)
  /// are caught.  The effective floor is raised to
  /// `tiny_reactance_rel_threshold × median(|X/V²|)` when larger; set both
  /// to `0.0` to disable promotion entirely.  Under LinDistFlow the
  /// absolute value is also the tie floor of `|R|/V²` and `|X|/V²` (V =
  /// the line voltage, else the receiving bus voltage): a line below it
  /// on both is a zero-impedance tie (`PlanningOptionsLP::ldf_tie`).
  OptReal dc_line_reactance_threshold {};
  /// Treatment of lines whose reactance is set but is `0` or has
  /// `|X/V²|` below `dc_line_reactance_threshold`: `"tie"` (default)
  /// keeps them as zero-impedance ties (KVL `θ_a − θ_b = φ` without the
  /// flow term: the two bus angles are forced equal) or `"dc"` (legacy)
  /// turns them into DC links without KVL coupling.  See
  /// TinyReactanceMode.  Lines with no `reactance` are DC links in both
  /// modes.  LinDistFlow lines: `"tie"` collapses a line whose `|R|/V²`
  /// and `|X|/V²` are both below the floor to `w_a/t² = w_b` (no drop
  /// terms, lossless unless `tie_line_losses`); `"dc"` keeps the full
  /// drop row.
  OptName tiny_reactance_mode {};

  /// Declared unit convention of the line impedances
  /// (`LineImpedanceUnits`): `"ohm_kv"` (R/X in Ω, every AC line has
  /// `voltage` > 0 kV) or `"pu"` (R/X per unit on the system base, no
  /// line `voltage`).  Unset (default): the historical per-line rule
  /// (voltage set → Ω/kV, else p.u.) with the mixed-units diagnostic.
  /// Merging files that declare different values is an error.
  OptName line_impedance_units {};
  /// Relative tie floor: a line whose `|X/V²|` is below
  /// `tiny_reactance_rel_threshold × median(|X/V²|)` (median over every
  /// line with a nonzero reactance) is treated exactly like one below
  /// the absolute `dc_line_reactance_threshold` — a zero-impedance tie
  /// (or a DC link under `tiny_reactance_mode = "dc"`).  The effective
  /// floor is `max(dc_line_reactance_threshold, rel × median)`; it is
  /// unit-system independent (per-unit, Ω/kV, PLEXOS `V = 10`) and
  /// catches placeholder "ideal connection" reactances (e.g. PLEXOS
  /// `X = 1e-4` p.u. on generator step-up links) sitting right at the
  /// absolute floor.  Default (when unset): `0.01` — a tie then shifts
  /// the flow split of any parallel path by at most ~1 %.  Set to `0`
  /// for the legacy absolute-only floor.
  OptReal tiny_reactance_rel_threshold {};
  /// Population of the median of the relative tie floor:
  /// `"voltage_level"` (default: one median per line voltage level, a
  /// line is compared with the lines of its own level) or `"global"`
  /// (legacy: one median over every line, written back into
  /// `dc_line_reactance_threshold`).  See `TinyReactanceRelScope`.
  OptName tiny_reactance_rel_scope {};
  /// Cycles of zero-impedance ties (`TieCycleMode`):
  /// `"split"` (default) adds one row per tie cycle and block so the
  /// tie flows are unique (parallel ties share in proportion to their
  /// ratings, no free circulation); `"keep"` leaves the LP as before
  /// and warns once with the list of tie cycles.
  OptName tie_cycle_mode {};
  /// Losses on zero-impedance ties.  `false` (default): a tie line is
  /// lossless — its `resistance` / `lossfactor` are dropped by
  /// `PlanningLP::validate_line_reactance`, so no loss column, segment,
  /// tangent or link row is built for it (a tie's `R` is as degenerate
  /// as its `X`, and its loss rows would only stamp `R/V²`-sized
  /// coefficients).  `true`: legacy, the tie keeps its loss model.
  OptBool tie_line_losses {};
  /// Per-unit resistance floor `|R/V²|` below which a transmission line's
  /// quadratic losses are dropped (the line is treated as lossless).  Mirrors
  /// `dc_line_reactance_threshold`: `PlanningLP::validate_line_resistance`
  /// rewrites the line's resistance schedule to scalar `0.0`, so the loss
  /// assembler (`line_losses`) takes its `R ≤ 0 → lossless` path and omits the
  /// loss-PWL entirely (both the loss-pricing row AND the `line_loss*_link`
  /// row).  This removes the huge `loss-link` coefficients (`∝ 1/(R/V²)`) that
  /// very-low-R lines — transformers, busbar segments, or V-vs-kV unit-typo
  /// lines (e.g. `R/V² ≈ 5e-8`) — otherwise inject as the largest matrix
  /// entries, blowing up `--no-scale` kappa.  Default (when unset): `1e-7`
  /// p.u. — one decade BELOW the reactance floor because real lines run lower
  /// in `R/V²` than `X/V²` (EHV lines have `R ≪ X`; a real 220 kV `R = 0.01 Ω`
  /// line is at `R/V² = 2e-7`), so `1e-7` spares genuine lossy lines while
  /// catching the degenerate ones.  Set to `0.0` to disable.
  OptReal dc_line_resistance_threshold {};
  /// Number of piecewise-linear segments for quadratic line losses
  /// (default 4; `1` = the earlier single secant `R·fmax·|f|/V²`).
  /// A per-line `Line.loss_segments` overrides it.
  OptInt loss_segments {};
  /// Divisor for all objective coefficients (numerical stability).
  OptReal scale_objective {};
  /// Voltage-angle enlargement: θ_LP = scale_theta · θ (rad), so `1` =
  /// radians and `1000` = milliradians.  When unset (and `auto_scale`),
  /// `1 / (3 · median(X/V²))`: 1/median would match the median line's
  /// KVL coefficients, and the extra ≈√D = 3 accounts for θ accumulating
  /// ~D line drops to the reference bus.
  /// Unset with `auto_scale = false` ⇒ `1`.  NOTE: before 2026-11 the
  /// meaning was inverted (θ = θ_LP · scale_theta); values < 1 now shrink
  /// θ and trigger a load-time warning.
  OptReal scale_theta {};
  /// Row-scale factor for the line-loss linking constraint
  /// (`loss − Σ loss_k · seg_k = 0`).  When unset, `auto_scale_loss_link`
  /// computes a power-of-10 factor from `median(R/V²)` so the smallest
  /// segment coefficient `seg_width · R · 1 / V²` is lifted into a
  /// numerically tractable range.  Set explicitly to override; set to
  /// `1.0` to disable row scaling.  Has no effect on `linear`,
  /// `piecewise_direct`, or `none` loss modes.
  OptReal scale_loss_link {};
  /// Global loss thermal cost [USD/MWh of losses] on the loss columns
  /// (``loss_p``/``loss_n`` in ``piecewise``/``bidirectional`` modes):
  /// the cost of the heat the losses dissipate, which also prevents
  /// fictitious losses under negative LMPs.
  /// Strictly breaks the LP-relax bidirectional-flow degeneracy: among
  /// all primal-feasible solutions sharing the same net dispatch, the
  /// LP picks the one with single-direction flow (``fn = 0`` for net
  /// flow ``f = fp − fn ≥ 0``).  The $/MWh value is block-duration
  /// weighted like any energy cost.  Unset resolves to 0.1 $/MWh
  /// (``PlanningOptionsLP::default_loss_thermal_cost``); ``0`` disables it.
  /// Per-line ``Line.loss_thermal_cost`` overrides this global default.
  /// Inert for ``none``, ``linear`` and ``piecewise_direct`` (no loss
  /// column).  In ``tangent_signed_flow`` c_th prices the LOSS column
  /// (no abs-flow proxy ``v`` exists unless ``loss_flow_abs_cost`` is
  /// set explicitly).  Sized
  /// ≥ ½·|worst credible bus-dual pair-sum| it is the pure-LP
  /// arbitrage guard, at loss-scaled (≈2λ·c_th) incidence; see the
  /// sizing guidance at ``Line.loss_thermal_cost`` (line.hpp).
  OptReal loss_thermal_cost {};
  /// OPT-IN abs-flow proxy of ``tangent_signed_flow`` [$/MWh, real cost
  /// units before ``scale_objective``].  UNSET (the default, there is no
  /// default value): no line builds ``v``, its abs rows or the ``v``
  /// chord — one signed flow per line, the loss capped by its column
  /// bound ``c·F²``.  SET to any value ≥ 0: every non-SOS2
  /// ``tangent_signed_flow`` line builds the proxy ``v_l`` (``Σ v_l ≥
  /// |f|``, chord ``ℓ ≤ Σ c·w·(2l−1)·v_l``, ``L = loss_secant_segments``)
  /// with this cost on ``Σ v_l`` (``0`` = proxy present at zero cost):
  /// a degeneracy pin making ``Σ v_l = |f|``, at most ≈ this value in
  /// $/MWh of extra LMP difference across the line.  ``1e-6``
  /// reproduces the pre-option internal constant, ``0.001`` the
  /// 2026-07..12 default.  Per-line ``Line.loss_flow_abs_cost``
  /// overrides.
  OptReal loss_flow_abs_cost {};
  /// Global price [$/MWh] on the loss carried by the OVERFLOW tier of a
  /// decoupled ``loss_envelope`` (flow between the envelope and the flow
  /// cap).  Each overflow |f| column / secant segment / λ breakpoint
  /// past the envelope is charged ``loss_overflow_cost × (its marginal
  /// loss)``, so the tier costs exactly ``loss_overflow_cost`` per MWh
  /// of loss it carries above ``R·envelope²/V²``.  Without it the tier
  /// is a free energy sink of up to ``R·fmax²/V²`` MW per line whenever
  /// a bus price goes negative (any pure-LP hull that reaches ±fmax on
  /// the quadratic contains ``(0, R·fmax²/V²)``).  Unset resolves to the
  /// case's global ``demand_fail_cost`` (per-demand ``fcost`` is not
  /// consulted; itself 1000 when unset), or to 1000 $/MWh with a warning when
  /// it is 0;
  /// ``0`` disables the guard.  Per-line ``Line.loss_overflow_cost``
  /// overrides.  Inert when the flow cap does not exceed the envelope,
  /// and on ``tangent_signed_flow`` lines with a finite cap and a single
  /// chord piece (no overflow tier there).
  OptReal loss_overflow_cost {};
  /// Global default for ``Line.loss_secant_segments`` (issue #504).
  /// When ``> 1`` and ``loss_use_sos2`` is enabled, the
  /// ``tangent_signed_flow`` loss model emits ``L`` segment columns
  /// per (line, block) with an SOS2 ordering constraint, tightening
  /// the loss upper bound from a single secant to a piecewise chord.
  /// Per-line ``Line.loss_secant_segments`` overrides this default.
  /// Unset → ``1`` (single-secant chord, current production behaviour).
  OptInt loss_secant_segments {};
  /// Global default for ``Line.loss_use_sos2`` (issue #504).
  /// Toggles SOS2 enforcement on the ``L`` secant-segment columns
  /// emitted by the ``tangent_signed_flow`` model when
  /// ``loss_secant_segments > 1``.  Needs a MIP-capable LP backend
  /// with native SOS2 (CPLEX / Gurobi / SCIP) unless
  /// ``sos2_fallback = "binary"``; otherwise the LP load raises a
  /// structured error with an unsupporting backend (HiGHS, CBC,
  /// MindOpt).  Per-line override beats this global.  Unset → false.
  OptBool loss_use_sos2 {};
  /// What to do with an SOS2 set (``loss_use_sos2``) when the LP
  /// backend has no native SOS2 (``SolverBackend::supports_sos2``).
  /// See ``Sos2Fallback`` (line_enums.hpp): ``error`` (default) keeps
  /// the native SOS2 declaration, which the backend rejects at load
  /// time with a structured error; ``binary`` emits the equivalent
  /// binary segment-selector encoding instead (``n−1`` binaries,
  /// ``Σ z = 1``, ``λ_l ≤ z_{l−1} + z_l``) on backends without
  /// SOS2 only; ``binary_always`` emits it on every backend.
  OptName sos2_fallback {};
  /// Ordered-fill cap on PWL loss segments (default `true`): every flow
  /// segment column `seg_k` (and the `|f|` segment columns `v_l` of
  /// `tangent_signed_flow`) whose breakpoint interval `[b_{k−1}, b_k]`
  /// reaches past the line's enforced flow cap `tmax` gets the upper
  /// bound `max(0, min(w_k, tmax − b_{k−1}))` — the most it carries in
  /// the physical (ordered) fill at `|f| ≤ tmax`, so the segments
  /// together book at most the ordered secant at `tmax` (`R·tmax²/V²`
  /// when `tmax` is a breakpoint).  A valid tightening cut: it
  /// never removes a physical operating point and only bites when the
  /// segments cover more than `tmax` (a `loss_envelope` wider than the
  /// flow cap, or the `fp + fn` circulation of `piecewise`).  It limits
  /// non-physical loss inflation; it is not an arbitrage fix.  `false`
  /// restores the legacy width-only bounds.
  OptBool loss_segment_bound {};
  /// Bound for voltage-angle variables: `θ ∈ [−theta_max, +theta_max]`.
  /// When unset, `PlanningLP::auto_scale_theta` computes it as
  /// `Σ_l tmax_l · x_τ_l` (a topology-aware upper bound on the
  /// largest possible θ spread between any two buses) so the bound
  /// never artificially caps line flows below their `tmax`.  The
  /// historical hardcoded `2π` default is preserved as a fallback when
  /// `auto_scale=false`.
  OptReal theta_max {};
  /// Enable per-element automatic scaling (reservoir, LNG terminal,
  /// battery and storage energy, bus theta) that `PlanningLP` computes at
  /// construction time.  When unset or true, the default heuristics
  /// (adaptive emax → power-of-10 scale, median x_τ for
  /// scale_theta) run.  When set to false (typically via the
  /// `--no-scale` CLI flag), every auto-scale pass is
  /// skipped so LP coefficients stay in raw physical units —
  /// useful for debug / coefficient validation, at the cost of
  /// much higher solver kappa.
  OptBool auto_scale {};
  /// Energy auto-scale of batteries (`PlanningLP::auto_scale_storage`):
  /// a power of ten of `emax` (else `capacity`, `capmax`) — storages above
  /// 1000 MWh are scaled down, storages below 1 MWh up, clamped to
  /// [1e-3, 1e6].  An explicit `variable_scales` energy entry always wins.
  /// Unset or true: on (default).  Ignored (off) under `auto_scale = false`.
  /// Only LP conditioning changes; solutions, duals and outputs are in
  /// physical units either way.
  OptBool auto_scale_batteries {};
  /// Same energy auto-scale for the other StorageLP-based storages:
  /// ThermalStorage, HydrogenStorage, AmmoniaStorage and AllowancePool.
  /// Unset or true: on (default).  Reservoirs and LNG terminals keep their
  /// own rule under `auto_scale`.
  OptBool auto_scale_storage {};
  /// How the LP energy column scale of a state-carrying storage is chosen
  /// (`PlanningLP::auto_scale_*`): `"energy"` (default) picks the power of
  /// ten that brings `energy_equivalent_factor × col_scale` (MWh per LP
  /// unit) closest to 1, so every carrier (water in hm³, LNG in m³, MWh
  /// storages) enters the LP at about one MWh per unit; `"magnitude"` is
  /// the historical size rule (emax / 1000 for reservoirs and LNG, the
  /// symmetric band for batteries and storages).  An explicit
  /// `variable_scales` energy entry always wins; `auto_scale = false`
  /// disables both.  Inputs and outputs keep their physical units.
  OptName energy_scale_mode {};
  /// Penalty cost for unserved demand [$/MWh] (unset = 1000).  It is
  /// also the VOLL of the SDDP elastic slack price; when it is below
  /// 1 USD/MWh the slacks use the 1 USD/MWh fallback price
  /// (`PlanningOptionsLP::voll_fallback_price`).  `0` keeps the demand as
  /// it is (no curtailment price): only the slack price uses the
  /// fallback.
  OptReal demand_fail_cost {};
  /// Default stepwise demand-failure (VoLL) curve for demands that
  /// define neither ``fcost`` nor ``fail_segments``.  Takes precedence
  /// over ``demand_fail_cost``.  Segment costs are scalars.
  std::optional<Array<ScalarFailSegment>> demand_fail_segments {};
  /// Penalty cost for unserved spinning-reserve [$/MWh].
  OptReal reserve_shortage_cost {};
  /// Default penalty cost for unmet hydro rights [$/m³].
  /// Per-element `fail_cost` overrides this global default.
  OptReal hydro_spill_cost {};
  /// Default value (benefit) of exercising hydro rights [$/m³].
  /// Per-element `use_value` overrides this global default.
  OptReal hydro_use_value {};
  /// Spill operation & maintenance cost [USD/hm³] of every reservoir
  /// without its own `Reservoir.spill_om_cost` (default
  /// `PlanningOptionsLP::default_spill_om_cost` = 1 USD/hm³; `0` disables,
  /// byte-identical LP).  Capped per reservoir so its energy equivalent
  /// stays below `Reservoir::spill_om_max_energy_cost` (0.01 USD/MWh).
  /// Breaks spill-degenerate SDDP faces; see spill_om_cost.hpp.
  OptReal spill_om_cost {};
  /// Weighting of the SDDP elastic slacks between states.  Every elastic
  /// slack is priced in money as energy valued at VOLL
  /// (`max(1 USD/MWh, demand_fail_cost)`,
  /// `PlanningOptionsLP::elastic_voll`):
  /// `"energy"` = the α blend (`sddp_options.elastic_energy_alpha`) of the
  /// per-state price `VOLL × |energy_equivalent_factor| ×
  /// cost_factor(probability, discount)` and the uniform price `b × VOLL ×
  /// cost_factor`; `"penalty"` (default) = the uniform price only (α = 0).
  /// The PLP-parity modes (`state_repair`, `farkas_recursive`) are on the
  /// same money scale (their z slacks too); their cuts are divided by κ,
  /// so under `penalty` they equal the PLP unit-price cuts.
  OptName elastic_cost_model {};

  /// Demand-failure substitution with RHS shift (renamed from the
  /// legacy `demand_option_c` per §11.10 of
  /// `docs/analysis/naming-conventions.md`; both Options A and C
  /// substitute `fail = lmax − load`, but Option C *additionally*
  /// shifts the `+fail_cost·ecost·lmax` baseline off `obj_constant`
  /// onto the bus-balance and capacity rows — the new name
  /// describes that distinguishing behaviour rather than referencing
  /// an internal code label).  The legacy `demand_option_c` JSON
  /// key is accepted as an alias via the naming-dialects registry.
  ///
  /// When false (default): demand_lp emits the column as
  /// `load ∈ [0, lmax]` with cost = `−fail_cost × ecost` and folds
  /// the `+fail_cost × ecost × lmax` baseline into
  /// `lp.add_obj_constant(...)` (Option A — current behaviour).
  ///
  /// When true: column is `neg_fail = load − lmax ∈ [−lmax, 0]`,
  /// `obj_constant` stays at 0, and the baseline is absorbed by RHS
  /// shifts on the bus-balance row (`+(1+loss)·lmax`) and capacity
  /// row (`+lmax`).  The AMPL resolver receives a per-block offset
  /// so user constraints referencing `demand.load` keep their
  /// physical meaning (resolved as `col + lmax`).
  ///
  /// Option C eliminates the ~$105 B obj_constant baseline visible
  /// on CEN-scale runs — `get_obj_value()` matches
  /// `get_obj_value_raw() × scale_objective` exactly with no
  /// large-magnitude cancellation noise.  Demands whose load column
  /// is coupled by another element (a Converter's battery-charge
  /// demand, a Pump's demand) always stay on Option A: those rows
  /// need the column to carry `load`.
  OptBool demand_fail_rhs_shift {};

  /// Phase range expression controlling which phases use LP relaxation
  /// (all integer/binary variables become continuous).
  /// Syntax: `"all"`, `"none"` (default), `"0"`, `"1,3:5,8:"`, `":3"`.
  /// Sets `phase.continuous = true` on matching phases at LP setup time.
  /// Settable per cascade level or globally via
  /// `--set model_options.continuous_phases="all"`.
  OptName continuous_phases {};

  /// Commitment elements contribute no rows or columns at all: no u/v/w
  /// variables, no C1/C3 logic, no ramp / min up-down / startup rows,
  /// and not even the commitment's own `pmin` — a floor restored from
  /// `Commitment.pmin` would drag the u-gating back in.  Only
  /// `Generator.pmin` applies, exactly as when the element has no
  /// commitment at all (SDDP clásico: unidades térmicas dispatchables
  /// en [0, pmax]).  Intended for long-term LP/SDDP levels ahead of a
  /// short UC MIP (gtopt-daily writes it on every LP cascade level);
  /// the week MIP level keeps the commitment normally.  Default:
  /// `false`.
  ///
  /// Caveat: reserves / inertia / PAMPL accessors that read commitment
  /// state find none in a skipped level; do not combine with reserve
  /// gating on skipped commitments.
  OptBool skip_commitment {};

  /// Apply the hydro flow ramps (`Waterway.flow_ramp`,
  /// `Turbine.flow_ramp`: per-block ramp rates and the daily band) on
  /// chronological stages.  `true` (default): rows are built where the
  /// data sets a limit.  `false`: the ramp data stays in the case but no
  /// row is built (the LP is the one without ramps).
  OptBool use_flow_ramp {};

  /// Name of the naming dialect to enforce on input and output.
  ///
  /// When set, the alias→canonical canonicalization (input) emits a
  /// once-per-alias warning whenever an input key matches an alias whose
  /// `dialect` tag differs from this value — useful for catching
  /// mixed-dialect input.  The reverse output rename (canonical → alias)
  /// is also driven by this field: the JSON writer rewrites canonical
  /// keys to the chosen dialect's aliases when emitting `planning.json`
  /// (parquet column rename is deferred to a follow-up).
  ///
  /// Recognised values are the `dialect` tags in
  /// `share/gtopt/naming_dialects.json` (e.g. `"gtopt"`, `"plp"`,
  /// `"sddp"`, `"plexos"`, `"pypsa"`, `"pandapower"`).  Unset (default)
  /// preserves the pre-feature behaviour: every alias is accepted on
  /// input, every key is emitted in canonical form on output.
  ///
  /// Settable via `--naming-dialect <name>` or
  /// `--set model_options.naming_dialect=<name>`.
  OptName naming_dialect {};

  /// Strictness of unit strings read from files (SI unit
  /// catalog `share/gtopt/units_catalog.json`, `gtopt::units`):
  ///
  ///   * ``"strict"`` (default, or unset) — an unknown unit, a
  ///     case-variant of a catalog symbol (`KWh`, `kwh`) or a
  ///     deprecated alias is an error;
  ///   * ``"lenient"`` — deprecated aliases (`$`, `hm³`, `tCO2`, …) are
  ///     accepted with a warning and normalized.
  ///
  /// Case-variants are rejected in both modes.  Read by every reader
  /// of unit-carrying files (cut manifests, …) through
  /// `PlanningOptionsLP::units_mode()`.  Settable via
  /// `--set model_options.units_mode=lenient`.
  OptName units_mode {};

  /// Objective formulation switch (issue #519).
  ///
  ///   * ``"cost"`` (default, or unset) — minimize the standard
  ///     dispatch cost: Σ (generator gcost + fuel·heat_rate·gen +
  ///     demand_fail·fail + line_overload·slack + … etc.).
  ///   * ``"emissions"`` — minimize weighted emissions.  The generator
  ///     dispatch cost (``gcost`` + fuel·heat_rate on the
  ///     ``generation`` column, and the fuel cost of the piecewise
  ///     heat-rate segment slacks) is zeroed; each ``EmissionSource``
  ///     then adds ``w_z · weight × (1 − capture) × rate`` onto its
  ///     dispatch / fuel-burn columns.  Every other cost term (demand
  ///     fail, reserve, line overload, soft pmin, user-constraint
  ///     penalties, commitment costs, storage terminal values, boundary
  ///     cuts, CAPEX) is KEPT as given, and is read as tCO₂-eq of the
  ///     reference zone (see ``emission_slack_zone``): the
  ///     converters' ``--only-emissions`` overlay stamps those fields in
  ///     tCO₂-eq.  The objective, and every dual, is then in tCO₂-eq of
  ///     the reference zone; multiply by its ``price`` for money.  By
  ///     LP duality ``Reservoir/water_value_dual`` and
  ///     ``Battery/energy_dual`` carry the carbon opportunity cost of
  ///     stored water / energy (``scripts/gtopt_emission_dual``).
  ///     Emissions that the cost objective only REPORTS (the LNG flare
  ///     CO₂ + CH₄ slip) are COUNTED here instead of their money cost
  ///     (``reported_emission_cost``), and money-only fuel flows (LNG
  ///     delivery / spot cargoes, rerouted cargoes, ``GasSupply.cost``,
  ///     ``CarrierProcess.vcost``, ``CarrierConverter.ocost``) cost
  ///     0 tCO₂-eq (fuels emit where they are burnt), so
  ///     ``LngTerminal/energy_dual`` is the emission value of the
  ///     stored LNG [tCO₂-eq/m³].
  ///
  /// LP shape is identical between modes; only objective
  /// coefficients change.  See ``GeneratorLP::add_to_lp`` (slope
  /// zeroing) and ``EmissionSourceLP::add_to_lp`` (per-tonne adder).
  ///
  /// Settable via ``--set model_options.objective_mode=<name>``
  /// (there is no dedicated CLI flag).
  OptName objective_mode {};

  /// Reference emission zone of the ``objective_mode = "emissions"``
  /// objective.  Every non-emission objective term (the
  /// demand-fail, overload, soft-pmin, penalty, commitment, storage
  /// and boundary-cut costs, which the converters' ``--only-emissions``
  /// overlay stamps in tCO₂-eq) is read as tCO₂-eq of this zone, and
  /// each zone z's emissions are weighted ``w_z = price_z / price_ref``
  /// (1 when a price is unset), so the objective equals
  /// ``(1 / price_ref) · [Σ_z price_z · E_z + price_ref · S]`` — the
  /// money objective of the issue divided by the constant
  /// ``price_ref``: same optimum, duals in tCO₂-eq.
  ///
  ///   * unset (default) — the only ``EmissionZone`` when the system
  ///     has exactly one; with several zones, none (``w_z = price_z``).
  ///   * ``"<zone name>"`` — that zone.
  ///   * ``"none"`` — no reference: every zone is charged its absolute
  ///     ``price`` (1 when unset) and the piecewise heat-rate fuel cost
  ///     stays in the objective (the earlier emissions objective).
  ///
  /// Ignored unless ``objective_mode = "emissions"``.
  OptName emission_slack_zone {};

  /// Whether to enforce the per-stage `emin` floor as a HARD lower bound
  /// on the reservoir's stage-end volume (`efin =
  /// reservoir_energy_<last_block>`) and on the stage-start volume
  /// (`reservoir_sini`).
  ///
  /// `true` (default): both columns get `lowb = stage_emin`.  The floor is a
  /// hard constraint at the inter-stage handoff state, giving the strictest
  /// volume-constraint enforcement.  Intra-stage blocks still use `lowb = 0`
  /// (see `storage_lp.hpp`) so the energy-balance row keeps PLP-style
  /// headroom mid-stage.
  ///
  /// `false` (opt-out, PLP-style): both columns have `lowb = 0`.  The floor
  /// is not enforced as a constraint; SDDP convergence is responsible for
  /// keeping the trajectory above `emin`.  Matches PLP's per-stage LP where
  /// `ve<u>` is `Free` mid-stage and only `vf<u>` (future volume) has the
  /// `vmin` lower bound.  Use this if iter-0 of an SDDP cascade
  /// over-constrains the forward pass when state vars cluster at the floor.
  OptBool strict_storage_emin {};

  /// Apply the water travel times of the hydro links (`travel_*` of
  /// Waterway / Turbine / FlowRight, `spill_travel_*` of Reservoir).
  /// `false` (default): every link is instantaneous.  Off by default
  /// because the travel times are unvalidated: they come from our own
  /// calculations only.  `true`: applied in `method = monolithic`, and,
  /// with `periodic_water_travel = true` as well, on periodic stages
  /// (`Stage.periodic`, typical day / week) under every method.  Load-duration
  /// (non-periodic) stages of SDDP / cascade stay instantaneous.
  OptBool use_water_travel_time {};

  /// Water travel times on periodic stages (`Stage.periodic`: a typical
  /// day / week standing for `duration / period_hours` repetitions),
  /// read only with `use_water_travel_time = true`.
  /// `true`: the delay wraps around the period inside
  /// the stage (the arrival of block b is the release `τ` real hours
  /// earlier, modulo the period), exact for the steady periodic regime,
  /// no in-transit state, so it applies under SDDP / cascade too.
  /// Unset / `false` (default; the travel times are unvalidated, own
  /// calculations only): the earlier rules — a periodic stage is routed like a
  /// chronological one in `method = monolithic` (chained to the previous
  /// stage, in-transit state) and not at all under SDDP / cascade.
  OptBool periodic_water_travel {};

  /// Regulation ponds of the hydro plants (`Turbine.regulation_*`):
  /// `off` (default) keeps them pure run-of-river; `cyclic` turns every
  /// pond with energy >= `regulation_pond_min_mwh` into a cyclic storage
  /// (a Reservoir on the plant intake, System::expand_regulation_ponds).
  OptName regulation_ponds {};

  /// Energy threshold of `regulation_ponds = cyclic` [MWh] (default 0.5):
  /// smaller ponds stay run-of-river.
  OptReal regulation_pond_min_mwh {};
  /// Default `Reservoir.emin_ramp` (emin_ramp.hpp): `none` (default) or
  /// `from_eini`.  Under `strict_storage_emin = true`, a reservoir whose
  /// `eini` is below its `emin` gets the deliverable floor
  /// `min(emin, ramp level from eini)` instead of an infeasible hard
  /// `emin`.  A reservoir's own `emin_ramp` overrides it.
  OptName emin_ramp {};

  /// Assembly-time elimination of provably-zero LP columns/rows at the
  /// SOURCE element (e.g. the generator skips its generation column when
  /// `pmax == pmin == 0`; the reservoir skips a zero extraction column;
  /// reserve/inertia provisions skip a zero-ceiling column; the inertia
  /// zone skips a zero-requirement row).  Default `false`.
  ///
  /// Elements that reduce: Generator, Demand (zero-bound blocks),
  /// Reservoir (zero extraction), Waterway (`fmin = fmax = 0` blocks),
  /// Flow (fixed discharge folded into the junction RHS; monolithic, not
  /// for a flow a flow-mode Turbine converts), Turbine and Pump (the
  /// `flow ≤ capacity` row becomes a column bound), Junction (a drain
  /// with `drain_capacity = 0`), ReserveProvision / InertiaProvision
  /// (zero ceiling), ReserveZone (the [0, 0] column of a priced zero
  /// requirement; the row stays), InertiaZone (zero-requirement row),
  /// Fuel (a `min_offtake = 0` floor), LngTerminal / AllowancePool
  /// (pinned delivery / free allocation folded into the bank RHS),
  /// GasSupply (`fmin = fmax = 0` blocks), GasDemand (the fail column of
  /// a zero load), carrier demands (`lmin = lmax = 0` blocks).  Not
  /// reduced, by design: Line (a zero-rated block still couples the
  /// angles through KVL), Battery / Converter (a lossy round trip is not
  /// provably zero; their grid columns belong to other elements),
  /// water rights (a `RightBoundRule` may raise a zero bound in
  /// `update_lp`), profiles (an aperture may raise a zero profile).
  ///
  /// DEFAULT OFF — the un-reduced LP is the honest model and a modern
  /// solver's presolve (CPLEX / Gurobi) reduces it to the same core, often
  /// marginally faster (PLEXOS 20260517: CPLEX presolve takes
  /// both LPs to ~555k×820k; the un-reduced solve comes out ahead).  Enable
  /// with
  /// `--lp-reduction` (or `model_options.lp_reduction = true`) for the
  /// weak-presolve backends (CLP / CBC / HiGHS) that benefit from the
  /// smaller LP up front — they will not otherwise strip the provably
  /// zero columns, and a serial-barrier solver (HiGHS IPM) factorizes the
  /// bigger matrix on one core.
  ///
  /// NOT strictly optimum-neutral: the reservoir / provision / requirement
  /// skips are pure `[0,0]` columns or `Σ≥0` rows and never move the
  /// optimum, but the GENERATOR skip cascades into dropping a commitment
  /// `u/v/w` for the pmax==pmin==0 unit — a real `[0,1]` binary that lets
  /// the unit be committed (must-run noload / synchronous-condenser
  /// inertia).  Enabling reduction therefore encodes "no generation column
  /// ⟹ no commitment ⟹ no ancillary participation" and can shift the
  /// optimum slightly (+$20k / 0.004% on 20260517, ~94% of it a
  /// demand-failure / reserve-shortage penalty slack).  Second documented
  /// difference: a ReservoirSeepage / ReservoirDischargeLimit on a
  /// waterway block elided at `fmin = fmax = 0` drops its row for that
  /// block, while the un-reduced LP keeps `0 = c + s·efin` (seepage) /
  /// `0 ≤ b + s·efin` (limit), which constrain — or make infeasible —
  /// the end volume; the reduced LP reads "no seepage flow ⇒ no seepage
  /// relation".  Leaving it OFF keeps the faithful model.  Consumers never
  /// need this flag — the switch lives ONLY at the source.
  OptBool lp_reduction {};

  /// Relax the per-bus power-balance equality (`Σ generation·(1−lf) ±
  /// flows = Σ demand·(1+lf)`) to a `≥` inequality (`generation ≥
  /// demand`), i.e. free disposal of surplus: over-generation is allowed
  /// and the excess is discarded at zero cost.  Default `false` (strict
  /// balance).
  ///
  /// Reserve and inertia PRODUCTION are already `≥ requirement`
  /// (`reserve_zone_lp` / `inertia_zone_lp` emit `greater_equal` rows), so
  /// this flag only affects the bus balance.  Water balances, KVL, and
  /// commitment-logic equalities are NOT relaxed (they are physical /
  /// structural, not supply-demand balances).
  ///
  /// Marginal-theory note: with `≥`, a bus dual is `≥ 0` (over-supplied
  /// buses price at 0), removing the negative-LMP artefacts that a strict
  /// `=` balance produces under must-run/ancillary over-production.  Use
  /// with care — it changes the reported LMPs and lets the model spill
  /// generation for free.  `--set model_options.allow_oversupply=true`.
  OptBool allow_oversupply {};

  /// Planning-wide default self-discharge for every `Battery` whose own
  /// `annual_standing_loss` is ABSENT [p.u./year, linear convention: hourly
  /// drain = annual_standing_loss / 8760].  When unset, resolves to
  /// `PlanningOptionsLP::default_battery_annual_standing_loss` = `0.24`
  /// p.u./year (2 %/month × 12, the lithium-ion cell self-discharge; see
  /// `docs/input-data.md` → Battery for the references).  An explicit
  /// per-battery `annual_standing_loss` (including `0`) always wins.  Set to
  /// `0`
  /// (`--set model_options.battery_annual_standing_loss=0`) to restore the
  /// legacy lossless default for a whole case.  Applies to `Battery` only —
  /// Reservoir, LngTerminal and the other storages keep their own
  /// `annual_standing_loss` default of `0`.
  OptReal battery_annual_standing_loss {};

  /// Planning-wide per-MWh throughput cost ε_b [$/MWh, real cost units
  /// before `scale_objective`] on BOTH the charge (`finp`) and the
  /// discharge (`fout`) column of every `Battery` whose own `cost_eps` is
  /// unset, block-duration weighted like any energy cost.  The battery
  /// analogue of `loss_thermal_cost`: cycling `x` MWh in (and `η_rt·x` out)
  /// withdraws `(1−η_rt)·x` from the bus, earning `−π·(1−η_rt)·x` at bus
  /// price π, and costs `ε_b·(1+η_rt)·x`, so the cycle is unprofitable
  /// while `π > −ε_b·(1+η_rt)/(1−η_rt)` (−0.95 $/MWh at η_rt = 0.81;
  /// never at η_rt = 1); it also breaks the zero-cost charge/discharge
  /// LP degeneracy.  Unset resolves to
  /// `PlanningOptionsLP::default_battery_cost_eps` = 0 (off); 0.1 $/MWh
  /// (as `loss_thermal_cost`) is recommended to suppress simultaneous
  /// charge/discharge under negative prices.
  OptReal battery_cost_eps {};

  /// Emit the battery power-envelope valid inequality
  /// `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` per block on every
  /// battery converter (`Converter/power_envelope` rows).  Default
  /// `true`.  It cuts simultaneous full-power charge + discharge, the
  /// LP vertex a lossy battery uses to dump surplus energy; partial
  /// simultaneous operation inside the envelope remains LP-feasible.
  /// Set `false` to reproduce the pre-envelope LP.
  OptBool battery_power_envelope {};

  /// Emit the single-period convex-hull facets of exclusive battery
  /// operation (Elgersma et al. 2024) per block:
  /// `a·e_{k−1} + η_in·Δ·p_charge ≤ emax` and
  /// `a·e_{k−1} − Δ·p_discharge/η_out ≥ emin` (`Battery/envelope_up`,
  /// `Battery/envelope_dn` rows).  Valid for every non-simultaneous
  /// schedule, so the LP optimum can only move toward the MIP one; it
  /// removes simultaneous charge + discharge whenever one direction alone
  /// would overflow / underflow the store (e.g. a battery shorter than
  /// the block under negative prices).  Default `false` (LP unchanged).
  OptBool battery_energy_envelope {};

  /// Post-solve battery simultaneity check: flag blocks
  /// where a battery charges AND discharges more than
  /// `battery_simultaneity_tol` MW, log the count, the MWh burned
  /// (`min(p_c, p_d)·(1/η_out − η_in)·Δ`) and the worst blocks, and
  /// write `Battery/simultaneous_sol` [MW] and
  /// `Battery/simultaneous_loss_sol` [MWh] for the flagged blocks.
  /// Report-only.  Default `true`.
  OptBool battery_simultaneity_check {};

  /// Apply the single charge/discharge mode binary (`Battery.mode_binary`)
  /// to every battery converter that leaves `mode_binary` unset: one
  /// per-block mode column `z` with `p_discharge ≤ Pd·z` and
  /// `p_charge ≤ Pc·(1 − z)`.  A battery with its own `mode_binary`
  /// value, with a mode commitment (`commitment`, a mode Commitment) or
  /// with a positive charge / discharge floor keeps its own form.
  /// Integer only where commitments are integer (relaxed in continuous
  /// phases, omitted under `skip_commitment`).  Default `false`.
  OptBool battery_mode_binary {};

  /// Tolerance [MW] of `battery_simultaneity_check`: a block is flagged
  /// when `min(p_charge, p_discharge)` exceeds it.  Default `1e-4`.
  OptReal battery_simultaneity_tol {};

  /// Battery charge/discharge formulation (`battery_flow_mode.hpp`):
  /// `"split"` (default) — separate charge and discharge columns with the
  /// equality SoC balance (synthetic Generator / Demand / Converter);
  /// `"single"` — one signed column `p` (+ = discharge) in the bus
  /// balance and two SoC rows `e_{t+1} ≤ a·e_t − Δ·p/η_d`,
  /// `e_{t+1} ≤ a·e_t − Δ·η_c·p` (exact while spilling energy never
  /// pays, i.e. non-negative prices).  `Battery.flow_mode` overrides it
  /// per battery.
  OptName battery_flow_mode {};

  /// Post-solve energy-spill check of `single`-flow batteries: `"warn"`
  /// (default) logs count / worst block / bus LMP and writes
  /// `Battery/spill_sol`; `"error"` also fails the run; `"off"` skips it.
  /// O(blocks) over the solution, no extra solve.
  OptName battery_spill_check {};

  /// Tolerance of `battery_spill_check`, relative to the block energy
  /// capacity (`max(emax, 1 MWh)`).  Default `1e-6`.
  OptReal battery_spill_tol {};

  /// Formulation of the Demand minimum energy `emin`
  /// (`demand_emin_mode.hpp`): `"served"` (default) — the floor acts on
  /// the served load, `Σ Δ·ℓ + u ≥ E` per stage (or day), the shortfall
  /// `u` priced at `Demand.ecost` and hard when `ecost` is unset;
  /// `"lman"` — the legacy PLP extra load `lman` rewarded at `ecost`
  /// (fallback `fcost` → `demand_fail_cost`, or the 1 USD/MWh fallback
  /// price when that is below 1 USD/MWh).
  /// `Demand.emin_mode` overrides it per demand.
  OptName demand_emin_mode {};

  /// How `validate_planning` treats a ReserveZone requirement that depends
  /// on endogenous (dispatch) quantities — `load_term:
  /// "endogenous_generation"`, plane `flow_coef` on `flow_lines`,
  /// contingency candidates with lines (signed flow) or
  /// `contingency_includes_reserve`, `inertia_term: "endogenous"`.  Such a
  /// coupling puts `β·μ` (plane coefficient × reserve price) into the LMP
  /// of every bus that reaches the coupled column, which can price buses
  /// negative.  `"warn"` (default) logs a warning, `"error"` rejects the
  /// case, `"off"` is silent.
  OptName reserve_coupling {};

  /// How `validate_planning` treats a Commitment that carries inter-block
  /// data (ramps, start-up / shut-down costs and ramps, min up / down
  /// times, start tiers or counts, `commitment_period`, `initial_power`)
  /// while one of its stages is not `chronological`.  Such a stage uses
  /// the per-block formulation (u only, `pmin·u ≤ g ≤ Pmax·u`), which
  /// ignores that data.  `"warn"` (default) logs ONE warning per run
  /// listing the affected commitments (count and the first names),
  /// `"error"` rejects the case, `"ignore"` is silent (#1159).  The same
  /// option governs LineCommitment, which builds NOTHING on such a stage
  /// (the line stays closed in every block): one more warning listing
  /// the LineCommitments (#1181).
  OptName uc_nonchronological_data {};

  /// How nodal prices (bus balance duals, reduced costs) are recovered
  /// after a MIP (unit-commitment) solve.  The reported dispatch is the
  /// MIP solution in every mode; only the duals change.  Values (see
  /// `PricingMode`, `include/gtopt/pricing_mode.hpp`):
  ///   * `"fixed"` (default) — fix every integer at the MIP incumbent and
  ///     re-solve the LP (the classic restricted / "IP" pricing).
  ///   * `"relaxed"` — duals of the LP relaxation of the full MIP (all
  ///     integers continuous in their bounds), solved as a separate
  ///     pricing pass after the MIP.  Approximates convex-hull pricing
  ///     when the UC formulation is tight.
  ///   * `"fast_start"` — integers fixed at the incumbent EXCEPT the
  ///     commitment u/v/w columns of fast-start units, which are relaxed
  ///     to continuous [0,1] (PJM/NYISO "integer relaxation" fast-start
  ///     pricing).
  /// A pricing LP that is not optimal falls back to `"fixed"` prices
  /// (warned and recorded in `pricing.csv`).  CLI: `--pricing-mode`.
  OptName pricing_mode {};

  /// Market price convention preset (`PriceConvention`,
  /// `include/gtopt/pricing_mode.hpp`): `"default"`, `"cl"`, `"pe"`,
  /// `"bo"`, `"pjm"`, `"nyiso"`, `"ercot"`.  Supplies `pricing_mode` when
  /// that is unset; an explicit `pricing_mode` wins.  Sources per market in
  /// docs/market-price-conventions.md.  CLI: `--price-convention`.
  OptName price_convention {};

  /// Auto rule threshold [h] for `Commitment.fast_start`: a commitment
  /// without an explicit `fast_start` is fast-start when both
  /// `min_up_time` and `min_down_time` (unset = 0) are `<=` this value.
  /// gtopt has no startup-time / notification-time field, so the rule
  /// uses min up/down only.  Default 1 h.
  OptReal fast_start_max_hours {};

  /// Ramp-rate discretisation for `Commitment.ramp_up` / `ramp_down`:
  ///  - `"backward"` (default, block and point stages): the interval
  ///    slope `−RD·u_k·h_k − SD·w_k ≤ p_k − p_{k−1} ≤ RU·u_{k−1}·h_k +
  ///    SU·v_k` with `h_k` the block length (block stages) or the node
  ///    spacing `t_k − t_{k−1}` (point stages; cyclic stages wrap
  ///    `h_0 = t_0 + H − t_{N−1}`).
  ///  - `"central2"` (opt-in, not recommended): second-order derivative
  ///    on the node grid `t_b`: interior `P'(t_k) = [h₋²P_{k+1} −
  ///    h₊²P_{k−1} + (h₊² − h₋²)P_k] / (h₊h₋(h₊ + h₋))`.  It is a convex
  ///    combination of the two adjacent slopes, so a zig-zag (with the
  ///    cyclic wrap, the checkerboard null vector) passes the rows with
  ///    arbitrarily large interval slopes.  A warning is issued.
  OptName ramp_formula {};

  /// `central2` only: treat the stage as a cycle (the first and last nodes
  /// use the wrapped neighbour across the period end, `period_hours`)
  /// instead of the one-sided end differences.  Default false.
  OptBool ramp_wrap {};

  /// Commitment state across consecutive stages of the SAME phase (one
  /// LP; default true): the first period of a stage continues the last
  /// period of the previous stage instead of restarting from
  /// `Commitment.initial_status` (`u₀ − u_last − v₀ + w₀ = 0`); when the
  /// stage boundary is not a `commitment_breaks` hour the two pieces are
  /// one cell (`v₀ = w₀ = 0`); min up / down windows and the ramps look
  /// back into the previous stage.  Never crosses a phase (an SDDP / LP
  /// boundary keeps `initial_status`).  `false` restores the per-stage
  /// restart (the LP before this option, byte for byte).
  OptBool commitment_cross_stage {};

  /// Prohibited operating zones of the commitments
  /// (`Commitment.prohibited_zones`, default true): the band binaries and
  /// rows are emitted on integer commitments.  `false` ignores every zone
  /// (the LP before the field, byte for byte).
  OptBool use_prohibited_zones {};

  /// Unit-commitment formulation on chronological block stages:
  ///  - `"energy_block"` (default): the tight three-binary model on
  ///    block-average power (C2 generation bounds, C4/C5 ramps between
  ///    block averages).
  ///  - `"power_based"`: Morales-España et al. power-based UC — the
  ///    power at every block boundary is a column, each block energy is
  ///    the trapezoid of its two boundary powers (read by the bus
  ///    balance, costs, fuel, emissions and storage through the
  ///    generation column), ramps bound the instantaneous power,
  ///    start-up / shut-down trajectories carry their energy and the
  ///    reserves are power-capacity and ramp-capability reserves.
  ///    Binaries stay on the (uniform, >= 1 h) commitment grid.
  /// `Commitment.uc_formulation` overrides it per unit.  See
  /// docs/unit-commitment.md §4.6.
  OptName uc_formulation {};

  /// Storage-balance time integration on (possibly non-uniform) node grids:
  ///  - `"block"` (default): `e_b = e_{b−1} + f_b·Δt_b` (block weight).
  ///    `"cc"` / `"clenshaw_curtis"` are aliases: on a Chebyshev node grid
  ///    the block weights are the Clenshaw–Curtis weights (node 0 carries
  ///    `w_0 + w_N`), so the closed-period ΣΔe is exactly the CC
  ///    quadrature of the net flow — the one that integrates energy and
  ///    cost.  As sparse as a block balance, positive weights.
  ///  - `"trapezoid"`: 2 coefficients per row, the increment over
  ///    `[t_{k−1}, t_k]` is `(t_k − t_{k−1})/2·(f_{k−1} + f_k)`; exact for
  ///    linear flows; columns corrected as below.
  ///  - `"lg4"` / `"lg6"`: banded local Lagrange rule on the
  ///    node times (`Block.time`, default block midpoints): the increment
  ///    over `[t_{k−1}, t_k]` integrates the cubic / quintic interpolant of
  ///    the flows on the 4 / 6 nearest nodes, columns corrected so the
  ///    period total equals the block-weight (Clenshaw–Curtis) quadrature;
  ///    `e_k` is then the level AT node `t_k` (last one at the period end).
  ///  - `"lg4_pos"` / `"lg6_pos"` (recommended high-order rule): same,
  ///    negative weights clipped to 0, then a balanced row / column
  ///    scaling keeps every weight ≥ 0 with column sums = block weights
  ///    and row sums = interval lengths.
  ///  - `"lg4"` / `"lg6"` with signed weights are NOT recommended for an
  ///    LP: negative weights shift energy between intervals (phantom
  ///    shifts) and invalidate the charge / discharge envelope (built
  ///    from max(D, 0) when used).
  /// Only the storage's own charge / discharge / drain flows are banded.
  /// Resolution per storage element: the element's own
  /// `storage_integration` → `reservoir_storage_integration` (reservoirs)
  /// / `battery_storage_integration` (batteries and the other energy
  /// storages) → this global value → the built-in per-type default
  /// (`lg4_pos` for reservoirs, `block` otherwise).  Block stages always
  /// use the block recursion.
  OptName storage_integration {};

  /// Point-stage storage integration of reservoirs (see
  /// `storage_integration`).  Unset: the global value, else `lg4_pos` —
  /// a reservoir's intermediate-level error times its accumulated
  /// production factor can be as large as a battery's whole generation.
  OptName reservoir_storage_integration {};

  /// Planning-level default of `Reservoir.spill_mode`: `"free"` (default;
  /// the drain is usable at any storage level) or `"overflow"` (the drain
  /// is an uncontrolled overflow spillway at `spill_crest`).  See
  /// `SpillMode`.
  OptName reservoir_spill_mode {};

  /// Planning-level default of `Reservoir.spill_profile`: `"auto"`
  /// (default; one spill flow per non-chronological stage, free by block
  /// on chronological stages), `"uniform"` or `"free"`.  See
  /// `SpillProfile`.
  OptName reservoir_spill_profile {};

  /// Cycles of a periodic stage that hold the volume limits of the
  /// reservoirs with a state variable, under `periodic_storage`:
  /// `"last"` (default: the last cycle only), `"first_last"` or `"none"`
  /// (only the stage start and end levels).  `Reservoir.periodic_bounds`
  /// overrides it per reservoir and stage.  See `PeriodicBounds`.
  OptName reservoir_periodic_bounds {};

  /// Margin [hm³] over the volume cap of reservoirs and water rights
  /// inside a stage (at most 0.1 % of the cap); the stage-end cap of a
  /// reservoir stays exact.  A full storage has two valid water values at
  /// its cap and the solver picks one, sometimes with the wrong sign;
  /// 0.01 makes it unique.  Default 0 (off).
  OptReal storage_cap_margin {};

  /// Point-stage storage integration of batteries and the other energy
  /// storages (hydrogen, thermal, ammonia).  Unset: the global value,
  /// else `block`.
  OptName battery_storage_integration {};

  /// Planning-level default of `Commitment.long_transition` ("on" /
  /// "off" / "no_uc") for cyclic units whose min up / down time or start
  /// window exceeds the typical period.  Explicit only: every affected
  /// unit still gets a warning.  Unset: undeclared units are an error.
  OptName long_transition {};

  /// Expansion of `Battery.commitment = true`:
  /// `"converter"` (default) — the discharge Commitment `uc_<bat>_gen`
  /// plus the Converter's own per-block `u_charge` binary (legacy LP);
  /// `"commitment"` — two binary Commitments, `uc_<bat>_gen` (discharge)
  /// and `uc_<bat>_dem` (charge), so every Commitment option applies to
  /// both modes.  Explicit battery-mode Commitments are honoured either
  /// way.
  OptName battery_commitment_model {};

  /// Legacy always-on battery commitment: synthesise the LP-relaxed
  /// discharge Commitment `uc_<bat>_gen` (u ∈ [0, 1], zero cost) for
  /// EVERY bus-form battery, even without `Battery.commitment` or an
  /// explicit battery-mode Commitment.  Default `false`: a battery gets
  /// no commitment columns / rows unless the modeller asks for battery
  /// commitment.  Only for inputs whose user constraints reference
  /// `commitment("uc_<bat>_gen")` of plain batteries (PLEXOS Units).
  /// Ignored (warning) under `method = sddp` / `cascade`.
  OptBool battery_commitment_synthetic {};

  /// Planning default of `Commitment.commitment_breaks`: the daily
  /// commitment grid (cell boundaries in hours of the day, [0, 24),
  /// strictly increasing, e.g. `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]`)
  /// for every unit without its own `commitment_breaks`,
  /// `commitment_period` or `commitment_grid` "block" / "cells".  Unset
  /// (default) = no daily grid.
  std::optional<std::vector<Real>> commitment_breaks {};

  /// Default integrality of the commitment startup / shutdown columns
  /// (v / w); `Commitment.transition_integrality` overrides it per unit.
  /// See `TransitionIntegrality` (transition_integrality.hpp):
  ///   * `"auto"` (default) — binary (exact);
  ///   * `"continuous"` — always continuous in [0, 1] (not exact with
  ///     start / stop ramps);
  ///   * `"binary"` — always binary;
  ///   * `"selective"` — continuous, and binary only for the units whose
  ///     v / w enter a ramp, startup-tier, power-based, min-starts or
  ///     user / PAMPL row or carry a negative cost (decided after the LP
  ///     is assembled; exact, see transition_integrality.hpp).
  /// The status u is always integer on a MIP build; `relax`,
  /// `continuous_phases` and `--no-mip` relax u, v, w together.
  OptName transition_integrality {};

  /// REMOVED 2026-11-26 — the commitment rows `v <= u` / `w <= 1 - u`
  /// no longer exist.  The key is still parsed (bool or name) so old
  /// inputs load; `validate_planning` warns once and it is ignored.
  OptBoolOrName transition_status_rows {};

  /// Default integrality of the hot / warm / cold startup-tier selectors;
  /// `Commitment.startup_tier_integrality` overrides it per unit.
  /// `"continuous"` (default: the tier rows are totally unimodular once
  /// v / w are integral) or `"integer"`.  See `StartupTierIntegrality`.
  OptName startup_tier_integrality {};

  /// Default loss allocation of every line (`LossAllocationMode`,
  /// line_enums.hpp): `"receiver"`, `"sender"` or `"split"`.  Per-line
  /// `Line.loss_allocation_mode` overrides it.  Unset (default): the
  /// allocation follows the losses mode — `split` for the signed-flow
  /// mode `tangent_signed_flow` (the only sign-symmetric allocation of a
  /// single signed flow column), `receiver` for every other mode.  An
  /// explicit `receiver` / `sender` (global or per line) with
  /// `tangent_signed_flow` is overridden to `split` with a warning.
  OptName loss_allocation_mode {};

  /// How a line's thermal limit (`tmax_ab` / `tmax_ba`, and the
  /// installed capacity of expandable lines) interacts with its loss
  /// variable.  See `LineThermalLimitMode` (line_enums.hpp):
  ///   * `"flow"` (default) — the limit applies to the flow variable
  ///     only (no extra constraint; historical behaviour);
  ///   * `"sending"` — the sending-end power, i.e. the flow plus the
  ///     share of the loss the line's `loss_allocation_mode` books at
  ///     the sending bus, stays within the limit;
  ///   * `"full"` — flow plus the whole loss stays within the limit
  ///     (`f + p_loss ≤ tmax` per direction).
  /// Per-line `Line.line_thermal_limit_mode` overrides this default.
  OptName line_thermal_limit_mode {};

  /// Loss model of an UNLIMITED line (no `tmax` / capacity, or a cap
  /// >= the 9999 MW placeholder; no `loss_envelope`, not expandable).
  /// See `UnlimitedLineLosses` (line_enums.hpp):
  ///   * `"none"` (default) — the line is lossless, one free signed
  ///     flow column, whatever its loss mode;
  ///   * `"tangent_signed_flow"` — losses kept with the
  ///     `tangent_signed_flow` model over the physical range of the
  ///     system;
  ///   * `"keep"` — the line's own loss mode over the physical range
  ///     (historical behaviour).
  OptName unlimited_line_losses {};

  /// PWL shape of the `tangent_signed_flow` loss rows (see
  /// `LineLossPwl`, line_enums.hpp; deprecated alias
  /// `line_losses_lower_bound`).  Both shapes are `ℓ ≥` rows and ℓ is
  /// minimized, so ℓ equals the chosen PWL:
  ///   * `"tangent"` (default) — outer approximation: K tangents of
  ///     `c·f²` over the signed range, K = `loss_segments`;
  ///     underestimates by at most `c·(F/K)²` (historical LP);
  ///   * `"secant"` — inner approximation: ⌈K/2⌉ secants of `c·|f|²` per
  ///     direction (K = 8 means 4 per direction); overestimates by at
  ///     most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating;
  ///   * `"centered"` — the secant rows lowered by `c·w²/8` (`w = F/m`,
  ///     each piece by its own width): error `±c·F²/(8m²)`, exact at 0
  ///     via `ℓ ≥ 0`, same rows as `secant`;
  ///   * `"mean_value"` — the secant rows lowered by `c·w²/6` (the
  ///     least-squares line per piece): zero mean error per piece, error
  ///     in `[−c·w²/6, +c·w²/12]` (below `c·f²` near the nodes).  Strict
  ///     footprint: pieces on `±f` only, no |f| proxy / chord / λ
  ///     ladder, the loss column bound `c·F²` is the only upper limit.
  ///     With `line_losses_secant_nodes = "quadratic"` = the P2L layout.
  /// Per-line `Line.line_losses_pwl` overrides this default.
  OptName line_losses_pwl {};

  /// Tangent points of `tangent_signed_flow` (only with
  /// `line_losses_pwl = "tangent"`;
  /// see `LineLossTangentPoints`, line_enums.hpp), m = ⌈K/2⌉ per
  /// direction:
  ///   * `"midpoint"` (default) — `t_k = F·(2k − K − 1)/K` (historical);
  ///   * `"rating"` — `±j·F/m`: exact at 0 (ℓ ≥ 0 is the free tangent
  ///     there) and at the rating F;
  ///   * `"minimax"` — `±j·F/(m + ½)`: equi-oscillating error, max
  ///     underestimate `c·F²/(2m + 1)²`.
  /// Per-line `Line.line_losses_tangent_points` overrides this default.
  OptName line_losses_tangent_points {};

  /// Breakpoints of the `tangent_signed_flow` secant-family pieces
  /// (`line_losses_pwl = "secant" | "centered" | "mean_value"`; see
  /// `LineLossSecantNodes`, line_enums.hpp), m = ⌈K/2⌉ pieces per
  /// direction:
  ///   * `"uniform"` (default) — `x_j = j·F/m` (historical);
  ///   * `"quadratic"` — `x_j = F·(j/m)²`: narrow pieces near zero flow.
  /// Per-line `Line.line_losses_secant_nodes` overrides this default.
  OptName line_losses_secant_nodes {};

  /// Radial-line detection: `"off"` (default; no detection, LP
  /// unchanged), `"report"` (detect radial lines and their structural
  /// flow direction and log them; LP unchanged) or `"structural"`
  /// (also apply the certified one-way and dead-end lines).  See
  /// `LineDirectionMode` (line_enums.hpp) and `line_direction.hpp`.
  /// Per-line `Line.flow_direction` overrides it.
  OptName line_direction_mode {};

  /// Formulation of piecewise `ReservoirSeepage` segments:
  /// `"convex_hull"` (default, see below), `"max_of_lines"` (`q >=
  /// c_k + s_k·efin` for every segment,
  /// the curve evaluated at the end-of-stage volume, no per-stage floor)
  /// `"segment_at_start"` (PLP: the segment selected at the
  /// start-of-stage volume, one equality row), `"convex_hull"` (the
  /// convex hull of the curve over the efin range: exact for convex
  /// and concave curves up to the hull gap, any shape, SDDP-valid) or
  /// `"exact_mip"` (q = curve(efin) with one binary per piece;
  /// monolithic only) or `"segment_at_start_hull"` (PLP form on the first
  /// stage of each phase, `convex_hull` on its later stages).  See
  /// `SeepageMode`.
  OptName seepage_mode {};

  /// Reservoirs (uid or name) that `seepage_mode` applies to.  Unset, an
  /// empty list or an entry `"all"` select every reservoir (the
  /// behaviour without this field); the seepage of any other reservoir
  /// keeps the built-in default (`convex_hull`).  See
  /// `effective_seepage_mode`.
  std::optional<std::vector<SingleId>> seepage_mode_reservoirs {};

  /// How a `ReservoirProductionFactor` curve enters the turbine
  /// conversion row: `"fixed"`, `"iterative"` (default, coefficient
  /// re-evaluated between solves), `"stage_start"` (the same at the
  /// volume the stage starts with, PLP) or `"taylor"` (first-order plane
  /// in the reservoir volume, head value inside the LP).  See
  /// `ProductionFactorMode`.
  OptName production_factor_mode {};

  /// Network power-flow model: `"dc"` (default; transport / DC power
  /// flow, today's LP) or `"lindistflow"` (linearised DistFlow for
  /// radial distribution feeders: squared voltages, reactive power,
  /// taps, MVA polygons).  See `NetworkModel` (line_enums.hpp).
  OptName network_model {};

  /// Sides of the polygon that approximates a line's MVA circle
  /// `P² + Q² ≤ S²` under `network_model = "lindistflow"` (default 8;
  /// 0 = no polygon, only the active-power `tmax`).  The polygon
  /// circumscribes the circle (over-estimate ≤ 1/cos(π/n) − 1).
  OptInt mva_polygon_sides {};

  /// Inscribe the LinDistFlow MVA polygons in the circle instead of
  /// circumscribing it (default false): every polygon row's radius is
  /// scaled by cos(π/n), so `√(P² + Q²) ≤ S` holds exactly at the cost
  /// of up to 1 − cos(π/n) of the rating (7.6 % for n = 8).  Applies to
  /// the line MVA polygon, `Generator.smax` and `s_rating_pu`.
  OptBool mva_polygon_inscribed {};

  /// Radiality under `network_model = "lindistflow"`: the in-service
  /// lines (switchable lines, built candidates, replaced lines) form a
  /// spanning forest rooted at the source buses (single-commodity-flow
  /// form).  Default false: no radiality rows.
  OptBool ldf_radiality {};

  /// Loop (KVL) rows under `network_model = "lindistflow"`: `"off"`
  /// (default, today's LP) or `"auto"` (linearised angle-drop rows on
  /// the loops of the LinDistFlow lines, in the `ldf_mesh_form`; none
  /// on a radial network).  See `LdfLoopRows` (line_enums.hpp).
  OptName ldf_loop_rows {};

  /// Bounds of the reactive-flow column `Line.qflow` under
  /// `network_model = "lindistflow"`: `"free"` (default, today's LP) or
  /// `"rating"` (|Q| bounded by the MVA polygon extent; implied by the
  /// polygon rows, it only removes free columns).  See `LdfQflowBound`.
  OptName ldf_qflow_bound {};

  /// Form of the LinDistFlow loop rows: `"angle"` (default; angle
  /// columns on meshed buses, one row per meshed line) or `"cycle"`
  /// (one row per fundamental cycle).  See `LdfMeshForm`.
  OptName ldf_mesh_form {};

  /// Voltage margin [p.u.] added to every bus `vmin_pu` under
  /// `lindistflow` (default 0): the LP keeps the far end that much
  /// above the limit to cover the LinDistFlow optimism (no series
  /// losses in the voltage drop).
  OptReal ldf_vmin_margin {};

  /// Voltage margin [p.u.] subtracted from every bus `vmax_pu` under
  /// `lindistflow` (default 0): the LP keeps the voltages that much
  /// below the limit to cover the LinDistFlow pessimism of the voltage
  /// rise (the series-loss term `|z|²ℓ`, always ≥ 0, that LinDistFlow
  /// drops lifts the AC voltages above the LinDistFlow ones).
  OptReal ldf_vmax_margin {};

  /// Mixed per-zone network model under `network_model =
  /// "lindistflow"`: buses above this nominal voltage [kV] keep the DC
  /// model (angles, KVL rows), the others LinDistFlow; a line between
  /// the zones is a boundary branch (`Bus.network_model` overrides per
  /// bus).  Unset (default): every bus is LinDistFlow.
  OptReal ldf_voltage_max {};

  /// Reactive power at the DC / LinDistFlow boundary (mixed model):
  /// `"pf_band"` (default; `|Q| ≤ tan(acos pf)·(P⁺ + P⁻)` per boundary
  /// branch) or `"free"`.  See `LdfBoundaryQ` (line_enums.hpp).
  OptName ldf_boundary_q {};

  /// Power factor of the boundary band (default 0.95).
  OptReal ldf_boundary_pf {};

  /// Cost of `|Q|` at the boundary branches [$/MVArh] (default 0).
  OptReal ldf_boundary_q_cost {};

  /// Reactive power of a `pf_band` boundary branch on export (the zone
  /// feeds the DC zone): `"free"` (default; only the MVA polygon) or
  /// `"band"` (the symmetric band).  See `LdfBoundaryExportQ`.
  OptName ldf_boundary_export_q {};

  /// Inductive power factor of the band on import, `Q_in ≤
  /// tan(acos pf)·p⁺` (unset: `ldf_boundary_pf`; NTSyCS < 30 kV: 0.93).
  OptReal ldf_boundary_pf_ind {};

  /// Capacitive power factor of the band on import, `−Q_in ≤
  /// tan(acos pf)·p⁺` (unset: `ldf_boundary_pf`; NTSyCS < 30 kV: 0.96).
  OptReal ldf_boundary_pf_cap {};

  /// Import / export binary per boundary branch and block so the band
  /// is exact (default true; false = LP relaxation, see
  /// docs/formulation §5.6 bis).
  OptBool ldf_boundary_export_guard {};

  /// Phase model of the LinDistFlow rows: `"balanced"` (default; the
  /// LP is unchanged) or `"coupled"` (the mutual impedance of
  /// `Line.ldf_mutual_*` couples the drop rows of the phase lines of a
  /// section, three-phase LinDistFlow).  See `LdfPhaseModel`.
  OptName ldf_phase_model {};
  /// In-process AC power-flow check of the LinDistFlow solution
  /// (`network_model = "lindistflow"`, monolithic): `"off"` (default),
  /// `"report"` (AC power flow of every block after the solve; Bus
  /// `vac_sol`, Line `iac_sol` / `lossac_sol`, `ac_check.csv`) or
  /// `"slp"` (sequential LP: the AC terms LinDistFlow drops are fed back
  /// into the rows and the LP re-solved until the LP voltages match AC).
  OptName ldf_ac_check {};

  /// AC power-flow method: `"auto"` (default: radial sweep, loop
  /// compensation when meshed, Newton–Raphson fallback), `"sweep"` or
  /// `"newton"`.
  OptName ldf_ac_method {};

  /// AC power-flow convergence tolerance [p.u.] (default 1e-10).
  OptReal ldf_ac_tolerance {};

  /// Fractionally built LinDistFlow lines (LP relaxation of a
  /// candidate / switch) in the AC check: `"scale"` (default; admittance
  /// × built fraction, an approximation, warned) or `"skip"` (no AC
  /// check of a stage with a fractional line).
  OptName ldf_ac_fractional {};

  /// Max re-solves of `ldf_ac_check = "slp"` (default 8).
  OptInt ldf_slp_iterations {};

  /// SLP stop: max |V_LDF − V_AC| [p.u.] (default 1e-4).
  OptReal ldf_slp_tolerance {};

  /// SLP stop: relative objective change (default 1e-4).
  OptReal ldf_slp_obj_tolerance {};

  /// SLP under-relaxation of the AC terms in (0, 1] (default 1).
  OptReal ldf_slp_damping {};

  /// SLP trust region [p.u.²] on the bus squared voltages w around the
  /// previous iterate (default 0 = off); halved whenever max |ΔV| does
  /// not improve.
  OptReal ldf_slp_trust_region {};

  /// SLP: fix every integer column at its first (MIP) solution and
  /// iterate on the LP (default true); false re-solves the MIP.
  OptBool ldf_slp_fix_integers {};

  /// SLP: calibrate the LinDistFlow drop coefficients from the AC
  /// points (per line and stage, least squares over the blocks, after
  /// Taheri, Gupta & Molzahn, IEEE TSG 17(2), 2026; default false).
  OptBool ldf_calibrate {};

  /// AC-check every k-th block of each stage (default 1 = every block;
  /// > 1 only for quick runs).
  OptInt ldf_ac_block_stride {};

  /// Threads of the AC check (blocks in parallel; 0 = hardware).
  OptInt ldf_ac_threads {};

  /// Who takes the AC-minus-scheduled P mismatch in the AC check:
  /// `"single"` (default: the reference bus, a radial feeder's
  /// substation), `"headroom"`, `"pmax"` or `"marginal"` (distributed
  /// over the units by pmax − p, by pmax, or over the block's marginal
  /// units).
  OptName ldf_ac_slack {};

  /// Formulation of the replacement disjunction under `lindistflow`:
  /// `"big_m"` (default: big-M drop pairs per line) or `"hull"` (one
  /// exact drop row over the replaced line and its alternatives, the
  /// convex hull with equal fixed taps).  See `LdfDisjunction`.
  OptName ldf_disjunction {};

  /// Floor of the LinDistFlow zero-impedance tie test: `"absolute"`
  /// (default: `dc_line_reactance_threshold`) or `"level"` (per voltage
  /// level, `tiny_reactance_rel_threshold × median |Z|/V²` of the
  /// LinDistFlow lines of the level, never below the absolute floor).
  /// See `LdfTieFloor`.
  OptName ldf_tie_floor {};

  /// Big-M of the LinDistFlow candidate drop rows: `"bounds"` (default,
  /// from the w bounds) or `"circuit"` (per replacement alternative,
  /// the largest drop `S·√(k_r² + k_x²)/cos(π/n)` of the circuit that is
  /// in service instead; equal fixed taps only).  See `LdfBigM`.
  OptName ldf_big_m {};

  /// LinDistFlow buses without an electrical path to a voltage source
  /// (no `reference_voltage` / `reference_theta`, no generator and no
  /// DC-zone bus in their island): `"drop"` (default: no `w` column,
  /// voltage bounds or reactive balance, no voltage-drop rows on their
  /// lines; the P balance stays, so their load is unserved through
  /// `demand_fail` as in the DC model) or `"keep"` (legacy: full rows,
  /// infeasible when such a bus has `vmin_pu` and a shunt or a reactive
  /// load).  See `LdfIsolatedBusMode`.
  OptName ldf_isolated_bus_mode {};

  /// Reactive series losses `r·Q²/V²` under `lindistflow`, as this many
  /// secant segments of |Q| up to the line rating, split half and half
  /// on the active balances of both ends (default 0: off; the P part
  /// is `use_line_losses`).
  OptInt ldf_q_loss_segments {};

  /// With `ldf_q_loss_segments`: a direction binary per line and block
  /// so |Q| is exact (no fictitious two-way Q that inflates the losses
  /// at negative prices).  Default false.
  OptBool ldf_q_loss_guard {};

  /// Radiality form with `ldf_radiality`: `"scf"` (default, single-
  /// commodity flow + edge count), `"st_scf"` (spanning-tree parent
  /// rows + directed SCF) or `"mcf_st"` (spanning tree + one commodity
  /// per bus).  See `LdfRadialityForm`.
  OptName ldf_radiality_form {};

  /// Reliability indices of the radial network: `"none"` (default) or
  /// `"radial_flow"` (EENS, SAIDI and SAIFI of the LinDistFlow radial
  /// topology, priced by the `ReliabilityZone`).  See `ReliabilityMode`.
  OptName reliability_mode {};

  /// Upstream load / customers in the reliability rows: `"feeder_label"`
  /// (default, feeder totals down the tree) or `"first_branch"` (the
  /// path-enumeration form of the paper, for validation on small
  /// cases).  See `ReliabilityUpstreamForm`.
  OptName reliability_upstream_form {};

  /// LinDistFlow: the MVA polygon of a line with `Line::smax` uses it
  /// as the radius (instead of its active limit), and a generator with
  /// `Generator::smax` gets a (P, Q) capability polygon (default false).
  OptBool ldf_use_smax {};

  /// LinDistFlow: a generator with `Generator::vset` fixes its bus at
  /// `w = vset²` (default false).
  OptBool ldf_use_vset {};

  /// @name AC validation of the DC (Kirchhoff) dispatch
  /// `ac_check`: `"off"` (default; LP and outputs untouched), `"report"`
  /// (after the solve, an AC power flow of EVERY (scenario, stage,
  /// block) built from the dispatch: PV units at `Generator::vset` with
  /// Q limits, loads with `Demand::qload` / `power_factor`, line
  /// charging, shunts and switched banks, built candidates and line
  /// status; Bus `vac_sol` / `thetaac_sol`, Line `iac_sol` / `lossac_sol`
  /// / `sac_sol`, `ac_check_*.csv` and a log summary) or `"derate"`
  /// (report, then iterate: the active limits of the lines are derated
  /// by their AC reactive flow, the AC-minus-DC losses booked at the
  /// buses, and the LP re-solved, `ac_check_iterations` times at most).
  /// Monolithic, `network_model = "dc"`; under `lindistflow` (mixed
  /// or all LinDistFlow) with `ac_check_lindistflow = "system"`.
  /// @{
  OptName ac_check {};
  /// Who takes the AC-minus-DC P mismatch (the extra losses):
  /// `"single"` (the reference bus), `"headroom"` (default; every
  /// dispatched unit by pmax − p) or `"pmax"` (by pmax).
  OptName ac_check_slack {};
  /// PV → PQ switching at the units' reactive limits (default true).
  OptBool ac_check_q_limits {};
  /// Write the AC operating point of every checked block (default
  /// false): `ac_check_op_<class>_s*_p*` tables (bus V/θ/slack/shunts,
  /// generator status/P/Q/vset, demand P/Q, line status/tap/shift,
  /// capacitor steps) keyed by planning uids, plus the stage's network
  /// fingerprint — the hand-off to gtopt-stability.
  OptBool ac_check_emit_operating_points {};
  /// Switch the steps of `Capacitor` banks that have a `vmin_pu` /
  /// `vmax_pu` band (default true).
  OptBool ac_check_shunt_control {};
  /// Dispatch of a band-controlled `Capacitor`: `"auto"` (default; a
  /// switched bank with `integer_steps: false` holds its bus at the
  /// band edge with Q in [0, capacity]·|V|², continuous, the others
  /// switch steps), `"steps"` (every bank switches `q_step` steps).
  OptName ac_check_shunt_dispatch {};
  /// Power-flow tolerance [MVA] (default 1e-8).
  OptReal ac_check_tolerance {};
  /// Threads of the block pool: 0 (default) = the LP solver pool's
  /// count and CPU factor, 1 = sequential, N = N threads.  The results
  /// do not depend on it.
  OptInt ac_check_threads {};
  /// Base power [MVA] of the impedances of lines without `voltage`
  /// (per-unit lines; default 100, the MATPOWER base).
  OptReal ac_check_base_mva {};
  /// Nominal system frequency [Hz] published in the operating-point
  /// hand-off (`ac_check_op_meta_*` column `f_base`) so gtopt-stability
  /// does not fall back to its built-in default.  Unset / 0 = not fixed
  /// (NaN in the emitted table).
  OptReal f_base {};
  /// Max LP re-solves of `ac_check = "derate"` (default 5).
  OptInt ac_check_iterations {};
  /// `derate` stop: max change of a derated limit or booked loss [MW]
  /// between iterations (default 0.1).
  OptReal ac_check_derate_tolerance {};
  /// `derate` step after the first iteration, in (0, 1] (default 0.5).
  OptReal ac_check_derate_damping {};
  /// `derate` with expansion: `monotone` (default; a line's derating
  /// never shrinks), `free` (limits and investment move every
  /// iteration; may oscillate between investment choices), `freeze`
  /// (investment fixed after `ac_check_derate_freeze_after` re-solves,
  /// then only the operation is derated), `capacity_cuts` (an
  /// overloaded expandable line gets a capacity lower bound at its AC
  /// MVA flow).
  OptName ac_check_derate_strategy {};
  /// Re-solves before `freeze` fixes the investment (default 2).
  OptInt ac_check_derate_freeze_after {};
  /// AC check: size shunt support at the AC-infeasible blocks and write
  /// it as Capacitor elements to merge into the next run (default off).
  OptBool ac_check_reactive_candidates {};
  /// Step [MVAr] of the reactive candidates (default 10).
  OptReal ac_check_reactive_step {};
  /// Banks of `ac_check_capacitors_*.json`: `"switched"` (default;
  /// continuous, Q in [0, capacity] in the 0.95-1.05 band), `"stepped"`
  /// (`reactive_step` integer steps), `"fixed"` (always in service).
  OptName ac_check_reactive_candidate_model {};
  /// A PV bus whose units hit a Q limit is a reactive candidate site,
  /// like a PQ bus (default true; false: PQ buses only).
  OptBool ac_check_reactive_candidates_pv {};
  /// Voltage rows: a row left with a deficit (no reactive source with
  /// headroom) gets a switched reactive investment at its bus with the
  /// largest |∂|V|/∂Q|, at `ac_check_reactive_candidate_cost` (2000
  /// $/MVAr-year when 0); default = `ac_check_reoptimize_investment`.
  OptBool ac_check_reactive_invest {};
  /// > 0: the emitted banks are expansion candidates of up to the
  /// sized MVAr at this annual cost [$/MVAr-year] (capacity 0);
  /// 0 (default): installed at the sized MVAr.
  OptReal ac_check_reactive_candidate_cost {};
  /// `derate` loss booking: `constant` (default; L_AC − L_DC in MW at
  /// the receiving bus), `tangent` (iterative loss factors: the LP
  /// loss plus the booking is the tangent of R f² at the LP flow) or
  /// `loss_factors` (the marginal loss factors 2 r P t²/|V|² of the AC
  /// point, less the LP's own R f² slope).
  OptName ac_check_loss_update {};
  /// `derate` limit of an overloaded expandable line: `"constant"`
  /// (default; C − f ≥ δ, the derating δ at the built C*) or
  /// `"tangent"` (the first-order MVA row a·C − f ≥ Q²/P at fixed Q,
  /// a = C*/P_max: an upgrade relieves P by dP_max/dC, so its dual
  /// prices the MVA rating).
  OptName ac_check_mva_update {};
  /// `derate`: linear voltage rows |V_i⁰| + Σ_j ∂|V_i|/∂P_j ΔP_j +
  /// ∂|V_i|/∂Q_j ΔQ_j ∈ [vmin, vmax] at the PQ buses whose AC |V| left
  /// its band (lazy; re-linearised at every AC point, kept once added),
  /// over the units' and demands' P (their Q at qload / lmax or the
  /// power factor) and the capacitor capacities.
  /// Their duals price voltage support (default false).
  OptBool ac_check_voltage_rows {};
  /// `voltage_rows`: penalty of a voltage deficit [$/p.u.·h] (× the
  /// block duration).  0 (default): hard rows; > 0: each row gets a
  /// slack at this cost, so a deficit the LP cannot close (no reactive
  /// source) is reported instead of an infeasible LP.
  OptReal ac_check_voltage_row_cost {};
  /// `voltage_rows`: trust region [p.u.] — each row asks the LP for a
  /// voltage change of at most this much from the AC point per derate
  /// iteration (the dV/dQ linearisation loses accuracy far from it).
  /// 0 / unset: no limit.
  OptReal ac_check_voltage_trust_region {};
  /// `derate` on a MIP: re-optimize the discrete (investment) decisions
  /// at each AC iteration instead of keeping the plan fixed after the
  /// post-MIP polish (`LinearInterface::unfix_mip`, warm-started from the
  /// incumbent, fixed again for duals).  Default false.
  OptBool ac_check_reoptimize_investment {};
  /// Cap on the MIP re-solves of `ac_check_reoptimize_investment`
  /// (default 40); later iterations keep the last plan fixed.
  OptInt ac_check_max_mip_resolves {};
  /// Pool tasks of the blocks: `"chunked"` (default; ac_check_chunk_size
  /// blocks per task, ≈ 4 tasks per thread when unset), `"per_scene"` (one task
  /// per (scenario, stage)) or `"per_block"`; in a task the blocks go by net
  /// load on one solver workspace.
  OptName ac_check_chunk_mode {};
  /// Blocks per task of `chunked` (unset: max(⌈n / (4·threads)⌉,
  /// min(8, n)) of the n blocks of a (scenario, stage)).
  OptInt ac_check_chunk_size {};
  /// Newton start: `"none"` (default, flat), `"previous_iteration"` (the
  /// same block of the previous derate check), `"scenario"` (the first
  /// scenario's same block), `"neighbor_block"` (the previous block of
  /// the task), `"auto"` (the first that exists).
  OptName ac_check_warm_start {};
  /// A warm start over this many Newton iterations is redone from a
  /// flat start (default 30).
  OptInt ac_check_warm_max_iterations {};
  /// A Newton solution with an energised bus below this |V| [p.u.] is
  /// a low-voltage branch: redone from a higher-voltage start, else the
  /// block is AC-unsolvable (default 0.7; 0 accepts it).
  OptReal ac_check_vmin_floor {};
  /// Sparse LU of the Newton Jacobian: `"auto"` (default; the rule in
  /// planning-options.md), `"builtin"`, `"klu"`, `"eigen"`, `"superlu"`
  /// (an unavailable backend is an error; `gtopt --list-linear-solvers`).
  OptName ac_check_linear_solver {};
  /// Builtin sparse LU pivot test (`sparse_lu::PivotMode`): `"relative"`
  /// (default; |d_k| against the largest entry of its row of A and U,
  /// invariant under row scaling) or `"absolute"` (|d_k| against 1e-12,
  /// the behaviour before the relative test).  A failing pivot takes the
  /// dense-LU fallback.
  OptName ac_check_lu_pivot_mode {};
  /// Builtin sparse LU element-growth check: max|U| > limit · max|A|
  /// takes the dense-LU fallback (default 1e8; 0 = off, else >= 1).
  OptReal ac_check_lu_growth_limit {};
  /// Builtin sparse LU: a static-order failure (a tiny pivot, growth)
  /// re-pivots the Jacobian with threshold pivoting
  /// (`sparse_lu::Options::threshold_fallback`, btf_amd, u = 0.1) before
  /// the dense-LU fallback.  Default true; false goes straight to the
  /// dense LU (the behaviour in 1.4.0 and earlier).  Also `ldf_ac_check`.
  OptBool ac_check_lu_threshold_fallback {};
  /// The LP's zero-impedance ties in the AC check
  /// (`acpf::ZeroImpedanceMode`): `"merge"` (default; their buses are
  /// joined, the network is the LP's, the tie flows come from the bus
  /// balance) or `"floor"` (stamped with |z| >= 1e-9 p.u., the
  /// behaviour before).
  OptName ac_check_tie_mode {};
  /// Newton start of a block without a warm start: `"dc"` (default; the
  /// DC power-flow angles on flat magnitudes) or `"flat"`.  A DC start
  /// that fails is redone flat.
  OptName ac_check_cold_start {};
  /// `ac_check` under `network_model = "lindistflow"` (the mixed
  /// DC + LinDistFlow model, or all LinDistFlow): `"skip"` (default;
  /// skipped with a warning, LinDistFlow has `ldf_ac_check`) or
  /// `"system"` (one AC power flow of the whole network per checked
  /// block: DC zone and LinDistFlow zone together, the boundary
  /// transformers at their solved taps, the LinDistFlow buses at the
  /// LP's reactive balance).
  OptName ac_check_lindistflow {};
  /// Comma-separated bus names / uids: the slack of an AC island is the
  /// first of them in it (before the `reference_theta` bus, the PV bus
  /// with the most capacity, the bus with the most generation).
  OptName ac_check_slack_buses {};
  /// Voltage control in the AC check (default true): units with
  /// `Generator::vset` are PV buses; false treats every unit as PQ.
  OptBool ac_check_voltage_control {};
  /// A unit with `vset` holds its bus only when dispatched (P > 0; an
  /// offline unit is PQ at Q = 0).  Default false (every unit with a
  /// generation column in the block holds it).
  OptBool ac_check_pv_dispatched {};
  /// With `ac_check_q_limits`: a power flow that fails with every PV
  /// bus at its set point is re-solved with the PV buses beyond their Q
  /// range at the best Newton iterate held at that limit.  Default: on
  /// under `ac_check_lindistflow = system`, off otherwise.
  OptBool ac_check_q_limits_retry {};
  /// Who solves a checked block: `"power_flow"` (default; Newton power
  /// flow at the LP dispatch) or `"opf"` (a per-block AC-OPF: the
  /// redispatch cost, binding limits and multipliers feed the loop; the
  /// minimal-redispatch AC-OPF with the `ac_opf_*` solver options: unit
  /// P/Q limits and bus |V| bands enforced, line ratings left to the
  /// derate).
  OptName ac_check_validator {};
  /// `"selected"` (default; the representative blocks of
  /// `ac_check_block_selectors`, for iterating) or `"all"` (every block:
  /// the final validation).
  OptName ac_check_blocks {};
  /// Comma-separated selectors of `ac_check_blocks = "selected"`:
  /// peak_demand, peak_net_demand, solar_peak, night (= min_net_demand),
  /// min_demand, min_net_demand, max_flow, hours, uids (default
  /// "peak_net_demand,solar_peak,night").
  OptName ac_check_block_selectors {};
  /// Top-k blocks of each selector (default 1).
  OptInt ac_check_blocks_per_selector {};
  /// `"stage"` (default; top-k per (scenario, stage)) or `"global"`.
  OptName ac_check_selection_scope {};
  /// Reach of a derate found on the checked blocks: `"checked"`
  /// (default), `"stage"` (the tightest one to every block of the
  /// (scenario, stage)) or `"all"` (to every block).
  OptName ac_check_subset_apply {};
  /// Comma-separated hours of day of the `hours` selector.
  OptName ac_check_block_hours {};
  /// Comma-separated block uids of the `uids` selector.
  OptName ac_check_block_uids {};
  /// AC-check calibration of the reactive / fault-level reserve
  /// requirements (`ReserveZone.reactive_req`, `fault_level_req`):
  /// `off` (default), `voltage` (raise the reactive requirement by the
  /// virtual-SVC deficit of every AC-infeasible / low-|V| block, Q–V
  /// effectiveness factors), `strength` (fault-level S0 and
  /// contributions from the Z-bus) or `both`.
  OptName ac_check_calibrate {};
  /// Zones the `voltage` calibration uses when no zone has an explicit
  /// reactive requirement: `reserve` (default; every ReserveZone of the
  /// case, its provisions reused, else one system-wide zone), `system`
  /// (one system-wide zone even when reserve zones exist) or `explicit`
  /// (only zones with an explicit reactive requirement).
  OptName ac_check_calibrate_zones {};
  /// Margin [MVAr] added to every calibrated reactive requirement
  /// (default 0).
  OptReal ac_check_calibrate_margin {};
  /// True: when every |V| is in band but the slack unit's Q exceeds its
  /// qmax, the calibration also raises the reactive requirement by the
  /// injection that brings it back (default false).
  OptBool ac_check_calibrate_slack_q {};
  /// @}

  /// @name Security-constrained dispatch (`contingency_*`)
  /// @{
  /// Security-constrained dispatch (formulation §5.6 quater): `off`
  /// (default; LP and outputs untouched), `report` (post-solve DC check
  /// of the listed contingencies, no rows added), `preventive` (lazy C81
  /// LODF rows + warm re-solve until no violation; a MIP is re-solved
  /// with the rows) or `corrective`
  /// (C84–C87 post-outage redispatch bounded by spinning reserves and
  /// per-contingency DC angle copies).  Monolithic method only.
  OptName contingency_mode {};
  /// Contingency list: `none` (default; `contingency_array` only),
  /// `lines` (also every AC branch, filtered by `contingency_min_kv`),
  /// `generators` (also every generator) or `all` (both).  Generator
  /// outages are supported in `report` and `corrective`.
  OptName contingency_auto {};
  /// `contingency_auto = lines`: only branches with `Line.voltage` >=
  /// this value [kV] (unset: all branches).
  OptReal contingency_min_kv {};
  /// Phases screened under SDDP / cascade: `operational` (default) or
  /// `all`.  Reserved: the MVP runs on the monolithic method only.
  OptName contingency_phases {};
  /// `lazy` (default; add violated rows round by round) or `full` (add
  /// a row for every checked (contingency, monitored line, block) pair
  /// before the first re-solve; for tests and small cases).
  OptName contingency_screening {};
  /// Post-contingency rating: `normal`, `lte` or `ste` (default).  Per
  /// line the fallback is ste → lte → normal limit.
  OptName contingency_rating {};
  /// Soft-row price [$/MWh] of a post-contingency overload (unset:
  /// hard rows).  `Contingency.penalty` overrides it.
  OptReal contingency_penalty {};
  /// Overload [MW] above which a pair is a violation (default 0.1).
  OptReal contingency_tolerance {};
  /// Rows added per block and round, worst first (default 5).
  OptInt contingency_max_rows_per_round {};
  /// Re-solve rounds of `preventive` (default 20); the residual
  /// violations are reported when the cap is hit.
  OptInt contingency_max_rounds {};
  /// |LODF| below which a pair is skipped by the check (default 1e-4);
  /// added rows keep the exact factors.
  OptReal contingency_lodf_threshold {};
  /// A contingency that splits an island: `skip` (default; warn),
  /// `error`, or `shed` (`corrective` only: balance each island with its
  /// own reserves and price any deficit at `demand_fail_cost`).
  OptName contingency_islanding {};
  /// `corrective` only: redispatch window τ [min] (NTSyCS Art. 5-30:
  /// 15).  `0` (default) co-optimises recourse bounded only by the
  /// scheduled spinning reserves (Arroyo & Galiana 2005) under
  /// `contingency_rating`.  `> 0` also enforces the immediate (t = 0+)
  /// post-outage flows within the STE rating and caps the post-window
  /// recourse by `Commitment.ramp_up` / `ramp_down` × τ/60.
  OptReal contingency_corrective_minutes {};
  /// `corrective` with `contingency_corrective_minutes > 0`: rating
  /// after the recourse window (default `lte` when τ > 0, else
  /// `contingency_rating`).  Per line lte → normal fallback.
  OptName contingency_post_rating {};
  /// `corrective` network copy: `angles` (default; sparse post-outage DC
  /// angle network per contingency).
  OptName contingency_copy {};
  /// @}

  /// @name AC optimal power flow (`ac_opf_*`, docs/methods/ac-opf.md)
  /// @{
  /// AC-OPF: off (default), validate (minimal MW redispatch for AC
  /// feasibility), redispatch (cheapest AC-feasible move from the dispatch) or
  /// cost (economic AC-OPF).
  OptName ac_opf_mode {};
  /// AC-OPF route: slp (default; sequential LP on the --solver LP plugin) or
  /// ipopt (NLP plugin libgtopt_nlp_ipopt.so; falls back to slp when missing).
  OptName ac_opf_solver {};
  /// AC-OPF blocks: selected (default; the AC check's representative-block
  /// selectors) or all.
  OptName ac_opf_blocks {};
  /// AC-OPF start: automatic (default), none (DC angles), power_flow (NR of the
  /// dispatch), previous_iteration, scenario, neighbor_block.
  OptName ac_opf_warm_start {};
  /// AC-OPF Ipopt linear solver: auto (default; spral if built in, else mumps),
  /// mumps, spral, ma27, ....
  OptName ac_opf_nlp_linear_solver {};
  /// AC-OPF mismatch / KKT tolerance [p.u. of 100 MVA] (default 1e-6).
  OptReal ac_opf_tolerance {};
  /// AC-OPF max SLP iterations (default 300).
  OptInt ac_opf_max_iterations {};
  /// AC-OPF max Ipopt iterations, Ipopt's max_iter (default 3000).
  OptInt ac_opf_nlp_max_iterations {};
  /// AC-OPF: offer load shedding at demand_fail_cost, or at the
  /// 1 USD/MWh fallback price when it is below 1 USD/MWh
  /// (`ac_opf_shed_cost`).  Off by default.
  OptBool ac_opf_load_shed {};
  /// AC-OPF redispatch mode: cost [$/MWh] of each MW moved (default 1).
  OptReal ac_opf_redispatch_premium {};
  /// AC-OPF bus voltage minimum [p.u.] where Bus.vmin_pu is unset (default
  /// 0.9).
  OptReal ac_opf_vmin {};
  /// AC-OPF bus voltage maximum [p.u.] where Bus.vmax_pu is unset
  /// (default 1.1).
  OptReal ac_opf_vmax {};
  /// @}

  /// What a user-constraint `<attr>_prev` term reads at the first block
  /// of a stage whose predecessor is in the same phase.  See
  /// `PrevStageLink` (planning_enums.hpp):
  ///   * `"stage"` (default) — the previous stage's last block;
  ///   * `"none"` — the constant 0 (legacy behaviour);
  ///   * `"period"` — on a periodic stage (typical day / week) the last
  ///     block of the SAME stage (the period wraps); else as `"stage"`.
  OptName prev_stage_link {};

  /// Global switch for the dynamic line rating (`Line.dlr`).  Default
  /// (unset) `true`: every line that carries a `dlr` block is limited by
  /// its critical-span ratings.  `false` ignores every `dlr` block (the
  /// lines keep their static `tmax`) — handy for static-vs-DLR runs.
  OptBool use_line_dlr {};

  /// DC voltage law of CANDIDATE lines (no installed capacity and an
  /// expansion column, i.e. new corridors).  Default (unset) `false`:
  /// the KVL row of a candidate line is the plain equality, so an
  /// UNBUILT candidate (flow forced to 0 by its capacity) still pins
  /// `θ_a − θ_b = −φ` and acts as an angle tie.  `true` writes the
  /// disjunctive (big-M) form `|θ_b − θ_a + φ + x·f| ≤ M·(1 − u)` with
  /// `u` the build indicator (`capainst / C_max` in an LP, a binary
  /// `kvlbuild` with `capainst ≤ C_max·u` under `integer_expmod`), in
  /// both `kirchhoff_mode`s.  `M` per line: `Line.kvl_big_m`, else the
  /// shortest existing-line path bound `Σ (|x_τ|·F_max + |φ|)`, capped by
  /// the angle bounds.  See the formulation doc §Candidate-line KVL.
  OptBool candidate_line_kvl_disjunctive {};

  /// Big-M of the disjunctive cycle KVL rows (`kirchhoff_mode =
  /// cycle_basis` with switchable `LineCommitment` lines or disjunctive
  /// candidate lines).  `"per_cycle"` (default): per cycle, block and
  /// switchable line `M_l = Σ_{e ∈ C, e ≠ l} |x_τ_e|·F_e + |Σ_e ε_e φ_e|`
  /// from the cycle's own flow-column bounds `F_e` (falls back to the
  /// global bound when a flow column is unbounded).  `"global_theta"`
  /// (legacy): `M_C = 2·θ_max·|C| + Σ |φ_e|` from the global `theta_max`.
  /// `LineCommitment.kvl_big_m` caps `M_l` in both modes.  See
  /// KvlBigMMode.
  OptName kvl_big_m_mode {};
  /// Per-area power base for LinDistFlow zones (`network_model =
  /// "lindistflow"`).  `"off"` (default): every power column in MW.
  /// `"area"`: each LinDistFlow area (connected set of zone buses) gets a
  /// column scale `s_a = 1 / median(|kr| + |kx|)` (kr = 2r/V², kx =
  /// 2x/V², rounded to a power of two, clamped to [1e-4, 1e3]) on its
  /// power columns (line P/Q flows and losses, generation, load, battery
  /// flows) via per-element `variable_scales`; a boundary line takes
  /// `max(s_a, 1)`; bound sentinels in the area are clamped to 100× the
  /// area's load + finite generation.  Only columns are scaled: duals
  /// (LMPs) and outputs stay in $/MWh and MW.  See PowerScaleMode.
  OptName power_scale_mode {};

  /// Build indicator of the disjunctive candidate KVL for CONTINUOUS
  /// modules (`integer_expmod` lines always use a binary): `"fraction"`
  /// (default; `u = capainst / C_max`, pure LP — a partly built line
  /// relaxes its voltage law) or `"binary"` (a `kvlbuild` binary with
  /// `capainst ≤ C_max·u`: the law is exact once built; makes a MIP).
  OptName candidate_line_kvl_indicator {};

  /// Finite bound of an expansion line with `capacity` unset and no
  /// finite expansion limit, where the formulation needs one (the
  /// `C_max` of the disjunctive candidate KVL, the loss range `F`):
  /// `"by_voltage"` (default; 3·SIL at the line kV, else
  /// `default_expansion_capacity_bound`), `"fixed"`
  /// (`default_expansion_capacity_bound`) or `"off"` (no bound).
  OptName expansion_capacity_bound_mode {};

  /// The fixed bound [MW] of `expansion_capacity_bound_mode` (`fixed`),
  /// and its no-kV fallback (`by_voltage`).  Default 5000 MW.
  OptReal default_expansion_capacity_bound {};

  /// Default `Line.dlr.limit_mode`: `"replace"` (the DLR rating replaces
  /// the conductor rating, or `max_rating` without one) or `"min"`
  /// (`min(static, DLR)`).  Unset: `replace` on lines with a
  /// `conductor_rating_*`, `min` otherwise.
  OptName dlr_limit_mode {};

  /// Default `Line.overload_slack_bound`: `"thermal"` (default;
  /// `min(hard − normal, max_overload_ratio × normal)`), `"ratio"` or
  /// `"unbounded"`.
  OptName overload_slack_bound {};
  /// Default `Line.max_overload_ratio` (default 1.5: the slack is at most
  /// +150 % of the normal threshold, flow ≤ 2.5 × normal — a guard rail
  /// well above reported DLR gains: +10–25 % typical, ~40 % at windy
  /// sites, 50–72 % outliers).
  OptReal max_overload_ratio {};

  /// How reserve provisions react to `Generator.outage_fraction`
  /// (maintenance schedule): `"none"` (default; provision caps
  /// untouched, only the headroom shrinks with the scaled generation
  /// bounds), `"proportional"` (`urmax`/`drmax` scaled by `1 − f`) or
  /// `"exclude"` (no reserve in a block with `f > 0`).  See
  /// `OutageReserveMode` (`generator_enums.hpp`).
  OptName outage_reserve_mode {};

  /// Risk measure of the scenario costs (see `RiskMeasure`,
  /// `include/gtopt/risk_measure.hpp`):
  ///   * `"expected"` (default) — minimise the expected total cost
  ///     Σ_s p_s C_s (risk-neutral; the LP is unchanged).
  ///   * `"cvar"` — minimise (1 − λ)·E[C] + λ·CVaR_α[C] over the
  ///     scenarios of each (scene, phase) LP, in the Rockafellar–Uryasev
  ///     form.  Investment is shared (first stage), so only the operating
  ///     cost is risk-adjusted.  Monolithic: single-phase planning only
  ///     (multi-phase runs are rejected by validation).  SDDP / cascade
  ///     (experimental): the NESTED mean-CVaR of the backward pass, over
  ///     each cell's apertures (`include/gtopt/sddp_nested_cvar.hpp`);
  ///     `cvar` with `risk_rank_by = "cost"` only, set at the top level.
  /// Use it INSTEAD of a risk premium in the candidates' `wacc`, never on
  /// top of one (risk would be counted twice).
  OptName risk_measure {};
  /// Tail level α ∈ [0, 1) of `risk_measure = "cvar"`: CVaR_α averages the
  /// worst (1 − α) share of the scenario-cost distribution.  α = 0 gives
  /// the expectation; α → 1 the worst scenario.  Default 0.95.
  OptReal cvar_alpha {};
  /// Weight λ ∈ [0, 1] of CVaR in the mean-CVaR blend of
  /// `risk_measure = "cvar"`.  λ = 0 is the expected cost.  Default 0.5.
  OptReal cvar_weight {};
  /// Tail selection of `risk_measure`: `"cost"` (default; endogenous, the
  /// costliest scenarios at the optimum) or `"index"` (exogenous, by
  /// `Scenario.risk_index`, e.g. a hydrology index wet → dry).
  OptName risk_rank_by {};
  /// Side of the ranking that forms the tail: `"upper"` (default; highest
  /// cost / index) or `"lower"` (lowest index; index ranking only).
  OptName risk_tail {};
  /// Priority of `DataCenter` load against public demand (see
  /// `DataCenterPriority`, `include/gtopt/datacenter_priority.hpp`):
  ///   * `"below_public"` (default) — data-center energy is valued
  ///     below 0.9 × `demand_fail_cost` (token prices clipped, firm and
  ///     curtailment-budget rows soft at that price), so public demand
  ///     is never curtailed while a data center is served.
  ///   * `"economic"` — token prices and firm rows as given.
  /// Changes nothing when the case has no `DataCenter`.
  OptName datacenter_priority {};
  /// Global override of every `OperatingMap.formulation` (see
  /// `MapFormulation`, include/gtopt/operating_map.hpp): `fixed`,
  /// `indexed`, `modes`, ...  Unset (default): each map's own
  /// formulation, else the default by its axis sources.  Changes nothing
  /// when the case has no `OperatingMap`.
  OptName operating_map_mode {};
  /// Largest number of hand-written modes of a `CarrierProcess`
  /// (default 8, the earlier fixed cap).  A process hosting an
  /// `OperatingMap` may have up to `CarrierProcess::max_modes` modes
  /// generated from the map's points.
  OptInt process_max_modes {};
  /// Storages on periodic stages (`Stage.periodic`: a typical day / week
  /// standing for n = `duration / period_hours` repetitions).
  /// Unset / `false` (default): the legacy rules — a `daily_cycle`
  /// storage chains its start level from the previous stage (and pins
  /// `eini`), a state storage integrates the weighted block durations as
  /// one stretched sequence.
  /// `true`: a `daily_cycle` storage starts every periodic stage at a
  /// free level and closes on itself (no chain, `eini` / `efin` not
  /// applied); a state storage runs ONE real cycle and its stage-end
  /// state is `efin = s + n·(x_{N−1} − s)` (`cycle_scale` row), with the
  /// bounds checked on the first and the ⌈n⌉-th repetition
  /// (`cycle_shift` rows).  A `VolumeRight` is an account of the stage and
  /// keeps the balance over the whole stage.
  OptBool periodic_storage {};
  /// Batteries without a state variable whose stage cannot meet the
  /// `efin == eini` close for lack of charging (no charge capability —
  /// `min(pmax_charge, pmax of a co-located source)` — on any block, or
  /// a full start: none in the trailing blocks with `eini` near `emax`)
  /// and that start with energy (`eini > 0`): unset / `false` (default)
  /// keeps the `efin == eini` close, which a standing loss makes
  /// infeasible; `true` uses
  /// `efin <= eini` there (`Battery.cycle_close = le`) when the battery
  /// gives no explicit `cycle_close` for the stage and its start level is
  /// pinned by `eini` (each relaxed (battery, stage) is logged).
  OptBool auto_relax_unchargeable_close {};

  /// Render style of LP column / row labels (issue #508): `"compact"`
  /// (default; element UID in the id segment, the pre-#508 labels) or
  /// `"extended"` (ASCII-fied element name in the id segment).  Only
  /// matters when labels are rendered (`write_lp`, `lp_debug`, LP names
  /// on); CLI `--lp-label-style`.  See the LP extended-labels design note.
  OptName lp_label_style {};

  /// Derived, not an input (absent from the JSON contract): the
  /// zero-impedance floor on `|X/V²|` per line voltage level [kV], as
  /// `(level, floor)` pairs ascending by level.  Written by
  /// `PlanningLP::validate_line_reactance` under
  /// `tiny_reactance_rel_scope = "voltage_level"`; each floor is
  /// `max(dc_line_reactance_threshold, tiny_reactance_rel_threshold ×
  /// median of the level)`.  Empty: the scalar
  /// `dc_line_reactance_threshold` applies to every line.  Read through
  /// `tie_floor_at`.
  std::vector<std::pair<double, double>> tie_floor_levels {};

  /// Derived, not an input: the LinDistFlow tie floor per voltage level
  /// [kV] under `ldf_tie_floor = "level"`, as `(level, floor)` pairs
  /// ascending by level; written by `PlanningLP::ldf_tie_level_floors`.
  /// Read through `tie_floor_at`.
  std::vector<std::pair<double, double>> ldf_tie_floor_levels {};

  void merge(const ModelOptions& opts)
  {
    merge_opt(use_single_bus, opts.use_single_bus);
    merge_opt(use_kirchhoff, opts.use_kirchhoff);
    merge_opt(kirchhoff_mode, opts.kirchhoff_mode);
    merge_opt(use_line_losses, opts.use_line_losses);
    merge_opt(line_losses_mode, opts.line_losses_mode);
    merge_opt(line_losses_override, opts.line_losses_override);
    merge_opt(lossless, opts.lossless);
    merge_opt(kirchhoff_threshold, opts.kirchhoff_threshold);
    merge_opt(dc_line_reactance_threshold, opts.dc_line_reactance_threshold);
    merge_opt(tiny_reactance_mode, opts.tiny_reactance_mode);
    // a unit convention is a property of the data: two files (or a
    // `--set`) declaring different ones cannot both be right
    if (line_impedance_units && opts.line_impedance_units
        && *line_impedance_units != *opts.line_impedance_units)
    {
      throw std::invalid_argument(std::format(
          "model_options.line_impedance_units: merged inputs declare both "
          "'{}' and '{}'",
          *line_impedance_units,
          *opts.line_impedance_units));
    }
    merge_opt(line_impedance_units, opts.line_impedance_units);
    merge_opt(tiny_reactance_rel_threshold, opts.tiny_reactance_rel_threshold);
    merge_opt(tiny_reactance_rel_scope, opts.tiny_reactance_rel_scope);
    merge_opt(tie_cycle_mode, opts.tie_cycle_mode);
    if (!opts.ldf_tie_floor_levels.empty()) {
      ldf_tie_floor_levels = opts.ldf_tie_floor_levels;
    }
    if (!opts.tie_floor_levels.empty()) {
      tie_floor_levels = opts.tie_floor_levels;
    }
    merge_opt(tie_line_losses, opts.tie_line_losses);
    merge_opt(dc_line_resistance_threshold, opts.dc_line_resistance_threshold);
    merge_opt(loss_segments, opts.loss_segments);
    merge_opt(scale_objective, opts.scale_objective);
    merge_opt(scale_theta, opts.scale_theta);
    merge_opt(scale_loss_link, opts.scale_loss_link);
    merge_opt(loss_thermal_cost, opts.loss_thermal_cost);
    merge_opt(loss_flow_abs_cost, opts.loss_flow_abs_cost);
    merge_opt(loss_overflow_cost, opts.loss_overflow_cost);
    merge_opt(loss_secant_segments, opts.loss_secant_segments);
    merge_opt(loss_use_sos2, opts.loss_use_sos2);
    merge_opt(sos2_fallback, opts.sos2_fallback);
    merge_opt(loss_segment_bound, opts.loss_segment_bound);
    merge_opt(theta_max, opts.theta_max);
    merge_opt(auto_scale, opts.auto_scale);
    merge_opt(auto_scale_batteries, opts.auto_scale_batteries);
    merge_opt(auto_scale_storage, opts.auto_scale_storage);
    merge_opt(energy_scale_mode, opts.energy_scale_mode);
    merge_opt(demand_fail_cost, opts.demand_fail_cost);
    merge_opt(demand_fail_segments, opts.demand_fail_segments);
    merge_opt(reserve_shortage_cost, opts.reserve_shortage_cost);
    merge_opt(hydro_spill_cost, opts.hydro_spill_cost);
    merge_opt(hydro_use_value, opts.hydro_use_value);
    merge_opt(spill_om_cost, opts.spill_om_cost);
    merge_opt(elastic_cost_model, opts.elastic_cost_model);
    merge_opt(demand_fail_rhs_shift, opts.demand_fail_rhs_shift);
    merge_opt(continuous_phases, opts.continuous_phases);
    merge_opt(skip_commitment, opts.skip_commitment);
    merge_opt(use_flow_ramp, opts.use_flow_ramp);
    merge_opt(naming_dialect, opts.naming_dialect);
    merge_opt(units_mode, opts.units_mode);
    merge_opt(objective_mode, opts.objective_mode);
    merge_opt(emission_slack_zone, opts.emission_slack_zone);
    merge_opt(strict_storage_emin, opts.strict_storage_emin);
    merge_opt(use_water_travel_time, opts.use_water_travel_time);
    merge_opt(periodic_water_travel, opts.periodic_water_travel);
    merge_opt(regulation_ponds, opts.regulation_ponds);
    merge_opt(regulation_pond_min_mwh, opts.regulation_pond_min_mwh);
    merge_opt(emin_ramp, opts.emin_ramp);
    merge_opt(lp_reduction, opts.lp_reduction);
    merge_opt(allow_oversupply, opts.allow_oversupply);
    merge_opt(battery_annual_standing_loss, opts.battery_annual_standing_loss);
    merge_opt(battery_cost_eps, opts.battery_cost_eps);
    merge_opt(battery_power_envelope, opts.battery_power_envelope);
    merge_opt(battery_energy_envelope, opts.battery_energy_envelope);
    merge_opt(battery_simultaneity_check, opts.battery_simultaneity_check);
    merge_opt(battery_mode_binary, opts.battery_mode_binary);
    merge_opt(battery_simultaneity_tol, opts.battery_simultaneity_tol);
    merge_opt(battery_flow_mode, opts.battery_flow_mode);
    merge_opt(battery_spill_check, opts.battery_spill_check);
    merge_opt(battery_spill_tol, opts.battery_spill_tol);
    merge_opt(demand_emin_mode, opts.demand_emin_mode);
    merge_opt(reserve_coupling, opts.reserve_coupling);
    merge_opt(uc_nonchronological_data, opts.uc_nonchronological_data);
    merge_opt(pricing_mode, opts.pricing_mode);
    merge_opt(price_convention, opts.price_convention);
    merge_opt(fast_start_max_hours, opts.fast_start_max_hours);
    merge_opt(risk_measure, opts.risk_measure);
    merge_opt(datacenter_priority, opts.datacenter_priority);
    merge_opt(operating_map_mode, opts.operating_map_mode);
    merge_opt(process_max_modes, opts.process_max_modes);
    merge_opt(cvar_alpha, opts.cvar_alpha);
    merge_opt(cvar_weight, opts.cvar_weight);
    merge_opt(risk_rank_by, opts.risk_rank_by);
    merge_opt(risk_tail, opts.risk_tail);
    merge_opt(transition_integrality, opts.transition_integrality);
    merge_opt(transition_status_rows, opts.transition_status_rows);
    merge_opt(startup_tier_integrality, opts.startup_tier_integrality);
    merge_opt(loss_allocation_mode, opts.loss_allocation_mode);
    merge_opt(line_thermal_limit_mode, opts.line_thermal_limit_mode);
    merge_opt(unlimited_line_losses, opts.unlimited_line_losses);
    merge_opt(line_losses_pwl, opts.line_losses_pwl);
    merge_opt(line_losses_tangent_points, opts.line_losses_tangent_points);
    merge_opt(line_losses_secant_nodes, opts.line_losses_secant_nodes);
    merge_opt(line_direction_mode, opts.line_direction_mode);
    merge_opt(seepage_mode, opts.seepage_mode);
    merge_opt(seepage_mode_reservoirs, opts.seepage_mode_reservoirs);
    merge_opt(production_factor_mode, opts.production_factor_mode);
    merge_opt(network_model, opts.network_model);
    merge_opt(mva_polygon_sides, opts.mva_polygon_sides);
    merge_opt(mva_polygon_inscribed, opts.mva_polygon_inscribed);
    merge_opt(ldf_radiality, opts.ldf_radiality);
    merge_opt(ldf_loop_rows, opts.ldf_loop_rows);
    merge_opt(ldf_qflow_bound, opts.ldf_qflow_bound);
    merge_opt(ldf_mesh_form, opts.ldf_mesh_form);
    merge_opt(ldf_vmin_margin, opts.ldf_vmin_margin);
    merge_opt(ldf_vmax_margin, opts.ldf_vmax_margin);
    merge_opt(ldf_voltage_max, opts.ldf_voltage_max);
    merge_opt(ldf_boundary_q, opts.ldf_boundary_q);
    merge_opt(ldf_boundary_pf, opts.ldf_boundary_pf);
    merge_opt(ldf_boundary_q_cost, opts.ldf_boundary_q_cost);
    merge_opt(ldf_boundary_export_q, opts.ldf_boundary_export_q);
    merge_opt(ldf_boundary_pf_ind, opts.ldf_boundary_pf_ind);
    merge_opt(ldf_boundary_pf_cap, opts.ldf_boundary_pf_cap);
    merge_opt(ldf_boundary_export_guard, opts.ldf_boundary_export_guard);
    merge_opt(ldf_phase_model, opts.ldf_phase_model);
    merge_opt(ldf_disjunction, opts.ldf_disjunction);
    merge_opt(ldf_tie_floor, opts.ldf_tie_floor);
    merge_opt(ldf_big_m, opts.ldf_big_m);
    merge_opt(ldf_isolated_bus_mode, opts.ldf_isolated_bus_mode);
    merge_opt(ldf_q_loss_segments, opts.ldf_q_loss_segments);
    merge_opt(ldf_q_loss_guard, opts.ldf_q_loss_guard);
    merge_opt(ldf_radiality_form, opts.ldf_radiality_form);
    merge_opt(reliability_mode, opts.reliability_mode);
    merge_opt(reliability_upstream_form, opts.reliability_upstream_form);
    merge_opt(ldf_ac_check, opts.ldf_ac_check);
    merge_opt(ldf_ac_method, opts.ldf_ac_method);
    merge_opt(ldf_ac_tolerance, opts.ldf_ac_tolerance);
    merge_opt(ldf_ac_fractional, opts.ldf_ac_fractional);
    merge_opt(ldf_slp_iterations, opts.ldf_slp_iterations);
    merge_opt(ldf_slp_tolerance, opts.ldf_slp_tolerance);
    merge_opt(ldf_slp_obj_tolerance, opts.ldf_slp_obj_tolerance);
    merge_opt(ldf_slp_damping, opts.ldf_slp_damping);
    merge_opt(ldf_slp_trust_region, opts.ldf_slp_trust_region);
    merge_opt(ldf_slp_fix_integers, opts.ldf_slp_fix_integers);
    merge_opt(ldf_calibrate, opts.ldf_calibrate);
    merge_opt(ldf_ac_block_stride, opts.ldf_ac_block_stride);
    merge_opt(ldf_ac_threads, opts.ldf_ac_threads);
    merge_opt(ldf_ac_slack, opts.ldf_ac_slack);
    merge_opt(ac_check, opts.ac_check);
    merge_opt(ac_check_slack, opts.ac_check_slack);
    merge_opt(ac_check_q_limits, opts.ac_check_q_limits);
    merge_opt(ac_check_emit_operating_points,
              opts.ac_check_emit_operating_points);
    merge_opt(ac_check_shunt_control, opts.ac_check_shunt_control);
    merge_opt(ac_check_shunt_dispatch, opts.ac_check_shunt_dispatch);
    merge_opt(ac_check_tolerance, opts.ac_check_tolerance);
    merge_opt(ac_check_threads, opts.ac_check_threads);
    merge_opt(ac_check_base_mva, opts.ac_check_base_mva);
    merge_opt(f_base, opts.f_base);
    merge_opt(ac_check_iterations, opts.ac_check_iterations);
    merge_opt(ac_check_derate_tolerance, opts.ac_check_derate_tolerance);
    merge_opt(ac_check_derate_damping, opts.ac_check_derate_damping);
    merge_opt(ac_check_derate_strategy, opts.ac_check_derate_strategy);
    merge_opt(ac_check_derate_freeze_after, opts.ac_check_derate_freeze_after);
    merge_opt(ac_check_reactive_candidates, opts.ac_check_reactive_candidates);
    merge_opt(ac_check_reactive_step, opts.ac_check_reactive_step);
    merge_opt(ac_check_reactive_candidate_model,
              opts.ac_check_reactive_candidate_model);
    merge_opt(ac_check_reactive_candidates_pv,
              opts.ac_check_reactive_candidates_pv);
    merge_opt(ac_check_reactive_invest, opts.ac_check_reactive_invest);
    merge_opt(ac_check_reactive_candidate_cost,
              opts.ac_check_reactive_candidate_cost);
    merge_opt(ac_check_loss_update, opts.ac_check_loss_update);
    merge_opt(ac_check_mva_update, opts.ac_check_mva_update);
    merge_opt(ac_check_voltage_rows, opts.ac_check_voltage_rows);
    merge_opt(ac_check_voltage_row_cost, opts.ac_check_voltage_row_cost);
    merge_opt(ac_check_voltage_trust_region,
              opts.ac_check_voltage_trust_region);
    merge_opt(ac_check_reoptimize_investment,
              opts.ac_check_reoptimize_investment);
    merge_opt(ac_check_max_mip_resolves, opts.ac_check_max_mip_resolves);
    merge_opt(ac_check_chunk_mode, opts.ac_check_chunk_mode);
    merge_opt(ac_check_chunk_size, opts.ac_check_chunk_size);
    merge_opt(ac_check_warm_start, opts.ac_check_warm_start);
    merge_opt(ac_check_warm_max_iterations, opts.ac_check_warm_max_iterations);
    merge_opt(ac_check_vmin_floor, opts.ac_check_vmin_floor);
    merge_opt(ac_check_linear_solver, opts.ac_check_linear_solver);
    merge_opt(ac_check_lu_pivot_mode, opts.ac_check_lu_pivot_mode);
    merge_opt(ac_check_lu_growth_limit, opts.ac_check_lu_growth_limit);
    merge_opt(ac_check_lu_threshold_fallback,
              opts.ac_check_lu_threshold_fallback);
    merge_opt(ac_check_tie_mode, opts.ac_check_tie_mode);
    merge_opt(ac_check_lindistflow, opts.ac_check_lindistflow);
    merge_opt(ac_check_slack_buses, opts.ac_check_slack_buses);
    merge_opt(ac_check_voltage_control, opts.ac_check_voltage_control);
    merge_opt(ac_check_pv_dispatched, opts.ac_check_pv_dispatched);
    merge_opt(ac_check_q_limits_retry, opts.ac_check_q_limits_retry);
    merge_opt(ac_check_cold_start, opts.ac_check_cold_start);
    merge_opt(ac_check_validator, opts.ac_check_validator);
    merge_opt(ac_check_blocks, opts.ac_check_blocks);
    merge_opt(ac_check_block_selectors, opts.ac_check_block_selectors);
    merge_opt(ac_check_blocks_per_selector, opts.ac_check_blocks_per_selector);
    merge_opt(ac_check_selection_scope, opts.ac_check_selection_scope);
    merge_opt(ac_check_subset_apply, opts.ac_check_subset_apply);
    merge_opt(ac_check_block_hours, opts.ac_check_block_hours);
    merge_opt(ac_check_block_uids, opts.ac_check_block_uids);
    merge_opt(ac_opf_mode, opts.ac_opf_mode);
    merge_opt(ac_opf_solver, opts.ac_opf_solver);
    merge_opt(ac_opf_blocks, opts.ac_opf_blocks);
    merge_opt(ac_opf_warm_start, opts.ac_opf_warm_start);
    merge_opt(ac_opf_nlp_linear_solver, opts.ac_opf_nlp_linear_solver);
    merge_opt(ac_opf_tolerance, opts.ac_opf_tolerance);
    merge_opt(ac_opf_max_iterations, opts.ac_opf_max_iterations);
    merge_opt(ac_opf_nlp_max_iterations, opts.ac_opf_nlp_max_iterations);
    merge_opt(ac_opf_load_shed, opts.ac_opf_load_shed);
    merge_opt(ac_opf_redispatch_premium, opts.ac_opf_redispatch_premium);
    merge_opt(ac_opf_vmin, opts.ac_opf_vmin);
    merge_opt(ac_opf_vmax, opts.ac_opf_vmax);
    merge_opt(ac_check_calibrate, opts.ac_check_calibrate);
    merge_opt(ac_check_calibrate_zones, opts.ac_check_calibrate_zones);
    merge_opt(ac_check_calibrate_margin, opts.ac_check_calibrate_margin);
    merge_opt(ac_check_calibrate_slack_q, opts.ac_check_calibrate_slack_q);
    merge_opt(contingency_mode, opts.contingency_mode);
    merge_opt(contingency_auto, opts.contingency_auto);
    merge_opt(contingency_min_kv, opts.contingency_min_kv);
    merge_opt(contingency_phases, opts.contingency_phases);
    merge_opt(contingency_screening, opts.contingency_screening);
    merge_opt(contingency_rating, opts.contingency_rating);
    merge_opt(contingency_penalty, opts.contingency_penalty);
    merge_opt(contingency_tolerance, opts.contingency_tolerance);
    merge_opt(contingency_max_rows_per_round,
              opts.contingency_max_rows_per_round);
    merge_opt(contingency_max_rounds, opts.contingency_max_rounds);
    merge_opt(contingency_lodf_threshold, opts.contingency_lodf_threshold);
    merge_opt(contingency_islanding, opts.contingency_islanding);
    merge_opt(contingency_corrective_minutes,
              opts.contingency_corrective_minutes);
    merge_opt(contingency_post_rating, opts.contingency_post_rating);
    merge_opt(contingency_copy, opts.contingency_copy);
    merge_opt(ldf_use_smax, opts.ldf_use_smax);
    merge_opt(ldf_use_vset, opts.ldf_use_vset);
    merge_opt(prev_stage_link, opts.prev_stage_link);
    merge_opt(use_line_dlr, opts.use_line_dlr);
    merge_opt(candidate_line_kvl_disjunctive,
              opts.candidate_line_kvl_disjunctive);
    merge_opt(kvl_big_m_mode, opts.kvl_big_m_mode);
    merge_opt(power_scale_mode, opts.power_scale_mode);
    merge_opt(candidate_line_kvl_indicator, opts.candidate_line_kvl_indicator);
    merge_opt(expansion_capacity_bound_mode,
              opts.expansion_capacity_bound_mode);
    merge_opt(default_expansion_capacity_bound,
              opts.default_expansion_capacity_bound);
    merge_opt(dlr_limit_mode, opts.dlr_limit_mode);
    merge_opt(overload_slack_bound, opts.overload_slack_bound);
    merge_opt(max_overload_ratio, opts.max_overload_ratio);
    merge_opt(outage_reserve_mode, opts.outage_reserve_mode);
    merge_opt(periodic_storage, opts.periodic_storage);
    merge_opt(auto_relax_unchargeable_close,
              opts.auto_relax_unchargeable_close);
    merge_opt(lp_label_style, opts.lp_label_style);
    merge_opt(ramp_formula, opts.ramp_formula);
    merge_opt(ramp_wrap, opts.ramp_wrap);
    merge_opt(commitment_cross_stage, opts.commitment_cross_stage);
    merge_opt(use_prohibited_zones, opts.use_prohibited_zones);
    merge_opt(uc_formulation, opts.uc_formulation);
    merge_opt(storage_integration, opts.storage_integration);
    merge_opt(reservoir_storage_integration,
              opts.reservoir_storage_integration);
    merge_opt(reservoir_spill_mode, opts.reservoir_spill_mode);
    merge_opt(reservoir_spill_profile, opts.reservoir_spill_profile);
    merge_opt(reservoir_periodic_bounds, opts.reservoir_periodic_bounds);
    merge_opt(storage_cap_margin, opts.storage_cap_margin);
    merge_opt(battery_storage_integration, opts.battery_storage_integration);
    merge_opt(long_transition, opts.long_transition);
    merge_opt(battery_commitment_model, opts.battery_commitment_model);
    merge_opt(battery_commitment_synthetic, opts.battery_commitment_synthetic);
    merge_opt(commitment_breaks, opts.commitment_breaks);
  }

  /// True if any field is set.
  [[nodiscard]] bool has_any() const noexcept
  {
    return use_single_bus.has_value() || use_kirchhoff.has_value()
        || kirchhoff_mode.has_value() || use_line_losses.has_value()
        || line_losses_mode.has_value() || line_losses_override.has_value()
        || lossless.has_value() || kirchhoff_threshold.has_value()
        || dc_line_reactance_threshold.has_value()
        || tiny_reactance_mode.has_value() || line_impedance_units.has_value()
        || tiny_reactance_rel_threshold.has_value()
        || tiny_reactance_rel_scope.has_value() || tie_cycle_mode.has_value()
        || tie_line_losses.has_value()
        || dc_line_resistance_threshold.has_value() || loss_segments.has_value()
        || scale_objective.has_value() || scale_theta.has_value()
        || scale_loss_link.has_value() || loss_thermal_cost.has_value()
        || loss_flow_abs_cost.has_value() || loss_overflow_cost.has_value()
        || loss_secant_segments.has_value() || loss_use_sos2.has_value()
        || sos2_fallback.has_value() || loss_segment_bound.has_value()
        || theta_max.has_value() || auto_scale.has_value()
        || auto_scale_batteries.has_value() || auto_scale_storage.has_value()
        || energy_scale_mode.has_value() || elastic_cost_model.has_value()
        || demand_fail_cost.has_value() || demand_fail_segments.has_value()
        || reserve_shortage_cost.has_value() || hydro_spill_cost.has_value()
        || hydro_use_value.has_value() || spill_om_cost.has_value()
        || demand_fail_rhs_shift.has_value() || continuous_phases.has_value()
        || skip_commitment.has_value() || use_flow_ramp.has_value()
        || naming_dialect.has_value() || units_mode.has_value()
        || objective_mode.has_value() || emission_slack_zone.has_value()
        || strict_storage_emin.has_value() || emin_ramp.has_value()
        || lp_reduction.has_value() || use_water_travel_time.has_value()
        || periodic_water_travel.has_value() || regulation_ponds.has_value()
        || regulation_pond_min_mwh.has_value() || allow_oversupply.has_value()
        || battery_annual_standing_loss.has_value()
        || battery_cost_eps.has_value() || battery_power_envelope.has_value()
        || battery_energy_envelope.has_value()
        || battery_simultaneity_check.has_value()
        || battery_mode_binary.has_value()
        || battery_simultaneity_tol.has_value() || battery_flow_mode.has_value()
        || battery_spill_check.has_value() || battery_spill_tol.has_value()
        || demand_emin_mode.has_value() || reserve_coupling.has_value()
        || uc_nonchronological_data.has_value() || pricing_mode.has_value()
        || price_convention.has_value() || fast_start_max_hours.has_value()
        || risk_measure.has_value() || datacenter_priority.has_value()
        || cvar_alpha.has_value() || cvar_weight.has_value()
        || risk_rank_by.has_value() || risk_tail.has_value()
        || transition_integrality.has_value() || operating_map_mode.has_value()
        || process_max_modes.has_value() || transition_status_rows.has_value()
        || startup_tier_integrality.has_value()
        || loss_allocation_mode.has_value()
        || line_thermal_limit_mode.has_value()
        || unlimited_line_losses.has_value() || line_losses_pwl.has_value()
        || line_losses_tangent_points.has_value()
        || line_losses_secant_nodes.has_value() || prev_stage_link.has_value()
        || line_direction_mode.has_value() || seepage_mode.has_value()
        || seepage_mode_reservoirs.has_value()
        || production_factor_mode.has_value() || network_model.has_value()
        || mva_polygon_sides.has_value() || mva_polygon_inscribed.has_value()
        || ldf_vmax_margin.has_value() || ldf_radiality.has_value()
        || ldf_loop_rows.has_value() || ldf_qflow_bound.has_value()
        || ldf_mesh_form.has_value() || ldf_vmin_margin.has_value()
        || ldf_voltage_max.has_value() || ldf_boundary_q.has_value()
        || ldf_boundary_pf.has_value() || ldf_boundary_q_cost.has_value()
        || ldf_phase_model.has_value() || ldf_boundary_export_q.has_value()
        || ldf_boundary_pf_ind.has_value() || ldf_boundary_pf_cap.has_value()
        || ldf_boundary_export_guard.has_value() || ldf_disjunction.has_value()
        || ldf_tie_floor.has_value() || ldf_big_m.has_value()
        || ldf_isolated_bus_mode.has_value() || ldf_q_loss_segments.has_value()
        || ldf_q_loss_guard.has_value() || ldf_radiality_form.has_value()
        || use_line_dlr.has_value() || reliability_mode.has_value()
        || reliability_upstream_form.has_value()
        || candidate_line_kvl_disjunctive.has_value()
        || ldf_ac_check.has_value() || ldf_ac_method.has_value()
        || ldf_ac_tolerance.has_value() || ldf_ac_fractional.has_value()
        || ldf_slp_iterations.has_value() || ldf_slp_tolerance.has_value()
        || ldf_slp_obj_tolerance.has_value() || ldf_slp_damping.has_value()
        || ldf_slp_trust_region.has_value() || ldf_slp_fix_integers.has_value()
        || ldf_calibrate.has_value() || ldf_ac_block_stride.has_value()
        || ldf_ac_threads.has_value() || ldf_ac_slack.has_value()
        || candidate_line_kvl_indicator.has_value()
        || expansion_capacity_bound_mode.has_value()
        || default_expansion_capacity_bound.has_value()
        || dlr_limit_mode.has_value() || overload_slack_bound.has_value()
        || max_overload_ratio.has_value() || ramp_formula.has_value()
        || outage_reserve_mode.has_value() || periodic_storage.has_value()
        || auto_relax_unchargeable_close.has_value() || ramp_wrap.has_value()
        || lp_label_style.has_value() || commitment_cross_stage.has_value()
        || use_prohibited_zones.has_value() || uc_formulation.has_value()
        || storage_integration.has_value() || ac_check.has_value()
        || ac_check_slack.has_value() || ac_check_q_limits.has_value()
        || ac_check_emit_operating_points.has_value()
        || ac_check_shunt_control.has_value() || ac_check_tolerance.has_value()
        || ac_check_threads.has_value() || ac_check_base_mva.has_value()
        || f_base.has_value() || ac_check_iterations.has_value()
        || ac_check_derate_tolerance.has_value() || ldf_use_smax.has_value()
        || ldf_use_vset.has_value() || reservoir_storage_integration.has_value()
        || reservoir_spill_mode.has_value()
        || reservoir_spill_profile.has_value()
        || reservoir_periodic_bounds.has_value()
        || storage_cap_margin.has_value() || ac_check_derate_damping.has_value()
        || ac_check_derate_strategy.has_value()
        || ac_check_derate_freeze_after.has_value()
        || ac_check_reactive_candidates.has_value()
        || ac_check_reactive_step.has_value()
        || ac_check_shunt_dispatch.has_value()
        || ac_check_reactive_candidate_model.has_value()
        || ac_check_reactive_candidates_pv.has_value()
        || ac_check_reactive_invest.has_value()
        || ac_check_reactive_candidate_cost.has_value()
        || ac_check_loss_update.has_value() || ac_check_chunk_mode.has_value()
        || ac_check_mva_update.has_value() || ac_check_chunk_size.has_value()
        || ac_check_voltage_rows.has_value() || ac_check_warm_start.has_value()
        || ac_check_voltage_row_cost.has_value()
        || ac_check_voltage_trust_region.has_value()
        || ac_check_reoptimize_investment.has_value()
        || ac_check_max_mip_resolves.has_value()
        || ac_check_warm_max_iterations.has_value()
        || ac_check_vmin_floor.has_value() || ac_check_linear_solver.has_value()
        || ac_check_lu_pivot_mode.has_value()
        || ac_check_lu_growth_limit.has_value()
        || ac_check_lu_threshold_fallback.has_value()
        || ac_check_tie_mode.has_value() || ac_check_lindistflow.has_value()
        || ac_check_slack_buses.has_value()
        || ac_check_voltage_control.has_value()
        || ac_check_pv_dispatched.has_value()
        || ac_check_q_limits_retry.has_value()
        || ac_check_cold_start.has_value() || ac_check_validator.has_value()
        || ac_check_blocks.has_value() || ac_check_block_selectors.has_value()
        || ac_check_blocks_per_selector.has_value()
        || ac_check_selection_scope.has_value()
        || ac_check_subset_apply.has_value() || ac_check_block_hours.has_value()
        || ac_check_block_uids.has_value() || kvl_big_m_mode.has_value()
        || power_scale_mode.has_value() || ac_opf_mode.has_value()
        || ac_opf_solver.has_value() || ac_opf_blocks.has_value()
        || ac_opf_warm_start.has_value() || ac_opf_nlp_linear_solver.has_value()
        || ac_opf_tolerance.has_value() || ac_opf_max_iterations.has_value()
        || ac_opf_nlp_max_iterations.has_value() || ac_opf_load_shed.has_value()
        || ac_opf_redispatch_premium.has_value() || ac_opf_vmin.has_value()
        || ac_opf_vmax.has_value() || ac_check_calibrate.has_value()
        || ac_check_calibrate_zones.has_value()
        || ac_check_calibrate_margin.has_value()
        || ac_check_calibrate_slack_q.has_value()
        || contingency_mode.has_value() || contingency_auto.has_value()
        || contingency_min_kv.has_value() || contingency_phases.has_value()
        || contingency_screening.has_value() || contingency_rating.has_value()
        || contingency_penalty.has_value() || contingency_tolerance.has_value()
        || contingency_max_rows_per_round.has_value()
        || contingency_max_rounds.has_value()
        || contingency_lodf_threshold.has_value()
        || contingency_islanding.has_value()
        || contingency_corrective_minutes.has_value()
        || contingency_post_rating.has_value() || contingency_copy.has_value()
        || battery_storage_integration.has_value()
        || long_transition.has_value() || commitment_breaks.has_value()
        || battery_commitment_model.has_value()
        || battery_commitment_synthetic.has_value();
  }

  /// True iff every field set in `other` has an equal value in `*this`.
  /// Fields that `other` leaves unset are ignored.  Semantically: "applying
  /// `other` as an override on top of `*this` would not change anything".
  [[nodiscard]] bool covers(const ModelOptions& other) const
  {
    const auto covers_opt = [](const auto& self, const auto& override_val)
    { return !override_val.has_value() || self == override_val; };
    return covers_opt(use_single_bus, other.use_single_bus)
        && covers_opt(use_kirchhoff, other.use_kirchhoff)
        && covers_opt(kirchhoff_mode, other.kirchhoff_mode)
        && covers_opt(use_line_losses, other.use_line_losses)
        && covers_opt(line_losses_mode, other.line_losses_mode)
        && covers_opt(line_losses_override, other.line_losses_override)
        && covers_opt(lossless, other.lossless)
        && covers_opt(kirchhoff_threshold, other.kirchhoff_threshold)
        && covers_opt(dc_line_reactance_threshold,
                      other.dc_line_reactance_threshold)
        && covers_opt(tiny_reactance_mode, other.tiny_reactance_mode)
        && covers_opt(line_impedance_units, other.line_impedance_units)
        && covers_opt(tiny_reactance_rel_threshold,
                      other.tiny_reactance_rel_threshold)
        && covers_opt(tiny_reactance_rel_scope, other.tiny_reactance_rel_scope)
        && covers_opt(tie_cycle_mode, other.tie_cycle_mode)
        && covers_opt(tie_line_losses, other.tie_line_losses)
        && covers_opt(dc_line_resistance_threshold,
                      other.dc_line_resistance_threshold)
        && covers_opt(loss_segments, other.loss_segments)
        && covers_opt(scale_objective, other.scale_objective)
        && covers_opt(scale_theta, other.scale_theta)
        && covers_opt(scale_loss_link, other.scale_loss_link)
        && covers_opt(loss_thermal_cost, other.loss_thermal_cost)
        && covers_opt(loss_flow_abs_cost, other.loss_flow_abs_cost)
        && covers_opt(loss_overflow_cost, other.loss_overflow_cost)
        && covers_opt(loss_secant_segments, other.loss_secant_segments)
        && covers_opt(loss_use_sos2, other.loss_use_sos2)
        && covers_opt(sos2_fallback, other.sos2_fallback)
        && covers_opt(loss_segment_bound, other.loss_segment_bound)
        && covers_opt(theta_max, other.theta_max)
        && covers_opt(auto_scale, other.auto_scale)
        && covers_opt(auto_scale_batteries, other.auto_scale_batteries)
        && covers_opt(auto_scale_storage, other.auto_scale_storage)
        && covers_opt(energy_scale_mode, other.energy_scale_mode)
        && covers_opt(elastic_cost_model, other.elastic_cost_model)
        && covers_opt(demand_fail_cost, other.demand_fail_cost)
        && covers_opt(demand_fail_segments, other.demand_fail_segments)
        && covers_opt(reserve_shortage_cost, other.reserve_shortage_cost)
        && covers_opt(hydro_spill_cost, other.hydro_spill_cost)
        && covers_opt(hydro_use_value, other.hydro_use_value)
        && covers_opt(spill_om_cost, other.spill_om_cost)
        && covers_opt(demand_fail_rhs_shift, other.demand_fail_rhs_shift)
        && covers_opt(continuous_phases, other.continuous_phases)
        && covers_opt(skip_commitment, other.skip_commitment)
        && covers_opt(use_flow_ramp, other.use_flow_ramp)
        && covers_opt(naming_dialect, other.naming_dialect)
        && covers_opt(units_mode, other.units_mode)
        && covers_opt(objective_mode, other.objective_mode)
        && covers_opt(emission_slack_zone, other.emission_slack_zone)
        && covers_opt(strict_storage_emin, other.strict_storage_emin)
        && covers_opt(use_water_travel_time, other.use_water_travel_time)
        && covers_opt(periodic_water_travel, other.periodic_water_travel)
        && covers_opt(regulation_ponds, other.regulation_ponds)
        && covers_opt(regulation_pond_min_mwh, other.regulation_pond_min_mwh)
        && covers_opt(emin_ramp, other.emin_ramp)
        && covers_opt(lp_reduction, other.lp_reduction)
        && covers_opt(allow_oversupply, other.allow_oversupply)
        && covers_opt(battery_annual_standing_loss,
                      other.battery_annual_standing_loss)
        && covers_opt(battery_cost_eps, other.battery_cost_eps)
        && covers_opt(battery_power_envelope, other.battery_power_envelope)
        && covers_opt(battery_energy_envelope, other.battery_energy_envelope)
        && covers_opt(battery_simultaneity_check,
                      other.battery_simultaneity_check)
        && covers_opt(battery_mode_binary, other.battery_mode_binary)
        && covers_opt(battery_simultaneity_tol, other.battery_simultaneity_tol)
        && covers_opt(battery_flow_mode, other.battery_flow_mode)
        && covers_opt(battery_spill_check, other.battery_spill_check)
        && covers_opt(battery_spill_tol, other.battery_spill_tol)
        && covers_opt(demand_emin_mode, other.demand_emin_mode)
        && covers_opt(reserve_coupling, other.reserve_coupling)
        && covers_opt(uc_nonchronological_data, other.uc_nonchronological_data)
        && covers_opt(pricing_mode, other.pricing_mode)
        && covers_opt(price_convention, other.price_convention)
        && covers_opt(fast_start_max_hours, other.fast_start_max_hours)
        && covers_opt(risk_measure, other.risk_measure)
        && covers_opt(datacenter_priority, other.datacenter_priority)
        && covers_opt(operating_map_mode, other.operating_map_mode)
        && covers_opt(process_max_modes, other.process_max_modes)
        && covers_opt(cvar_alpha, other.cvar_alpha)
        && covers_opt(cvar_weight, other.cvar_weight)
        && covers_opt(risk_rank_by, other.risk_rank_by)
        && covers_opt(risk_tail, other.risk_tail)
        && covers_opt(transition_integrality, other.transition_integrality)
        && covers_opt(transition_status_rows, other.transition_status_rows)
        && covers_opt(startup_tier_integrality, other.startup_tier_integrality)
        && covers_opt(loss_allocation_mode, other.loss_allocation_mode)
        && covers_opt(line_thermal_limit_mode, other.line_thermal_limit_mode)
        && covers_opt(unlimited_line_losses, other.unlimited_line_losses)
        && covers_opt(line_losses_pwl, other.line_losses_pwl)
        && covers_opt(line_losses_tangent_points,
                      other.line_losses_tangent_points)
        && covers_opt(line_losses_secant_nodes, other.line_losses_secant_nodes)
        && covers_opt(line_direction_mode, other.line_direction_mode)
        && covers_opt(seepage_mode, other.seepage_mode)
        && covers_opt(seepage_mode_reservoirs, other.seepage_mode_reservoirs)
        && covers_opt(production_factor_mode, other.production_factor_mode)
        && covers_opt(prev_stage_link, other.prev_stage_link)
        && covers_opt(use_line_dlr, other.use_line_dlr)
        && covers_opt(candidate_line_kvl_disjunctive,
                      other.candidate_line_kvl_disjunctive)
        && covers_opt(kvl_big_m_mode, other.kvl_big_m_mode)
        && covers_opt(power_scale_mode, other.power_scale_mode)
        && covers_opt(candidate_line_kvl_indicator,
                      other.candidate_line_kvl_indicator)
        && covers_opt(expansion_capacity_bound_mode,
                      other.expansion_capacity_bound_mode)
        && covers_opt(default_expansion_capacity_bound,
                      other.default_expansion_capacity_bound)
        && covers_opt(network_model, other.network_model)
        && covers_opt(mva_polygon_sides, other.mva_polygon_sides)
        && covers_opt(mva_polygon_inscribed, other.mva_polygon_inscribed)
        && covers_opt(ldf_radiality, other.ldf_radiality)
        && covers_opt(ldf_loop_rows, other.ldf_loop_rows)
        && covers_opt(ldf_qflow_bound, other.ldf_qflow_bound)
        && covers_opt(ldf_mesh_form, other.ldf_mesh_form)
        && covers_opt(ldf_vmin_margin, other.ldf_vmin_margin)
        && covers_opt(ldf_vmax_margin, other.ldf_vmax_margin)
        && covers_opt(ldf_voltage_max, other.ldf_voltage_max)
        && covers_opt(ldf_boundary_q, other.ldf_boundary_q)
        && covers_opt(ldf_boundary_pf, other.ldf_boundary_pf)
        && covers_opt(ldf_boundary_q_cost, other.ldf_boundary_q_cost)
        && covers_opt(ldf_boundary_export_q, other.ldf_boundary_export_q)
        && covers_opt(ldf_boundary_pf_ind, other.ldf_boundary_pf_ind)
        && covers_opt(ldf_boundary_pf_cap, other.ldf_boundary_pf_cap)
        && covers_opt(ldf_boundary_export_guard,
                      other.ldf_boundary_export_guard)
        && covers_opt(ldf_phase_model, other.ldf_phase_model)
        && covers_opt(ldf_disjunction, other.ldf_disjunction)
        && covers_opt(ldf_tie_floor, other.ldf_tie_floor)
        && covers_opt(ldf_big_m, other.ldf_big_m)
        && covers_opt(ldf_isolated_bus_mode, other.ldf_isolated_bus_mode)
        && covers_opt(ldf_q_loss_segments, other.ldf_q_loss_segments)
        && covers_opt(ldf_q_loss_guard, other.ldf_q_loss_guard)
        && covers_opt(ldf_radiality_form, other.ldf_radiality_form)
        && covers_opt(reliability_mode, other.reliability_mode)
        && covers_opt(reliability_upstream_form,
                      other.reliability_upstream_form)
        && covers_opt(ldf_ac_check, other.ldf_ac_check)
        && covers_opt(ldf_ac_method, other.ldf_ac_method)
        && covers_opt(ldf_ac_tolerance, other.ldf_ac_tolerance)
        && covers_opt(ldf_ac_fractional, other.ldf_ac_fractional)
        && covers_opt(ldf_slp_iterations, other.ldf_slp_iterations)
        && covers_opt(ldf_slp_tolerance, other.ldf_slp_tolerance)
        && covers_opt(ldf_slp_obj_tolerance, other.ldf_slp_obj_tolerance)
        && covers_opt(ldf_slp_damping, other.ldf_slp_damping)
        && covers_opt(ldf_slp_trust_region, other.ldf_slp_trust_region)
        && covers_opt(ldf_slp_fix_integers, other.ldf_slp_fix_integers)
        && covers_opt(ldf_calibrate, other.ldf_calibrate)
        && covers_opt(ldf_ac_block_stride, other.ldf_ac_block_stride)
        && covers_opt(ldf_ac_threads, other.ldf_ac_threads)
        && covers_opt(ldf_ac_slack, other.ldf_ac_slack)
        && covers_opt(ac_check, other.ac_check)
        && covers_opt(ac_check_slack, other.ac_check_slack)
        && covers_opt(ac_check_q_limits, other.ac_check_q_limits)
        && covers_opt(ac_check_emit_operating_points,
                      other.ac_check_emit_operating_points)
        && covers_opt(ac_check_shunt_control, other.ac_check_shunt_control)
        && covers_opt(ac_check_tolerance, other.ac_check_tolerance)
        && covers_opt(ac_check_threads, other.ac_check_threads)
        && covers_opt(ac_check_base_mva, other.ac_check_base_mva)
        && covers_opt(f_base, other.f_base)
        && covers_opt(ac_check_iterations, other.ac_check_iterations)
        && covers_opt(ac_check_derate_tolerance,
                      other.ac_check_derate_tolerance)
        && covers_opt(ac_check_derate_damping, other.ac_check_derate_damping)
        && covers_opt(ac_check_derate_strategy, other.ac_check_derate_strategy)
        && covers_opt(ac_check_derate_freeze_after,
                      other.ac_check_derate_freeze_after)
        && covers_opt(ac_check_reactive_candidates,
                      other.ac_check_reactive_candidates)
        && covers_opt(ac_check_reactive_step, other.ac_check_reactive_step)
        && covers_opt(ac_check_shunt_dispatch, other.ac_check_shunt_dispatch)
        && covers_opt(ac_check_reactive_candidate_model,
                      other.ac_check_reactive_candidate_model)
        && covers_opt(ac_check_reactive_candidates_pv,
                      other.ac_check_reactive_candidates_pv)
        && covers_opt(ac_check_reactive_invest, other.ac_check_reactive_invest)
        && covers_opt(ac_check_reactive_candidate_cost,
                      other.ac_check_reactive_candidate_cost)
        && covers_opt(ac_check_loss_update, other.ac_check_loss_update)
        && covers_opt(ac_check_mva_update, other.ac_check_mva_update)
        && covers_opt(ac_check_voltage_rows, other.ac_check_voltage_rows)
        && covers_opt(ac_check_voltage_row_cost,
                      other.ac_check_voltage_row_cost)
        && covers_opt(ac_check_voltage_trust_region,
                      other.ac_check_voltage_trust_region)
        && covers_opt(ac_check_reoptimize_investment,
                      other.ac_check_reoptimize_investment)
        && covers_opt(ac_check_max_mip_resolves,
                      other.ac_check_max_mip_resolves)
        && covers_opt(ac_check_chunk_mode, other.ac_check_chunk_mode)
        && covers_opt(ac_check_chunk_size, other.ac_check_chunk_size)
        && covers_opt(ac_check_warm_start, other.ac_check_warm_start)
        && covers_opt(ac_check_warm_max_iterations,
                      other.ac_check_warm_max_iterations)
        && covers_opt(ac_check_vmin_floor, other.ac_check_vmin_floor)
        && covers_opt(ac_check_linear_solver, other.ac_check_linear_solver)
        && covers_opt(ac_check_lu_pivot_mode, other.ac_check_lu_pivot_mode)
        && covers_opt(ac_check_lu_growth_limit, other.ac_check_lu_growth_limit)
        && covers_opt(ac_check_lu_threshold_fallback,
                      other.ac_check_lu_threshold_fallback)
        && covers_opt(ac_check_tie_mode, other.ac_check_tie_mode)
        && covers_opt(ac_check_lindistflow, other.ac_check_lindistflow)
        && covers_opt(ac_check_slack_buses, other.ac_check_slack_buses)
        && covers_opt(ac_check_voltage_control, other.ac_check_voltage_control)
        && covers_opt(ac_check_pv_dispatched, other.ac_check_pv_dispatched)
        && covers_opt(ac_check_q_limits_retry, other.ac_check_q_limits_retry)
        && covers_opt(ac_check_cold_start, other.ac_check_cold_start)
        && covers_opt(ac_check_validator, other.ac_check_validator)
        && covers_opt(ac_check_blocks, other.ac_check_blocks)
        && covers_opt(ac_check_block_selectors, other.ac_check_block_selectors)
        && covers_opt(ac_check_blocks_per_selector,
                      other.ac_check_blocks_per_selector)
        && covers_opt(ac_check_selection_scope, other.ac_check_selection_scope)
        && covers_opt(ac_check_subset_apply, other.ac_check_subset_apply)
        && covers_opt(ac_check_block_hours, other.ac_check_block_hours)
        && covers_opt(ac_check_block_uids, other.ac_check_block_uids)
        && covers_opt(ac_opf_mode, other.ac_opf_mode)
        && covers_opt(ac_opf_solver, other.ac_opf_solver)
        && covers_opt(ac_opf_blocks, other.ac_opf_blocks)
        && covers_opt(ac_opf_warm_start, other.ac_opf_warm_start)
        && covers_opt(ac_opf_nlp_linear_solver, other.ac_opf_nlp_linear_solver)
        && covers_opt(ac_opf_tolerance, other.ac_opf_tolerance)
        && covers_opt(ac_opf_max_iterations, other.ac_opf_max_iterations)
        && covers_opt(ac_opf_nlp_max_iterations,
                      other.ac_opf_nlp_max_iterations)
        && covers_opt(ac_opf_load_shed, other.ac_opf_load_shed)
        && covers_opt(ac_opf_redispatch_premium,
                      other.ac_opf_redispatch_premium)
        && covers_opt(ac_opf_vmin, other.ac_opf_vmin)
        && covers_opt(ac_opf_vmax, other.ac_opf_vmax)
        && covers_opt(ac_check_calibrate, other.ac_check_calibrate)
        && covers_opt(ac_check_calibrate_zones, other.ac_check_calibrate_zones)
        && covers_opt(ac_check_calibrate_margin,
                      other.ac_check_calibrate_margin)
        && covers_opt(ac_check_calibrate_slack_q,
                      other.ac_check_calibrate_slack_q)
        && covers_opt(contingency_mode, other.contingency_mode)
        && covers_opt(contingency_auto, other.contingency_auto)
        && covers_opt(contingency_min_kv, other.contingency_min_kv)
        && covers_opt(contingency_phases, other.contingency_phases)
        && covers_opt(contingency_screening, other.contingency_screening)
        && covers_opt(contingency_rating, other.contingency_rating)
        && covers_opt(contingency_penalty, other.contingency_penalty)
        && covers_opt(contingency_tolerance, other.contingency_tolerance)
        && covers_opt(contingency_max_rows_per_round,
                      other.contingency_max_rows_per_round)
        && covers_opt(contingency_max_rounds, other.contingency_max_rounds)
        && covers_opt(contingency_lodf_threshold,
                      other.contingency_lodf_threshold)
        && covers_opt(contingency_islanding, other.contingency_islanding)
        && covers_opt(contingency_corrective_minutes,
                      other.contingency_corrective_minutes)
        && covers_opt(contingency_post_rating, other.contingency_post_rating)
        && covers_opt(contingency_copy, other.contingency_copy)
        && covers_opt(ldf_use_smax, other.ldf_use_smax)
        && covers_opt(ldf_use_vset, other.ldf_use_vset)
        && covers_opt(dlr_limit_mode, other.dlr_limit_mode)
        && covers_opt(overload_slack_bound, other.overload_slack_bound)
        && covers_opt(max_overload_ratio, other.max_overload_ratio)
        && covers_opt(outage_reserve_mode, other.outage_reserve_mode)
        && covers_opt(periodic_storage, other.periodic_storage)
        && covers_opt(auto_relax_unchargeable_close,
                      other.auto_relax_unchargeable_close)
        && covers_opt(lp_label_style, other.lp_label_style)
        && covers_opt(ramp_formula, other.ramp_formula)
        && covers_opt(ramp_wrap, other.ramp_wrap)
        && covers_opt(commitment_cross_stage, other.commitment_cross_stage)
        && covers_opt(use_prohibited_zones, other.use_prohibited_zones)
        && covers_opt(uc_formulation, other.uc_formulation)
        && covers_opt(storage_integration, other.storage_integration)
        && covers_opt(reservoir_storage_integration,
                      other.reservoir_storage_integration)
        && covers_opt(reservoir_spill_mode, other.reservoir_spill_mode)
        && covers_opt(reservoir_spill_profile, other.reservoir_spill_profile)
        && covers_opt(reservoir_periodic_bounds,
                      other.reservoir_periodic_bounds)
        && covers_opt(storage_cap_margin, other.storage_cap_margin)
        && covers_opt(battery_storage_integration,
                      other.battery_storage_integration)
        && covers_opt(long_transition, other.long_transition)
        && covers_opt(battery_commitment_model, other.battery_commitment_model)
        && covers_opt(battery_commitment_synthetic,
                      other.battery_commitment_synthetic)
        && covers_opt(commitment_breaks, other.commitment_breaks);
  }
};

/**
 * @brief Zero-impedance floor on `|X/V²|` of a line at voltage @p v.
 *
 * @p levels: `ModelOptions::tie_floor_levels`.  Empty → @p fallback (the
 * scalar `dc_line_reactance_threshold`).  Otherwise the floor of the
 * level equal to @p v (relative tolerance 1e-6), else of the nearest
 * level in log scale (a per-stage voltage off every level).
 */
[[nodiscard]] constexpr double tie_floor_at(
    const std::vector<std::pair<double, double>>& levels,
    double v,
    double fallback) noexcept
{
  if (levels.empty() || !(v > 0.0)) {
    return fallback;
  }
  const auto it = std::ranges::lower_bound(
      levels, v, {}, [](const auto& lf) { return lf.first; });
  if (it == levels.end()) {
    return levels.back().second;
  }
  if (it == levels.begin() || it->first <= v * (1.0 + 1e-6)) {
    return it->second;
  }
  const auto prev = std::prev(it);
  // nearest in log scale: v² < lo·hi ⇔ closer to lo
  return v * v < prev->first * it->first ? prev->second : it->second;
}

}  // namespace gtopt
