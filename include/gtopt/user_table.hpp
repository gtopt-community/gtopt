/**
 * @file      user_table.hpp
 * @brief     Numeric sets and multi-dimensional params of PAMPL / JSON
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Standard AMPL data, as PAMPL reads it (user-constraints.md §9):
 *
 * ```ampl
 * set TGEN := 45 47.7 50.41;
 * set TCOND := 22 24.21;
 * param cop{TGEN, TCOND}:  22     24.21 :=
 *                    45    0.651  0.601
 *                    47.7  0.656  .
 *                    50.41 0.660  0.618 ;
 * param qcap{TGEN, TCOND} := 45 22 34.77  45 24.21 28.9 ;
 * table ads_map IN "ads_map.csv": [TGEN, TCOND], cop, qcap;
 * ```
 *
 * A ``UserSet`` is a numeric set (an axis grid); a ``UserTable`` is a
 * multi-dimensional param over sets, stored sparse: one key tuple per
 * entry, and a missing entry (``.`` in the table form, or absent in the
 * list form) is absent, never zero.  In JSON:
 *
 * ```json
 * {"name": "TGEN", "elements": [45, 47.7, 50.41], "unit": "degC"}
 * {"name": "cop", "index_sets": ["TGEN", "TCOND"],
 *  "keys": [[45, 22], [45, 24.21]], "values": [0.651, 0.601],
 *  "unit": "kW/kW"}
 * ```
 *
 * ``OperatingMap`` references them by name (``"param:cop"``,
 * ``"set:TGEN"``); the PAMPL ``interp(cop, x1, x2)`` function reads them
 * directly.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// A numeric set: the sorted breakpoints of one axis.
struct UserSet
{
  Name name {};  ///< Set name (AMPL identifier)
  std::vector<Real> elements {};  ///< Members, declaration order
  OptName unit {};  ///< Unit of the members (optional, checked on use)

  [[nodiscard]] bool operator==(const UserSet&) const = default;
};

/// A multi-dimensional param over numeric sets, stored sparse.
struct UserTable
{
  Name name {};  ///< Param name (AMPL identifier)
  std::vector<Name> index_sets {};  ///< One set name per dimension
  /// One key tuple per entry (index_sets.size() coordinates each).
  std::vector<std::vector<Real>> keys {};
  std::vector<Real> values {};  ///< One value per key
  OptName unit {};  ///< Unit of the values (optional, checked on use)

  [[nodiscard]] std::size_t dims() const noexcept { return index_sets.size(); }

  [[nodiscard]] bool operator==(const UserTable&) const = default;
};

/// The name after a `"param:"` / `"set:"` prefix, or nullopt when
/// @p ref does not start with @p prefix (or names nothing).
[[nodiscard]] constexpr std::optional<std::string_view> ampl_ref_name(
    std::string_view ref, std::string_view prefix) noexcept
{
  if (!ref.starts_with(prefix) || ref.size() == prefix.size()) {
    return std::nullopt;
  }
  return ref.substr(prefix.size());
}

}  // namespace gtopt
