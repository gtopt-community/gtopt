/**
 * @file      json_foreign_sections.hpp
 * @brief     The closed allow-list of top-level planning keys owned by
 *            other tools (gtopt-stability), ignored by gtopt with a warning
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt and gtopt-stability read the SAME planning files (,
 * integration review §4.1): the network, units, costs and commitment are
 * gtopt's; the dynamic models, controls, model library, per-unit
 * dynamic instances and the stability study belong to gtopt-stability.
 * Those live under a few reserved top-level keys of a planning file.
 * gtopt's parser is strict (`UseExactMappingsByDefault::yes`): an
 * unknown key is an error, so a typo never passes silently.  This file
 * is the ONE place that names the keys gtopt may skip:
 *
 *  - only top-level members of a planning document are considered (a
 *    reserved name inside `system`, `options`, ... is still an error);
 *  - the name must match exactly (`"dynamic"`, `"Dynamics"` still fail);
 *  - the whole document, the skipped value included, is checked for
 *    JSON syntax and number ranges first (`validate_json_input`);
 *  - every skipped section is logged (`spdlog::warn`) with its file,
 *    key, owner and size: gtopt never ignores silently.
 *
 * The skipped members are overwritten with blanks (newlines kept), so
 * every later error still points at the original line and column.
 * `GTOPT_JSON_FOREIGN_SECTIONS=0` (or `off`, `false`, `no`) restores the
 * previous behaviour: a reserved key is an unknown-member error.
 *
 * Versioned: a new key is added here, with its owner, and the version
 * bumped (documented in docs/gtopt-stability-coherence.md).
 */

#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// One reserved top-level planning key owned by another tool.
struct ForeignSectionSpec
{
  std::string_view key;  ///< exact top-level member name
  std::string_view owner;  ///< the tool that reads it
  std::string_view content;  ///< what it holds
};

/// Version of the allow-list (bumped when a key is added or removed).
inline constexpr int k_foreign_sections_version = 1;

/// The allow-list (the only place that names these keys).
inline constexpr std::array k_foreign_planning_sections {
    ForeignSectionSpec {
        .key = "dynamics",
        .owner = "gtopt-stability",
        .content = "dynamic models, controls, model library and per-unit "
                   "dynamic instances (DynamicSystem / dyn_params)",
    },
    ForeignSectionSpec {
        .key = "stability",
        .owner = "gtopt-stability",
        .content = "stability study: events, contingencies, simulation "
                   "options",
    },
};

/// Environment variable that disables the allow-list (`0`, `off`,
/// `false`, `no`): reserved keys are then unknown members (errors).
inline constexpr std::string_view k_json_foreign_sections_env =
    "GTOPT_JSON_FOREIGN_SECTIONS";

/// True unless `GTOPT_JSON_FOREIGN_SECTIONS` disables the allow-list.
[[nodiscard]] bool json_foreign_sections_enabled() noexcept;

/// The allow-list entry of @p key, or nullptr.
[[nodiscard]] const ForeignSectionSpec* find_foreign_section(
    std::string_view key) noexcept;

/// One skipped section.
struct ForeignSectionHit
{
  std::string key;
  std::size_t bytes {0};  ///< size of the skipped value [bytes]
};

/// Blank out every top-level member of the planning document @p text
/// whose key is in the allow-list (spaces, newlines kept, the adjacent
/// comma included), and warn once per section naming @p source.  The
/// document must already be syntactically valid JSON (validate first);
/// a document whose top level is not an object is left as it is.
/// Returns the sections skipped (none when the allow-list is disabled).
std::vector<ForeignSectionHit> blank_foreign_sections(std::string& text,
                                                      std::string_view source);

}  // namespace gtopt
