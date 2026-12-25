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
 *
 * **Run-time options (`ampl.<module>.<param>`).**  A `.pampl` file may
 * declare its module once (`module conv_laja;`); every param of the file
 * is then stored qualified (`conv_laja.costo_x`) with `module` set.  A
 * scalar param declared with `default` instead of `=`
 *
 * ```text
 * param costo_x >= 0, default 50 "Tucapel savings cost [USD/hm3]";
 * ```
 *
 * is an *option*: `options.ampl`, `--set ampl.<module>.<param>=v` and a
 * cascade level's `ampl` map may set its value (`ampl_options.hpp`).
 * `option_default` keeps the declared default, `lower` / `upper` /
 * `domain` the declared AMPL attributes, `folded` the uses the parser
 * folded into numbers (a level override of such a param is an error)
 * and `source` where the effective value came from.  Every one of these
 * members is unset for a plain param, so its JSON image is unchanged.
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

  // ── Run-time option metadata (PAMPL `module` / `default`) ──
  OptName module {};  ///< PAMPL module of the declaring file (`name` is
                      ///< then `<module>.<bare name>`)
  OptBool option {};  ///< true: a `default` param, settable at run time
                      ///< as `ampl.<module>.<bare name>`
  OptReal option_default {};  ///< The declared default of an option
  OptReal lower {};  ///< Declared `>= a` of an option
  OptReal upper {};  ///< Declared `<= b` of an option
  OptName domain {};  ///< Declared `binary` | `integer` of an option
  OptName doc {};  ///< Trailing doc string of an option
  /// Parse-time uses that folded the option into a number (a penalty, a
  /// param defined from it, an rhs list): a level override cannot reach
  /// them.
  std::optional<std::vector<Name>> folded {};
  OptName source {};  ///< Where the value came from: `default`, `json`,
                      ///< `cli` or `level:<name>`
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
  // The option metadata counts too (a param that is an option in one
  // file and fixed data in another is a conflict); the doc string, the
  // folded uses and the value source describe a use, not the value.
  return lhs.name == rhs.name && lhs.value == rhs.value
      && lhs.monthly == rhs.monthly && lhs.stage_uids == rhs.stage_uids
      && lhs.stage_values == rhs.stage_values && lhs.module == rhs.module
      && lhs.option == rhs.option && lhs.option_default == rhs.option_default
      && lhs.lower == rhs.lower && lhs.upper == rhs.upper
      && lhs.domain == rhs.domain;
}

}  // namespace gtopt
