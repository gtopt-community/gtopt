/**
 * @file      defaults_schema.hpp
 * @brief     Schema of the built-in option defaults file
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The value of every built-in option default lives in one INI file,
 * `share/gtopt/gtopt-defaults.conf` (same dialect as `.gtopt.conf`, see
 * config_file.hpp), installed to `<prefix>/share/gtopt/`.  INI cannot say
 * what a value may be, so each entry of the file is described here by a
 * `DefaultSpec`: section, key, type, numeric range, enum values (taken
 * from the option's `NamedEnum`), unit and a one-line doc.  The loader
 * (builtin_defaults.hpp) validates the file against the specs; a file
 * entry without a spec, a spec without a file entry, a wrong type, a value
 * out of range or an unknown enum name are fatal errors.
 *
 * The specs of each option group sit next to that group's option
 * definitions (`model_options_defaults.hpp`, `sddp_options_defaults.hpp`,
 * ...); this header only holds the types and the spec constructors.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Version of the defaults-file schema.  Bump it when the meaning of an
/// existing entry changes (not when entries are added or removed: the
/// key sets are checked exactly anyway).  The file states it in
/// `[defaults] schema-version`.
inline constexpr int k_defaults_schema_version = 1;

/// Value type of one defaults-file entry.
enum class DefaultType : std::uint8_t
{
  boolean,  ///< true / false (also yes / no / 1 / 0, as in .gtopt.conf)
  integer,  ///< decimal integer, optional range
  real,  ///< finite floating-point number, optional range
  string,  ///< free text (may be empty only when allowed)
  enumeration,  ///< canonical name of a NamedEnum value
};

[[nodiscard]] constexpr std::string_view default_type_name(
    DefaultType t) noexcept
{
  switch (t) {
    case DefaultType::boolean:
      return "boolean";
    case DefaultType::integer:
      return "integer";
    case DefaultType::real:
      return "real";
    case DefaultType::string:
      return "string";
    case DefaultType::enumeration:
      return "enum";
  }
  return "unknown";
}

/// Parse a canonical enum name into its underlying value.
using DefaultEnumParser = std::optional<std::int64_t> (*)(std::string_view);
/// The accepted enum names, comma separated (for error messages / docs).
using DefaultEnumChoices = std::string (*)();

/// Description of one entry of the defaults file.
struct DefaultSpec
{
  std::string_view section {};
  std::string_view key {};  ///< kebab-case JSON field name of the group
  DefaultType type {DefaultType::string};
  double min {-std::numeric_limits<double>::infinity()};
  double max {std::numeric_limits<double>::infinity()};
  bool min_open {false};  ///< `min` itself is excluded
  bool max_open {false};  ///< `max` itself is excluded
  bool allow_empty {false};  ///< string: the empty value is valid
  /// The range checks the defaults file only.  A user value outside it is
  /// judged by the option's own code (clamp, error or special meaning),
  /// not by check_option_ranges() (validate_option_ranges.hpp).
  bool file_only {false};
  /// string: the accepted values, ", "-separated (empty = free text)
  std::string_view choices {};
  std::string_view unit {};
  std::string_view doc {};
  DefaultEnumParser parse_enum {nullptr};
  DefaultEnumChoices enum_choices {nullptr};
};

/// Numeric range of an integer / real entry.  `open` excludes the bound.
struct DefaultRange
{
  double min {-std::numeric_limits<double>::infinity()};
  double max {std::numeric_limits<double>::infinity()};
  bool min_open {false};
  bool max_open {false};
  bool file_only {false};  ///< see DefaultSpec::file_only
};

namespace defaults_range
{
inline constexpr DefaultRange any {};
inline constexpr DefaultRange non_negative {.min = 0.0};
inline constexpr DefaultRange positive {.min = 0.0, .min_open = true};
inline constexpr DefaultRange unit_interval {.min = 0.0, .max = 1.0};
[[nodiscard]] constexpr DefaultRange at_least(double lo) noexcept
{
  return {.min = lo};
}
[[nodiscard]] constexpr DefaultRange between(double lo, double hi) noexcept
{
  return {.min = lo, .max = hi};
}
/// @p r for the defaults file only (DefaultSpec::file_only).
[[nodiscard]] constexpr DefaultRange file_only(DefaultRange r) noexcept
{
  r.file_only = true;
  return r;
}
}  // namespace defaults_range

namespace detail
{
template<NamedEnum E>
[[nodiscard]] std::optional<std::int64_t> parse_default_enum(
    std::string_view name)
{
  // Canonical names only (no aliases, exact case): the file is the
  // reference spelling of every default.
  for (const auto& e : enum_entries(
           E {}))  // NOLINT(bugprone-invalid-enum-default-initialization)
  {
    if (!e.is_alias && e.name == name) {
      return static_cast<std::int64_t>(std::to_underlying(e.value));
    }
  }
  return std::nullopt;
}

template<NamedEnum E>
[[nodiscard]] std::string default_enum_choices()
{
  std::string out;
  for (const auto& e : enum_entries(
           E {}))  // NOLINT(bugprone-invalid-enum-default-initialization)
  {
    if (e.is_alias) {
      continue;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += e.name;
  }
  return out;
}
}  // namespace detail

/// Spec constructors, used by the per-group `*_defaults.hpp` tables.
namespace defaults_spec
{
[[nodiscard]] consteval DefaultSpec boolean(std::string_view section,
                                            std::string_view key,
                                            std::string_view doc)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::boolean,
      .doc = doc,
  };
}

[[nodiscard]] consteval DefaultSpec integer(std::string_view section,
                                            std::string_view key,
                                            DefaultRange range,
                                            std::string_view unit,
                                            std::string_view doc)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::integer,
      .min = range.min,
      .max = range.max,
      .min_open = range.min_open,
      .max_open = range.max_open,
      .file_only = range.file_only,
      .unit = unit,
      .doc = doc,
  };
}

[[nodiscard]] consteval DefaultSpec real(std::string_view section,
                                         std::string_view key,
                                         DefaultRange range,
                                         std::string_view unit,
                                         std::string_view doc)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::real,
      .min = range.min,
      .max = range.max,
      .min_open = range.min_open,
      .max_open = range.max_open,
      .file_only = range.file_only,
      .unit = unit,
      .doc = doc,
  };
}

[[nodiscard]] consteval DefaultSpec string(std::string_view section,
                                           std::string_view key,
                                           std::string_view doc,
                                           bool allow_empty = false)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::string,
      .allow_empty = allow_empty,
      .doc = doc,
  };
}

/// Text option with a fixed list of values that has no NamedEnum: the
/// option is an `OptName` its own code compares by name.  @p choices is
/// the ", "-separated list of canonical names.
[[nodiscard]] consteval DefaultSpec choice(std::string_view section,
                                           std::string_view key,
                                           std::string_view choices,
                                           std::string_view doc)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::string,
      .choices = choices,
      .doc = doc,
  };
}

template<NamedEnum E>
[[nodiscard]] consteval DefaultSpec enumeration(std::string_view section,
                                                std::string_view key,
                                                std::string_view doc)
{
  return {
      .section = section,
      .key = key,
      .type = DefaultType::enumeration,
      .doc = doc,
      .parse_enum = &detail::parse_default_enum<E>,
      .enum_choices = &detail::default_enum_choices<E>,
  };
}
}  // namespace defaults_spec

}  // namespace gtopt
