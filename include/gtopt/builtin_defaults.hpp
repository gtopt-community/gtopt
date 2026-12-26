/**
 * @file      builtin_defaults.hpp
 * @brief     Built-in option defaults read from the installed defaults file
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every built-in option default is a value of
 * `<prefix>/share/gtopt/gtopt-defaults.conf`, not a literal
 * in the code.  The C++ names (`PlanningOptionsLP::default_sddp_max_iterations`
 * and friends) are `DefaultRef<T>` handles: a compile-time checked
 * (section, key) reference into the schema (defaults_schema.hpp) whose
 * value is read from the file the first time any default is used.
 *
 * Precedence for users is unchanged: CLI > `--set` > planning JSON >
 * `.gtopt.conf` > defaults file.  The defaults file is the bottom layer
 * and is never replaced by `.gtopt.conf`.
 *
 * ### Where the file is read from
 * Only from a path fixed when gtopt is built and installed:
 * 1. `<dir of the running executable>/<k_defaults_install_relpath>`
 *    (`../share/gtopt/gtopt-defaults.conf` for the standard layout);
 * 2. in a build tree only (the executable lies under the build directory),
 *    the build tree's copy `<build>/share/gtopt/gtopt-defaults.conf`.
 *
 * Never from the current directory, the case directory or an environment
 * variable.  The one exception is the test hook `GTOPT_TEST_DEFAULTS_FILE`,
 * honoured only when the `GTOPT_TEST_*` hooks are compiled in (not in
 * Release / MinSizeRel, see process_util.hpp `test_hooks_enabled()`).
 *
 * ### Integrity
 * The build embeds the SHA-256 of the file and refuses a file whose hash
 * differs.  Development escape (test-hook builds only):
 * `GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1` turns the mismatch into a
 * warning.  A file or directory writable by "others" is refused too.
 *
 * ### Failure
 * A missing, unreadable or invalid file is a fatal error naming the path,
 * the line and the key.  There is no fallback to compiled-in values.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/cascade_options_defaults.hpp>
#include <gtopt/defaults_schema.hpp>
#include <gtopt/future_cost_defaults.hpp>
#include <gtopt/gas_options_defaults.hpp>
#include <gtopt/input_options_defaults.hpp>
#include <gtopt/integrity_options_defaults.hpp>
#include <gtopt/lp_matrix_options_defaults.hpp>
#include <gtopt/model_options_defaults.hpp>
#include <gtopt/monolithic_options_defaults.hpp>
#include <gtopt/planning_options_defaults.hpp>
#include <gtopt/reserve_market_options_defaults.hpp>
#include <gtopt/sanity_options_defaults.hpp>
#include <gtopt/sddp_options_defaults.hpp>
#include <gtopt/simulation_defaults.hpp>
#include <gtopt/solver_options_defaults.hpp>

namespace gtopt
{

namespace detail
{
template<std::size_t... N>
[[nodiscard]] consteval auto join_default_specs(
    const std::array<DefaultSpec, N>&... tables)
{
  std::array<DefaultSpec, (N + ... + 0)> out {};
  std::size_t i = 0;
  (
      [&]
      {
        for (const auto& s : tables) {
          out[i++] = s;
        }
      }(),
      ...);
  return out;
}
}  // namespace detail

/// The complete schema: one spec per entry of the defaults file.
inline constexpr auto k_default_specs =
    detail::join_default_specs(k_planning_default_specs,
                               k_model_default_specs,
                               k_sddp_default_specs,
                               k_cascade_default_specs,
                               k_solver_default_specs,
                               k_monolithic_default_specs,
                               k_lp_matrix_default_specs,
                               k_sanity_default_specs,
                               k_input_default_specs,
                               k_integrity_default_specs,
                               k_gas_default_specs,
                               k_reserve_market_default_specs,
                               k_future_cost_default_specs,
                               k_simulation_default_specs);

/// Where a loaded defaults file came from.
enum class DefaultsSource : std::uint8_t
{
  install,  ///< `<exe>/../share/gtopt/gtopt-defaults.conf`
  build_tree,  ///< the build tree's copy (executable inside the build dir)
  test_override,  ///< `GTOPT_TEST_DEFAULTS_FILE` (test-hook builds only)
  explicit_path,  ///< load_defaults_file() called directly (tests, tools)
};

[[nodiscard]] constexpr std::string_view defaults_source_name(
    DefaultsSource s) noexcept
{
  switch (s) {
    case DefaultsSource::install:
      return "install";
    case DefaultsSource::build_tree:
      return "build_tree";
    case DefaultsSource::test_override:
      return "test_override";
    case DefaultsSource::explicit_path:
      return "explicit_path";
  }
  return "unknown";
}

/// Typed value of one entry (enums hold their underlying value).
using DefaultValue = std::variant<bool, std::int64_t, double, std::string>;

/// How to check the file while loading it.
struct DefaultsLoadOptions
{
  /// Expected SHA-256 (64 lowercase hex); unset = do not check.
  std::optional<std::string> expected_sha256 {};
  /// A hash mismatch is a warning instead of an error.
  bool allow_hash_mismatch {false};
  DefaultsSource source {DefaultsSource::explicit_path};
};

/// A validated defaults file.
class DefaultsTable
{
public:
  DefaultsTable() = default;

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return m_path_;
  }
  [[nodiscard]] const std::string& sha256() const noexcept { return m_sha256_; }
  [[nodiscard]] int schema_version() const noexcept
  {
    return m_schema_version_;
  }
  [[nodiscard]] DefaultsSource source() const noexcept { return m_source_; }
  /// True when the hash was checked and matched.
  [[nodiscard]] bool hash_verified() const noexcept { return m_hash_verified_; }
  [[nodiscard]] std::span<const DefaultSpec> specs() const noexcept
  {
    return m_specs_;
  }
  [[nodiscard]] std::size_t size() const noexcept { return m_values_.size(); }

  [[nodiscard]] const DefaultValue& value(std::size_t index) const
  {
    return m_values_.at(index);
  }
  /// The value as written in the file.
  [[nodiscard]] const std::string& text(std::size_t index) const
  {
    return m_texts_.at(index);
  }
  /// Index of (section, key), or nullopt.
  [[nodiscard]] std::optional<std::size_t> find(std::string_view section,
                                                std::string_view key) const;

private:
  friend std::expected<DefaultsTable, std::string> load_defaults_file(
      const std::filesystem::path& path,
      const DefaultsLoadOptions& options,
      std::span<const DefaultSpec> specs);

  std::filesystem::path m_path_ {};
  std::string m_sha256_ {};
  int m_schema_version_ {0};
  DefaultsSource m_source_ {DefaultsSource::explicit_path};
  bool m_hash_verified_ {false};
  std::span<const DefaultSpec> m_specs_ {};
  std::vector<DefaultValue> m_values_ {};
  std::vector<std::string> m_texts_ {};
};

/**
 * @brief Read and validate a defaults file against @p specs.
 *
 * Errors (each names the path and, where there is one, the line and the
 * key): file missing / unreadable, a line that is not INI, a duplicate
 * key, a missing or wrong `[defaults] schema-version`, a section or key
 * without a spec, a spec without an entry, a wrong type, a value out of
 * range, an unknown enum name, a hash mismatch (unless allowed), and a
 * file or directory writable by "others".
 */
