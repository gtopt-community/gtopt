/**
 * @file      cascade_model_options.hpp
 * @brief     Resolution of a cascade level's model options
 *            (cumulative vs base inheritance) and inherited-override audit
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A cascade level's `model_options` are merged either onto the previous
 * level's effective options (`cumulative`, historical default) or onto
 * the cascade base (`base`).  In cumulative mode an override set by an
 * earlier level silently stays in force; `inherited_model_options`
 * names every such option so the cascade can warn about it.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <gtopt/cascade_options.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

/// One option a level inherits from an earlier level's override.
struct InheritedModelOption
{
  std::string key;  ///< JSON key, e.g. `line_losses_mode`
  std::string value;  ///< Inherited value (JSON text)
  std::string base_value;  ///< Value in the base (`"unset"` when absent)
};

/// JSON key → JSON value text of every option set in @p opts.
[[nodiscard]] auto model_option_values(const ModelOptions& opts)
    -> std::map<std::string, std::string, std::less<>>;

/// Why the name of cascade level @p index cannot be used: an intermediate
/// level writes into `<output>/<level name>/`, so the name must be one
/// safe path component (no `/`, not `.`/`..`, not absolute).
/// `std::nullopt` for a valid or absent name.
[[nodiscard]] auto cascade_level_name_error(const CascadeLevel& level,
                                            std::size_t index)
    -> std::optional<std::string>;

/// Effective inheritance mode of @p level: the level's
/// `model_options_inherit`, else the cascade-wide one, else
/// `cumulative`.  Throws `std::invalid_argument` on an unknown name.
[[nodiscard]] auto resolve_model_options_inherit(const CascadeLevel& level,
                                                 const CascadeOptions& cascade)
    -> ModelOptionsInherit;

/// Effective model options of a level.
///
/// @param base     cascade base (`cascade_options.model_options`).
/// @param previous previous level's effective options (== @p base for
///                 the first level).
/// @param level    the level's own overrides.
/// @param mode     `cumulative` merges @p level onto @p previous,
///                 `base` onto @p base.
[[nodiscard]] auto resolve_level_model_options(
    const ModelOptions& base,
    const ModelOptions& previous,
    const std::optional<ModelOptions>& level,
    ModelOptionsInherit mode) -> ModelOptions;

/// Options that `previous ⊕ level` (cumulative) holds with a value
/// different from `base ⊕ level`, i.e. inherited from an earlier
/// level's override rather than from the base.  Empty when the two
/// modes agree.  Sorted by key.
[[nodiscard]] auto inherited_model_options(
    const ModelOptions& base,
    const ModelOptions& previous,
    const std::optional<ModelOptions>& level)
    -> std::vector<InheritedModelOption>;

}  // namespace gtopt
