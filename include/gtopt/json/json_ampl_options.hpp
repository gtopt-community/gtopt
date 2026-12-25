/**
 * @file      json_ampl_options.hpp
 * @brief     JSON binding of the PAMPL run-time option map
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `{"conv_laja": {"costo_ahorro_tucap": 100}}`: module -> param -> value
 * (`options.ampl`, `cascade_options.level_array[i].ampl`).  Absent stays
 * absent (nullable), so a case without options writes no `ampl` key.
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/ampl_options.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{

/// The nested member `"<Name>": {module: {param: number}}`.
template<JSONNAMETYPE Name>
using json_ampl_options_null = json_key_value_null<
    Name,
    gtopt::OptAmplOptions,
    json_key_value_no_name<gtopt::AmplModuleValues, gtopt::Real, gtopt::Name>,
    gtopt::Name>;

}  // namespace daw::json
