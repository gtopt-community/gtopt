/**
 * @file      option_registry.hpp
 * @brief     Central option registry: JSON path and class of every option
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * First layer of the central option registry (#1103).  The defaults schema
 * (defaults_schema.hpp, the per-group `*_defaults.hpp` tables) already has
 * one `DefaultSpec` per option with a built-in default: section, key,
 * type, range, enum values, unit and doc.  This header adds, for each of
 * them:
 *
 * - its **JSON path** in the planning file (`[model] demand-fail-cost` ->
 *   `model_options.demand_fail_cost`), computed from (section, key);
 * - its **class** (`OptionClass`): `cosmetic` (logs, dumps, memory and
 *   pool tuning: never changes a result), `numerical` (solver / algorithm
 *   tuning: may change a result within tolerances), `model` (changes the
 *   optimisation problem) or `security` (trust / permission decisions).
 *   The class feeds the run-configuration signatures (`model_signature`,
 *   `result_signature`) and the secure-mode rules of #1103.
 *
 * The class of an option is the default class of its section unless the
 * override table below names it; every override must name an existing
 * spec (checked at compile time).
 *
 * `gtopt --options-registry-json` prints the registry (with the default
 * value read from the installed defaults file) as JSON, for the docs, the
 * options catalogue and the Python tools.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/defaults_schema.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/option_class.hpp>

namespace gtopt
{

/// JSON object of a defaults-file section in the planning `options`
/// (empty for `[planning]`: the top-level PlanningOptions fields).
[[nodiscard]] constexpr std::string_view option_section_json_group(
    std::string_view section) noexcept
{
  if (section == "model") {
    return "model_options";
  }
  if (section == "sddp") {
    return "sddp_options";
  }
  if (section == "cascade") {
    return "cascade_options";
  }
  if (section == "solver") {
    return "solver_options";
  }
  if (section == "sanity") {
    return "sanity_options";
  }
  return {};
}

/// Class of every option of a section unless overridden.
[[nodiscard]] constexpr OptionClass option_section_class(
    std::string_view section) noexcept
{
  if (section == "model" || section == "cascade" || section == "planning") {
    return OptionClass::model;
  }
  if (section == "sddp" || section == "solver") {
    return OptionClass::numerical;
  }
  return OptionClass::cosmetic;  // sanity
}

/// One per-option exception to `option_section_class`.
struct OptionDefaultClassOverride
{
  std::string_view section {};
  std::string_view key {};
  OptionClass cls {OptionClass::model};
};

// clang-format off
inline constexpr auto k_option_class_overrides = std::to_array<OptionDefaultClassOverride>({
    // [model]: encoding / scaling / checks that leave the problem unchanged
    {.section = "model", .key = "scale-objective", .cls = OptionClass::numerical},
    {.section = "model", .key = "auto-scale", .cls = OptionClass::numerical},
    {.section = "model", .key = "auto-scale-batteries", .cls = OptionClass::numerical},
    {.section = "model", .key = "auto-scale-storage", .cls = OptionClass::numerical},
    {.section = "model", .key = "energy-scale-mode", .cls = OptionClass::numerical},
    {.section = "model", .key = "scale-theta", .cls = OptionClass::numerical},
    {.section = "model", .key = "scale-loss-link", .cls = OptionClass::numerical},
    {.section = "model", .key = "power-scale-mode", .cls = OptionClass::numerical},
    {.section = "model", .key = "lp-reduction", .cls = OptionClass::numerical},
    {.section = "model", .key = "demand-fail-rhs-shift", .cls = OptionClass::numerical},
    {.section = "model", .key = "sos2-fallback", .cls = OptionClass::numerical},
    {.section = "model", .key = "ac-opf-tolerance", .cls = OptionClass::numerical},
    {.section = "model", .key = "ac-opf-max-iterations", .cls = OptionClass::numerical},
    {.section = "model", .key = "ac-opf-nlp-max-iterations", .cls = OptionClass::numerical},
    {.section = "model", .key = "ac-opf-nlp-linear-solver", .cls = OptionClass::numerical},
    {.section = "model", .key = "ac-opf-warm-start", .cls = OptionClass::numerical},
    {.section = "model", .key = "lp-label-style", .cls = OptionClass::cosmetic},
    {.section = "model", .key = "units-mode", .cls = OptionClass::cosmetic},
    {.section = "model", .key = "reserve-coupling", .cls = OptionClass::cosmetic},
    // [sddp]: output, dumps, memory and pool tuning
    {.section = "sddp", .key = "api-enabled", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "cut-directory", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "save-per-iteration", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "fcut-log", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "save-aperture-lp", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "aperture-failure-dump", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "aperture-failure-dump-max", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "aperture-fcut-dump-after", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "infeasibility-dump-after", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "infeasibility-dump-factor", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "infeasibility-dump-keep", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "infeasibility-dump-max-mb", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "infeasibility-dump-iis", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "cut-audit-oracle", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "release-after-alpha", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "share-cell-scales", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "free-solver-scratch", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "release-backends", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "low-memory-mode", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "memory-codec", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "memory-checksum", .cls = OptionClass::cosmetic},
    // Pools: cosmetic per the pending owner decision 2 of #1103 (proposal:
    // solver threads numerical, I/O and pool sizing cosmetic).
    {.section = "sddp", .key = "pool-cpu-factor", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "build-pool-cpu-factor", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "pool-memory-limit-mb", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "pool-max-process-swap-mb", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "pool-swap-growth-mb", .cls = OptionClass::cosmetic},
    {.section = "sddp", .key = "api-stop-auth", .cls = OptionClass::security},
    {.section = "sddp", .key = "api-status-mode", .cls = OptionClass::security},
    // [cascade]
    {.section = "cascade", .key = "write-level-outputs", .cls = OptionClass::cosmetic},
});
// clang-format on

namespace detail
{
[[nodiscard]] consteval bool option_class_overrides_valid()
{
  for (std::size_t i = 0; i < k_option_class_overrides.size(); ++i) {
    const auto& o = k_option_class_overrides[i];
    bool found = false;
    for (const auto& s : k_default_specs) {
      found = found || (s.section == o.section && s.key == o.key);
    }
    if (!found || option_section_class(o.section) == o.cls) {
      return false;  // unknown option, or an override that changes nothing
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (k_option_class_overrides[j].section == o.section
          && k_option_class_overrides[j].key == o.key)
      {
        return false;  // duplicate
      }
    }
  }
  return true;
}
}  // namespace detail

static_assert(detail::option_class_overrides_valid(),
              "k_option_class_overrides: unknown, duplicate or no-op entry");

/// Class of the option of @p spec.
[[nodiscard]] constexpr OptionClass option_class(
    const DefaultSpec& spec) noexcept
{
  for (const auto& o : k_option_class_overrides) {
    if (o.section == spec.section && o.key == spec.key) {
      return o.cls;
    }
  }
  return option_section_class(spec.section);
}

/// Options of the defaults file with no single member in the planning
/// `options` object: their JSON path is empty.
struct OptionNoJsonPath
{
  std::string_view section {};
  std::string_view key {};
};

// clang-format off
inline constexpr auto k_option_no_json_path = std::to_array<OptionNoJsonPath>({
    // [sddp]: CLI-only (`--sddp-cpu-factor`, `--memory-limit`, ...):
    // SddpOptions fields the JSON contract does not read.
    {.section = "sddp", .key = "max-iterations-level0"},
    {.section = "sddp", .key = "pool-cpu-factor"},
    {.section = "sddp", .key = "build-pool-cpu-factor"},
    {.section = "sddp", .key = "pool-memory-limit-mb"},
    // [cascade]: per level, `cascade_options.level_array.N.transition.*`.
    {.section = "cascade", .key = "inherit-optimality-cuts"},
    {.section = "cascade", .key = "inherit-feasibility-cuts"},
    {.section = "cascade", .key = "inherit-cuts-missing-key"},
});
// clang-format on

namespace detail
{
[[nodiscard]] consteval bool option_no_json_path_valid()
{
  for (std::size_t i = 0; i < k_option_no_json_path.size(); ++i) {
    const auto& o = k_option_no_json_path[i];
    bool found = false;
    for (const auto& s : k_default_specs) {
      found = found || (s.section == o.section && s.key == o.key);
    }
    if (!found) {
      return false;  // unknown option
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (k_option_no_json_path[j].section == o.section
          && k_option_no_json_path[j].key == o.key)
      {
        return false;  // duplicate
      }
    }
  }
  return true;
}
}  // namespace detail

static_assert(detail::option_no_json_path_valid(),
              "k_option_no_json_path: unknown or duplicate entry");

/// JSON path of the option of @p spec in the planning `options` object:
/// `<group>.<key in snake_case>`, or the bare snake_case key for
/// `[planning]`; empty for an option of `k_option_no_json_path` (no
/// single planning-file member: CLI-only or per cascade level).
[[nodiscard]] std::string option_json_path(const DefaultSpec& spec);

/// One entry of `gtopt --options-registry-json`.
struct OptionRegistryEntry
{
  std::string section {};
  std::string key {};
  std::string json_path {};
  std::string type {};  ///< default_type_name()
  std::string cls {};  ///< OptionClass name
  std::string default_value {};  ///< text of the defaults-file entry
  std::optional<double> min {};  ///< unset: unbounded below
  std::optional<double> max {};  ///< unset: unbounded above
  bool min_open {false};
  bool max_open {false};
  std::vector<std::string> choices {};  ///< enum names (enumeration only)
  std::string unit {};
  std::string doc {};
};

/// The whole registry.
struct OptionRegistry
{
  int schema_version {k_defaults_schema_version};
  std::string defaults_sha256 {};
  std::vector<OptionRegistryEntry> options {};
};

/// Build the registry from the loaded defaults table (one entry per spec,
/// in schema order).
[[nodiscard]] OptionRegistry make_option_registry(const DefaultsTable& table);

/// The registry as JSON text (daw_json).
[[nodiscard]] std::string option_registry_to_json(
    const OptionRegistry& registry);

}  // namespace gtopt
