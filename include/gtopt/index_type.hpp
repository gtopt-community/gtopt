/**
 * @file      index_type.hpp
 * @brief     The one integer index type of gtopt (`gtopt::Index`)
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Licensed under the
 *            Apache License 2.0 (GTOpt Extension SDK), see LICENSING.md
 *
 * Split out of basic_types.hpp so that dependency-free headers (the
 * sparse LU layer, built into plugins that only see include/gtopt) use
 * the same alias without pulling in strong_type.  basic_types.hpp
 * includes this header: there is one declaration of `gtopt::Index`.
 */

#pragma once

#include <cstdint>

namespace gtopt
{

/** @brief Index type for large-scale sparse matrices and arrays */
using Index = std::int32_t;

}  // namespace gtopt
