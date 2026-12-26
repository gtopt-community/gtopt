/**
 * @file      reserve_market_options_defaults.hpp
 * @brief     Defaults-file schema of the `[reserve-market]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[reserve-market]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_reserve_market_default_specs {
    defaults_spec::choice("reserve-market", "clearing-rule", "hard_priority, cap_penalty", "How bidders get priority over non-bidders"),
    defaults_spec::choice("reserve-market", "priority-rhs", "committed, constant", "Right-hand side of the priority cut"),
    defaults_spec::real("reserve-market", "epsilon", defaults_range::non_negative, "$/MWh", "Stage-1 reserve cost of a non-bidder"),
    defaults_spec::choice("reserve-market", "bid-cost", "scaled, price", "Stage-1 cost of a bidder under hard_priority"),
    defaults_spec::boolean("reserve-market", "semicontinuous", "The minimum reserve of a service is semi-continuous"),
    defaults_spec::boolean("reserve-market", "settlement", "Run the pay-as-bid settlement after the solve"),
    defaults_spec::real("reserve-market", "settlement-nonbidder-cost", defaults_range::non_negative, "$/MWh", "Settlement cost of the reserve of a non-bidder"),
    defaults_spec::real("reserve-market", "cap-margin", defaults_range::any, "p.u.", "Margin on the non-pivotal price cap"),
    defaults_spec::boolean("reserve-market", "offer-time-scope", "Honour the day field of offers, capacities and pivotal flags"),
    defaults_spec::choice("reserve-market", "offer-quantity-source", "availability, offer", "Where the quantity of an offer comes from"),
    defaults_spec::choice("reserve-market", "raw-bands", "first, error", "Raw offers with more than one band"),
    defaults_spec::choice("reserve-market", "raw-zero-price", "keep, drop", "Raw offers with price 0"),
    defaults_spec::choice("reserve-market", "raw-invalid-rows", "error, discard", "Invalid raw offers when the inputs are not confidential"),
    defaults_spec::choice("reserve-market", "raw-invalid-rows-confidential", "error, discard", "Invalid raw offers in confidential mode (default of raw_invalid_rows there)"),
    defaults_spec::integer("reserve-market", "raw-hour-base", defaults_range::between(0.0, 1.0), "h", "First hour number of the raw hour column"),
    defaults_spec::boolean("reserve-market", "publish-requirement-dual", "Confidential mode: publish the requirement duals in clear text"),
};
// clang-format on

}  // namespace gtopt
