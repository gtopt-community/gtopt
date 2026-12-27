/**
 * @file      element_let.hpp
 * @brief     AMPL `let` statements: change one field of a system element
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A constraint can only tighten a limit of an element.  An operating
 * instruction such as "unit 1 may run down to 20 MW" loosens one, so a
 * `.pampl` file can change the data itself:
 *
 * ```pampl
 * let commitment('uc_PANGUE_U1').pmin := 20;   # MW
 * ```
 *
 * The value replaces the field in every stage and block.  Only the fields
 * of the closed table in element_let.cpp can be changed.
 */

#pragma once

#include <expected>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

/// One `let class('id').field := value;` statement.
struct ElementLet
{
  std::string element_class {};  ///< Class token, e.g. "generator"
  std::string id {};  ///< Element name, or "uid:<N>"
  std::string field {};  ///< JSON name of the field, e.g. "pmin"
  Real value {};
  std::string origin {};  ///< `file:line` of the statement, for messages

  [[nodiscard]] bool operator==(const ElementLet&) const = default;
};

/// Can `let` change @p field of class @p element_class?  The error lists
/// the classes, or the fields of the class, that it can change.
[[nodiscard]] std::expected<void, std::string> check_element_let_field(
    std::string_view element_class, std::string_view field);

/// Apply @p lets to @p system, logging the old and the new value.  An
/// unknown element, or two statements that give one field different
/// values, is an error and leaves @p system unchanged.
[[nodiscard]] std::expected<void, std::string> apply_element_lets(
    System& system, std::span<const ElementLet> lets);

}  // namespace gtopt
