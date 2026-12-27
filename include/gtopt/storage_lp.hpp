/**
 * @file      storage_lp.hpp
 * @brief     LP formulation for energy storage elements
 * @date      Wed Apr  2 01:47:11 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines StorageLP and StorageOptions, which build the LP
 * energy balance constraints and state-of-charge variables for storage.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/cell_partition.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/slack_mode.hpp>
#include <gtopt/state_chain.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/storage_integration.hpp>

namespace gtopt
{

namespace storage_detail
{

/// The per-(stage, block) schedule of an optional storage field: built
/// from the element's field when `get(element)` is well formed (the
/// accessor lambda SFINAEs on the member), empty otherwise.  Lets an
/// element whose stock has no user-facing bounds (GasPipe line pack,
/// EmissionZone cumulative emissions) use StorageLP without carrying
/// unused `emin` / `emax` / ... fields.
template<typename Sched, typename Element, typename Get>
[[nodiscard]] Sched field_sched(const InputContext& ic,
                                std::string_view cname,
                                const auto& id,
                                Element& element,
                                Get get)
{
  if constexpr (std::invocable<Get&, Element&>) {
    return Sched(ic, cname, id, std::move(get(element)));
  } else {
    return Sched {};
  }
}

/// The value of an optional scalar storage field (`eini`, `efin`,
/// `efin_cost`): the element's field when it has one, nullopt otherwise.
template<typename Element, typename Get>
[[nodiscard]] constexpr std::optional<Real> field_value(const Element& element,
                                                        Get get)
{
  if constexpr (std::invocable<Get&, const Element&>) {
    return get(element);
  } else {
    return std::nullopt;
  }
}

/// The value of an optional text storage field (`efin_mode`): the
/// element's field when it has one, nullopt otherwise.
template<typename Element, typename Get>
[[nodiscard]] std::optional<std::string> field_text(const Element& element,
                                                    Get get)
{
  if constexpr (std::invocable<Get&, const Element&>) {
    return get(element);
  } else {
    return std::nullopt;
  }
}

}  // namespace storage_detail

/// Largest `StorageOptions::cap_margin` as a share of the cap, so that a
/// small pond does not grow by the margin of a big reservoir.
inline constexpr double cap_margin_max_share = 1.0e-3;

/// @p cap plus @p margin, the margin limited to `cap_margin_max_share`.
[[nodiscard]] constexpr double storage_cap_with_margin(double cap,
                                                       double margin) noexcept
{
  return margin > 0.0 && cap > 0.0 && cap < LinearProblem::DblMax
      ? cap + std::min(margin, cap_margin_max_share * cap)
      : cap;
}

/// Options controlling storage LP behaviour for a single add_to_lp call.
struct StorageOptions
{
  /// Propagate SoC/energy across phase/stage boundaries via StateVariables.
  /// Forced to false when daily_cycle is true.
  bool use_state_variable {true};

  /// PLP daily-cycle mode: scale block durations in the energy balance by
  /// 24/stage_duration and close each stage with efin==eini. Implies
  /// use_state_variable=false.
  bool daily_cycle {false};

  /// Every stage of a `daily_cycle` storage starts at `eini` (limited to
  /// the band of the stage) and closes there: a pond with a known level
  /// and no carry-over.  Without it only the first stage reads `eini`, and
  /// the start level of a periodic stage or of a later phase is free.
  bool cycle_at_eini {false};

  /// Form of this stage's `storage_close` row (`Battery.cycle_close`,
  /// cycle_close.hpp): `equal` (`efin == eini`), `le` (`efin <= eini`)
  /// or `none` (no row).  Unset: `equal`, unless
  /// `relax_unchargeable_close` applies.  Only read when the stage closes
  /// (no state variable, outside a weighted cycle group).
  std::optional<CycleClose> cycle_close {};

  /// The previous stage closes with `cycle_close = none`: its end level
  /// carries into this stage.  Inside a phase this is the plain chain
  /// (the previous efin column is this stage's start); at a phase
  /// boundary the start column is linked to the previous phase's efin
  /// state variable, as with `use_state_variable`.
  bool prev_close_none {false};

  /// `model_options.auto_relax_unchargeable_close` is on and the stage
  /// has no explicit `cycle_close`: the close becomes `le` where the
  /// `equal` close cannot hold for lack of charging (see
  /// `no_charge_blocks`), provided the element's `eini > 0` and the stage
  /// start level is bounded by `eini` (the first-stage chain; a free
  /// start level would let `le` create energy).  Each relaxed (element,
  /// stage) is logged.
  bool relax_unchargeable_close {false};

  /// Per block of the stage (stage block order): 1 = no charging
  /// capability (`pmax_charge`, or a co-located source, is 0).  Read only
  /// with `relax_unchargeable_close`.  The close is relaxed when the
  /// trailing run of such blocks is the whole stage, or when the level
  /// needed at the start of the run to come back to `eini` exceeds the
  /// `emax` of the block before it (a full start: `eini` near `emax`).
  /// Empty: every block can charge.
  std::span<const std::uint8_t> no_charge_blocks {};

  /// How `ecost` enters the objective (reservoir_enums.hpp):
  /// `per_block` (default; Reservoir, Battery, the other storages) puts
  /// it on every block's energy column, `per_stage` (VolumeRight, PLP's
  /// `FVol · EconInvernCosto`) once on the stage-end stock (the `efin`
  /// column), sampled at the stage's last block.
  StorageEcostMode ecost_mode {StorageEcostMode::per_block};

  /// Daily energy-throughput cap N (PLEXOS ``Max Cycles Day``).
  /// 0 = off; >0 = emit per-day ``cycle_limit`` rows enforcing
  /// ``Σ_{b∈window} (fcr / fout_eff_b) · duration(b) · dc_stage_scale ·
  /// fout[b] ≤ N · capacity``.  Generic to all storage elements; only the
  /// parameter is element-supplied (Battery passes
  /// ``battery().max_cycles_day``; Reservoir/VolumeRight leave it at 0).
  double max_cycles_day {0.0};

  /// Cyclic window [h] inside a closing stage (`Reservoir.cycle_window`,
  /// `Battery.cycle_window`).  0 = off.  > 0: besides the stage close,
  /// the level at every window boundary inside the stage (cumulative
  /// block time a multiple of the window, e.g. 24 h = each day of a
  /// chronological week) equals the stage start level (same `equal` /
  /// `le` form as the stage close).  Only read when the stage closes
  /// (no state variable) and its blocks are chronological.
  double cycle_window_hours {0.0};

  /// State storage on a periodic stage (`periodic_storage`): cycles that
  /// hold its limits.  Under `last` and `none` the one-cycle levels (the
  /// first cycle) are free columns.
  PeriodicBounds cycle_bounds {PeriodicBounds::first_last};

  /// Account of a volume over the stage (`VolumeRight`), not a store that
  /// repeats a typical day: `periodic_storage` keeps its balance over the
  /// whole stage.  On one cycle a balance near zero limits the use of the
  /// first cycle, which all n repetitions copy: one more unit at the start
  /// would be worth n units, times n again at each earlier stage.
  bool stage_account {false};

  /// `model_options.storage_cap_margin` [energy unit]: the blocks inside
  /// the stage may exceed their cap by this much, never by more than
  /// `cap_margin_max_share` of it.  A full start level then binds no
  /// block cap, so its dual is unique.  0 = off.
  double cap_margin {0.0};

  /// Apply `cap_margin` to the last block too.  Only for a stock that
  /// cannot grow inside the stage (a water right without savings): the
  /// margin is then never used.
  bool cap_margin_at_end {false};

  /// Skip linking sini to the previous phase's efin at this cross-phase
  /// boundary.  When true, the sini column is left free (within emin/emax
  /// bounds) so that the caller can fix it to a provisioned value (e.g.,
  /// VolumeRight reset_month).  The efin StateVariable is still registered
  /// for outgoing propagation to the next phase.
  ///
  /// This prevents SDDP from propagating stale duals backward through a
  /// rights reset boundary, and from overwriting the provisioned eini with
  /// the previous phase's efin trial value in the forward pass.
  ///
  /// Should only be set when the stage is a phase boundary AND the storage
  /// element's initial state is independently determined (reset/reprovision).
  ///
  /// For SAME-PHASE reset stages use `break_stage_chain` instead —
  /// skip_state_link only affects the cross-phase sini creation.
  bool skip_state_link {false};

  /// Break the same-phase stage chain at this (reset) stage: instead of
  /// reusing the previous stage's efin column as this stage's initial
  /// energy, create a FRESH `eini` column that the caller provisions
  /// (bounds pin or a debit/credit row).  Without this, an in-phase
  /// reset would pin the PREVIOUS stage's ending volume — corrupting
  /// the prior balance (the previous efin column and this stage's
  /// initial state are the same LP column in the shared-LP layout).
  /// No effect on the first stage of a phase (cross-phase boundaries
  /// already allocate a fresh sini column).
  bool break_stage_chain {false};

  /// Full class name for VariableScaleMap metadata (e.g. "Reservoir",
  /// "Battery").  When non-empty, StorageBase sets class_name/variable_name
  /// on energy columns so LinearProblem::add_col can auto-resolve scales.
  std::string_view class_name {};

  /// Element UID for per-element VariableScaleMap lookup.
  Uid variable_uid {unknown_uid};

  /// Energy (volume) scale factor: the LP energy variable is divided by this
  /// value so that the LP works in scaled units (physical_energy /
  /// energy_scale).  Default 1.0 = no scaling.  Callers resolve it from the
  /// `VariableScaleMap` (class, "energy", uid); unless the user set an
  /// entry, the map holds the automatic power-of-ten scale of
  /// `PlanningLP::storage_energy_scale` (reservoirs / LNG terminals:
  /// `auto_scale_reservoirs` / `auto_scale_lng_terminals`; batteries and the
  /// other storages: `auto_scale_storage`).
  double energy_scale {1.0};

  /// Flow variable scale factor applied to finp/fout/drain LP variables.
  ///
  /// flatten() applies col_scale to both flow and energy column coefficients,
  /// so the physical coefficient in the energy-balance row is simply:
  ///
  ///   coeff = flow_conversion_rate × duration
  ///
  /// For drain: bounds are divided and LP cost is multiplied by flow_scale so
  /// that the physical objective value is preserved.
  ///
  /// Default 1.0 = no flow scaling (battery behaviour is unchanged).
  double flow_scale {1.0};

  /// Energy-equivalent factor [MWh per physical state unit] registered on
  /// the efin StateVariable (0 = not an energy state); the SDDP elastic
  /// slacks of the state are priced at VOLL × this factor.
  double energy_equivalent_factor {0.0};
  /// Whether the SDDP elastic clones may relax the stock's state with
  /// slacks (`StateVariable::elastic_relax`); false for the stocks
  /// without an energy meaning (EmissionZone, AllowancePool).
  bool elastic_relax {true};

  /// Expected |water value| [$/physical_unit] used to set
  /// `SparseRow::dual_hint` on the energy-balance row (0 = none).
  double water_value_hint {0.0};
  /// Explicit post-equilibration factor for the energy-balance row
  /// (`SparseRow::post_scale`); 1.0 = off.
  double dual_scale {1.0};

  /// Self-discharge [p.u./year] used for every stage where the element's
  /// own `annual_standing_loss` schedule has no value (ignored under
  /// `lossless`).  `0.0` (no self-discharge) for
  /// all storages except Battery, which passes
  /// `PlanningOptionsLP::battery_annual_standing_loss()` (default 0.24 =
  /// 2 %/month).
  double default_annual_standing_loss {0.0};
  /// Cost per physical energy unit lost to the standing loss (e.g. the
  /// LNG boil-off handling cost [$/m³]); 0 = the loss is free.  Charged
  /// on the stock the loss term reads, ``c · λ_h · Δ · e_{b−1}``, with
  /// the scenario probability and discount of the block.
  double standing_loss_cost {0.0};
  /// Point-stage storage integration rule resolved for the element
  /// (`PlanningOptionsLP::storage_integration(element, reservoir)`);
  /// unset: the global `storage_integration`.
  std::optional<StorageIntegration> integration {};

  /// Fixed per-block inflow RATE (same units as a `finp` column) folded
  /// into the row right-hand sides instead of an LP column — the
  /// substitute-out of a pinned `lowb = uppb = rate` inflow column
  /// (`LngTerminal.delivery`, `AllowancePool.free_allocation` under
  /// `model_options.lp_reduction`).  Every row a `finp` column of that
  /// value would enter (energy balance, envelope rows) gets the same
  /// constant moved to its bounds, so the feasible set, the optimum
  /// and the balance duals are unchanged.  A block must not appear in
  /// both `finp_cols` and here.  `nullptr` (default) = none.
  const BIndexHolder<double>* fixed_finp {nullptr};
  /// Exogenous outflow [energy units / h] per block (Battery.offtake);
  /// empty = none.  Enters the energy balance as a constant.
  std::function<double(BlockUid)> exogenous_outflow {};

  /// Emit the single-period convex-hull facets of exclusive charge /
  /// discharge on the block recursion (Elgersma et al. 2024, TO-MIP
  /// (4a)/(4b)):
  ///   a·e_{k−1} + η_in·Δ·finp  ≤ U   (charge alone must fit)
  ///   a·e_{k−1} − Δ·fout/η_out ≥ L   (discharge alone must fit)
  /// with a = 1 − loss·Δ the self-discharge factor of the balance row,
  /// U = max(emax_k, a·ub(e_{k−1})) and L = min(lowb_k, a·lb(e_{k−1})).
  /// Valid for every schedule with finp·fout = 0, so they only cut
  /// simultaneous charge + discharge.  Banded integration already emits
  /// the same rows; this switch adds them to the plain recursion.
  /// Battery passes `model_options.battery_energy_envelope` (default
  /// false); the other storages leave it off.
  bool energy_envelope {false};

  /// Single-flow storage (`Battery.flow_mode = single`,
  /// battery_flow_mode.hpp): `fout_cols` holds ONE signed flow column `p`
  /// (+ = outflow), `finp_cols` is empty, and the energy balance of each
  /// block becomes the two rows
  ///   e_k − a·e_{k−1} + Δ·p/η_out ≤ rhs   (`energy_balance`)
  ///   e_k − a·e_{k−1} + Δ·η_in·p  ≤ rhs   (`energy_balance_c`)
  /// (η_in from `finp_efficiency_at`).  Each block's coefficients are
  /// recorded for the post-solve spill check (`single_flow_balance`).
  /// Requires the plain block recursion (no banded integration).
  bool single_flow {false};

  /// `model_options.lossless`: the caller passes efficiencies of 1, so a
  /// single signed flow needs one balance equality (no twin row, no
  /// spill), and the standing (self-discharge / boil-off) loss is off:
  /// the element's `annual_standing_loss` and
  /// `default_annual_standing_loss` are ignored (no loss term, no
  /// `standing_loss_cost`).  Set by every non-water storage (Battery,
  /// the CarrierStorage family, LngTerminal); water storages (Reservoir,
  /// VolumeRight, WaterTravelBuffer) never set it, so evaporation /
  /// seepage losses stay under the lossless mode.
  bool lossless {false};

  /// emin ramp from eini (`Reservoir.emin_ramp`, emin_ramp.hpp): caps
  /// on the hard `emin` floor of `strict_storage_emin`, physical units.
  /// Entry k caps the floor of block k of the stage (stage block order):
  /// the ramp level at the END of that block, so block k's lower bound
  /// is `min(emin_k, emin_ramp_caps[k])`; the stage-end (`efin`) handoff
  /// floor uses the last entry.  `emin_ramp_start` caps the stage-start
  /// (`sini` / `eini` chain) floor: the ramp level at the start of the
  /// stage.  Empty / +inf = no cap (the default; the floor is `emin`).
  /// The caps are a precomputed schedule identical in every scene and
  /// phase (never the trial state), so they keep the LP non-anticipative.
  std::span<const double> emin_ramp_caps {};
  double emin_ramp_start {std::numeric_limits<double>::infinity()};

  /// Initial level used instead of the element's `eini` field (unset:
  /// the field).  For elements whose start level is derived rather
  /// than input (GasPipe: the line pack of the end nodes' `p_init`;
  /// EmissionZone: 0 tCO2 at a window start) or that have no `eini`
  /// field at all.  Same semantics as the field: pins the global
  /// initial / commissioning column.
  std::optional<Real> eini {};
  /// Terminal target used instead of the element's `efin` field (unset:
  /// the field): the `vol_end >= efin` row of the horizon's last stage.
  /// GasPipe passes `linepack_ini` under `gas_options.linepack_cyclic`.
  std::optional<Real> efin {};

  /// Signed stock: every level column (`eini` without a pin, `sini`,
  /// `energy`, the `efin` of a periodic stage, the cycle-shift rows) has
  /// no lower bound instead of 0 / `emin`.  For a running total that
  /// may go negative (EmissionZone cumulative emissions with
  /// net-negative sources).  Default false: unchanged bounds.
  bool free_level {false};
};

template<typename Object>
class StorageLP : public Object
{
public:
  using Object::id;
  using Object::is_active;
  using Object::object;
  using Object::uid;

  // LP variable/constraint name constants — shared between add_to_lp and
  // add_to_output so that column names are guaranteed unique and consistent.
  static constexpr std::string_view EiniName {"eini"};
  static constexpr std::string_view SiniName {"sini"};
  static constexpr std::string_view EnergyName {"energy"};
  /// Constraint name for the per-block energy-balance row.  Distinct
  /// from `EnergyName` (the variable) so the LP row and column do not
  /// share a base label — without this split, writers like
  /// `CPXwriteprob` emit `#<col_index>` disambiguators on every
  /// column when they detect the row/col name clash, making LP files
  /// much harder to diff.  Keeping `EnergyName` for the variable
  /// preserves the `<class>.energy.*` column convention that
  /// downstream tooling (ScaledView lookup, cut I/O, Pampl readers)
  /// already depends on.
  static constexpr std::string_view EnergyBalanceName {"energy_balance"};
  /// Charge-side twin of the energy-balance row under
  /// `StorageOptions::single_flow` (`e_k ≤ a·e_{k−1} − Δ·η_in·p`).
  static constexpr std::string_view EnergyBalanceChargeName {
      "energy_balance_c"};
  /// Point-stage envelope rows (banded integration): charge-only /
  /// discharge-only level bounds over each node interval.
  static constexpr std::string_view EnvelopeUpName {"envelope_up"};
  static constexpr std::string_view EnvelopeDnName {"envelope_dn"};
  static constexpr std::string_view SoftEminName {"soft_emin"};
  static constexpr std::string_view DrainName {"drain"};
  static constexpr std::string_view EfinName {"efin"};
  /// Slack variable name for the soft-`efin` slack column (created only
  /// when ``Reservoir.efin_cost`` is set).  Mirrors `SoftEminName` —
  /// the slack relaxes the hard ``vol_end >= efin`` row into
  /// ``vol_end + slack >= efin`` priced at `efin_cost`.
  static constexpr std::string_view EfinSlackName {"efin_slack"};
  static constexpr std::string_view CapacityName {"capacity"};
  /// Start level ≤ installed energy capacity (expandable storage).
  static constexpr std::string_view EiniCapacityName {"eini_capacity"};
  static constexpr std::string_view SeminGeName {"semin_ge"};
  /// LP row label for the daily energy-throughput limit
  /// (``StorageOptions::max_cycles_day`` / PLEXOS ``Max Cycles Day``).
  /// Duals surface as ``<class>/cycle_limit_…``.
  static constexpr std::string_view CycleLimitName {"cycle_limit"};
  /// Weighted cycle group (``Stage::cycle_group``) rows: the chain
  /// carrying the SoC from one grouped stage to the next
  /// (`eini_{d+1} = eini_d + w_d·Δ_d`), the group closure
  /// (`Σ_d w_d·Δ_d = 0`) and the per-block bound of the LAST repetition
  /// (`emin ≤ energy_b + (w_d − 1)·Δ_d ≤ emax`).
  static constexpr std::string_view CycleChainName {"cycle_chain"};
  static constexpr std::string_view CycleCloseName {"cycle_close"};
  /// Window close inside a closing stage
  /// (`StorageOptions::cycle_window_hours`).
  static constexpr std::string_view CycleWindowName {"cycle_window"};
  static constexpr std::string_view CycleShiftName {"cycle_shift"};
  static constexpr std::string_view CycleShiftCapName {"cycle_shift_cap"};
  /// Stage-end state of a state storage on a periodic stage standing for
  /// n repetitions of its typical period: `efin = s + n·(x_{N−1} − s)`
  /// (`model_options.periodic_storage`).
  static constexpr std::string_view CycleScaleName {"cycle_scale"};

  [[nodiscard]] constexpr auto&& storage(this auto&& self) noexcept
  {
    // Forward the object() call with same value category as self
    return self.object();
  }

  template<typename ObjectT>
  explicit StorageLP(ObjectT&& pstorage,
                     const InputContext& ic,
                     const LPClassName& cname)
      : Object(std::forward<ObjectT>(pstorage), ic, cname)
      , emin(storage_detail::field_sched<OptTBRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.emin)) { return s.emin; }))
      , emax(storage_detail::field_sched<OptTBRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.emax)) { return s.emax; }))
      , ecost(storage_detail::field_sched<OptTBRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.ecost)) { return s.ecost; }))
      , annual_standing_loss(storage_detail::field_sched<OptTRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.annual_standing_loss))
            { return s.annual_standing_loss; }))
      , soft_emin(storage_detail::field_sched<OptTBRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.soft_emin)) { return s.soft_emin; }))
      , soft_emin_cost(storage_detail::field_sched<OptTBRealSched>(
            ic,
            cname.full_name(),
            id(),
            storage(),
            [](auto& s) -> decltype((s.soft_emin_cost))
            { return s.soft_emin_cost; }))
  {
    // Hard / soft `efin` (#1104): the mode word decides, never a 0 cost.
    // Resolved once here so an invalid pair is an error at construction.
    const auto efin_slack =
        resolve_slack(std::format("{} '{}'", cname.full_name(), id().second),
                      {.mode = "efin_mode", .cost = "efin_cost"},
                      storage_efin_mode(),
                      storage_efin_cost());
    if (!efin_slack.has_value()) {
      throw std::runtime_error(efin_slack.error());
    }
    m_efin_slack_ = *efin_slack;
  }

  /// The element's `eini` / `efin` / `efin_cost` field (nullopt when the
  /// element has none).
  [[nodiscard]] constexpr std::optional<Real> storage_eini() const
  {
    return storage_detail::field_value(
        storage(), [](const auto& s) -> decltype((s.eini)) { return s.eini; });
  }
  [[nodiscard]] constexpr std::optional<Real> storage_efin() const
  {
    return storage_detail::field_value(
        storage(), [](const auto& s) -> decltype((s.efin)) { return s.efin; });
  }
  [[nodiscard]] constexpr std::optional<Real> storage_efin_cost() const
  {
    return storage_detail::field_value(
        storage(),
        [](const auto& s) -> decltype((s.efin_cost)) { return s.efin_cost; });
  }
  /// The element's `efin_mode` word (nullopt when unset or absent).
  [[nodiscard]] std::optional<std::string> storage_efin_mode() const
  {
    return storage_detail::field_text(
        storage(),
        [](const auto& s) -> decltype((s.efin_mode)) { return s.efin_mode; });
  }

  [[nodiscard]] constexpr auto efin_col_at(const ScenarioLP& scenario,
                                           const StageLP& stage) const
  {
    return efin_cols.at({scenario.uid(), stage.uid()});
  }

  /// Non-throwing lookup of the explicit ``vol_end >= efin`` row for
  /// (scenario, stage).  Returns the row index if present, or
  /// ``std::nullopt`` when ``Storage::efin`` is unset on this element.
  [[nodiscard]] constexpr std::optional<RowIndex> find_efin_row(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = efin_rows.find({scenario.uid(), stage.uid()});
    if (it == efin_rows.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Non-throwing lookup of the `storage_close` row (`efin == eini` /
  /// `efin <= eini`, `StorageOptions::cycle_close`) of (scenario, stage);
  /// `nullopt` with a state variable, inside a cycle group or under
  /// `cycle_close = none`.
  [[nodiscard]] constexpr std::optional<RowIndex> find_close_row(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = close_rows.find({scenario.uid(), stage.uid()});
    if (it == close_rows.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Non-throwing lookup of the `eini_capacity` row (`capacity ≥ eini`,
  /// expandable storage with a fresh start-level column) of
  /// (scenario, stage).
  [[nodiscard]] constexpr std::optional<RowIndex> find_eini_capacity_row(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = eini_capacity_rows.find({scenario.uid(), stage.uid()});
    if (it == eini_capacity_rows.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Return the initial-energy column for (scenario, stage).
  ///
  /// Three cases:
  ///   - Global initial condition (first stage of first phase): stored in
  ///     eini_cols with a fixed "eini" column.
  ///   - Same-phase reuse: eini_cols stores the previous stage's efin col.
  ///   - Cross-phase SDDP boundary: sini_cols stores the "sini" col; fall
  ///     back from eini_cols (which does NOT have this entry) to sini_cols.
  ///
  /// Invariant: every active (scenario, stage) pair is stored in exactly one
  /// of the two maps.  The fallback throws std::out_of_range only if the
  /// caller passes an invalid (scenario, stage) combination.
  [[nodiscard]] ColIndex eini_col_at(const ScenarioLP& scenario,
                                     const StageLP& stage) const
  {
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    if (const auto it = eini_cols.find(key); it != eini_cols.end()) {
      return it->second;
    }
    // Cross-phase SDDP boundary: key must be in sini_cols.
    // std::out_of_range is thrown if neither map has the key, which
    // indicates a programming error (stage was never added to the LP).
    return sini_cols.at(key);
  }

  /// Row that bounds block @p buid on the last cycle of a periodic stage
  /// (`cycle_shift`); nullopt when the stage has none.
  [[nodiscard]] std::optional<RowIndex> find_cycle_shift_row(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const
  {
    const auto it = cycle_shift_rows.find({scenario.uid(), stage.uid()});
    if (it == cycle_shift_rows.end()) {
      return std::nullopt;
    }
    const auto bit = it->second.find(buid);
    return bit == it->second.end() ? std::nullopt
                                   : std::optional<RowIndex> {bit->second};
  }

  /// True when no level inside the stage has limits, only its start and
  /// its end (`PeriodicBounds::none` on a periodic stage).
  [[nodiscard]] bool has_free_cycle_levels(const ScenarioLP& scenario,
                                           const StageLP& stage) const
  {
    return free_cycle_stages.contains({scenario.uid(), stage.uid()});
  }

  /// Non-throwing `efin_col_at`: nullopt when (scenario, stage) was not
  /// built (storage inactive in the stage).  See `active_ref.hpp`.
  [[nodiscard]] constexpr std::optional<ColIndex> find_efin_col(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = efin_cols.find({scenario.uid(), stage.uid()});
    if (it == efin_cols.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Non-throwing `eini_col_at` (same eini → sini fallback): nullopt when
  /// (scenario, stage) was not built (storage inactive in the stage).
  [[nodiscard]] std::optional<ColIndex> find_eini_col(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    if (const auto it = eini_cols.find(key); it != eini_cols.end()) {
      return it->second;
    }
    if (const auto it = sini_cols.find(key); it != sini_cols.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  /// Non-throwing `energy_rows_at`: nullptr when (scenario, stage) was not
  /// built (storage inactive in the stage).
  [[nodiscard]] constexpr const BIndexHolder<RowIndex>* find_energy_rows(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = energy_rows.find({scenario.uid(), stage.uid()});
    return it != energy_rows.end() ? &it->second : nullptr;
  }

  [[nodiscard]] constexpr const auto& energy_cols_at(const ScenarioLP& scenario,
                                                     const StageLP& stage) const
  {
    return energy_cols.at({scenario.uid(), stage.uid()});
  }

  /// Return the energy balance row indices for (scenario, stage).
  ///
  /// These are the storage balance constraint rows (one per block).
  /// External entities can add coefficients to these rows to couple
  /// their flow variables into this storage's energy balance.
  [[nodiscard]] constexpr const auto& energy_rows_at(const ScenarioLP& scenario,
                                                     const StageLP& stage) const
  {
    return energy_rows.at({scenario.uid(), stage.uid()});
  }

  /// Return the drain/spill column indices for (scenario, stage).
  ///
  /// Drain columns represent the spillway (for reservoirs) or energy
  /// curtailment (for batteries).  They are only present when the storage
  /// object has a non-zero drain cost; if absent for the requested pair,
  /// `std::out_of_range` is thrown (caught by the user-constraint resolver
  /// to produce a graceful `std::nullopt`).
  [[nodiscard]] constexpr const auto& drain_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return drain_cols.at({scenario.uid(), stage.uid()});
  }

  /// Time scale of the energy-balance rows of (scenario, stage): the
  /// factor an external term `fcr · rate · duration_b` (block weight)
  /// must carry to enter the balance in the units of the storage's own
  /// flows.  1 except on periodic stages under
  /// `model_options.periodic_storage`, where the balance runs on ONE
  /// typical period (real Δt = duration_b · period_hours / duration).
  [[nodiscard]] double balance_time_scale_at(const ScenarioLP& scenario,
                                             const StageLP& stage) const
  {
    const auto it = balance_time_scale.find({scenario.uid(), stage.uid()});
    return it != balance_time_scale.end() ? it->second : 1.0;
  }

  /// Per-(scenario, stage) factor applied to the energy-balance dual at
  /// Parquet-write time.  Folds two effects: a constant `-1` sign flip
  /// (industry-convention positive water value / marginal storage value)
  /// and the `24/duration` daily-cycle correction when `daily_cycle=true`.
  /// Exposed for regression tests that pin the sign convention.
  [[nodiscard]] constexpr double output_dual_scale_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return output_dual_scale.at({scenario.uid(), stage.uid()});
  }

  /// Non-throwing lookup: returns a pointer to the drain/spill column map
  /// for (scenario, stage), or nullptr when not present.
  [[nodiscard]] constexpr const BIndexHolder<ColIndex>* find_drain_cols(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = drain_cols.find({scenario.uid(), stage.uid()});
    return it != drain_cols.end() ? &it->second : nullptr;
  }

  /// Return the soft-emin slack column for (scenario, stage), if it exists.
  ///
  /// The soft-emin slack is only created when `soft_emin > 0` and
  /// `soft_emin_cost > 0` for the given stage.  Returns `std::nullopt` when
  /// the column was not created (i.e., soft_emin is inactive for this stage).
  [[nodiscard]] std::optional<ColIndex> soft_emin_col_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    if (const auto it = soft_emin_slack_cols.find(key);
        it != soft_emin_slack_cols.end())
    {
      return it->second;
    }
    return std::nullopt;
  }

  /// Return the soft-`efin` slack column for (scenario, stage), if it
  /// exists.
  ///
  /// The slack is created only when ``Reservoir.efin`` is set AND
  /// ``Reservoir.efin_cost`` is > 0 AND the stage is the last stage of the
  /// last phase.  Returns `std::nullopt` when the column was not
  /// created (i.e., the hard ``vol_end >= efin`` row is in effect, or no
  /// efin target exists for this storage element).
  [[nodiscard]] std::optional<ColIndex> efin_slack_col_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    if (const auto it = efin_slack_cols.find(key); it != efin_slack_cols.end())
    {
      return it->second;
    }
    return std::nullopt;
  }

  /// Energy/volume scale factor used in the LP: LP_var = physical / scale.
  /// The `StorageOptions::energy_scale` resolved for this element (from
  /// `variable_scales`, explicit or automatic).  Use to convert between LP
  /// and physical units.
  [[nodiscard]] constexpr double energy_scale() const noexcept
  {
    return m_energy_scale_;
  }

  /// Flow variable scale factor used in the LP.
  ///
  /// For drain (and extraction/finp/fout in the reservoir case):
  ///   LP_var = physical / flow_scale.
  /// Default 1.0 (no scaling; battery default).  Reservoirs use energy_scale.
  [[nodiscard]] constexpr double flow_scale() const noexcept
  {
    return m_flow_scale_;
  }

  /// Convert an LP-unit energy/volume value to physical units.
  [[nodiscard]] constexpr double to_physical(double lp_value) const noexcept
  {
    return lp_value * m_energy_scale_;
  }

  /// Retrieve the physical eini (initial energy/volume) for a given
  /// scenario and stage.
  ///
  /// For the first stage of the first phase the eini column is the fixed
  /// initial condition, so @p default_eini is returned directly.
  ///
  /// For cross-phase boundaries (phase > 0), eini corresponds to the
  /// previous phase's efin.  When the current LP hasn't been solved, the
  /// method looks up the previous
  /// phase's efin from sys.prev_phase_sys().  Fallback chain:
  ///   1. Current LP optimal solution (eini/sini column)
  ///   2. Current LP warm column solution (from hot-start state file)
  ///   3. Previous phase's efin (via sys.prev_phase_sys())
  ///   4. default_eini (system initial volume / vini)
  ///
  /// @param sys          Current SystemLP (provides linear_interface and
  ///   prev_phase_sys for cross-phase lookups).
  /// @param scenario     Current scenario LP object.
  /// @param stage        Current stage LP object.
  /// @param default_eini Initial energy/volume when no LP solution exists.
  /// @param sid  ObjectSingleId for this element, used to look up
  ///   the same storage element in the previous phase.
  template<typename SystemLPT, typename SIdT>
  [[nodiscard]] double physical_eini(const SystemLPT& sys,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     double default_eini,
                                     const SIdT& sid) const
  {
    if (stage.is_horizon_first()) {
      return default_eini;
    }
    // Priority chain:
    //   1. Previous phase's optimal efin — the only "live" source.
    //      Cross-phase reads the predecessor's freshly-propagated
    //      reservoir trajectory.  Under `off` this is the live
    //      backend's col_solution; under `compress` it's the cached
    //      col_solution captured at the predecessor's last
    //      `release_backend()`.  Both modes produce the same value
    //      because the cache is populated post-solve and never
    //      overwritten by subsequent reconstructs.
    //
    //   2. Global default `eini` from the JSON — last-resort
    //      fallback.  Iter-0 first phase falls through here.
    if (const auto* prev_sys = sys.prev_phase_sys()) {
      const auto& prev_li = prev_sys->linear_interface();
      if (prev_li.is_optimal()) {
        const auto& prev_rsv =
            prev_sys->template element<typename SIdT::object_type>(sid);
        const auto& prev_stages = prev_sys->phase().stages();
        if (!prev_stages.empty()) {
          return prev_rsv.physical_efin(
              prev_li, scenario, prev_stages.back(), default_eini);
        }
      }
    }
    return default_eini;
  }

  /// Retrieve the physical eini without cross-phase lookup.
  ///
  /// Used by callers that only have a LinearInterface (e.g. tests, non-SDDP
  /// code).  Fallback chain: optimal solution → default_eini.
  [[nodiscard]] double physical_eini(const LinearInterface& li,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     double default_eini) const
  {
    if (stage.is_horizon_first()) {
      return default_eini;
    }
    const auto col = eini_col_at(scenario, stage);
    if (li.is_optimal()) {
      // Physical + optimal-only bound-clamped view (see sister
      // overload above).
      return li.get_col_sol()[col];
    }
    return default_eini;
  }

  /// Retrieve the physical efin (final energy/volume) for a given
  /// scenario and stage.  Fallback chain:
  ///   1. LP optimal solution
  ///   2. default_efin
  [[nodiscard]] double physical_efin(const LinearInterface& li,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     double default_efin) const
  {
    const auto col = efin_col_at(scenario, stage);
    if (li.is_optimal()) {
      // Physical + optimal-only bound-clamped view: scrubs solver-
      // tolerance noise so a propagated efin never lands outside
      // the reservoir's physical envelope.
      return li.get_col_sol()[col];
    }
    return default_efin;
  }

  /// Overload accepting a SystemLP (extracts LinearInterface internally).
  template<typename SystemLPT>
  [[nodiscard]] double physical_efin(const SystemLPT& sys,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     double default_efin) const
  {
    return physical_efin(sys.linear_interface(), scenario, stage, default_efin);
  }

  /// Add the storage energy-balance columns and rows of one (scenario,
  /// stage) to @p lp.
  ///
  /// @param cname       Class name used for column/row labels.
  /// @param ampl_class  AMPL class name under which the storage
  ///        attributes are registered for user constraints (empty to
  ///        skip the registration).
  /// @param sc          System context (schedules, state variables).
  /// @param scenario    Scenario being built.
  /// @param stage       Stage being built.
  /// @param lp          Linear problem that receives the columns/rows.
  /// @param flow_conversion_rate  Flow-to-energy factor applied to the
  ///        inflow / outflow / drain terms of the energy balance.
  /// @param finp_cols   Per-block inflow (charge) columns.
  /// @param finp_efficiency_at  Callable ``(BlockUid) -> double`` returning
  ///        the per-block charge / inflow efficiency.  Pass a lambda
  ///        sampling an ``OptTBRealSched`` for per-block schedules
  ///        (e.g. Battery's input_efficiency since PR-E), or
  ///        ``[](BlockUid){ return 1.0; }`` for elements with no
  ///        efficiency loss (Reservoir / LngTerminal / VolumeRight).
  /// @param fout_cols   Per-block outflow (discharge) columns.
  /// @param fout_efficiency_at  Same shape, for discharge / outflow.
  /// @param stage_capacity  Installed capacity of the stage, used to
  ///        resolve the per-block energy bounds.
  /// @param capacity_col  Optional expansion capacity column; when set,
  ///        each block's energy is bounded by it.
  /// @param drain_cost  Optional cost of the drain (spill) column; no
  ///        drain column is added when unset.
  /// @param drain_capacity  Optional upper bound of the drain column
  ///        (unbounded when unset; a value <= 0 disables the drain).
  /// @param opts        Storage options (state variables, daily cycle,
  ///        scaling, ...).
  /// @return true on success.
  template<typename SystemContextT, typename FinpEffFn, typename FoutEffFn>
  bool add_to_lp(const LPClassName& cname,
                 std::string_view ampl_class,
                 SystemContextT& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp,
                 const double flow_conversion_rate,
                 const BIndexHolder<ColIndex>& finp_cols,
                 FinpEffFn&& finp_efficiency_at,
                 const BIndexHolder<ColIndex>& fout_cols,
                 FoutEffFn&& fout_efficiency_at,
                 const double stage_capacity,
                 const std::optional<ColIndex> capacity_col = {},
                 const std::optional<Real> drain_cost = {},
                 const std::optional<Real> drain_capacity = {},
                 const StorageOptions opts = {})
  {
    if (!is_active(stage)) {
      return true;
    }

    const bool effective_usv =
        opts.daily_cycle ? false : opts.use_state_variable;

    // Energy scale factor: LP variable = physical_energy / energy_scale.
    // Default 1.0 = no scaling.  Both Battery and Reservoir default to 1.0.
    const double energy_scale =
        opts.energy_scale > 0.0 ? opts.energy_scale : 1.0;
    m_energy_scale_ = energy_scale;

    // Flow variable scale factor for finp/fout/drain LP variables.
    // When flow_scale > 1.0 the caller has pre-divided those variables by
    // flow_scale; we multiply the energy-balance coefficients by flow_scale to
    // compensate.  Default 1.0 = no flow scaling (battery case).
    const double flow_scale = opts.flow_scale > 0.0 ? opts.flow_scale : 1.0;
    m_flow_scale_ = flow_scale;

    // Daily-cycle scaling is only meaningful when the stage is longer than
    // 24 h AND the average block duration exceeds 1 h.  Below those thresholds
    // the stage already represents sub-daily operation and no scaling is
    // needed.
    const auto& blocks = stage.blocks();
    //
    // A stage with `period_hours` (typical week / day with weighted block
    // durations) states its real period explicitly: the cycle is that
    // period and the balance runs on real time steps
    // Δt_b = duration_b · period_hours / stage_duration.
    const auto period_hours = stage.period_hours();
    const bool use_daily_cycle = opts.daily_cycle
        && (period_hours.has_value()
            || (stage.duration() > 24.0
                && (stage.duration() / static_cast<double>(blocks.size()))
                    > 1.0));
    // Periodic stage (typical day / week, `Stage.periodic`) standing for
    // n = duration / period_hours repetitions, under the opt-in
    // `model_options.periodic_storage` (off: the legacy rules below).
    //  * A STATE storage (not daily_cycle) is not periodic: its balance
    //    runs on ONE cycle with real time steps (levels x_k, bounds of
    //    one cycle) and the stage-end state is efin = s + n·(x_{N−1} − s)
    //    (see `CycleScaleName`).
    //  * A daily_cycle storage wraps within the period: its start level
    //    is free per stage (no chain to the previous stage, no `eini` /
    //    `efin`), except inside a weighted cycle group.
    const bool periodic_mode = !opts.stage_account
        && sc.options().periodic_storage() && stage.is_periodic();
    const double n_rep = stage.repetitions();
    const bool cycle_scaled = periodic_mode && !opts.daily_cycle
        && period_hours.has_value() && std::abs(n_rep - 1.0) > 1e-12;
    const bool free_cycle_start = periodic_mode && opts.daily_cycle;
    // The `cycle_shift` rows (`none`: the stage-end column) carry the
    // limits; without a second cycle the columns keep them.
    const bool free_first_cycle = cycle_scaled
        && opts.cycle_bounds != PeriodicBounds::first_last && n_rep > 1.0;
    const bool free_cycle_levels =
        free_first_cycle && opts.cycle_bounds == PeriodicBounds::none;
    const bool last_cycle_only = opts.cycle_bounds == PeriodicBounds::last;
    const double dc_stage_scale = use_daily_cycle
        ? (period_hours ? stage.time_scale() : 24.0 / stage.duration())
        : (cycle_scaled ? stage.time_scale() : 1.0);

    const auto is_last_stage =
        stage.uid() == sc.simulation().stages().back().uid();
    const auto [prev_stage, prev_phase] = sc.prev_stage(stage);

    // Physical objective cost per energy unit.  `ecost` is now
    // per-(stage, block); we resolve it inside the block loop below.
    // The legacy per-stage `stage_ecost` is no longer cached.
    const bool ecost_per_stage = opts.ecost_mode == StorageEcostMode::per_stage;

    // `StorageOptions::lossless` (non-water storages under
    // `model_options.lossless`): no standing loss.
    const auto hour_loss = opts.lossless
        ? 0.0
        : annual_standing_loss.at(stage.uid())
                .value_or(opts.default_annual_standing_loss)
            / hours_per_year;
    const auto stg_ctx = make_stage_context(scenario.uid(), stage.uid());

    // Physical bounds — stored directly in SparseCol; flatten() converts
    // to LP units by dividing by col.scale.  ``emin`` / ``emax`` are
    // ``OptTBRealSched`` (per-(stage, block)); for the eini / sini
    // boundary columns (created BEFORE the block loop) we read the
    // first block's bound, which represents the SoC at the start of
    // the stage.
    const auto [stage_emax, stage_emin] =
        sc.block_maxmin_at(stage, blocks.front(), emax, emin, stage_capacity);

    // PLP-style emin enforcement gate.  When false (default), the per-stage
    // `emin` floor is dropped from the `sini` (cross-phase initial energy)
    // and last-block `efin` columns so the LP can dip below `emin` at iter-0
    // of an SDDP cascade — exactly mirroring PLP, where `ve<u>` is Free and
    // only the future-volume column `vf<u>` carries the `vmin` lower bound.
    // When true, the strict bound is restored on both columns.
    const bool strict_volume = sc.options().strict_storage_emin();
    // emin ramp from eini (`StorageOptions::emin_ramp_caps`): the strict
    // floor is capped by the deliverable ramp level, block by block.
    const auto ramp_cap = [&](std::size_t k) noexcept
    {
      return k < opts.emin_ramp_caps.size()
          ? opts.emin_ramp_caps[k]
          : std::numeric_limits<double>::infinity();
    };
    // `StorageOptions::free_level`: a signed stock, no floor at all.
    const double level_floor = opts.free_level ? -LinearProblem::DblMax : 0.0;
    const double sini_lowb = opts.free_level
        ? level_floor
        : (strict_volume ? std::min(stage_emin, opts.emin_ramp_start) : 0.0);
    // Stage-end floor: the `emin` in force at the END of the stage, i.e.
    // the last block's schedule value (not the first block's, which only
    // bounds the stage start `sini`).
    const double last_block_emin = std::get<1>(
        sc.block_maxmin_at(stage, blocks.back(), emax, emin, stage_capacity));
    const double efin_block_lowb = opts.free_level ? level_floor
        : strict_volume ? std::min(last_block_emin, ramp_cap(blocks.size() - 1))
                        : 0.0;
    // Initial level: `StorageOptions::eini` over the element's field.
    const auto elem_eini = opts.eini ? opts.eini : storage_eini();

    // Level at which a `cycle_at_eini` storage starts, and closes, this
    // stage: `eini` within the band of the stage.
    const auto cycle_level = [&]() -> std::optional<Real>
    {
      const bool closes =
          opts.cycle_close.value_or(CycleClose::equal) == CycleClose::equal
          && !opts.prev_close_none;
      if (!opts.cycle_at_eini || !opts.daily_cycle || !elem_eini || !closes) {
        return std::nullopt;
      }
      // First and last block: the level is both the start and the end.
      const double low = std::max(sini_lowb, efin_block_lowb);
      const double high =
          std::min(stage_emax,
                   std::get<0>(sc.block_maxmin_at(
                       stage, blocks.back(), emax, emin, stage_capacity)));
      return std::clamp(*elem_eini, std::min(low, high), high);
    }();

    // Determine the initial-energy column (vicol / eini):
    //
    //  ┌─────────────────────┬──────────────────────────────────────────────┐
    //  │ Case                │ LP column                                    │
    //  ├─────────────────────┼──────────────────────────────────────────────┤
    //  │ First stage of      │ "eini" col – GLOBAL INITIAL CONDITION.       │
    //  │ first phase         │ Bounds fixed to storage().eini.              │
    //  │                     │ Only one per scenario, in phase-0 LP only.   │
    //  ├─────────────────────┼──────────────────────────────────────────────┤
    //  │ Commissioning stage │ "eini" col fixed at eini (emin if unset).    │
    //  │ (inactive in prev)  │ Any phase; no state link is queued.          │
    //  ├─────────────────────┼──────────────────────────────────────────────┤
    //  │ Same phase,         │ Reuse previous stage's efin col (shared LP). │
    //  │ later stage         │ Inter-stage connection – no new column.      │
    //  ├─────────────────────┼──────────────────────────────────────────────┤
    //  │ Cross-phase SDDP    │ "sini" col – INTER-PHASE STATE VARIABLE.     │
    //  │ boundary            │ Bounds free (lp_emin/lp_emax); SDDP forward  │
    //  │                     │ pass fixes to prev phase's efin trial value. │
    //  │                     │ Linked via DependentVariable when usv=true.  │
    //  └─────────────────────┴──────────────────────────────────────────────┘
    //
    // Global final condition ("efin") is an explicit named constraint row
    // added AFTER the block loop for the last stage of the last phase only.
    //
    // Weighted cycle group (`Stage::cycle_group`, daily_cycle storages
    // only).  Stage d of a group stands for `w_d` identical repetitions
    // of its day, played in stage order; Δ_d = efin_d − eini_d is the
    // SoC change of ONE repetition.  Instead of the per-stage closure
    // `efin_d == eini_d`:
    //   chain    eini_{d+1} = eini_d + w_d·Δ_d          (fresh eini col)
    //   closure  eini_last + w_last·Δ_last = eini_first  (Σ_d w_d·Δ_d = 0)
    //   bounds   emin ≤ energy_{d,b} + (w_d − 1)·Δ_d ≤ emax  (w_d > 1)
    // The SoC of repetition j is energy_{d,b} + j·Δ_d — linear in j — so
    // bounding the first (column bounds) and the last repetition bounds
    // them all.  A stage following a grouped stage in the same phase
    // always starts from the chained level (which, after the closure of
    // the previous group, is that group's start level).
    const auto cycle_group =
        opts.daily_cycle ? stage.cycle_group() : std::optional<Int> {};
    const bool in_cycle_group = cycle_group.has_value();
    const bool prev_chained = prev_stage != nullptr && prev_phase == nullptr
        && opts.daily_cycle && prev_stage->cycle_group().has_value()
        && efin_cols.contains({scenario.uid(), prev_stage->uid()});
    const bool group_first =
        !(prev_chained && prev_stage->cycle_group() == cycle_group);
    const auto* const next_stage = sc.simulation().next_stage_in_phase(stage);
    const bool group_last = in_cycle_group
        && (next_stage == nullptr || next_stage->cycle_group() != cycle_group
            || !is_active(*next_stage));

    ColIndex eicol;
    // True when `eicol` is a start-level column created for this stage
    // (not the previous stage's efin, nor an SDDP-linked incoming state):
    // it then gets its own `eini_capacity` row below.
    bool eicol_fresh = false;
    // Commissioning: a state-carrying storage that was inactive in the
    // previous stage (e.g. a battery that enters service in this stage).
    // There is no previous efin to inherit — in the same LP or across a
    // phase boundary — so the chain starts here with the initial-state
    // column FIXED at `eini` (`emin` when unset; validate_planning warns
    // about the default) and no SDDP state link is queued.  The active
    // schedule is input data, so the same predicate holds in every phase.
    // Leaving the column free would let the LP pick a "free" initial
    // charge and under-state the cost.  Storage without a state variable
    // closes every stage with efin == eini, so its free start is harmless
    // and keeps the historical behaviour.
    const bool commissioning =
        effective_usv && prev_stage != nullptr && !is_active(*prev_stage);
    // A same-phase previous stage with no efin column (element skipped
    // there) also starts the chain here.
    const bool prev_inactive_same_phase = prev_stage != nullptr
        && prev_phase == nullptr
        && !efin_cols.contains({scenario.uid(), prev_stage->uid()});
    const bool is_first_stage =
        (prev_stage == nullptr) || prev_inactive_same_phase || commissioning;
    const bool is_cross_phase = !is_first_stage && prev_phase != nullptr;
    if (is_first_stage) {
      // Global initial condition (first stage of the first phase) keeps the
      // historical [emin, emax] range when eini is unset; a commissioning
      // stage pins the column at eini (default emin).
      // eini bounds are in LP (scaled) units.  A daily_cycle storage on
      // a periodic stage (`periodic_storage`) has a free start level
      // (`eini` ignored).
      const auto eini_pin = cycle_level ? cycle_level
          : free_cycle_start            ? std::optional<Real> {}
                                        : elem_eini;
      const double eini_lowb =
          eini_pin.value_or(opts.free_level ? level_floor : stage_emin);
      const double eini_uppb = commissioning ? eini_pin.value_or(stage_emin)
                                             : eini_pin.value_or(stage_emax);
      eicol = lp.add_col({
          .lowb = eini_lowb,
          .uppb = eini_uppb,
          .cost_scale_type = ConstraintScaleType::Energy,
          .scale = energy_scale,
          .class_name = opts.class_name,
          .variable_name = EiniName,
          .variable_uid = opts.variable_uid,
          .context = stg_ctx,
      });
      eicol_fresh = true;
    } else if (prev_phase == nullptr) {
      if (prev_chained && !opts.break_stage_chain) {
        // Weighted cycle group: fresh start level chained to the
        // previous grouped stage.
        eicol = lp.add_col({
            .lowb = sini_lowb,
            .uppb = stage_emax,
            .cost_scale_type = ConstraintScaleType::Energy,
            .scale = energy_scale,
            .class_name = opts.class_name,
            .variable_name = EiniName,
            .variable_uid = opts.variable_uid,
            .context = stg_ctx,
        });
        const auto prev_ctx =
            make_stage_context(scenario.uid(), prev_stage->uid());
        const double w_prev = prev_stage->cycle_weight();
        auto chain_row =
            SparseRow {
                .cost_scale_type = ConstraintScaleType::Energy,
                .class_name = cname,
                .constraint_name = CycleChainName,
                .variable_uid = opts.variable_uid,
                .context = stg_ctx,
            }
                .equal(0);
        chain_row[eicol] += 1.0;
        chain_row[eini_col_at(scenario, *prev_stage)] += w_prev - 1.0;
        chain_row[efin_cols.at(prev_ctx)] += -w_prev;
        cycle_chain_rows[stg_ctx] = lp.add_row(std::move(chain_row));
        eicol_fresh = true;
      } else if ((free_cycle_start || cycle_level) && !opts.break_stage_chain) {
        // daily_cycle storage on a periodic stage (`periodic_storage`):
        // the period wraps, the start level is a fresh column (not the
        // previous stage's end level — the storage is not a state), free
        // unless `cycle_at_eini` gives it.
        eicol = lp.add_col({
            .lowb = cycle_level.value_or(sini_lowb),
            .uppb = cycle_level.value_or(stage_emax),
            .cost_scale_type = ConstraintScaleType::Energy,
            .scale = energy_scale,
            .class_name = opts.class_name,
            .variable_name = EiniName,
            .variable_uid = opts.variable_uid,
            .context = stg_ctx,
        });
        eicol_fresh = true;
      } else if (opts.break_stage_chain) {
        // Reset stage inside a shared LP: decouple from the previous
        // stage's efin — a fresh eini column becomes the chain start
        // and the caller provisions it (bounds pin / debit row).  The
        // previous stage's balance stays untouched.
        eicol = lp.add_col({
            .lowb = level_floor,
            .uppb = stage_emax,
            .cost_scale_type = ConstraintScaleType::Energy,
            .scale = energy_scale,
            .class_name = opts.class_name,
            .variable_name = EiniName,
            .variable_uid = opts.variable_uid,
            .context = stg_ctx,
        });
        eicol_fresh = true;
      } else {
        // Same phase – the previous stage's efin column serves as eini
        // here (both stages live in the same LP, so the column is
        // shared).
        eicol = efin_col_at(scenario, *prev_stage);
      }
    } else {
      // Cross-phase boundary (gtopt-phase = PLP-stage for SDDP).
      // Create a new "sini" (state-initial) column for this phase's LP.
      // Named "sini" to distinguish from the global "eini" which only exists
      // in the first phase; sini columns are the SDDP inter-phase coupling
      // variables propagated by the forward pass.
      // `cycle_close = none` on the previous stage carries its end
      // level into this phase like a state variable.
      const bool linked = effective_usv
          || (opts.prev_close_none
              && !(opts.daily_cycle && prev_stage->cycle_group())
              && is_active(*prev_stage));
      // Linked: a deferred dependent-variable link to the previous
      // phase's efin StateVariable (shared helper, state_chain.hpp).
      eicol = add_phase_state_ini_col(
          sc,
          lp,
          {
              .lowb = linked ? sini_lowb : cycle_level.value_or(sini_lowb),
              .uppb = linked ? stage_emax : cycle_level.value_or(stage_emax),
              .cost_scale_type = ConstraintScaleType::Energy,
              .scale = energy_scale,
              .class_name = opts.class_name,
              .variable_name = SiniName,
              .variable_uid = opts.variable_uid,
              .context = stg_ctx,
          },
          // NOLINTNEXTLINE(readability-suspicious-call-argument)
          StateVariable::key(scenario, *prev_stage, cname, uid(), EfinName),
          linked && !opts.skip_state_link);
      if (linked && opts.skip_state_link) {
        SPDLOG_TRACE(
            "StorageLP: skipping state link at phase boundary "
            "(class='{}' uid={}) — eini is independently provisioned "
            "(reset_month or similar).",
            cname,
            uid());
      }
      // If !use_state_variable: sini is free (within emin/emax bounds).
      // An efin==eini close constraint is added after the block loop below.
      // A linked sini is the previous phase's efin trial value, already
      // bounded there by that phase's installed capacity (a row here
      // could only turn a derated carry-forward infeasible).
      eicol_fresh = !linked || opts.skip_state_link;
    }

    // Start level of an expandable storage: ≤ the installed energy
    // capacity of the stage, like every energy level (#1153).
    // The column bounds only know `stage_emax`, derived from the capacity
    // column's upper bound (`capmax`), so a free start level (eini unset,
    // a state variable: no close row ties it to an end level) started
    // full with nothing built and discharged that energy for free.
    // A pinned `eini` above the built size now forces the build (or is
    // infeasible when the expansion cannot reach it).
    if (capacity_col && eicol_fresh) {
      auto eicap_row =
          SparseRow {
              .class_name = cname,
              .constraint_name = EiniCapacityName,
              .variable_uid = opts.variable_uid,
              .context = stg_ctx,
          }
              .greater_equal(0);
      eicap_row[*capacity_col] = 1;
      eicap_row[eicol] = -1.0;
      eini_capacity_rows[stg_ctx] = lp.add_row(std::move(eicap_row));
    }

    // Start level bounded by `eini`: the first stage of a chain
    // pinned at `eini`, or a same-phase stage reusing the end level of
    // such a stage.  Only there may the close be relaxed to `efin <= eini`
    // without letting a free start level create energy.
    const bool start_bounded = [&]
    {
      if (effective_usv) {
        return false;  // no close row: nothing to relax
      }
      if (is_first_stage) {
        return !free_cycle_start && elem_eini.has_value();
      }
      const bool plain_chain = prev_phase == nullptr && !prev_chained
          && !free_cycle_start && !opts.break_stage_chain;
      return plain_chain
          && bounded_start_stages.contains(
              make_stage_context(scenario.uid(), prev_stage->uid()));
    }();
    if (start_bounded) {
      bounded_start_stages[stg_ctx] = 1;
    }

    // Drain (spillway) emission gate: skip the per-block drain column when
    // the caller signals the drain is disabled by passing a *zero* capacity.
    // For Reservoir this corresponds to `Reservoir.spillway_capacity == 0`
    // (PLP `IBind`/`SerVer == 0` reservoirs whose spillway is structurally
    // bound to zero — emitting a `[0,0]` column adds dead variables and rows
    // to the energy balance).  When the capacity is unset the column keeps
    // the historical unbounded behaviour (DblMax), so existing callers that
    // pass `drain_capacity = std::nullopt` are unchanged.
    const bool drain_enabled =
        drain_cost.has_value() && drain_capacity.value_or(1.0) > 0.0;

    BIndexHolder<ColIndex> ecols;
    BIndexHolder<ColIndex> dcols;
    BIndexHolder<RowIndex> erows;
    BIndexHolder<RowIndex> crows;
    map_reserve(ecols, blocks.size());
    map_reserve(erows, blocks.size());
    map_reserve(crows, blocks.size());
    if (drain_enabled) {
      map_reserve(dcols, blocks.size());
    }

    // stg_ctx (StageContext = tuple<ScenarioUid, StageUid>) serves as both
    // the LP hierarchy context and the index holder key.

    // Point-sampled stages (`Stage.sampling = "point"`): the element's
    // resolved `storage_integration` (block | trapezoid | lg4 | lg6
    // [_pos]; see ModelOptions) — banded (local Lagrange) integration of
    // the storage's own flows on the node grid `Block.time`.
    // The level of block k is then the state AT node t_k (the last one at
    // the period end) and the period total stays the block-weight
    // quadrature.  See storage_integration.hpp.
    // Block-sampled stages always use the block recursion.
    const auto integration = stage.point_sampling()
        ? opts.integration.value_or(sc.options().storage_integration())
        : StorageIntegration {};
    IntegrationRows band_rows;
    std::vector<double> band_interval;
    if (integration.banded() && blocks.size() >= 2) {
      std::vector<double> times;
      std::vector<double> weights;
      times.reserve(blocks.size());
      weights.reserve(blocks.size());
      double clock = 0.0;
      for (const auto& block : blocks) {
        const double real_dt = stage.real_duration(block);
        times.push_back(block.time().value_or(clock + (0.5 * real_dt)));
        weights.push_back(block.duration() * dc_stage_scale);
        clock += real_dt;
      }
      const bool increasing =
          std::ranges::adjacent_find(times, std::greater_equal<>())
              == times.end()
          && times.front() >= 0.0 && times.back() <= clock + 1e-9;
      if (increasing) {
        band_rows = local_integration_rows(
            times, weights, 0.0, std::max(clock, times.back()), integration);
        // interval lengths (in the weights' units) for the loss term
        const double wsum = std::ranges::fold_left(weights, 0.0, std::plus<>());
        const double scale = clock > 0.0 ? wsum / clock : 1.0;
        band_interval.reserve(times.size());
        for (std::size_t k = 0; k < times.size(); ++k) {
          const double a = k == 0 ? 0.0 : times[k - 1];
          const double b = k + 1 == times.size() ? clock : times[k];
          band_interval.push_back((b - a) * scale);
        }
      } else {
        SPDLOG_WARN(
            "StorageLP: storage_integration needs increasing block times "
            "inside the stage period (class='{}' uid={} stage={}); using "
            "the block recursion",
            cname,
            uid(),
            stage.uid());
      }
    }
    const bool banded = !band_rows.empty();

    // Banded rows reference the drain of neighbouring blocks: create all
    // drain columns first.
    const auto make_drain_col = [&](const auto& block)
    {
      return lp.add_col({
          .lowb = 0,
          .uppb = drain_capacity.value_or(LinearProblem::DblMax),
          .cost = CostHelper::block_ecost(scenario, stage, block, *drain_cost),
          .scale = flow_scale,
          .class_name = opts.class_name,
          .variable_name = DrainName,
          .variable_uid = opts.variable_uid,
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
    };
    if (banded && drain_enabled) {
      for (const auto& block : blocks) {
        dcols[block.uid()] = make_drain_col(block);
      }
    }

    // Fixed inflow rate of block `b` (`StorageOptions::fixed_finp`).
    const auto fixed_finp_at = [&](BlockUid b) -> std::optional<double>
    {
      if (opts.fixed_finp == nullptr) {
        return std::nullopt;
      }
      const auto it = opts.fixed_finp->find(b);
      if (it == opts.fixed_finp->end()) {
        return std::nullopt;
      }
      return it->second;
    };
    // Move the LHS constant `v` of `row` to its (finite) bounds.
    const auto shift_row_rhs = [](SparseRow& row, double v)
    {
      if (row.lowb > -LinearProblem::DblMax) {
        row.lowb -= v;
      }
      if (row.uppb < LinearProblem::DblMax) {
        row.uppb -= v;
      }
    };

    // Flow terms of block `fb` with time weight `dt` (the block's own
    // duration·dc_stage_scale for the block recursion, D_kj when banded).
    const auto add_flow_terms = [&](SparseRow& row, const auto& fb, double dt)
    {
      const auto fbuid = fb.uid();
      const auto has_fout = fout_cols.contains(fbuid);
      const auto has_finp = finp_cols.contains(fbuid);
      if (has_fout) {
        const auto fout_col = fout_cols.at(fbuid);
        row[fout_col] +=
            (flow_conversion_rate / fout_efficiency_at(fbuid)) * dt;
        if (has_finp) {
          const auto finp_col = finp_cols.at(fbuid);
          // if the input and output are the same, we only need one entry
          if (fout_col != finp_col) {
            row[finp_col] -=
                (flow_conversion_rate * finp_efficiency_at(fbuid)) * dt;
          }
        }
      } else if (has_finp) {
        // No fout — finp is a pure inflow (adds to storage volume).
        row[finp_cols.at(fbuid)] -=
            (flow_conversion_rate * finp_efficiency_at(fbuid)) * dt;
      }
      if (drain_enabled && dcols.contains(fbuid)) {
        row[dcols.at(fbuid)] += flow_conversion_rate * dt;
      }
      // Fixed inflow: the `−fcr·η·dt·rate` LHS constant moves to the RHS.
      if (const auto r = fixed_finp_at(fbuid)) {
        shift_row_rhs(
            row, -(flow_conversion_rate * finp_efficiency_at(fbuid)) * dt * *r);
      }
    };

    // Charge-only / discharge-only terms of block `fb` (envelope rows).
    // A storage whose input and output share one signed column has no
    // separable charge: it gets no envelope.
    const auto add_charge_terms = [&](SparseRow& row, const auto& fb, double dt)
    {
      const auto fbuid = fb.uid();
      if (const auto r = fixed_finp_at(fbuid)) {
        shift_row_rhs(
            row, (flow_conversion_rate * finp_efficiency_at(fbuid)) * dt * *r);
      }
      if (!finp_cols.contains(fbuid)) {
        return;
      }
      const auto finp_col = finp_cols.at(fbuid);
      if (fout_cols.contains(fbuid) && fout_cols.at(fbuid) == finp_col) {
        return;
      }
      row[finp_col] += (flow_conversion_rate * finp_efficiency_at(fbuid)) * dt;
    };
    const auto add_discharge_terms =
        [&](SparseRow& row, const auto& fb, double dt)
    {
      const auto fbuid = fb.uid();
      if (fout_cols.contains(fbuid)) {
        const auto fout_col = fout_cols.at(fbuid);
        if (finp_cols.contains(fbuid) && finp_cols.at(fbuid) == fout_col) {
          return;
        }
        row[fout_col] +=
            (flow_conversion_rate / fout_efficiency_at(fbuid)) * dt;
      }
      if (drain_enabled && dcols.contains(fbuid)) {
        row[dcols.at(fbuid)] += flow_conversion_rate * dt;
      }
    };

    auto prev_vc = eicol;
    std::size_t block_pos = 0;
    for (const auto& block : blocks) {
      const auto k = block_pos++;
      const auto buid = block.uid();
      // The eini column feeds into the first block automatically via
      // prev_vc = eicol; the global efin condition is added after the
      // loop on the stage-end level.

      // Hoisted once per block: every per-block LP col / row in this
      // loop body shares the same (scenario, stage, block) context.
      // Pre-2026-05-14 the four `SparseRow{...}` / `lp.add_col(...)`
      // sites below re-built it from the three `.uid()` accessors.
      const auto block_ctx =
          make_block_context(scenario.uid(), stage.uid(), block.uid());

      auto erow =
          SparseRow {
              // STOCK constraint: its dual is the water value / energy
              // shadow price ($/stored-unit, e.g. $/CMD) — duration-
              // independent, read back WITHOUT the per-block 1/duration term.
              .post_scale = opts.dual_scale,
              .dual_hint = opts.water_value_hint > 0.0
                  ? sc.scenario_stage_ecost(
                        scenario, stage, opts.water_value_hint)
                      / stage.duration()
                  : 0.0,
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = cname,
              .constraint_name = EnergyBalanceName,
              .variable_uid = opts.variable_uid,
              .context = block_ctx,
          }
              .equal(0);

      // Energy LP variable is in scaled units (physical / energy_scale).
      // - Global initial condition (eini) is a separate column created before
      //   this loop, used as prev_vc for the first block (is_first_block).
      // - Global final condition (efin) is a named >= row added below for the
      //   last block (is_last_block) of the last stage.
      //
      // PLP-style emin enforcement (revised 2026-06-19): the per-(stage,
      // block) `emin` floor is bound as the per-block energy column's lower
      // bound — `.lowb = block_emin` — ONLY when the user opts in via
      // `model_options.strict_storage_emin=true`.  When false (the PLP-
      // faithful default for plp2gtopt), intra-stage blocks AND the
      // last-block efin handoff use `lowb = 0` so the energy-balance row has
      // the same headroom as PLP's `qe<u>_b` Free / `ve<u>` Free formulation.
      //
      // Why the `strict_storage_emin` flag IS the feasibility guard: at
      // iter-0 of an SDDP cascade, the forward pass may fix `sini =
      // stage_emin` if the predecessor's trial drove the reservoir to its
      // floor.  Combined with the energy-balance equation
      // `energy_b = sini − fcr·duration·extraction − ...`, a per-block
      // `lowb = stage_emin` leaves zero headroom and forces a primal
      // infeasibility.  PLP's per-stage LP avoids this by enforcing emin only
      // on the future-volume column (`vf<u> ≥ vmin`).  plp2gtopt therefore
      // emits `strict_storage_emin=false`, keeping the LP feasible across the
      // iter-0 cascade.  plexos2gtopt runs monolithic with no Benders cuts
      // clamping `sini`, so the strict default (`true`) is feasible and
      // makes the PLEXOS per-period Min Volume floor bind every block (was
      // previously dropped on intra-stage blocks → storage dipped below emin,
      // e.g. PEHUENCHE 1175 < emin 1234).  When `strict_storage_emin=true`,
      // the last-block efin column ALSO carries `efin_block_lowb` (the
      // last block's emin), preserving the inter-stage handoff so the next
      // stage's `sini` is ≥ the stage-end emin.
      //
      // Capacity (uppb = block_emax) is a real physical bound and is
      // read per-block — ``emin`` / ``emax`` are ``OptTBRealSched`` so
      // per-(stage, block) overrides bind correctly here (UC.jl-style
      // ``Last period maximum level`` etc.).
      const auto [block_emax, block_emin] =
          sc.block_maxmin_at(stage, block, emax, emin, stage_capacity);
      const bool emin_block = (buid == blocks.back().uid());
      // Per-block hard emin floor.  Under the lax default
      // (`strict_storage_emin=false`) this stays 0 for every block (PLP /
      // SDDP iter-0 feasibility).  Under strict mode the last block uses the
      // efin handoff floor (`efin_block_lowb`) and the intra-stage blocks use
      // their own per-(stage, block) `block_emin` schedule value.
      const double block_lowb = free_first_cycle ? -LinearProblem::DblMax
          : opts.free_level                      ? level_floor
          : strict_volume
          ? (emin_block ? efin_block_lowb : std::min(block_emin, ramp_cap(k)))
          : 0.0;
      // Per-(stage, block) ecost (since PR-D).  `scenario_stage_ecost`
      // applies the scenario probability + discount; we divide by
      // stage.duration() so the LP cost stays in $/(physical_unit)
      // matching the legacy stage-scalar formulation.
      //   per_block: every block's stock carries it (N charges/stage);
      //   per_stage: only the stage-end stock — this last block, or the
      //              `efin` column below under a cycle-scaled stage.
      const bool ecost_here = !ecost_per_stage || (emin_block && !cycle_scaled);
      const auto block_ecost_val = ecost_here
          ? sc.scenario_stage_ecost(
                scenario, stage, ecost.at(stage.uid(), buid).value_or(0.0))
              / stage.duration()
          : 0.0;
      const double block_cap = free_first_cycle ? LinearProblem::DblMax
          : (emin_block && !cycle_scaled && !opts.cap_margin_at_end)
          ? block_emax
          : storage_cap_with_margin(block_emax, opts.cap_margin);
      const auto ec = lp.add_col({
          .lowb = block_lowb,
          .uppb = block_cap,
          .cost = block_ecost_val,
          // STOCK state column: reduced cost is $/stored-unit, read back
          // WITHOUT the per-block 1/duration term (Energy time-basis).
          .cost_scale_type = ConstraintScaleType::Energy,
          .scale = energy_scale,
          .class_name = opts.class_name,
          .variable_name = EnergyName,
          .variable_uid = opts.variable_uid,
          .context = block_ctx,
      });

      ecols[buid] = ec;

      const double loss_dt =
          banded ? band_interval[k] : block.duration() * dc_stage_scale;
      erow[prev_vc] = -(1 - (hour_loss * loss_dt));
      erow[ec] = 1;
      // Standing-loss handling cost on the stock the loss reads.
      if (opts.standing_loss_cost > 0.0 && hour_loss > 0.0) {
        lp.col_at(prev_vc).cost += opts.standing_loss_cost * hour_loss * loss_dt
            * CostHelper::cost_factor(scenario.probability_factor(),
                                      stage.discount_factor());
      }

      // Physical flow coefficients: fcr × duration × dc_stage_scale.
      // flatten() applies col_scale to both flow and energy columns.
      //
      // fout_cols and finp_cols may each be empty.  VolumeRight with
      // source_flow_right passes empty finp (outflow injected later);
      // VolumeRight always passes empty fout (outflow via FlowRight).
      if (drain_enabled && !banded) {
        dcols[buid] = make_drain_col(block);
      }
      if (banded) {
        for (const auto& term : band_rows[k]) {
          add_flow_terms(erow, blocks[term.node], term.weight);
        }
      } else {
        add_flow_terms(erow, block, block.duration() * dc_stage_scale);
      }

      // Exogenous outflow [energy units / h] (Battery.offtake): a
      // constant on the balance, weighted like the flow terms.
      if (opts.exogenous_outflow) {
        double out = 0.0;
        if (banded) {
          for (const auto& term : band_rows[k]) {
            out +=
                term.weight * opts.exogenous_outflow(blocks[term.node].uid());
          }
        } else {
          out =
              opts.exogenous_outflow(buid) * block.duration() * dc_stage_scale;
        }
        if (out != 0.0) {
          erow.equal(-out);
        }
      }

      // ── Single-flow storage: the equality becomes two ≤ rows ──
      // The row built above carries the outflow coefficient Δ/η_out on
      // the signed flow p; its twin carries Δ·η_in instead.  Together:
      // e_k ≤ a·e_{k−1} − Δ·max(p/η_out, η_in·p) − offtake.
      if (opts.single_flow && !opts.lossless && !banded) {
        const double dt = block.duration() * dc_stage_scale;
        const double rhs = erow.uppb;
        erow.less_equal(rhs);
        if (const auto pit = fout_cols.find(buid); pit != fout_cols.end()) {
          const auto pcol = pit->second;
          const double coef_d =
              (flow_conversion_rate / fout_efficiency_at(buid)) * dt;
          const double coef_c =
              (flow_conversion_rate * finp_efficiency_at(buid)) * dt;
          auto crow = erow;
          crow.constraint_name = EnergyBalanceChargeName;
          crow[pcol] = coef_c;
          single_flow_rows[stg_ctx][buid] = lp.add_row(std::move(crow));
          single_flow_balance[stg_ctx][buid] = SingleFlowBalance {
              .prev = prev_vc,
              .cur = ec,
              .flow = pcol,
              .a = 1.0 - (hour_loss * loss_dt),
              .coef_d = coef_d,
              .coef_c = coef_c,
              .rhs = rhs,
              .emax = block_emax,
              .duration = block.duration(),
          };
        }
      }

      erows[buid] = lp.add_row(std::move(erow));

      // Capacity constraint: capacity_col >= ec (both physical).
      // flatten() applies col_scale to matrix coefficients automatically.
      // A free first cycle leaves it to the `cycle_shift_cap` rows.
      if (capacity_col && !free_first_cycle) {
        auto crow =
            SparseRow {
                .class_name = cname,
                .constraint_name = CapacityName,
                .variable_uid = opts.variable_uid,
                .context = block_ctx,
            }
                .greater_equal(0);
        crow[*capacity_col] = 1;
        crow[ec] = -1.0;

        crows[buid] = lp.add_row(std::move(crow));
      }

      // ── Single-period convex-hull facets (opt-in, plain recursion) ──
      // Elgersma et al. (2024), TO-MIP (4a)/(4b): with the balance row
      //   e_k = a·e_{k−1} + η_in·Δ·finp − Δ·fout/η_out
      // an exclusive schedule (finp·fout = 0) satisfies
      //   a·e_{k−1} + η_in·Δ·finp  ≤ U,  U = max(emax_k, a·ub(e_{k−1}))
      //   a·e_{k−1} − Δ·fout/η_out ≥ L,  L = min(lowb_k, a·lb(e_{k−1}))
      // (charge-only: the first row IS e_k ≤ emax_k; discharge-only:
      // a·e_{k−1} ≤ a·ub(e_{k−1}); symmetric for the second row).  A
      // simultaneous point whose charge (discharge) alone would overflow
      // (underflow) the store is cut.  With an expandable store the
      // in-stage rows (k > 0) use the capacity column instead of U:
      // a·e_{k−1} ≤ e_{k−1} ≤ capacity.
      if (!banded && opts.energy_envelope) {
        const double a = 1.0 - (hour_loss * loss_dt);
        static constexpr double unbounded = 1e20;
        const double prev_lb = lp.get_col_lowb(prev_vc);
        const double prev_ub = lp.get_col_uppb(prev_vc);
        const bool cap_form = capacity_col.has_value() && k > 0;
        const double up_rhs =
            cap_form ? 0.0 : std::max(block_emax, a * prev_ub);
        if (a > 0.0 && (cap_form || up_rhs < unbounded)) {
          auto up =
              SparseRow {
                  .class_name = cname,
                  .constraint_name = EnvelopeUpName,
                  .variable_uid = opts.variable_uid,
                  .context = block_ctx,
              }
                  .less_equal(up_rhs);
          add_charge_terms(up, block, block.duration() * dc_stage_scale);
          if (up.size() > 0) {
            up[prev_vc] += a;
            if (cap_form) {
              up[*capacity_col] = -1.0;
            }
            [[maybe_unused]] const auto r = lp.add_row(std::move(up));
          }
        }
        const double dn_rhs = std::min(block_lowb, a * prev_lb);
        if (a > 0.0 && dn_rhs > -unbounded) {
          auto dn =
              SparseRow {
                  .class_name = cname,
                  .constraint_name = EnvelopeDnName,
                  .variable_uid = opts.variable_uid,
                  .context = block_ctx,
              }
                  .greater_equal(dn_rhs);
          add_discharge_terms(dn, block, block.duration() * dc_stage_scale);
          if (dn.size() > 0) {
            for (auto&& [col, coef] : dn.cmap) {
              coef = -coef;
            }
            dn[prev_vc] += a;
            [[maybe_unused]] const auto r = lp.add_row(std::move(dn));
          }
        }
      }

      // ── Envelope rows (banded integration on point stages) ──
      // Levels are bounded only AT the nodes, so a charge at t_{k−1} and
      // a discharge at t_k would cancel inside the row of [t_{k−1}, t_k]
      // and let the storage shift up to ½·Δ·pmax beyond emax per switch.
      // The true level of the interpolated flows inside the interval is
      // bounded by its charge-only / discharge-only integrals, taken with
      // the SAME interval weights D_kj as the balance row (so a pure
      // charge or discharge makes the envelope coincide with the balance
      // and never binds tighter than it):
      //   e_{k−1} + Σ_j D_kj·η_in·fin_j       ≤ emax (≤ capacity)
      //   e_{k−1} − Σ_j D_kj·fout_j/η_out     ≥ emin
      if (banded && band_interval[k] > 0.0) {
        const auto add_interval = [&](SparseRow& row, const auto& terms)
        {
          // max(D_kj, 0): a negative weight must not loosen the bound
          for (const auto& term : band_rows[k]) {
            terms(row, blocks[term.node], std::max(term.weight, 0.0));
          }
        };
        auto up =
            SparseRow {
                .class_name = cname,
                .constraint_name = EnvelopeUpName,
                .variable_uid = opts.variable_uid,
                .context = block_ctx,
            }
                .less_equal(capacity_col ? 0.0 : block_emax);
        const double up_rhs = up.uppb;
        add_interval(up, add_charge_terms);
        // A folded fixed inflow (`fixed_finp`) leaves no column but still
        // moves the bound: keep the row exactly as the column form would.
        if (up.size() > 0 || up.uppb != up_rhs) {
          up[prev_vc] += 1.0;
          if (capacity_col) {
            up[*capacity_col] = -1.0;
          }
          [[maybe_unused]] const auto r = lp.add_row(std::move(up));
        }
        auto dn =
            SparseRow {
                .class_name = cname,
                .constraint_name = EnvelopeDnName,
                .variable_uid = opts.variable_uid,
                .context = block_ctx,
            }
                .greater_equal(block_lowb);
        add_interval(dn, add_discharge_terms);
        if (dn.size() > 0) {
          for (auto&& [col, coef] : dn.cmap) {
            coef = -coef;
          }
          dn[prev_vc] += 1.0;
          [[maybe_unused]] const auto r = lp.add_row(std::move(dn));
        }
      }

      prev_vc = ec;
    }

    // Bounds of the LAST of `reps` repetitions of the stage's cycle:
    // emin ≤ x_b + (reps − 1)·(x_{N−1} − s) ≤ emax for every block (the
    // level of repetition j is x_b + j·Δ, linear in j, so the first
    // repetition — the column bounds — and the last bound them all).
    const auto add_shift_rows =
        [&](double shift, ColIndex start_col, ColIndex end_col)
    {
      BIndexHolder<RowIndex> shift_rows;
      std::size_t shift_pos = 0;
      map_reserve(shift_rows, blocks.size());
      for (const auto& block : blocks) {
        const auto sk = shift_pos++;
        const auto buid = block.uid();
        const auto [block_emax, block_emin] =
            sc.block_maxmin_at(stage, block, emax, emin, stage_capacity);
        const bool last_blk = (buid == blocks.back().uid());
        // `cap_margin` as in the block columns: a storage that stays full
        // binds no inner row.  The stage end keeps the exact cap (efin).
        const double block_cap = last_cycle_only && !last_blk
            ? storage_cap_with_margin(block_emax, opts.cap_margin)
            : block_emax;
        const double lowb = opts.free_level ? level_floor
            : strict_volume
            ? (last_blk ? efin_block_lowb : std::min(block_emin, ramp_cap(sk)))
            : 0.0;
        auto shift_row =
            SparseRow {
                .cost_scale_type = ConstraintScaleType::Energy,
                .class_name = cname,
                .constraint_name = CycleShiftName,
                .variable_uid = opts.variable_uid,
                .context =
                    make_block_context(scenario.uid(), stage.uid(), buid),
            }
                .bound(lowb, block_cap);
        shift_row[ecols.at(buid)] += 1.0;
        shift_row[end_col] += shift;
        shift_row[start_col] += -shift;
        if (capacity_col) {
          // capacity_col ≥ x_b + shift·Δ  (expandable storage)
          auto cap_row = shift_row;
          cap_row.constraint_name = CycleShiftCapName;
          cap_row.bound(-LinearProblem::DblMax, 0.0);
          cap_row[*capacity_col] += -1.0;
          [[maybe_unused]] const auto cap_idx = lp.add_row(std::move(cap_row));
        }
        shift_rows[buid] = lp.add_row(std::move(shift_row));
      }
      return shift_rows;
    };

    // ── State storage on a periodic stage (`periodic_storage`) ──
    //   efin = s + n·(x_{N−1} − s)     (n = duration / period_hours)
    // with x the one-cycle levels above.  efin (not x_{N−1}) is the
    // stage-end level: next stage's start, SDDP state and `efin` output.
    if (cycle_scaled) {
      const auto last_x = prev_vc;
      const auto last_emax = std::get<0>(
          sc.block_maxmin_at(stage, blocks.back(), emax, emin, stage_capacity));
      const auto efc = lp.add_col({
          .lowb = (strict_volume || opts.free_level) ? efin_block_lowb : 0.0,
          .uppb = last_emax,
          // per_stage ecost rides the stage-end stock (efin), not x_{N−1}.
          .cost = ecost_per_stage
              ? sc.scenario_stage_ecost(
                    scenario,
                    stage,
                    ecost.at(stage.uid(), blocks.back().uid()).value_or(0.0))
                  / stage.duration()
              : 0.0,
          .cost_scale_type = ConstraintScaleType::Energy,
          .scale = energy_scale,
          .class_name = opts.class_name,
          .variable_name = EfinName,
          .variable_uid = opts.variable_uid,
          .context = stg_ctx,
      });
      auto scale_row =
          SparseRow {
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = cname,
              .constraint_name = CycleScaleName,
              .variable_uid = opts.variable_uid,
              .context = stg_ctx,
          }
              .equal(0);
      scale_row[efc] += 1.0;
      scale_row[eicol] += n_rep - 1.0;
      scale_row[last_x] += -n_rep;
      cycle_scale_rows[stg_ctx] = lp.add_row(std::move(scale_row));
      const double reps = std::ceil(n_rep - 1e-9);
      if (free_cycle_levels) {
        // No limits inside the stage: the stage end `efc` has its own.
        free_cycle_stages.emplace(stg_ctx, true);
      } else if (reps > 1.0) {
        // `PeriodicBounds::last`: the cycle that ENDS at efin, with n =
        // stage hours / period hours (never rounded).
        cycle_shift_rows[stg_ctx] = add_shift_rows(
            last_cycle_only ? n_rep - 1.0 : reps - 1.0, eicol, last_x);
      }
      prev_vc = efc;
    }

    // Global final condition: for the last block of the last stage only,
    // add a named ">=" constraint row enforcing vol_last >= storage().efin.
    // Counterpart of the global "eini" equality column (first block, first
    // stage):
    //
    //   eini col   (1st phase, 1st stage, 1st block): vol_start  = eini [=]
    //   efin row   (last phase, last stage, last block): vol_end >= efin [>=]
    //
    // Named "efin" so it appears as rsv_efin_uid_scen_stage (or
    // bat_soc_efin_uid_scen_stage) in the LP file.
    const auto efin_opt = opts.efin ? opts.efin : storage_efin();
    if (is_last_stage && efin_opt.has_value() && !free_cycle_start) {
      // Hard terminal floor `vmin_last`: the last block's `emin` (the
      // physical minimum level, e.g. the intake level of the turbines),
      // capped by the emin ramp as the strict column floor is.
      // `efin >= vmin` is an input invariant (validate_planning warns
      // when it does not hold): an `efin` below the floor is treated as
      // the floor, so the row never asks for less than `vmin` — in strict
      // mode it is then redundant with the column bound, in lax mode it
      // is the terminal `vmin` floor.  `free_level` storages have no
      // floor (-inf).
      const double floor_last = [&]
      {
        if (opts.free_level) {
          return -LinearProblem::DblMax;
        }
        const auto last_emin = std::get<1>(sc.block_maxmin_at(
            stage, blocks.back(), emax, emin, stage_capacity));
        return std::max(0.0, std::min(last_emin, ramp_cap(blocks.size() - 1)));
      }();
      const double lp_efin = std::max(*efin_opt, floor_last);
      auto efin_row =
          SparseRow {
              // Terminal-volume target `vol_end >= efin` — its dual is a
              // $/stored-unit shadow price (Energy time-basis).
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = cname,
              .constraint_name = EfinName,
              .variable_uid = opts.variable_uid,
              .context = stg_ctx,
          }
              .greater_equal(lp_efin);
      efin_row[prev_vc] = 1.0;
      // Soft-`efin` slack: when the element's `efin_mode` resolves to
      // soft (`efin_cost > 0`, or `efin_mode: soft` with any cost >= 0;
      // see slack_mode.hpp), make the hard ``vol_end >= efin`` row soft by
      // adding a slack column priced at `efin_cost`.  The row becomes
      // ``vol_end + slack >= efin`` so the LP can miss the
      // end-of-horizon target at a cost rather than going infeasible
      // when upstream Benders cuts have clamped `sini` below what one
      // stage of inflows can recover.  Mirrors PLP's per-stage
      // rebalse-cost slack on the volume target.  Hard (`efin_cost`
      // unset, or `efin_mode: hard`) keeps the plain `>=` row; a bare
      // `efin_cost: 0` is an input error.
      //
      // The slack is capped at `efin − vmin_last` (floored at 0), with
      // `vmin_last` the hard terminal floor above (`floor_last`).  A
      // soft target may relax the TARGET down to the floor, never the
      // floor itself: `vol_end ≥ efin − slack ≥ vmin_last`; an efin at
      // the floor gets a zero cap.  Without the
      // cap, under `strict_storage_emin = false` (no floor on the
      // column) the slack let the LP end below `emin` at `efin_cost`.
      // Same physical units as `efin` and the energy column; flatten()
      // divides both by `energy_scale`.  `free_level` storages have no
      // floor and keep the uncapped slack.
      if (m_efin_slack_.is_soft()) {
        // Penalty cost per LP unit of slack: physical cost.  Apply
        // scenario probability and discount via scenario_stage_ecost,
        // then remove the duration factor (state penalty, not flow).
        // flatten() applies col_scale (energy_scale) to the objective.
        const double slack_cost =
            sc.scenario_stage_ecost(scenario, stage, m_efin_slack_.cost)
            / stage.duration();
        const double efin_slack_uppb = opts.free_level
            ? LinearProblem::DblMax
            : std::max(0.0, lp_efin - floor_last);
        const auto efin_slack_col = lp.add_col({
            .lowb = 0,
            .uppb = efin_slack_uppb,
            .cost = slack_cost,
            // STOCK state penalty: $/stored-unit (Energy time-basis).
            .cost_scale_type = ConstraintScaleType::Energy,
            .scale = energy_scale,
            .class_name = opts.class_name,
            .variable_name = EfinSlackName,
            .variable_uid = opts.variable_uid,
            .context = stg_ctx,
        });
        efin_row[efin_slack_col] = 1.0;
        efin_slack_cols[stg_ctx] = efin_slack_col;
      }
      efin_rows[stg_ctx] = lp.add_row(std::move(efin_row));
    }

    // Soft minimum energy constraint (PLP "holgura" / slack):
    //   efin + slack >= soft_emin
    // The slack variable has a penalty cost in the objective, allowing the
    // volume/SoC to drop below soft_emin at a cost.  One constraint per
    // stage, applied to the efin column (prev_vc = last block's energy col).
    // `soft_emin` / `soft_emin_cost` are per-(stage, block) since PR-D;
    // since the constraint itself is stage-scoped (applies to the efin
    // column), we sample the last block — where the efin lives.  Block
    // 0 would also be valid; the last-block choice keeps round-trip
    // semantics with the legacy single-value-per-stage form.
    const auto soft_emin_buid = blocks.back().uid();
    const auto stage_soft_emin =
        soft_emin.at(stage.uid(), soft_emin_buid).value_or(0.0);
    const auto stage_soft_emin_cost =
        soft_emin_cost.at(stage.uid(), soft_emin_buid).value_or(0.0);
    if (stage_soft_emin > 0.0 && stage_soft_emin_cost > 0.0) {
      const double lp_soft_emin = stage_soft_emin;
      // Penalty cost per LP unit of slack: physical cost.
      // Apply scenario probability and discount via scenario_stage_ecost,
      // then remove the duration factor (state penalty, not flow).
      // flatten() applies col_scale (energy_scale) to the objective.
      const double slack_cost =
          sc.scenario_stage_ecost(scenario, stage, stage_soft_emin_cost)
          / stage.duration();

      const auto semin_col = lp.add_col({
          .lowb = 0,
          .uppb = LinearProblem::DblMax,
          .cost = slack_cost,
          // STOCK state penalty: $/stored-unit (Energy time-basis).
          .cost_scale_type = ConstraintScaleType::Energy,
          .scale = energy_scale,
          .class_name = opts.class_name,
          .variable_name = SoftEminName,
          .variable_uid = opts.variable_uid,
          .context = stg_ctx,
      });

      auto semin_row =
          SparseRow {
              // Soft minimum-volume floor — its dual is a $/stored-unit
              // shadow price (Energy time-basis).
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = cname,
              .constraint_name = SeminGeName,
              .variable_uid = opts.variable_uid,
              .context = stg_ctx,
          }
              .greater_equal(lp_soft_emin);
      semin_row[prev_vc] = 1.0;
      semin_row[semin_col] = 1.0;

      soft_emin_rows[stg_ctx] = lp.add_row(std::move(semin_row));
      soft_emin_slack_cols[stg_ctx] = semin_col;
    }

    // Register efin (the last block's energy column) as a StateVariable so
    // that PlanningLP::resolve_scene_phases() and the SDDP solver can
    // discover and propagate the reservoir/battery state across phase
    // boundaries (gtopt-phase = PLP-stage).
    if (effective_usv) {
      // Register the already-added last-block energy column as a state
      // variable (efin); sets is_state=true for SDDP cut I/O.  Column names
      // are available at LpNamesLevel::all, but state variable
      // I/O uses the StateVariable map (ColIndex-based) directly.
      sc.add_state_col(
          lp,
          // NOLINTNEXTLINE(readability-suspicious-call-argument)
          StateVariable::key(scenario, stage, cname, uid(), EfinName),
          prev_vc,
          energy_scale,
          stg_ctx,
          opts.energy_equivalent_factor,
          opts.elastic_relax);
    } else if (in_cycle_group) {
      // Weighted cycle group: remember the group's start level; close the
      // group at its last stage (Σ_d w_d·Δ_d = 0).
      const auto start_col = group_first
          ? eicol
          : cycle_group_start_cols.at(
                make_stage_context(scenario.uid(), prev_stage->uid()));
      cycle_group_start_cols[stg_ctx] = start_col;
      const double w_d = stage.cycle_weight();
      if (group_last) {
        auto close_row =
            SparseRow {
                .cost_scale_type = ConstraintScaleType::Energy,
                .class_name = cname,
                .constraint_name = CycleCloseName,
                .variable_uid = opts.variable_uid,
                .context = stg_ctx,
            }
                .equal(0);
        close_row[prev_vc] += w_d;
        close_row[eicol] += 1.0 - w_d;
        close_row[start_col] += -1.0;
        cycle_close_rows[stg_ctx] = lp.add_row(std::move(close_row));
      }
      if (w_d > 1.0) {
        // Bounds of the last repetition: emin ≤ e_b + (w_d−1)·Δ_d ≤ emax.
        cycle_shift_rows[stg_ctx] = add_shift_rows(w_d - 1.0, eicol, prev_vc);
      }
    } else {
      // No cross-stage/phase state coupling: close the stage so that each
      // independent segment (phase or single-stage horizon) ends at the
      // energy level it started with (`equal`, the default), at most at
      // it (`le`: the stored energy may only decay or be discharged), or
      // not at all (`none`) — `StorageOptions::cycle_close`.
      auto close = opts.cycle_close.value_or(CycleClose::equal);
      const double eini_v = elem_eini.value_or(0.0);
      if (!opts.cycle_close && opts.relax_unchargeable_close && start_bounded
          && eini_v > 0.0 && opts.no_charge_blocks.size() == blocks.size())
      {
        // Trailing run of blocks without charging capability.
        std::size_t run = 0;
        while (run < blocks.size()
               && opts.no_charge_blocks[blocks.size() - 1 - run] != 0)
        {
          ++run;
        }
        std::string_view reason;
        if (run == blocks.size()) {
          reason = "no charging capability in the stage";
        } else if (run > 0 && band_interval.empty()) {
          // Level needed at the start of the run to end at eini.
          double keep = 1.0;
          for (std::size_t k = blocks.size() - run; k < blocks.size(); ++k) {
            keep *= 1.0 - (hour_loss * blocks[k].duration() * dc_stage_scale);
          }
          const auto& before = blocks[blocks.size() - run - 1];
          const auto [before_emax, before_emin] =
              sc.block_maxmin_at(stage, before, emax, emin, stage_capacity);
          if (keep > 0.0 && eini_v > before_emax * keep * (1.0 + 1e-9) + 1e-9) {
            reason =
                "full start: no charging capability in the trailing "
                "blocks";
          }
        }
        if (!reason.empty()) {
          close = CycleClose::le;
          SPDLOG_INFO(
              "{} uid={} stage {} scenario {}: {} and eini {} > 0 -> "
              "storage_close relaxed to efin <= eini "
              "(auto_relax_unchargeable_close)",
              cname,
              uid(),
              stage.uid(),
              scenario.uid(),
              reason,
              eini_v);
        }
      }
      // Start of the cycle this close returns to: the stage's own start,
      // or — after `none` stages of the same phase, whose end level
      // carries on — the start of that run, so `none … none equal` is
      // ONE cycle over the run (e.g. a cyclic PCP week), not a close of
      // its last stage alone.
      ColIndex close_ref = eicol;
      if (opts.prev_close_none && prev_stage != nullptr
          && prev_phase == nullptr)
      {
        const auto prev_ctx =
            make_stage_context(scenario.uid(), prev_stage->uid());
        if (const auto it = close_start_cols.find(prev_ctx);
            it != close_start_cols.end())
        {
          close_ref = it->second;
        }
      }
      close_start_cols[stg_ctx] = close_ref;
      if (close == CycleClose::none && next_stage == nullptr) {
        // `none` on the last stage of a phase: the end level carries into
        // the next phase (its first stage links to this state variable,
        // `StorageOptions::prev_close_none`).
        sc.add_state_col(
            lp,
            // NOLINTNEXTLINE(readability-suspicious-call-argument)
            StateVariable::key(scenario, stage, cname, uid(), EfinName),
            prev_vc,
            energy_scale,
            stg_ctx,
            opts.energy_equivalent_factor,
            opts.elastic_relax);
      }
      if (close != CycleClose::none) {
        auto close_row = SparseRow {
            .class_name = cname,
            .constraint_name = storage_close_constraint_name,
            .variable_uid = opts.variable_uid,
            .context = stg_ctx,
        };
        if (close == CycleClose::le) {
          close_row.less_equal(0);
        } else {
          close_row.equal(0);
        }
        close_row[prev_vc] = 1;
        close_row[close_ref] = -1;
        close_rows[stg_ctx] = lp.add_row(std::move(close_row));

        // Window closes (`cycle_window_hours`): the level at each window
        // boundary strictly inside the stage returns to the start level,
        // e.g. one cycle per day inside a chronological week.
        // Not on a PLP-compressed daily-cycle stage (its blocks are not
        // chronological; the stage already stands for one day).
        if (const double win = opts.cycle_window_hours;
            win > 0.0 && !use_daily_cycle)
        {
          const auto& st_ecols = ecols;
          BIndexHolder<RowIndex> wrows;
          // Window boundaries are REAL hours: on a typical-period stage
          // (`period_hours`) a block's duration is its weight
          // (#1214).
          double t_end = 0.0;
          for (std::size_t k = 0; k + 1 < blocks.size(); ++k) {
            t_end += stage.real_duration(blocks[k]);
            const double rem = std::fmod(t_end, win);
            if (std::min(rem, win - rem) > 1e-6) {
              continue;
            }
            const auto buid = blocks[k].uid();
            const auto eit = st_ecols.find(buid);
            if (eit == st_ecols.end()) {
              continue;
            }
            auto wrow = SparseRow {
                .class_name = cname,
                .constraint_name = CycleWindowName,
                .variable_uid = opts.variable_uid,
                .context =
                    make_block_context(scenario.uid(), stage.uid(), buid),
            };
            if (close == CycleClose::le) {
              wrow.less_equal(0);
            } else {
              wrow.equal(0);
            }
            wrow[eit->second] = 1;
            wrow[eicol] = -1;
            wrows[buid] = lp.add_row(std::move(wrow));
          }
          if (!wrows.empty()) {
            cycle_window_rows[stg_ctx] = std::move(wrows);
          }
        }
      }
    }

    // Store the per-(scenario, stage) factor applied to the
    // energy-balance dual at write time.  Two effects are folded
    // together:
    //
    //   1. **Sign flip (always −1).**  The energy-balance row is an
    //      equality whose RHS is 0; raising the RHS by +1 is
    //      algebraically equivalent to injecting one extra unit of
    //      stored energy at block `b` (the `+1` slot belongs to
    //      `energy_b`).  In a minimization LP this lowers the
    //      objective, so the raw LP dual π is ≤ 0 whenever stored
    //      energy is valuable.  Industry tools (PLEXOS Shadow
    //      Price, PyPSA `mu_energy_balance`, PLP / PSR-SDDP
    //      "water value", Calliope, GenX, Backbone) publish a
    //      **positive** number for the same quantity.  We flip the
    //      sign at the write boundary so the Parquet column is
    //      directly comparable with those reports.  The flip is
    //      confined to the energy-balance row dual; capacity,
    //      efin, and soft-emin row duals keep their natural LP
    //      signs (those rows are inequalities with orthogonal sign
    //      conventions).
    //
    //   2. **Daily-cycle time-rescale.**  When `daily_cycle=true`,
    //      the LP is built in compressed (per-block) time but the
    //      physical reporting basis is 24 h; multiplying by
    //      `dc_stage_scale = 24 / stage.duration()` converts the
    //      LP-units dual back to physical $/MWh (Battery) or $/m³
    //      (Reservoir).  When daily_cycle is off, `dc_stage_scale`
    //      is 1.0 and only the sign flip applies.
    //
    // flatten() applies col_scale to coefficients, so energy_scale
    // is already accounted for in the LP matrix — no manual
    // correction needed here.
    //
    // The map is populated unconditionally (one entry per (scen,
    // stage) call to `add_to_lp`) so downstream `add_field_st_scaled`
    // always finds the negative factor and never falls back to the
    // absent-key default of 1.0.
    output_dual_scale[stg_ctx] = -dc_stage_scale;
    if (periodic_mode && dc_stage_scale != 1.0) {
      balance_time_scale[stg_ctx] = dc_stage_scale;
    }

    // Daily energy-throughput limit (PLEXOS `Max Cycles Day`).  HARD
    // constraint, NOT an objective cost:
    //
    //     Σ_{b∈W} (flow_conversion_rate / fout_eff_b) · duration(b)
    //             · dc_stage_scale · fout[b]   ≤   N · capacity
    //
    // The per-block coefficient is IDENTICAL to the SoC-drain term in the
    // energy balance above, so it measures cell-side throughput: the
    // `/fout_eff_b` makes discharge losses count toward a cycle (one full
    // discharge of the usable capacity == one cycle).  Generic to every
    // storage element; only the cap `N` is element-supplied via
    // `opts.max_cycles_day`.  Emitted only when `max_cycles_day > 0` AND the
    // stage capacity is finite.
    if (opts.max_cycles_day > 0.0 && stage_capacity < LinearProblem::DblMax) {
      // With `period_hours` the windows are real days while a coupled
      // (non-daily-cycle) storage's coefficients carry weighted durations
      // (1/κ repetitions): scale the cap by dc_stage_scale / κ (= 1 for a
      // daily_cycle storage).
      const double rhs = opts.max_cycles_day * stage_capacity
          * (period_hours ? dc_stage_scale / stage.time_scale() : 1.0);

      // `cycle_rows` is an STBIndexHolder = (scenario, stage) → per-block
      // map.  We collect each window's row keyed by the window's first block
      // (one entry per window) and store the per-stage map once below.
      BIndexHolder<RowIndex> cyc_rows;

      // Emit one `cycle_limit` row per window, keyed by the window's first
      // block.  Daily-cycle: one window spanning ALL blocks of the stage
      // (the stage already represents one rescaled day).  Chronological:
      // rolling 24 h windows walked in chronological block order — each
      // consecutive 24 h span is one clean per-day group (blocks never
      // straddle a day boundary), and a stage ≤ 24 h yields a single window.
      const auto emit_window =
          [&](BlockUid first_buid, auto block_first, auto block_last)
      {
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = CycleLimitName,
                .variable_uid = opts.variable_uid,
                .context =
                    make_block_context(scenario.uid(), stage.uid(), first_buid),
            }
                .less_equal(rhs);
        for (auto it = block_first; it != block_last; ++it) {
          const auto buid = it->uid();
          if (!fout_cols.contains(buid)) {
            continue;
          }
          const auto fout_col = fout_cols.at(buid);
          const auto fout_eff_b = fout_efficiency_at(buid);
          row[fout_col] = (flow_conversion_rate / fout_eff_b) * it->duration()
              * dc_stage_scale;
        }
        cyc_rows[first_buid] = lp.add_row(std::move(row));
      };

      if (use_daily_cycle && !period_hours) {
        // One row summing all blocks of the stage.
        emit_window(blocks.front().uid(), blocks.begin(), blocks.end());
      } else {
        // Days are unions of whole cells (block stages: the blocks;
        // point stages: the quadrature cells around the nodes): cell k
        // joins day ⌊mid_k / 24⌋ (cell_partition.hpp), so a day's energy
        // is the quadrature of its cells.
        std::vector<double> cells;
        cells.reserve(blocks.size());
        for (const auto& block : blocks) {
          cells.push_back(stage.real_duration(block));
        }
        const auto day_of =
            duration_groups(cells, 24.0, stage.point_sampling());
        auto win_begin = blocks.begin();
        std::size_t k = 0;
        for (auto it = blocks.begin(); it != blocks.end(); ++it, ++k) {
          if (k > 0 && day_of[k] != day_of[k - 1]) {
            emit_window(win_begin->uid(), win_begin, it);
            win_begin = it;
          }
        }
        emit_window(win_begin->uid(), win_begin, blocks.end());
      }

      cycle_rows[stg_ctx] = std::move(cyc_rows);
    }

    // storing the indices for this scenario and stage
    if (is_cross_phase) {
      // Cross-phase SDDP state variable (sini): stored only in sini_cols.
      // eini_col_at() falls back to sini_cols when the key is absent from
      // eini_cols, so no duplicate entry is needed in eini_cols.
      sini_cols[stg_ctx] = eicol;
    } else {
      // Global initial condition (first stage) or same-phase reuse:
      // stored in eini_cols for direct access via eini_col_at().
      eini_cols[stg_ctx] = eicol;
    }
    efin_cols[stg_ctx] = prev_vc;
    energy_rows[stg_ctx] = std::move(erows);
    energy_cols[stg_ctx] = std::move(ecols);
    if (drain_enabled) {
      drain_cols[stg_ctx] = std::move(dcols);
    }

    if (!crows.empty()) {
      capacity_rows[stg_ctx] = std::move(crows);
    }

    // ── Central PAMPL variable registration ──────────────────────────
    // Register the generic storage variables (energy/drain/eini/efin/
    // soft_emin) under the caller's canonical AMPL class name.  Callers
    // that pass an empty ampl_class opt out and must register manually.
    if (!ampl_class.empty()) {
      sc.add_ampl_variable(
          ampl_class, uid(), EnergyName, scenario, stage, energy_cols[stg_ctx]);
      if (drain_enabled) {
        sc.add_ampl_variable(
            ampl_class, uid(), DrainName, scenario, stage, drain_cols[stg_ctx]);
      }
      sc.add_ampl_variable(ampl_class, uid(), EiniName, scenario, stage, eicol);
      sc.add_ampl_variable(
          ampl_class, uid(), EfinName, scenario, stage, prev_vc);
      if (const auto sit = soft_emin_slack_cols.find(stg_ctx);
          sit != soft_emin_slack_cols.end())
      {
        sc.add_ampl_variable(
            ampl_class, uid(), SoftEminName, scenario, stage, sit->second);
      }
    }

    return true;
  }

  /// @param energy_dual_name  Name of the energy-balance dual stream
  ///        (Reservoir: `water_value`).
  /// @param energy_sol_name   Name of the per-block level `_sol` /
  ///        `_cost` streams (GasPipe: `linepack`, EmissionZone:
  ///        `cumulative`).  The LP column keeps the `energy` name.
  template<typename OutputContext>
  bool add_to_output(OutputContext& out,
                     std::string_view cname,
                     std::string_view energy_dual_name = EnergyName,
                     std::string_view energy_sol_name = EnergyName) const
  {
    const auto pid = id();

    // Primal and reduced-cost outputs: the LinearInterface now returns
    // physical values from get_col_sol() (LP × col_scale) and
    // get_col_cost() (LP / col_scale), so no manual rescaling needed.
    // All energy/SoC columns are STOCK state ($/stored-unit): their
    // `cost_scale_type` is set to Energy at add_to_lp, so OutputContext
    // reads their reduced costs back with the duration-free factor,
    // consistent with the energy-balance dual below.
    out.add_col_sol(cname, EiniName, pid, eini_cols);
    out.add_col_cost(cname, EiniName, pid, eini_cols);
    out.add_col_sol(cname, SiniName, pid, sini_cols);
    out.add_col_cost(cname, SiniName, pid, sini_cols);
    out.add_col_sol(cname, EfinName, pid, efin_cols);
    out.add_col_cost(cname, EfinName, pid, efin_cols);
    out.add_col_sol(cname, energy_sol_name, pid, energy_cols);
    out.add_col_cost(cname, energy_sol_name, pid, energy_cols);

    // Energy-balance dual.  `output_dual_scale = -dc_stage_scale`
    // (sign-flipped at `add_to_lp` time so the Parquet column matches
    // PLEXOS / PyPSA / PLP / PSR-SDDP sign conventions).  Row
    // equilibration is already removed by get_row_dual(); flatten()
    // handles energy_scale via col_scale on coefficients.  The
    // `energy_dual_name` argument lets subclasses publish the column
    // under a domain-specific name (e.g. ReservoirLP overrides it
    // with `"water_value"`) while keeping the LP variable / row
    // names — and thus `<class>.energy.sol` / `<class>.energy.cost` —
    // untouched.
    // The energy balance is a STOCK constraint (stored-unit, e.g. CMD), so its
    // dual (water value / energy shadow price) must be back-scaled WITHOUT the
    // block-duration term — otherwise multi-hour blocks report slope/duration
    // instead of the true per-stored-unit value.  The `energy_rows` carry
    // `cost_scale_type = Energy` (set at add_to_lp), so OutputContext selects
    // the 1/(prob*discount) factor.  (Per-block power duals like LMP keep the
    // duration term via the Power default.)
    out.add_row_dual(
        cname, energy_dual_name, pid, energy_rows, output_dual_scale);
    // Single-flow storage: dual of the charge-side twin row (the SoC
    // value is the sum of both duals).  Empty map otherwise.
    out.add_row_dual(cname,
                     EnergyBalanceChargeName,
                     pid,
                     single_flow_rows,
                     output_dual_scale);

    out.add_row_dual(cname, CapacityName, pid, capacity_rows);
    out.add_row_dual(cname, EfinName, pid, efin_rows);
    // Soft-`efin` slack (present only with `efin_cost > 0`): the shortfall
    // below the end-of-stage target and its reduced cost (Energy basis).
    out.add_col_sol(cname, EfinSlackName, pid, efin_slack_cols);
    out.add_col_cost(cname, EfinSlackName, pid, efin_slack_cols);

    out.add_col_sol(cname, SoftEminName, pid, soft_emin_slack_cols);
    out.add_col_cost(cname, SoftEminName, pid, soft_emin_slack_cols);
    out.add_row_dual(cname, SoftEminName, pid, soft_emin_rows);

    out.add_col_sol(cname, DrainName, pid, drain_cols);
    out.add_col_cost(cname, DrainName, pid, drain_cols);

    // Daily energy-throughput limit duals (<class>/cycle_limit_…).  Empty
    // map when max_cycles_day is off, so no columns are emitted.
    out.add_row_dual(cname, CycleLimitName, pid, cycle_rows);

    return true;
  }

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_emin(StageUid s, BlockUid b) const
  {
    return emin.at(s, b);
  }
  [[nodiscard]] auto param_emax(StageUid s, BlockUid b) const
  {
    return emax.at(s, b);
  }
  [[nodiscard]] auto param_ecost(StageUid s, BlockUid b) const
  {
    return ecost.at(s, b);
  }
  /// @}

  /// Per-block coefficients of the two SoC rows of a single-flow storage
  /// (`StorageOptions::single_flow`); empty otherwise.
  [[nodiscard]] constexpr const auto& single_flow_balances() const noexcept
  {
    return single_flow_balance;
  }

  /// Charge-side twin rows of a single-flow storage; empty otherwise.
  [[nodiscard]] constexpr const auto& single_flow_charge_rows() const noexcept
  {
    return single_flow_rows;
  }

private:
  OptTBRealSched emin;  ///< Per-(stage, block) min SoC.  Sources from
                        ///< the Element's ``emin`` field (Battery /
                        ///< Reservoir / VolumeRight / LngTerminal —
                        ///< all are ``OptTBRealFieldSched`` since
                        ///< 2026-05-18).
  OptTBRealSched emax;  ///< Per-(stage, block) max SoC.  Same source
                        ///< contract as ``emin``.
  OptTBRealSched ecost;  ///< Per-(stage, block) holding cost.

  OptTRealSched annual_standing_loss;

  OptTBRealSched soft_emin;  ///< Per-(stage, block) soft-emin floor.
  OptTBRealSched soft_emin_cost;  ///< Per-(stage, block) soft-emin
                                  ///< penalty cost.
  /// Hard, or soft `efin` at a cost (`efin_mode` / `efin_cost`, #1104).
  ResolvedSlack m_efin_slack_ {};

  STBIndexHolder<ColIndex> energy_cols;
  STBIndexHolder<ColIndex> drain_cols;
  STBIndexHolder<RowIndex> energy_rows;
  STBIndexHolder<RowIndex> capacity_rows;
  /// `StorageOptions::single_flow`: charge-side twin rows and the
  /// per-block coefficients of both rows (spill check).
  STBIndexHolder<RowIndex> single_flow_rows;
  STBIndexHolder<SingleFlowBalance> single_flow_balance;

  STIndexHolder<ColIndex> eini_cols;  ///< Global initial (first stage) and
                                      ///< same-phase reuse entries; used by
                                      ///< eini_col_at().
  STIndexHolder<ColIndex>
      sini_cols;  ///< Cross-phase SDDP state-initial cols
                  ///< ("sini"); subset of eini_cols entries.
  STIndexHolder<ColIndex> efin_cols;  ///< Last-block energy col per stage;
                                      ///< used by SDDP StateVariable linking.
  STIndexHolder<RowIndex> efin_rows;  ///< Explicit >= efin constraint rows;
                                      ///< only for last stage when efin set.
  STIndexHolder<ColIndex>
      efin_slack_cols;  ///< Soft-`efin` slack variable per
                        ///< (scenario, stage); only present when
                        ///< ``Reservoir.efin_cost`` is > 0.

  STIndexHolder<ColIndex> soft_emin_slack_cols;  ///< Soft emin slack variable
                                                 ///< per (scenario, stage).
  STIndexHolder<RowIndex> soft_emin_rows;  ///< Soft emin >= constraint rows.

  /// Daily energy-throughput limit rows (``CycleLimitName``).  Each row is
  /// keyed by the first block of its window: in PLP daily-cycle mode there
  /// is exactly one row per (scenario, stage) keyed by the stage's first
  /// block; in chronological mode there is one row per rolling 24 h window
  /// keyed by that window's first block.  Empty when
  /// ``StorageOptions::max_cycles_day`` is unset/zero or the stage capacity
  /// is unbounded.
  STBIndexHolder<RowIndex> cycle_rows;

  /// Weighted cycle group bookkeeping (``Stage::cycle_group``): the group's
  /// start-level column per grouped stage, and the chain / closure /
  /// last-repetition bound rows.
  STIndexHolder<ColIndex> cycle_group_start_cols;
  STIndexHolder<RowIndex> cycle_chain_rows;
  STIndexHolder<RowIndex> cycle_close_rows;
  STBIndexHolder<RowIndex> cycle_shift_rows;
  /// `efin = s + n·(x_{N−1} − s)` rows (state storages, periodic stages).
  STIndexHolder<RowIndex> cycle_scale_rows;
  /// Stages whose inside levels have no limits (`PeriodicBounds::none`).
  STIndexHolder<bool> free_cycle_stages;
  /// `storage_close` rows (`efin == eini` / `efin <= eini`) per
  /// (scenario, stage); absent with a state variable or `none`.
  STIndexHolder<RowIndex> close_rows;
  /// `capacity ≥ eini` rows of an expandable storage's fresh start level
  /// per (scenario, stage) (`EiniCapacityName`).
  STIndexHolder<RowIndex> eini_capacity_rows;
  /// Start-level column each `storage_close` row returns to: the stage's
  /// own start, or the start of the run of `none` stages before it.
  STIndexHolder<ColIndex> close_start_cols;
  /// Window-close rows (`StorageOptions::cycle_window_hours`).
  STBIndexHolder<RowIndex> cycle_window_rows;
  /// (scenario, stage) whose start level is bounded by `eini`.
  STIndexHolder<std::uint8_t> bounded_start_stages;  ///< value unused (set)
  /// Balance time scale of periodic stages (see balance_time_scale_at).
  STIndexHolder<double> balance_time_scale;

  /// Combined dual correction factor per (scenario, stage):
  ///   dual_physical = dual_LP * output_dual_scale[{suid, tuid}]
  /// When a key is absent, downstream flat() defaults to 1.0 (no correction).
  STIndexHolder<double> output_dual_scale;

  /// Energy scale factor cached from the last add_to_lp call.
  /// Equals StorageOptions::energy_scale; used in add_to_output to rescale
  /// primal solution values back to physical units.
  double m_energy_scale_ {1.0};

  /// Flow variable scale factor cached from the last add_to_lp call.
  /// Equals StorageOptions::flow_scale; used in add_to_output to rescale
  /// drain primal solution values back to physical units.
  double m_flow_scale_ {1.0};
};

}  // namespace gtopt
