// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      input_values.hpp
 * @brief     Value checks of the input data, tables included
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/planning.hpp>
#include <gtopt/validation/diagnostic.hpp>
#include <gtopt/validation/input_schedules.hpp>

namespace gtopt
{

/**
 * @brief Checks the sign and size of the input values, inline or in tables
 *
 * One line per rule, with the count and the first names.
 *
 * Errors (impossible data):
 *  - battery efficiency outside [0, 1];
 *  - loss factor of a line, generator or demand outside [0, 1).
 *
 * Warnings (`sanity_options.enable`):
 *  - negative costs, negative line resistance, negative demand;
 *  - a line with both ends at the same bus;
 *  - profiles outside [0, 1] and negative `Generator.pmin` in a table
 *    (`validate_planning` reports the inline ones);
 *  - an input price below zero that pays for fictitious losses in lines or
 *    batteries, with the cost that prevents it.
 *
 * A log line at info level counts the table fields that the other sanity
 * rules do not read.  Tables are read through @p res, each once.
 */
void check_input_values(ValidationResult& result,
                        const Planning& planning,
                        input_sched::Resolver& res);

}  // namespace gtopt
