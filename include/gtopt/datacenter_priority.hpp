/**
 * @file      datacenter_priority.hpp
 * @brief     Priority of data-center load against public demand
 * @date      Wed Dec  9 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.datacenter_priority` decides whether a `DataCenter`
 * may outbid public demand in a scarcity hour.  A token-valued MWh of
 * compute is worth 1 300 – 9 000 $/MWh, above the default
 * `demand_fail_cost` (1 000 $/MWh), so an economic LP would curtail
 * households before GPUs.  That is a regulatory choice the planner must
 * expose, not hide in a parameter:
 *
 *  - `below_public` (default): the LP values a served data-center MWh
 *    below α·c_fail (α = `datacenter_priority_factor` = 0.9, c_fail =
 *    `demand_fail_cost`).  That value is the token value plus the
 *    avoided firm-share and curtailment-budget penalties, so the bound
 *    is split among the n terms in use: token prices are clipped to
 *    (α·c_fail / n) / max_k tokens_per_mwh_k and the firm-share and
 *    budget rows become soft at α·c_fail / n per MWh.  Public demand
 *    priced at c_fail or more is then never curtailed while a data
 *    center is served.
 *  - `economic`: token prices and the firm rows enter the LP as given.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

enum class DataCenterPriority : std::uint8_t
{
  below_public = 0,  ///< Data centers served after public demand
  economic = 1,  ///< Token value as given (may outbid public demand)
};

inline constexpr auto datacenter_priority_entries =
    std::to_array<EnumEntry<DataCenterPriority>>({
        {.name = "below_public", .value = DataCenterPriority::below_public},
        {.name = "economic", .value = DataCenterPriority::economic},
    });

[[nodiscard]] constexpr auto enum_entries(DataCenterPriority /*tag*/) noexcept
{
  return std::span {datacenter_priority_entries};
}

}  // namespace gtopt
