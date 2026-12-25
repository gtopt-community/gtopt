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
#include <string_view>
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
/// level writes into `<output>/<level dir>/`, so the name must not try to
/// leave the output directory (no `/` or `\`, not `.` / `..`, not
/// absolute).  Characters a file system forbids (Windows `< > : " | ? *`,
/// ...) are NOT an error: `cascade_level_dir_name` replaces them.
/// `std::nullopt` for a valid or absent name.
[[nodiscard]] auto cascade_level_name_error(const CascadeLevel& level,
                                            std::size_t index)
    -> std::optional<std::string>;

/// Portable directory name for cascade level @p index named @p name
/// (#988): the same on every platform, readable, and valid on Windows and
/// POSIX.  Every byte outside `[A-Za-z0-9]`, space and
/// `- _ . + = , ; ( ) [ ] { } @ # ~ ! $ % & ' ^` becomes `_` (so `"`, `:`,
/// `/`, control and non-ASCII bytes do); leading spaces and trailing dots
/// / spaces are dropped; at most 64 bytes; a reserved Windows device stem
/// (CON, PRN, AUX, NUL, COM1-9, LPT1-9) gets a leading `_`; an empty
/// result falls back to `level_<index>`.  A valid name is kept as is.
[[nodiscard]] auto cascade_level_dir_name(std::string_view name,
                                          std::size_t index) -> std::string;

/// Directory name of every level of @p levels (`cascade_level_dir_name`
/// of the level name, or `level_<index>` when unnamed), unique ignoring
/// case (Windows and macOS file systems): a clash gets `_<index>`
/// appended.
[[nodiscard]] auto cascade_level_dir_names(
    const std::vector<CascadeLevel>& levels) -> std::vector<std::string>;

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

/// True when @p declared asks for line losses (`use_line_losses = true`)
/// without naming a `line_losses_mode`, while @p merged — the options
/// @p declared was merged onto — carries an INHERITED
/// `line_losses_mode = "none"`.  The named mode beats
/// the bool in `PlanningOptionsLP::line_losses_mode_of`, so without the
/// repair below the layer that declared the losses would run lossless.
[[nodiscard]] bool inherited_line_loss_mode_defeats(
    const ModelOptions& declared, const ModelOptions& merged) noexcept;

/// True when @p declared asks for line losses (`use_line_losses = true` or
/// a loss mode) without naming `lossless`, while @p merged carries an
/// INHERITED `lossless = true`: a level that asks for losses is not the
/// verification run, so `resolve_inherited_line_loss_mode` drops it.
[[nodiscard]] bool inherited_lossless_defeats(
    const ModelOptions& declared, const ModelOptions& merged) noexcept;

/// Repairs the line-losses trap of a level that asks for losses while an
/// inherited mode defeats them: when @p level explicitly sets
/// `use_line_losses = true` without naming a `line_losses_mode`, but the
/// resolved @p effective carries an INHERITED `line_losses_mode = "none"`
/// (from the cascade base or an earlier level under `cumulative`), the
/// level would silently run lossless.  Returns @p effective with that
/// inherited `"none"` dropped, so `PlanningOptionsLP::line_losses_mode_of`
/// falls back to the next layer (the run's own mode, else the default)
/// and the level gets the losses it declared.  A `line_losses_mode` the
/// level itself declares always wins — including an intentional `"none"`
/// (`use_line_losses = true` + `line_losses_mode = "none"` stays lossless
/// by design).
[[nodiscard]] auto resolve_inherited_line_loss_mode(
    const std::optional<ModelOptions>& level, ModelOptions effective)
    -> ModelOptions;

/// The warning logged for a repaired trap (see above): @p layer is the
/// level (or the cascade base) that declared `use_line_losses = true`.
[[nodiscard]] auto inherited_line_loss_mode_message(std::string_view layer)
    -> std::string;

}  // namespace gtopt