[[nodiscard]] std::expected<DefaultsTable, std::string> load_defaults_file(
    const std::filesystem::path& path,
    const DefaultsLoadOptions& options = {},
    std::span<const DefaultSpec> specs = k_default_specs);

/// A located defaults file.
struct DefaultsLocation
{
  std::filesystem::path path {};
  DefaultsSource source {DefaultsSource::install};
};

/**
 * @brief Find the defaults file of an executable living in @p exe_dir.
 *
 * Pure function of its arguments (no environment, no cwd): @p build_file
 * when @p exe_dir lies under @p build_root and @p build_file exists (an
 * executable inside its own build tree), else the install path
 * `<exe_dir>/<install_relpath>` when it exists.  Otherwise an error
 * naming the install path that was expected.
 */
[[nodiscard]] std::expected<DefaultsLocation, std::string> locate_defaults_file(
    const std::filesystem::path& exe_dir,
    const std::filesystem::path& install_relpath,
    const std::filesystem::path& build_root,
    const std::filesystem::path& build_file);

/// The SHA-256 of the defaults file this binary was built with.
[[nodiscard]] std::string_view embedded_defaults_sha256() noexcept;

/**
 * @brief Load the process-wide defaults (once) and report errors.
 *
 * Applies the location rules, the hash check and the test hooks described
 * in the file comment.  The result is cached: later calls return the same
 * table or the same error.  gtopt_main calls it first so that a bad file
 * ends the run with a clean message and exit code.
 */
[[nodiscard]] const std::expected<DefaultsTable, std::string>&
try_builtin_defaults();

