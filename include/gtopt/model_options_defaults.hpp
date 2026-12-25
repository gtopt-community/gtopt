/**
 * @file      model_options_defaults.hpp
 * @brief     Defaults-file schema of the `[model]` option group
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[model]` section of
 * `share/gtopt/gtopt-defaults.conf`: type, range, enum values, unit and a
 * one-line doc.  The values live in that file only; see
 * builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/datacenter_priority.hpp>
#include <gtopt/defaults_schema.hpp>
#include <gtopt/emin_ramp.hpp>
#include <gtopt/generator_enums.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/seepage_check_enums.hpp>
#include <gtopt/transition_integrality.hpp>
#include <gtopt/units.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_model_default_specs {
    defaults_spec::real("model", "demand-fail-cost", defaults_range::non_negative, "$/MWh", "Penalty for unserved demand (value of lost load) of every demand without its own fcost"),
    defaults_spec::real("model", "scale-objective", defaults_range::positive, "", "Divisor of the objective coefficients (one value for every method)"),
    defaults_spec::boolean("model", "use-line-losses", "Model line losses when line_losses_mode is unset (true = line_losses_mode, false = none)"),
    defaults_spec::enumeration<LineLossesMode>("model", "line-losses-mode", "Line-loss formulation"),
    defaults_spec::boolean("model", "line-losses-override", "Global use_line_losses / line_losses_mode beat every per-line value"),
    defaults_spec::integer("model", "loss-segments", defaults_range::non_negative, "", "Piecewise-linear loss segments per line"),
    defaults_spec::real("model", "loss-thermal-cost", defaults_range::non_negative, "$/MWh", "Small cost on the loss variables (blocks phantom losses)"),
    defaults_spec::real("model", "spill-om-cost", defaults_range::non_negative, "$/hm3", "Spill O&M cost of each reservoir own spill (capped at 0.01 $/MWh of energy equivalent; 0 = off)"),
    defaults_spec::enumeration<LineThermalLimitMode>("model", "line-thermal-limit-mode", "How line thermal limits are applied"),
    defaults_spec::enumeration<UnlimitedLineLosses>("model", "unlimited-line-losses", "Loss model of lines with no tmax or a placeholder cap (none: lossless; tangent_signed_flow; keep: the line's own mode)"),
    defaults_spec::enumeration<LineLossPwl>("model", "line-losses-pwl", "PWL shape of the tangent_signed_flow loss rows (tangent: outer approximation; secant: inner approximation, exact at 0, the nodes and the rating; centered: secants lowered by c*w^2/8, error +-c*w^2/8; mean_value: secants lowered by c*w^2/6, zero mean error, pieces on the signed flow only)"),
    defaults_spec::enumeration<LineLossTangentPoints>("model", "line-losses-tangent-points", "Tangent points of tangent_signed_flow losses (midpoint, rating, minimax)"),
    defaults_spec::enumeration<LineLossSecantNodes>("model", "line-losses-secant-nodes", "Breakpoints of the tangent_signed_flow secant-family loss pieces (uniform: j*F/m; quadratic: F*(j/m)^2)"),
    defaults_spec::enumeration<Sos2Fallback>("model", "sos2-fallback", "SOS2 loss rows on a backend without native SOS2 (error or binary encoding)"),
    defaults_spec::enumeration<units::UnitMode>("model", "units-mode", "Strictness of unit strings read from files (strict, or lenient: deprecated aliases accepted)"),
    defaults_spec::enumeration<SeepageMode>("model", "seepage-mode", "Piecewise seepage curve form (convex_hull, max_of_lines, exact_mip, segment_at_start_hull, or the PLP segment_at_start)"),
    defaults_spec::enumeration<ProductionFactorMode>("model", "production-factor-mode", "Volume-dependent production factor in the turbine row (fixed, iterative re-evaluation, taylor plane in the reservoir volume, or stage_start: re-evaluated at the stage-start volume)"),
    defaults_spec::enumeration<LineDirectionMode>("model", "line-direction-mode", "Line flow-direction handling"),
    defaults_spec::enumeration<PrevStageLink>("model", "prev-stage-link", "How a stage links to the previous stage's state"),
    defaults_spec::boolean("model", "use-kirchhoff", "DC power flow with voltage angles (Kirchhoff voltage law)"),
    defaults_spec::enumeration<KirchhoffMode>("model", "kirchhoff-mode", "Formulation of the Kirchhoff voltage law rows"),
    defaults_spec::enumeration<KvlBigMMode>("model", "kvl-big-m-mode", "Big-M rule of the disjunctive cycle KVL rows of candidate lines"),
    defaults_spec::enumeration<PowerScaleMode>("model", "power-scale-mode", "LinDistFlow power column scaling (off, or per-area)"),
    defaults_spec::boolean("model", "use-single-bus", "Copper-plate model (ignore the network)"),
    defaults_spec::boolean("model", "strict-storage-emin", "Storage emin is a hard bound"),
    defaults_spec::boolean("model", "use-water-travel-time", "Apply water travel times (unvalidated, own calculations; off): chronological stages of monolithic solves; periodic stages need periodic-water-travel too"),
    defaults_spec::boolean("model", "periodic-water-travel", "With use-water-travel-time: travel times wrap around the period of periodic (typical-day) stages, also under SDDP / cascade (unvalidated, own calculations; off)"),
    defaults_spec::boolean("model", "use-flow-ramp", "Build the hydro flow_ramp rows (ramp rates, daily band) of Waterway / Turbine on chronological stages"),
    defaults_spec::string("model", "regulation-ponds", "Regulation ponds of the hydro plants: off or cyclic storage"),
    defaults_spec::real("model", "regulation-pond-min-mwh", defaults_range::non_negative, "MWh", "Energy threshold of regulation_ponds = cyclic"),
    defaults_spec::enumeration<EminRamp>("model", "emin-ramp", "Reservoir emin ramp: none, or from_eini (hard floor = min(emin, deliverable level from eini))"),
    defaults_spec::real("model", "kirchhoff-threshold", defaults_range::non_negative, "kV", "Minimum bus voltage for Kirchhoff rows"),
    defaults_spec::real("model", "dc-line-reactance-threshold", defaults_range::non_negative, "p.u.", "Reactance at or below which a line is classified as DC / tiny"),
    defaults_spec::enumeration<TinyReactanceMode>("model", "tiny-reactance-mode", "Treatment of lines with tiny reactance"),
    defaults_spec::real("model", "tiny-reactance-rel-threshold", defaults_range::non_negative, "p.u.", "Relative reactance threshold of tiny lines"),
    defaults_spec::enumeration<TinyReactanceRelScope>("model", "tiny-reactance-rel-scope", "Median population of the relative tie floor"),
    defaults_spec::enumeration<TieCycleMode>("model", "tie-cycle-mode", "Cycles of zero-impedance ties: split (one row per cycle) or keep"),
    defaults_spec::boolean("model", "tie-line-losses", "Model losses on tie (tiny-reactance) lines"),
    defaults_spec::real("model", "dc-line-resistance-threshold", defaults_range::non_negative, "p.u.", "Resistance at or below which a line is lossless"),
    defaults_spec::real("model", "battery-annual-standing-loss", defaults_range::unit_interval, "p.u./year", "Annual standing (self-discharge) loss of batteries"),
    defaults_spec::real("model", "battery-cost-eps", defaults_range::non_negative, "$/MWh", "Small cost on battery charge and discharge (blocks simultaneous cycling)"),
    defaults_spec::real("model", "theta-max", defaults_range::positive, "rad", "Bound of the voltage-angle columns (2 pi)"),
    defaults_spec::enumeration<NetworkModel>("model", "network-model", "Network model"),
    defaults_spec::integer("model", "mva-polygon-sides", defaults_range::non_negative, "", "Sides of the MVA-limit polygon"),
    defaults_spec::boolean("model", "mva-polygon-inscribed", "Inscribe the MVA-limit polygon in the circle"),
    defaults_spec::boolean("model", "ldf-radiality", "LinDistFlow: radiality constraints"),
    defaults_spec::enumeration<LdfLoopRows>("model", "ldf-loop-rows", "LinDistFlow: loop rows"),
    defaults_spec::enumeration<LdfQflowBound>("model", "ldf-qflow-bound", "LinDistFlow: bounds of the reactive-flow column"),
    defaults_spec::enumeration<LdfMeshForm>("model", "ldf-mesh-form", "LinDistFlow: mesh row form"),
    defaults_spec::real("model", "ldf-vmin-margin", defaults_range::any, "p.u.", "LinDistFlow: margin on the minimum voltage"),
    defaults_spec::real("model", "ldf-vmax-margin", defaults_range::any, "p.u.", "LinDistFlow: margin on the maximum voltage"),
    defaults_spec::enumeration<LdfBoundaryQ>("model", "ldf-boundary-q", "LinDistFlow: reactive power at the zone boundary"),
    defaults_spec::real("model", "ldf-boundary-pf", defaults_range::unit_interval, "", "LinDistFlow: boundary power factor"),
    defaults_spec::real("model", "ldf-boundary-q-cost", defaults_range::non_negative, "$/MVArh", "LinDistFlow: cost of boundary reactive power"),
    defaults_spec::enumeration<LdfBoundaryExportQ>("model", "ldf-boundary-export-q", "LinDistFlow: boundary reactive power on export"),
    defaults_spec::boolean("model", "ldf-boundary-export-guard", "LinDistFlow: import/export binary of the boundary band"),
    defaults_spec::enumeration<LdfPhaseModel>("model", "ldf-phase-model", "LinDistFlow: phase model (balanced, or coupled three-phase)"),
    defaults_spec::enumeration<LdfBigM>("model", "ldf-big-m", "LinDistFlow: big-M source"),
    defaults_spec::enumeration<LdfIsolatedBusMode>("model", "ldf-isolated-bus-mode", "LinDistFlow: buses without a voltage source"),
    defaults_spec::integer("model", "ldf-q-loss-segments", defaults_range::non_negative, "", "LinDistFlow: reactive-loss segments"),
    defaults_spec::boolean("model", "ldf-q-loss-guard", "LinDistFlow: reactive-loss guard rows"),
    defaults_spec::enumeration<LdfRadialityForm>("model", "ldf-radiality-form", "LinDistFlow: radiality formulation"),
    defaults_spec::enumeration<ReliabilityMode>("model", "reliability-mode", "Reliability indices of the radial network"),
    defaults_spec::enumeration<ReliabilityUpstreamForm>("model", "reliability-upstream-form", "Reliability: upstream load formulation"),
    defaults_spec::enumeration<LdfDisjunction>("model", "ldf-disjunction", "LinDistFlow: disjunction formulation"),
    defaults_spec::enumeration<LdfTieFloor>("model", "ldf-tie-floor", "LinDistFlow: zero-impedance tie floor"),
    defaults_spec::boolean("model", "demand-fail-rhs-shift", "Shift the demand-fail column into the balance RHS"),
    defaults_spec::boolean("model", "lp-reduction", "LP reduction pass"),
    defaults_spec::boolean("model", "allow-oversupply", "Allow injection above demand (free disposal)"),
    defaults_spec::string("model", "ramp-formula", "Ramp formula: backward or central2"),
    defaults_spec::string("model", "uc-formulation", "Unit-commitment formulation: energy_block or power_based"),
    defaults_spec::boolean("model", "ramp-wrap", "Ramp rows wrap around the stage"),
    defaults_spec::boolean("model", "commitment-cross-stage", "Commitment state carried across stages of one phase"),
    defaults_spec::boolean("model", "use-prohibited-zones", "Emit the prohibited operating zones of integer commitments"),
    defaults_spec::string("model", "storage-integration", "Storage energy integration rule"),
    defaults_spec::string("model", "reservoir-storage-integration", "Storage integration rule of reservoirs when no rule is set"),
    defaults_spec::string("model", "reservoir-spill-mode", "Reservoir drain use: free (any level) or overflow (crest only)"),
    defaults_spec::string("model", "reservoir-spill-profile", "Reservoir spill by block: auto (uniform on non-chronological stages), uniform or free"),
    defaults_spec::string("model", "reservoir-periodic-bounds", "Cycles of a periodic stage that hold the volume limits of a state reservoir: first_last or last"),
    defaults_spec::real("model", "storage-cap-margin", defaults_range::non_negative, "hm³", "Volume cap margin of reservoirs and water rights inside a stage; 0 = off"),
    defaults_spec::string("model", "battery-storage-integration", "Storage integration rule of batteries when no rule is set"),
    defaults_spec::string("model", "battery-commitment-model", "Battery commitment model: converter or commitment"),
    defaults_spec::boolean("model", "battery-commitment-synthetic", "Legacy always-on relaxed uc_<bat>_gen for every battery (monolithic only)"),
    defaults_spec::boolean("model", "battery-power-envelope", "Battery charge + discharge power envelope row"),
    defaults_spec::enumeration<OutageReserveMode>("model", "outage-reserve-mode", "Outage-reserve requirement"),
    defaults_spec::enumeration<LpLabelStyle>("model", "lp-label-style", "LP column / row label style: compact (UID) or extended (element name)"),
    defaults_spec::enumeration<PricingMode>("model", "pricing-mode", "MIP only: LP that supplies the nodal prices"),
    defaults_spec::enumeration<RiskMeasure>("model", "risk-measure", "Risk measure of the scenario costs"),
    defaults_spec::real("model", "cvar-alpha", {.min = 0.0, .max = 1.0, .max_open = true}, "", "CVaR tail level alpha"),
    defaults_spec::enumeration<RiskRankBy>("model", "risk-rank-by", "Tail ranking of risk_measure"),
    defaults_spec::enumeration<RiskTail>("model", "risk-tail", "Tail side of risk_measure"),
    defaults_spec::real("model", "cvar-weight", defaults_range::unit_interval, "", "Weight of CVaR in the mean-CVaR objective"),
    defaults_spec::enumeration<DataCenterPriority>("model", "datacenter-priority", "Data-center load against public demand: below_public or economic"),
    defaults_spec::integer("model", "process-max-modes", defaults_range::positive, "", "Largest number of hand-written CarrierProcess modes"),
    defaults_spec::real("model", "fast-start-max-hours", defaults_range::non_negative, "h", "Auto fast-start rule: min up / down time at most this"),
    defaults_spec::enumeration<TransitionIntegrality>("model", "transition-integrality", "Commitment startup / shutdown integrality"),
    defaults_spec::enumeration<StartupTierIntegrality>("model", "startup-tier-integrality", "Commitment hot / warm / cold selector integrality"),
    defaults_spec::real("model", "scale-theta", defaults_range::positive, "", "Scale of the voltage-angle columns"),
    defaults_spec::real("model", "scale-loss-link", defaults_range::positive, "", "Scale of the loss link rows"),
    defaults_spec::boolean("model", "use-line-dlr", "Apply dynamic line ratings"),
    defaults_spec::boolean("model", "candidate-line-kvl-disjunctive", "Disjunctive KVL rows for candidate lines"),
    defaults_spec::enumeration<ExpansionCapacityBoundMode>("model", "expansion-capacity-bound-mode", "Finite bound of an expansion line with capacity unset and no finite expansion limit (by_voltage, fixed, off)"),
    defaults_spec::real("model", "default-expansion-capacity-bound", defaults_range::positive, "MW", "Fixed bound / no-kV fallback of expansion-capacity-bound-mode"),
    defaults_spec::enumeration<LineOverloadSlackBound>("model", "overload-slack-bound", "Bound of the line-overload slack"),
    defaults_spec::real("model", "max-overload-ratio", defaults_range::non_negative, "p.u.", "Maximum overload ratio of lines"),
    defaults_spec::boolean("model", "periodic-storage", "Storage ends each stage at its initial level"),
    defaults_spec::boolean("model", "auto-relax-unchargeable-close", "Close an unchargeable battery stage with efin <= eini"),
    defaults_spec::integer("model", "loss-secant-segments", defaults_range::non_negative, "", "Secant segments of the loss model"),
    defaults_spec::boolean("model", "loss-use-sos2", "SOS2 lambda form of the loss model"),
    defaults_spec::boolean("model", "loss-segment-bound", "Bound the loss segments"),
    defaults_spec::boolean("model", "auto-scale", "Automatic column / row scaling of the LP (scale_theta, loss links, ...)"),
    defaults_spec::boolean("model", "auto-scale-batteries", "Power-of-ten energy auto-scale of batteries (off under auto-scale = false)"),
    defaults_spec::boolean("model", "auto-scale-storage", "Energy auto-scale of the other StorageLP storages (thermal, hydrogen, ammonia, allowance pools)"),
    defaults_spec::string("model", "energy-scale-mode", "LP energy scale of storages: energy (MWh per LP unit near 1) or magnitude (historical size rule)"),
    defaults_spec::string("model", "elastic-cost-model", "SDDP elastic slack weighting, priced at VOLL (demand_fail_cost) x energy factor: penalty (uniform, default) or energy (per-state, alpha blend)"),
    defaults_spec::string("model", "reserve-coupling", "Reserve coupling check: warn, error or off"),
    defaults_spec::string("model", "uc-nonchronological-data", "Commitment ramp / start / min up-down data on a non-chronological stage: warn, error or ignore"),
    defaults_spec::string("model", "ac-opf-mode", "AC-OPF of the solved plan: off, validate, redispatch or cost"),
    defaults_spec::string("model", "ac-opf-solver", "AC-OPF route: slp (sequential LP) or ipopt (NLP plugin, falls back to slp)"),
    defaults_spec::string("model", "ac-opf-blocks", "AC-OPF blocks: selected (the AC check's representative blocks) or all"),
    defaults_spec::string("model", "ac-opf-warm-start", "AC-OPF start: automatic, none, power_flow, previous_iteration, scenario, neighbor_block"),
    defaults_spec::string("model", "ac-opf-nlp-linear-solver", "AC-OPF Ipopt linear solver: auto (spral if built in, else mumps), mumps, spral, ma27, ..."),
    defaults_spec::real("model", "ac-opf-tolerance", defaults_range::positive, "p.u.", "AC-OPF mismatch / KKT tolerance (100 MVA base)"),
    defaults_spec::integer("model", "ac-opf-max-iterations", defaults_range::positive, "", "AC-OPF max SLP iterations per block"),
    defaults_spec::integer("model", "ac-opf-nlp-max-iterations", defaults_range::positive, "", "AC-OPF max Ipopt iterations per block (Ipopt max_iter)"),
    defaults_spec::boolean("model", "ac-opf-load-shed", "AC-OPF: offer load shedding at demand_fail_cost"),
    defaults_spec::real("model", "ac-opf-redispatch-premium", defaults_range::non_negative, "$/MWh", "AC-OPF redispatch mode: cost of each MW moved"),
    defaults_spec::real("model", "ac-opf-vmin", defaults_range::positive, "p.u.", "AC-OPF bus voltage minimum where Bus.vmin_pu is unset"),
    defaults_spec::real("model", "ac-opf-vmax", defaults_range::positive, "p.u.", "AC-OPF bus voltage maximum where Bus.vmax_pu is unset"),
};
// clang-format on

}  // namespace gtopt
