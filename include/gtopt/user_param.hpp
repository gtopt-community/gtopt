/**
 * @file      user_param.hpp
 * @brief     User-defined named parameters for constraint expressions
 * @date      Wed Apr  2 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the UserParam struct, which stores a named constant or
 * monthly-indexed parameter for use in pseudo-AMPL constraint scripts.
 *
 * Parameters can be defined in a pseudo-AMPL script file:
 *
 * ```text
 * # Scalar parameter
 * param pct_elec = 35;
 *
 * # Monthly-indexed parameter (jan..dec)
 * param irr_seasonal[month] = [0, 0, 0, 100, 100, 100, 100, 100, 100, 100, 0,
 * 0];
 * ```
 *
 * Or in JSON:
 *
 * ```json
 * {"name": "pct_elec", "value": 35.0}
 * {"name": "irr_seasonal", "monthly": [0,0,0,100,100,100,100,100,100,100,0,0]}
 * ```
 *
 * When a monthly-indexed parameter is referenced in a constraint,
 * the value is automatically resolved using the stage's calendar month.
 *
 * A stage-indexed parameter (PAMPL ``set S within stage := 2 5;`` +
 * ``param p{S} [default v] := 2 40 5 35;``) carries parallel
 * ``stage_uids`` / ``stage_values`` arrays; ``value`` is then the
 * default for stages without an entry:
 *
 * ```json
 * {"name": "p", "value": 0, "stage_uids": [2, 5], "stage_values": [40, 35]}
 * ```
 */

#pragma once

#include <optional>
#include <vector>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Named parameter for user constraint expressions.
///
/// Either `value` (scalar) or `monthly` (12-element array) must be set,
/// or the stage-indexed pair `stage_uids` / `stage_values`.
/// When `monthly` is set, the parameter is resolved using the stage's
/// calendar month (0=january, 11=december).  When `stage_uids` is set,
/// it is resolved by the stage uid; `value` (if set) is the default for
/// stages without an entry, otherwise such a stage is an error.
struct UserParam
{
  Name name {};  ///< Parameter name (referenced in expressions)
  OptReal value {};  ///< Scalar value, or default of a stage-indexed param
  std::optional<std::vector<Real>>
      monthly {};  ///< Monthly values [jan=0 .. dec=11], must have 12 elements
  std::optional<std::vector<Uid>>
      stage_uids {};  ///< Stage-indexed keys (parallel to stage_values)
  std::optional<std::vector<Real>>
      stage_values {};  ///< Stage-indexed values (parallel to stage_uids)
};

/// A collection of named parameters, keyed by name for fast lookup.
using UserParamMap = std::unordered_map<Name, UserParam>;

/// Full-definition equality: same name AND same value payload.  Lets a
/// loader accept an identical re-declaration of a param (legacy
/// converter output declares e.g. ``soft_floor_penalty`` once per
/// ``uc_<family>.pampl`` file) with a warning instead of an error —
/// the two definitions are interchangeable.  Values compare exactly:
/// the re-declaration is only tolerated when it cannot change the LP.
[[nodiscard]] inline bool operator==(const UserParam& lhs, const UserParam& rhs)
{
  return lhs.name == rhs.name && lhs.value == rhs.value
      && lhs.monthly == rhs.monthly && lhs.stage_uids == rhs.stage_uids
      && lhs.stage_values == rhs.stage_values;
}

}  // namespace gtopt
