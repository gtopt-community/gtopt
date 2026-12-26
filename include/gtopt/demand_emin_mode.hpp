/**
 * @file      demand_emin_mode.hpp
 * @brief     Formulation of the Demand minimum-energy requirement `emin`
 *            (`served` / `lman`)
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.demand_emin_mode` (per-demand `Demand.emin_mode`):
 *
 *  - `served` (default): the floor acts on the SERVED load ℓ of the
 *    demand itself, per window p (the stage, or each 24 h day with
 *    `emin_period = "day"`):
 *
 *        Σ_{b∈p} Δ_b·ℓ_b + u_p ≥ E_p,   0 ≤ u_p ≤ E_p
 *
 *    The shortfall u_p [MWh] costs `ecost` [$/MWh].  Without
 *    `Demand.ecost` there is no u_p: the floor is hard.
 *    ℓ_b stays within [lmin, lmax].
 *  - `lman`: the legacy PLP path (bit-identical to the pre-option
 *    default).  Per block an EXTRA load column m_b ∈ [0, E/Δ_b] at the
 *    bus (with the demand's loss factor), independent of lmax, and one
 *    stage row Σ_b Δ_b·m_b ≤ E with a reward −ecost [$/MWh] on each m_b
 *    (ecost falls back to the stepwise curve's top cost, then `fcost`,
 *    then `model_options.demand_fail_cost`).  The floor is extra energy
 *    on top of the ordinary demand.
 *
 * Resolution: `Demand.emin_mode` → `served` when `Demand.emin_period`
 * is set → `model_options.demand_emin_mode` → `served`.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/builtin_defaults.hpp>

namespace gtopt
{

/// Minimum-energy (`Demand.emin`) formulation.
enum class DemandEminMode : std::uint8_t
{
  served,  ///< floor on the served load, shortfall at ecost (default)
  lman,  ///< legacy PLP extra load `lman` rewarded at ecost
};

/// Parse a mode name; nullopt for an unknown name.
[[nodiscard]] constexpr std::optional<DemandEminMode> parse_demand_emin_mode(
    std::string_view name) noexcept
{
  if (name == "served") {
    return DemandEminMode::served;
  }
  if (name == "lman") {
    return DemandEminMode::lman;
  }
  return std::nullopt;
}

/// Effective mode of one demand: its own `emin_mode`, else `served` when
/// it sets `emin_period`, else the planning-wide
/// `model_options.demand_emin_mode`, else the default of the defaults
/// file (`[model] demand-emin-mode`).  An unknown name
/// resolves to `served` (validate_planning rejects it).
[[nodiscard]] inline DemandEminMode resolve_demand_emin_mode(
    const std::optional<std::string_view>& element,
    bool has_period,
    const std::optional<std::string_view>& global) noexcept
{
  if (element) {
    return parse_demand_emin_mode(*element).value_or(DemandEminMode::served);
  }
  if (has_period) {
    return DemandEminMode::served;
  }
  if (global) {
    return parse_demand_emin_mode(*global).value_or(DemandEminMode::served);
  }
  const std::string def = DefaultRef<std::string> {"model", "demand-emin-mode"};
  return parse_demand_emin_mode(def).value_or(DemandEminMode::served);
}

}  // namespace gtopt
