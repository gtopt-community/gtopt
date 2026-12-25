/**
 * @file      spill_om_cost.hpp
 * @brief     Spill operation & maintenance cost of a reservoir's own spill
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A small cost [USD/hm³] on the volume a reservoir spills through its own
 * spill works (operating, maintaining and cleaning the spill gates and the
 * spill tunnel).  It is not an opportunity cost and is not tied to the
 * downstream energy value; its purpose is to break the spill-degenerate
 * faces of the SDDP forward pass (several end volumes with the same cost).
 *
 * Resolution, per reservoir:
 *
 * - `Reservoir.spill_om_cost` set: used as given (0 disables), never capped.
 * - else the global `model_options.spill_om_cost` `c` (default 1 USD/hm³,
 *   0 disables), capped at `spill_om_max_energy_cost × E`
 *   (0.01 USD/MWh × E [MWh per PHYSICAL hm³] = 0.01 × E_chain / 0.0036,
 *   E_chain [MW/(m³/s)] the downstream chain; from an explicit
 *   `energy_equivalent_factor` f [MWh per volume unit], E_chain =
 *   f × flow_conversion_rate) (`Reservoir::spill_om_cost_cap`, filled by
 *   validation).  `E = 0` (no
 *   plant downstream, e.g. irrigation-only reservoirs): no cap, `c` as is.
 *
 * Units are physical, independent of the reservoir's volume unit
 * (`flow_conversion_rate` may be 0.0036 = hm³ or e.g. 1/24 = (m³/s)·day):
 * the LP cost is `cost_hm3 × spill_om_hm3_per_flow_hour` (0.0036 hm³ per
 * (m³/s)·h) USD per (m³/s)·h of spilled flow, priced like `spillway_cost`
 * through `CostHelper::block_ecost` (× duration × probability × discount /
 * scale_objective).  It is ADDED to any user cost of the spill columns:
 *
 * - the reservoir's storage drain (only when it exists, i.e.
 *   `spillway_cost` set and `spillway_capacity` not 0);
 * - the drain of the reservoir's junction (`Junction.drain`);
 * - the spill waterways leaving the reservoir's junction: name
 *   `<x>_ver` / `<x>_ver_<a>_<b>` (plp2gtopt), `Vert_<x>` (plexos2gtopt),
 *   or `type = "spill"`, case-insensitive.
 *
 * Energy equivalent of 1 USD/hm³: 1/E USD/MWh; `< 0.01` ⇔ `E > 100`
 * MWh/hm³ ⇔ a chain of more than 0.36 MW/(m³/s).
 */

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/block_lp.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/waterway.hpp>

namespace gtopt
{

struct System;
class LinearProblem;
class ScenarioLP;
class StageLP;

/// Physical hm³ per (m³/s)·h: the spill O&M conversion, independent of the
/// reservoir's `flow_conversion_rate` (its volume unit).
inline constexpr double spill_om_hm3_per_flow_hour = 0.0036;

/// Reservoir data the spill O&M price needs (copied once by the LP
/// elements that carry the reservoir's spill).
struct SpillOmRef
{
  Uid reservoir_uid {unknown_uid};
  OptReal element_cost {};  ///< `Reservoir.spill_om_cost` [USD/hm³]
  OptReal cap {};  ///< `Reservoir.spill_om_cost_cap` [USD/hm³]
  std::optional<SpillProfile> profile {};  ///< `Reservoir.spill_profile`
  /// The volume passes from one stage to the next (`storage_carries_state`).
  bool carries_state {true};

  [[nodiscard]] static SpillOmRef from(const Reservoir& rsv) noexcept;
};

/// Effective spill O&M cost [USD/hm³] of @p ref under the global
/// `model_options.spill_om_cost` @p global_cost (rules in the file header).
[[nodiscard]] double spill_om_cost_hm3(const SpillOmRef& ref,
                                       double global_cost) noexcept;

/// The same cost per (m³/s)·h of spilled flow [USD/((m³/s)·h)].
[[nodiscard]] double spill_om_flow_cost(const SpillOmRef& ref,
                                        double global_cost) noexcept;

/// True when @p ww is a spill arc by name / type (`_ver`, `Vert_`,
/// `type = "spill"`).  The caller also checks that it leaves a
/// reservoir's junction.
[[nodiscard]] bool is_spill_waterway(const Waterway& ww) noexcept;

/// Row name of `add_uniform_spill`.
inline constexpr std::string_view spill_uniform_name {"spill_uniform"};

/// True when the spill of a reservoir must be one flow over the blocks of
/// @p stage under the resolved @p profile (see `SpillProfile`).  Never for
/// a reservoir without a state variable, whatever the profile.
[[nodiscard]] bool spill_is_uniform(SpillProfile profile,
                                    const StageLP& stage,
                                    const SpillOmRef& ref) noexcept;

/// Usable volume a reservoir needs so that ONE spill flow over the blocks
/// can pass the fixed inflow @p volumes (one per block, signed) of blocks
/// @p hours long, from any start volume and with no other outlet.
///
/// With C_b and T_b the accumulated inflow and hours, a full start needs
/// the flow w = max(C_b / T_b) and then falls max(w·T_b − C_b); an empty
/// start allows w = min(C_b / T_b) and rises max(C_b − w·T_b).  The
/// result is the larger of both; the starts in between need no more (the
/// feasible (start, w) pairs are a convex set).  0 for a constant inflow.
/// @return volume in the unit of @p volumes
[[nodiscard]] double uniform_spill_volume(
    std::span<const double> volumes, std::span<const double> hours) noexcept;

/// Tie the spill columns @p cols of (scenario, stage) to one flow:
/// `spill_b − spill_ref = 0` [m³/s], `ref` = the first open block.  A
/// block whose spill is closed (upper bound 0, e.g. a spillway in
/// maintenance) is left out; so is the whole stage when a block carries a
/// floor above 0 (a forced release, not a spill).
/// @return the number of rows added
int add_uniform_spill(LinearProblem& lp,
                      std::string_view class_name,
                      Uid uid,
                      const ScenarioLP& scenario,
                      const StageLP& stage,
                      const BIndexHolder<ColIndex>& cols);

/// Outcome of the validation pass over the reservoirs
/// (`summarize_spill_om`).
struct SpillOmSummary
{
  std::size_t priced {};  ///< Reservoirs with a cost > 0
  /// Reservoirs on the global cost whose cap binds:
  /// "name (cost c $/hm3 = 0.01 $/MWh x E e MWh/hm3)".
  std::vector<std::string> capped {};
  /// Reservoirs on the global cost with no plant downstream (E = 0,
  /// plain global cost, no cap).
  std::vector<std::string> no_energy {};
  std::vector<std::string> errors {};  ///< Negative costs
};

/// Check the spill O&M costs of @p sys under the global cost
/// @p global_cost [USD/hm³] (validation; needs the caps filled by
/// `fill_energy_equivalent_factors`).  Logs one debug line per reservoir
/// (energy equivalent in USD/MWh).
[[nodiscard]] SpillOmSummary summarize_spill_om(const System& sys,
                                                double global_cost);

}  // namespace gtopt
