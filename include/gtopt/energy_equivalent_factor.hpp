/**
 * @file      energy_equivalent_factor.hpp
 * @brief     Fill the energy-equivalent factor of state-creating elements
 * @date      Mon Dec  7 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every element that creates an energy state variable carries one
 * optional `energy_equivalent_factor` [deliverable MWh per state unit].
 * It prices the SDDP elastic slack (VOLL = `demand_fail_cost` × factor)
 * and drives the LP energy scale (`energy_scale_mode = energy`).  When the
 * user leaves it unset, validation fills it (never LP assembly):
 *
 * - **Reservoir** [MWh/hm³]: the effective value of the downstream hydro
 *   chain.  Walking from the reservoir's junction along the release arcs
 *   (waterways and built-in turbine arcs; pumping waterways excluded) down
 *   to the sink, the value of a junction is the largest, over its outgoing
 *   arcs, of (average production factor of the plants on the arc + value of
 *   the arc's downstream junction).  The walk continues through
 *   downstream reservoirs.  At a bifurcation (diversion, irrigation
 *   offtake) the branch with the LARGEST value wins.  A plant's production
 *   factor comes from its `ReservoirProductionFactor` (mean over several):
 *   its `mean_production_factor` when set and > 0, else the head curve
 *   pf(V) = min_i(constant_i + slope_i·(V − volume_i)) at the reservoir's
 *   `eini`, else at the midpoint of its mean `emin`/`emax`, else at the
 *   largest-volume breakpoint (never the plain mean of the constants).
 *   Without one: the mean of the turbine's inline `production_factor`
 *   values times the mean `efficiency`.  The chain sum [MW/(m³/s)] becomes
 * MWh/hm³ through the reservoir's `flow_conversion_rate` (0.0036 hm³ per
 * m³/s·h).
 * - **LngTerminal** [MWh/m³]: the plain mean over the linked generators of
 *   1 / heat_rate.
 * - **DieselTank** [MWh/m³]: the plain mean over the diesel generator
 *   links of 1 / heat_rate.
 * - **CoalStockpile** [MWh/t]: the plain mean over the coal generator
 *   links of heating_value / heat_rate (the grade of the link's first
 *   node; 1 / heat_rate for an ungraded node).
 * - **GasPipe** line pack [MWh/km³] (pipes with `linepack` only): the
 *   plain mean over the gas turbines of 1 / heat_rate (km³/MWh).
 * - **VolumeRight** [MWh/hm³]: the downstream-chain value of its source
 *   `reservoir` (of the first right up its `right_reservoir` chain that
 *   has one) over the right's `flow_conversion_rate`.  No source
 *   reservoir or no plant downstream: left unset (a ledger without
 *   energy conversion, counted exempt).
 * - **Battery, ThermalStorage, HydrogenStorage, AmmoniaStorage,
 *   CommodityStorage**: the mean discharge (output) efficiency, 1 when
 *   unset.
 * - Anything that yields no value: 1, with a warning naming the element.
 *
 * - **`capainst`** (every capacity owner) has no energy factor: its
 *   SDDP elastic slack is priced at its own investment cost per MW as
 *   the LP books it in the stage (`StateVariable::elastic_unit_cost`,
 *   set by `CapacityObjectBase::add_to_lp`), a direct money price; not
 *   relaxed when that cost is 0.
 *
 * States without an energy meaning (AllowancePool, EmissionZone, coarse
 * DecisionVariable `state`s, the FlowLP AR inflow lag, `attr_prev` links
 * and `capacost`) are registered with `StateVariable::elastic_relax = false`:
 * the SDDP elastic clones never relax them (their dependent column stays
 * fixed at the trial, no slack; the cuts carry the state with the reduced
 * cost of that column, `pinned_link_terms`).
 * Logging: one debug line per filled element, one info summary.
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <gtopt/system.hpp>

namespace gtopt
{

/// Counts of one `fill_energy_equivalent_factors` pass.
struct EnergyFactorFillSummary
{
  std::size_t filled {};  ///< Filled from a rule (chain, heat rate, eff.)
  std::size_t fallback {};  ///< Filled with the fallback 1 (warned)
  std::size_t explicit_set {};  ///< Already set by the user (kept)
  std::size_t exempt {};  ///< Non-energy state elements (no factor)
  /// One message per fallback element (also logged as warnings).
  std::vector<std::string> warnings {};
};

/// Effective downstream-chain value of reservoir @p index of @p sys
/// [MWh/hm³]; 0 when no plant lies downstream.  Exposed for tests.
[[nodiscard]] double reservoir_chain_energy_factor(const System& sys,
                                                   std::size_t index);

/// Fill every unset `energy_equivalent_factor` of @p sys (rules above).
/// Idempotent: explicit and already-filled values are kept, so a second
/// pass fills nothing.
EnergyFactorFillSummary fill_energy_equivalent_factors(System& sys);

}  // namespace gtopt
