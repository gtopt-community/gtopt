/**
 * @file      planning_options_defaults.hpp
 * @brief     Defaults-file schema of the `[planning]` option group
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[planning]` section of
 * `share/gtopt/gtopt-defaults.conf`.  The values live in that file only;
 * see builtin_defaults.hpp.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>

namespace gtopt
{

inline constexpr std::array<DefaultSpec, 0> k_planning_default_specs {};

}  // namespace gtopt