/// The process-wide defaults.  A load error is fatal: the message is
/// written to stderr and the process exits with status 2.
[[nodiscard]] const DefaultsTable& builtin_defaults() noexcept;

namespace detail
{
[[noreturn]] void defaults_type_error(std::size_t index,
                                      std::string_view expected) noexcept;

[[nodiscard]] consteval std::size_t find_default_spec(std::string_view section,
                                                      std::string_view key)
{
  for (std::size_t i = 0; i < k_default_specs.size(); ++i) {
    if (k_default_specs[i].section == section && k_default_specs[i].key == key)
    {
      return i;
    }
  }
  // Not a constant expression: a DefaultRef naming an entry that is not
  // in the schema fails to compile here.
  throw "DefaultRef: (section, key) is not in k_default_specs";
}

template<typename T>
[[nodiscard]] consteval bool default_type_matches(const DefaultSpec& spec)
{
  if constexpr (std::is_same_v<T, bool>) {
    return spec.type == DefaultType::boolean;
  } else if constexpr (std::is_enum_v<T>) {
    if constexpr (NamedEnum<T>) {
      return spec.type == DefaultType::enumeration
          && spec.parse_enum == &detail::parse_default_enum<T>;
    } else {
      return false;
    }
  } else if constexpr (std::is_integral_v<T>) {
    return spec.type == DefaultType::integer;
  } else if constexpr (std::is_floating_point_v<T>) {
    return spec.type == DefaultType::real;
  } else if constexpr (std::is_same_v<T, std::string>) {
    return spec.type == DefaultType::string;
  } else {
    return false;
  }
}
}  // namespace detail

/**
 * @brief Compile-time checked handle to one built-in default.
 *
 * `DefaultRef<int> {"sddp", "max-iterations"}` fails to compile when the
 * schema has no such entry or the entry is not an integer.  Converting
 * the handle to `T` reads the value from the process-wide defaults
 * (builtin_defaults()), so `opt.value_or(default_x)` keeps working.
 */
template<typename T>
class DefaultRef
{
public:
  consteval DefaultRef(std::string_view section, std::string_view key)
      : m_index_ {detail::find_default_spec(section, key)}
  {
    if (!detail::default_type_matches<T>(k_default_specs[m_index_])) {
      throw "DefaultRef: C++ type does not match the schema entry";
    }
  }

  [[nodiscard]] T value() const noexcept
  {
    const auto& v = builtin_defaults().value(m_index_);
    if constexpr (std::is_same_v<T, bool>) {
      if (const auto* b = std::get_if<bool>(&v)) {
        return *b;
      }
    } else if constexpr (std::is_enum_v<T>) {
      if (const auto* i = std::get_if<std::int64_t>(&v)) {
        return static_cast<T>(*i);
      }
    } else if constexpr (std::is_integral_v<T>) {
      if (const auto* i = std::get_if<std::int64_t>(&v)) {
        return static_cast<T>(*i);
      }
    } else if constexpr (std::is_floating_point_v<T>) {
      if (const auto* d = std::get_if<double>(&v)) {
        return static_cast<T>(*d);
      }
    } else {
      if (const auto* s = std::get_if<std::string>(&v)) {
        return *s;
      }
    }
    detail::defaults_type_error(m_index_, typeid_name());
  }

  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  [[nodiscard]] operator T() const noexcept { return value(); }

  [[nodiscard]] constexpr const DefaultSpec& spec() const noexcept
  {
    return k_default_specs[m_index_];
  }
  [[nodiscard]] constexpr std::size_t index() const noexcept
  {
    return m_index_;
  }

private:
  [[nodiscard]] static constexpr std::string_view typeid_name() noexcept
  {
    if constexpr (std::is_same_v<T, bool>) {
      return "boolean";
    } else if constexpr (std::is_enum_v<T> || std::is_integral_v<T>) {
      return "integer";
    } else if constexpr (std::is_floating_point_v<T>) {
      return "real";
    } else {
      return "string";
    }
  }

  std::size_t m_index_;
};

}  // namespace gtopt

/// `std::format("{:.6g}", default_x)` formats the loaded value, with the
/// format spec of the underlying type.
template<typename T>
struct std::formatter<gtopt::DefaultRef<T>> : std::formatter<T>
{
  auto format(const gtopt::DefaultRef<T>& ref, std::format_context& ctx) const
  {
    return std::formatter<T>::format(ref.value(), ctx);
  }
};
