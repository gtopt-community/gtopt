/**
 * @file      input_options_defaults.hpp
 * @brief     Defaults-file schema of the `[input]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[input]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/input_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_input_default_specs {
    defaults_spec::enumeration<CsvDelimiter>("input", "csv-delimiter", "Field separator of CSV input tables"),
    defaults_spec::enumeration<CsvDecimal>("input", "csv-decimal", "Decimal mark of CSV input tables"),
    defaults_spec::enumeration<NullCellPolicy>("input", "null-cells", "What an empty cell of an input table means"),
    defaults_spec::enumeration<MissingRowsPolicy>("input", "missing-rows", "What a (scenario, stage, block) without a row in an input table does"),
    defaults_spec::enumeration<MissingCutsFilePolicy>("input", "missing-cuts-file", "What a cut file that does not exist does"),
    defaults_spec::enumeration<LongIndexBuild>("input", "long-index-build", "How the index of a long-form input table is built"),
    defaults_spec::boolean("input", "schedule-value-cache", "Resolve the value pointer of a file schedule once"),
    defaults_spec::boolean("input", "uc-expression-cache", "Parse each user constraint once per run"),
};
// clang-format on

}  // namespace gtopt
