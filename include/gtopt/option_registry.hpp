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

/// One defaults-file section and its JSON object.
struct OptionSectionGroup
{
  std::string_view section {};
  std::string_view group {};
};

// clang-format off
inline constexpr auto k_option_section_groups = std::to_array<OptionSectionGroup>({
    {.section = "gas", .group = "gas_options"},
    {.section = "input", .group = "input_options"},
    {.section = "integrity", .group = "integrity_options"},
    {.section = "reserve-market", .group = "reserve_market_options"},
    {.section = "sanity", .group = "sanity_options"},
    {.section = "sanity.pampl-limits", .group = "sanity_options.pampl_limits"},
    {.section = "lp-matrix", .group = "lp_matrix_options"},
    {.section = "lp-matrix.validation", .group = "lp_matrix_options.validation"},
    {.section = "monolithic", .group = "monolithic_options"},
    {.section = "monolithic.mip-start", .group = "monolithic_options.mip_start"},
    {.section = "monolithic.mip-start.relax", .group = "monolithic_options.mip_start.relax"},
    {.section = "monolithic.mip-start.round", .group = "monolithic_options.mip_start.round"},
    {.section = "monolithic.mip-start.domain-rules", .group = "monolithic_options.mip_start.domain_rules"},
    {.section = "monolithic.mip-start.domain-rules.peak-injection", .group = "monolithic_options.mip_start.domain_rules.peak_injection"},
    {.section = "monolithic.mip-start.domain-rules.peak-injection.peak-window", .group = "monolithic_options.mip_start.domain_rules.peak_injection.peak_window"},
    {.section = "monolithic.mip-start.domain-rules.peak-injection.solar-window", .group = "monolithic_options.mip_start.domain_rules.peak_injection.solar_window"},
    {.section = "monolithic.mip-start.dive", .group = "monolithic_options.mip_start.dive"},
    {.section = "monolithic.mip-start.scip-repair", .group = "monolithic_options.mip_start.scip_repair"},
    {.section = "monolithic.mip-start.unserved-guard", .group = "monolithic_options.mip_start.unserved_guard"},
    {.section = "monolithic.mip-start.unserved-check", .group = "monolithic_options.mip_start.unserved_check"},
    {.section = "monolithic.mip-start.inject", .group = "monolithic_options.mip_start.inject"},
    {.section = "monolithic.mip-start.skip-proven", .group = "monolithic_options.mip_start.skip_proven"},
    {.section = "cascade", .group = "cascade_options"},
    {.section = "sddp", .group = "sddp_options"},
    {.section = "solver", .group = "solver_options"},
    {.section = "model", .group = "model_options"},
});
// clang-format on

/// JSON object of a defaults-file section in the planning `options`
/// (dotted for a nested object).  Empty for `[planning]` (the top-level
/// PlanningOptions fields) and for the two sections that are not in
/// `options`: `[future-cost]` (FutureCost elements) and `[simulation]`.
[[nodiscard]] constexpr std::string_view option_section_json_group(
    std::string_view section) noexcept
{
  for (const auto& g : k_option_section_groups) {
    if (g.section == section) {
      return g.group;
    }
  }
  return {};
}

/// Class of every option of a section unless overridden.
[[nodiscard]] constexpr OptionClass option_section_class(
    std::string_view section) noexcept
{
  if (section == "sddp" || section == "solver" || section == "lp-matrix") {
    return OptionClass::numerical;
  }
  if (section == "integrity") {
    return OptionClass::security;
  }
  if (section.starts_with("sanity") || section == "lp-matrix.validation"
      || section == "simulation")  // checks and warnings only
  {
    return OptionClass::cosmetic;
  }
  return OptionClass::model;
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
    // [planning]: files, output and logs
    {.section = "planning", .key = "input-directory", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "input-format", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-directory", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-format", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-compression", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-compression-level", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "use-uid-fname", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-round-decimals", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-drop-rounded-zeros", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-write-empty", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-mantissa-bits", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-partition", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-buffer-cells", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-row-group-rows", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-key-encoding", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-value-encoding", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-probe-overlap", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-flush-parallel", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-fsync", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-preflight", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-min-free-mb", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "keep-partial-outputs", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-anonymous-staging", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-usage-metrics", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-dense-integer", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "output-dense-continuous", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "signal-handling", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "time-limits-count-suspended", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "lp-debug", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "lp-error", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "lp-only", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "lp-fingerprint", .cls = OptionClass::cosmetic},
    {.section = "planning", .key = "lp-scales", .cls = OptionClass::numerical},
    // threads, memory and file layout
    {.section = "model", .key = "uc-nonchronological-data", .cls = OptionClass::cosmetic},
    {.section = "model", .key = "ac-check-threads", .cls = OptionClass::cosmetic},
    {.section = "model", .key = "ldf-ac-threads", .cls = OptionClass::cosmetic},
    {.section = "input", .key = "long-index-build", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "compute-stats", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "label-meta-without-names", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "share-label-meta", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "deferred-label-check", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "drop-element-collections", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "output-plan-max-cells", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "output-plan-storage", .cls = OptionClass::cosmetic},
    {.section = "lp-matrix", .key = "aperture-resident-collections", .cls = OptionClass::cosmetic},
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
    {.section = "cascade", .key = "demand-loss-estimate"},
    {.section = "cascade", .key = "demand-loss-scale"},
    {.section = "cascade", .key = "inherit-cuts-key-match"},
    {.section = "cascade", .key = "inherit-cuts-key-mismatch"},
    {.section = "cascade", .key = "inherit-cuts-lb-failed"},
    {.section = "cascade", .key = "inherit-cuts-lb-tol"},
    {.section = "cascade", .key = "inherit-cuts-max-loss"},
    // Code rules with a value of their own (no field of the same name).
    {.section = "sddp", .key = "pass-algorithm"},
    {.section = "sddp", .key = "pass-threads"},
    {.section = "sddp", .key = "pass-scaling"},
    {.section = "reserve-market", .key = "raw-invalid-rows-confidential"},
    {.section = "monolithic", .key = "barrier-solver"},
    // Not in `options`: FutureCost elements and `simulation`.
    {.section = "future-cost", .key = "mode"},
    {.section = "future-cost", .key = "sharing"},
    {.section = "future-cost", .key = "iteration-limit"},
    {.section = "future-cost", .key = "cut-filter"},
    {.section = "future-cost", .key = "missing-cut-var-mode"},
    {.section = "future-cost", .key = "valuation"},
    {.section = "future-cost", .key = "mean-shift"},
    {.section = "future-cost", .key = "single-cut-equality"},
    {.section = "future-cost", .key = "use-user-alpha"},
    {.section = "future-cost", .key = "cut-splice"},
    {.section = "future-cost", .key = "cut-missing-state"},
    {.section = "future-cost", .key = "cut-target-discount"},
    {.section = "future-cost", .key = "load-feasibility-cuts"},
    {.section = "simulation", .key = "kappa-warning"},
    {.section = "simulation", .key = "kappa-threshold"},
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
