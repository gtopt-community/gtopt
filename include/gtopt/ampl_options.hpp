/**
 * @file      ampl_options.hpp
 * @brief     Run-time PAMPL options `ampl.<module>.<param>`
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `.pampl` file declares its module once (`module conv_laja;`) and its
 * overridable params with an AMPL `default`:
 *
 * ```text
 * module conv_laja;
 * param costo_ahorro_tucap >= 0, default 50 "Tucapel savings cost";
 * param vol_max = 5582;            # fixed data: not an option
 * ```
 *
 * The value of `conv_laja.costo_ahorro_tucap` then comes from, lowest
 * precedence first: the PAMPL default, the planning JSON
 * (`options.ampl = {"conv_laja": {"costo_ahorro_tucap": 100}}`), the
 * command line (`--set ampl.conv_laja.costo_ahorro_tucap=100`) and a
 * cascade level (`cascade_options.level_array[i].ampl`, that level only).
 *
 * The global map (JSON + `--set`) is final before the PAMPL files are
 * parsed: the parser substitutes it for the default, so it also reaches
 * the values folded at parse time (penalties, params defined from params,
 * rhs lists).  A level map is applied to the level's copy of the system:
 * it reaches only the uses resolved when the LP is built, and a level
 * override of a folded param is an error naming the use.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/user_param.hpp>

namespace gtopt
{

struct System;

/// param -> value of one module.
using AmplModuleValues = std::map<Name, Real>;
/// module -> param -> value (`options.ampl`, `CascadeLevel::ampl`).
using AmplOptionMap = std::map<Name, AmplModuleValues>;
using OptAmplOptions = std::optional<AmplOptionMap>;

/// Merge @p src onto @p dst key by key (a value of @p src wins).
inline void merge_ampl_options(OptAmplOptions& dst, OptAmplOptions src)
{
  if (!src.has_value()) {
    return;
  }
  if (!dst.has_value()) {
    dst = std::move(src);
    return;
  }
  for (auto& [module, values] : *src) {
    auto& target = (*dst)[module];
    for (auto& [param, value] : values) {
      target.insert_or_assign(param, value);
    }
  }
}

/// `<module>.<param>`: the stored name of a param of a module.
[[nodiscard]] std::string ampl_qualified_name(std::string_view module,
                                              std::string_view param);

/// The bare name of a param (its name without the `<module>.` prefix).
[[nodiscard]] std::string_view ampl_bare_name(const UserParam& param) noexcept;

/// The error text when @p value is outside the declared domain of the
/// option @p param (`>= a`, `<= b`, `binary`, `integer`); nullopt when it
/// is inside.
[[nodiscard]] std::optional<std::string> ampl_option_domain_error(
    const UserParam& param, double value);

/// The `<module>.<param>` keys that `--set` arguments write under
/// `ampl.` (also `options.ampl.` / `planning_options.ampl.`).
[[nodiscard]] std::vector<std::string> ampl_keys_of_set_options(
    std::span<const std::string> set_options);

/// After every PAMPL file is loaded: check the global map @p ampl against
/// the declared options of @p system, apply a value the parser could not
/// apply (a JSON user_param), record the source of every option
/// (`default`, `json`, `cli` for a key in @p cli_keys) and log one INFO
/// line per option.  Errors: an unknown module or param (with the nearest
/// declared options), a fixed param, a value outside the declared domain.
[[nodiscard]] std::expected<void, std::string> check_ampl_options(
    System& system,
    const OptAmplOptions& ampl,
    std::span<const std::string> cli_keys = {});

/// Apply a cascade level's map to the level's copy @p level_system.
/// @p full_system is the case before the level's file filter: a key whose
/// module only the filter dropped is a warning, not an error.  Errors: an
/// unknown key, a fixed param, a value outside the domain, a param folded
/// at parse time (the message names the use).  Returns the number of
/// options set.
[[nodiscard]] std::expected<std::size_t, std::string> apply_level_ampl_options(
    System& level_system,
    const System& full_system,
    const AmplOptionMap& level_ampl,
    std::string_view level_name);

/// One declared option (`--list-ampl-options`).
struct AmplOptionInfo
{
  Name module {};
  Name name {};
  OptReal default_value {};
  OptReal value {};
  OptReal lower {};
  OptReal upper {};
  OptName domain {};
  OptName doc {};
  OptName source {};
  std::vector<Name> folded {};
};

/// Every declared option of @p system, sorted by module then name.
[[nodiscard]] std::vector<AmplOptionInfo> list_ampl_options(
    const System& system);

/// A text table of @p options (`--list-ampl-options`).
[[nodiscard]] std::string format_ampl_options(
    std::span<const AmplOptionInfo> options);

}  // namespace gtopt
