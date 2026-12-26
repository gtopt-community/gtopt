/**
 * @file      gas_options_defaults.hpp
 * @brief     Defaults-file schema of the `[gas]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[gas]`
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
inline constexpr std::array k_gas_default_specs {
    defaults_spec::real("gas", "gas-specific-gravity", defaults_range::positive, "p.u.", "Specific gravity of the gas (air = 1)"),
    defaults_spec::real("gas", "gas-temperature", defaults_range::positive, "K", "Flowing gas temperature"),
    defaults_spec::real("gas", "compressibility", defaults_range::positive, "p.u.", "Gas compressibility factor Z"),
    defaults_spec::integer("gas", "slp-iterations", defaults_range::non_negative, "", "Successive-LP passes that re-linearise the Weymouth pipes (0 = one LP)"),
    defaults_spec::real("gas", "slp-tolerance", defaults_range::non_negative, "p.u.", "Largest relative flow change at which the successive LP stops"),
    defaults_spec::real("gas", "slp-damping", defaults_range::between(0.0, 1.0), "p.u.", "Step of the reference flow between passes (1 = no damping)"),
    defaults_spec::real("gas", "slp-min-flow", defaults_range::non_negative, "p.u.", "Smallest reference flow, as a fraction of fmax"),
    defaults_spec::real("gas", "slp-initial-flow", defaults_range::non_negative, "p.u.", "Reference flow of the first pass, as a fraction of fmax"),
    defaults_spec::real("gas", "slp-proximal-cost", defaults_range::non_negative, "$/flow-unit/h", "Cost of moving away from the reference flow (0 = off)"),
    defaults_spec::boolean("gas", "linepack-cyclic", "The line pack ends the horizon with at least its initial value"),
};
// clang-format on

}  // namespace gtopt
