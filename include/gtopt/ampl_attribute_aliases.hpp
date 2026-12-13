/**
 * @file      ampl_attribute_aliases.hpp
 * @brief     Accepted alternative spellings of PAMPL element attributes
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A user-constraint reference `class("id").alias` is rewritten by the
 * constraint parser to `class("id").canonical`, so the resolver, the
 * dropped-term accounting and the diagnostics only ever see canonical
 * LP-variable attribute names (the ones `add_ampl_variable` registers
 * and `register_ampl_variable_attributes` catalogues).  Parameter
 * aliases (`tmax → tmax_ab`, …) are the input-key naming dialects of
 * `share/gtopt/naming_dialects.json`, applied by `resolve_single_param`;
 * this table covers LP-variable attributes only.
 *
 * Every row here is documented in docs/user-constraints.md §3 and pinned
 * by `test_user_constraint_attr_catalogue.cpp`.
 */

#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <utility>

namespace gtopt
{

/// One accepted alternative spelling of a class's LP-variable attribute.
struct AmplAttributeAlias
{
  std::string_view class_name;  ///< snake_case PAMPL class
  std::string_view alias;  ///< accepted spelling
  std::string_view canonical;  ///< registered attribute it stands for
};

/// The alias table (class-scoped: `down` is `dn` on both reserve classes,
/// `spill` is `drain` on the storages that build a drain column).
inline constexpr auto ampl_attribute_aliases = std::to_array<
    AmplAttributeAlias>({
    {.class_name = "bus", .alias = "angle", .canonical = "theta"},
    {.class_name = "flow", .alias = "discharge", .canonical = "flow"},
    {.class_name = "seepage", .alias = "seepage", .canonical = "flow"},
    {.class_name = "seepage", .alias = "filtration", .canonical = "flow"},
    {.class_name = "volume_right", .alias = "fout", .canonical = "extraction"},
    {.class_name = "reserve_provision",
     .alias = "uprovision",
     .canonical = "up"},
    {.class_name = "reserve_provision",
     .alias = "up_provision",
     .canonical = "up"},
    {.class_name = "reserve_provision",
     .alias = "dprovision",
     .canonical = "dn"},
    {.class_name = "reserve_provision",
     .alias = "dn_provision",
     .canonical = "dn"},
    {.class_name = "reserve_provision", .alias = "down", .canonical = "dn"},
    {.class_name = "reserve_zone", .alias = "urequirement", .canonical = "up"},
    {.class_name = "reserve_zone",
     .alias = "up_requirement",
     .canonical = "up"},
    {.class_name = "reserve_zone", .alias = "drequirement", .canonical = "dn"},
    {.class_name = "reserve_zone",
     .alias = "dn_requirement",
     .canonical = "dn"},
    {.class_name = "reserve_zone", .alias = "down", .canonical = "dn"},
    {.class_name = "reservoir", .alias = "spill", .canonical = "drain"},
    {.class_name = "lng_terminal", .alias = "spill", .canonical = "drain"},
});

/// Canonical attribute of @p alias on @p class_name; nullopt when
/// @p alias is not an alias of that class (it is then used verbatim).
[[nodiscard]] constexpr std::optional<std::string_view>
canonical_ampl_attribute(std::string_view class_name,
                         std::string_view alias) noexcept
{
  for (const auto& row : ampl_attribute_aliases) {
    if (row.class_name == class_name && row.alias == alias) {
      return row.canonical;
    }
  }
  return std::nullopt;
}

/// Deprecated element-type spellings accepted by the parser (folded onto
/// the canonical class): `simple_commitment` (merged into Commitment)
/// and `filtration` (the reservoir seepage element, class `seepage`).
inline constexpr auto ampl_class_aliases =
    std::to_array<std::pair<std::string_view, std::string_view>>({
        {"simple_commitment", "commitment"},
        {"filtration", "seepage"},
    });

}  // namespace gtopt
