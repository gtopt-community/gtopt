/**
 * @file      builtin_defaults.cpp
 * @brief     Loader and validator of the built-in option defaults file
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/config_file.hpp>
#include <gtopt/defaults_file_hash.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/file_security.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sha256.hpp>

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

constexpr std::string_view k_meta_section = "defaults";
constexpr std::string_view k_meta_schema_key = "schema-version";

[[nodiscard]] bool others_can_write(const fs::path& p) noexcept
{
  return platform::others_can_write(p);
}

template<typename T>
[[nodiscard]] std::optional<T> defaults_parse_number(std::string_view text)
{
  if (text.empty()) {
    return std::nullopt;
  }
  if (text.front() == '+') {
    text.remove_prefix(1);
  }
  T value {};
  const std::string buf {text};  // owned, so data() is NUL-terminated
  const auto* const end = buf.data() + buf.size();
  const auto [ptr, ec] = std::from_chars(buf.data(), end, value);
  if (ec != std::errc {} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

[[nodiscard]] std::string range_text(const DefaultSpec& s)
{
  const auto lo =
      std::isinf(s.min) ? std::string {"-inf"} : std::format("{}", s.min);
  const auto hi =
      std::isinf(s.max) ? std::string {"inf"} : std::format("{}", s.max);
  return std::format(
      "{}{}, {}{}", s.min_open ? '(' : '[', lo, hi, s.max_open ? ')' : ']');
}

[[nodiscard]] bool spec_in_range(const DefaultSpec& s, double v) noexcept
{
  if (s.min_open ? !(v > s.min) : !(v >= s.min)) {
    return false;
  }
  return s.max_open ? v < s.max : v <= s.max;
}

/// True when @p name is one of the ", "-separated @p choices.
[[nodiscard]] bool is_default_choice(std::string_view choices,
                                     std::string_view name) noexcept
{
  constexpr std::string_view sep {", "};
  while (!choices.empty()) {
    const auto cut = choices.find(sep);
    if (choices.substr(0, cut) == name) {
      return true;
    }
    if (cut == std::string_view::npos) {
      return false;
    }
    choices.remove_prefix(cut + sep.size());
  }
  return false;
}

/// Parse @p text as the value of @p spec; error text on failure.
[[nodiscard]] std::expected<DefaultValue, std::string> parse_value(
    const DefaultSpec& spec, const std::string& text)
{
  switch (spec.type) {
    case DefaultType::boolean:
      if (text == "true" || text == "yes" || text == "1") {
        return DefaultValue {true};
      }
      if (text == "false" || text == "no" || text == "0") {
        return DefaultValue {false};
      }
      return std::unexpected(
          std::format("'{}' is not a boolean (true/false/yes/no/1/0)", text));

    case DefaultType::integer: {
      const auto v = defaults_parse_number<std::int64_t>(text);
      if (!v) {
        return std::unexpected(std::format("'{}' is not an integer", text));
      }
      if (!spec_in_range(spec, static_cast<double>(*v))) {
        return std::unexpected(
            std::format("{} is out of range {}", text, range_text(spec)));
      }
      return DefaultValue {*v};
    }

    case DefaultType::real: {
      const auto v = defaults_parse_number<double>(text);
      if (!v || !std::isfinite(*v)) {
        return std::unexpected(
            std::format("'{}' is not a finite number", text));
      }
      if (!spec_in_range(spec, *v)) {
        return std::unexpected(
            std::format("{} is out of range {}", text, range_text(spec)));
      }
      return DefaultValue {*v};
    }

    case DefaultType::string:
      if (text.empty() && !spec.allow_empty) {
        return std::unexpected(std::string {"empty value"});
      }
      if (!spec.choices.empty() && !is_default_choice(spec.choices, text)) {
        return std::unexpected(
            std::format("'{}' is not one of: {}", text, spec.choices));
      }
      return DefaultValue {text};

    case DefaultType::enumeration: {
      const auto v = spec.parse_enum != nullptr
          ? spec.parse_enum(text)
          : std::optional<std::int64_t> {};
      if (!v) {
        return std::unexpected(std::format("'{}' is not one of: {}",
                                           text,
                                           spec.enum_choices != nullptr
                                               ? spec.enum_choices()
                                               : std::string {}));
      }
      return DefaultValue {*v};
    }
  }
  return std::unexpected(std::string {"unknown schema type"});
}

[[nodiscard]] bool env_flag(const char* name) noexcept
{
  const char* const v = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  return v != nullptr && std::string_view {v} == "1";
}

}  // namespace

std::optional<std::size_t> DefaultsTable::find(std::string_view section,
                                               std::string_view key) const
{
  for (std::size_t i = 0; i < m_specs_.size(); ++i) {
    if (m_specs_[i].section == section && m_specs_[i].key == key) {
      return i;
    }
  }
  return std::nullopt;
}

std::expected<DefaultsTable, std::string> load_defaults_file(
    const fs::path& path,
    const DefaultsLoadOptions& options,
    std::span<const DefaultSpec> specs)
{
  const auto where = path.string();
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    return std::unexpected(std::format(
        "defaults file '{}' not found (gtopt reads its built-in option "
        "defaults only from this file; reinstall gtopt or rebuild)",
        where));
  }
  if (others_can_write(path)) {
    return std::unexpected(std::format(
        "defaults file '{}' is writable by others; refusing it (install "
        "it 0644)",
        where));
  }
  if (const auto dir = path.parent_path();
      !dir.empty() && others_can_write(dir))
  {
    return std::unexpected(std::format(
        "defaults file '{}' lies in a directory writable by others ('{}'); "
        "refusing it",
        where,
        dir.string()));
  }

  DefaultsTable table;
  table.m_path_ = path;
  table.m_source_ = options.source;
  table.m_specs_ = specs;
  // Read ONCE: the bytes that are hashed (and compared with the build's
  // hash) are the very bytes that are parsed.  A second read by path
  // would let a file swapped in between pass the hash check.
  std::string text;
  {
    std::ifstream in(path, std::ios::binary);
    constexpr std::size_t max_bytes = std::size_t {4} << 20U;
    if (in) {
      text.assign(std::istreambuf_iterator<char> {in}, {});
    }
    if (!in.is_open() || in.bad() || text.size() > max_bytes) {
      return std::unexpected(
          std::format("defaults file '{}' cannot be read", where));
    }
  }
  table.m_sha256_ = sha256_hex(text);

  if (options.expected_sha256) {
    if (table.m_sha256_ == *options.expected_sha256) {
      table.m_hash_verified_ = true;
    } else if (options.allow_hash_mismatch) {
      SPDLOG_WARN(
          "defaults file '{}': SHA-256 {} differs from the one this "
          "binary was built with ({}); accepted because "
          "GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1",
          where,
          table.m_sha256_,
          *options.expected_sha256);
    } else {
      return std::unexpected(std::format(
          "defaults file '{}': SHA-256 {} differs from the one this binary "
          "was built with ({}).  The file was edited after the build or "
          "belongs to another gtopt build: reinstall / rebuild (dev builds: "
          "GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1 accepts it)",
          where,
          table.m_sha256_,
          *options.expected_sha256));
    }
  }

  auto entries = parse_ini_text_strict(text, path.string());
  if (!entries) {
    return std::unexpected(std::format("defaults file {}", entries.error()));
  }

  std::vector<std::string> errors;
  std::vector<bool> seen(specs.size(), false);
  table.m_values_.assign(specs.size(), DefaultValue {false});
  table.m_texts_.assign(specs.size(), std::string {});
  std::set<std::string_view, std::less<>> sections;
  for (const auto& s : specs) {
    sections.insert(s.section);
  }
  bool have_schema = false;

  for (const auto& e : *entries) {
    const auto at =
        std::format("{}:{}: [{}] {}", where, e.line, e.section, e.key);
    if (e.section == k_meta_section) {
      if (e.key != k_meta_schema_key) {
        errors.push_back(std::format("{}: unknown key", at));
        continue;
      }
      const auto v = defaults_parse_number<int>(e.value);
      if (!v) {
        errors.push_back(
            std::format("{}: '{}' is not an integer", at, e.value));
      } else if (*v != k_defaults_schema_version) {
        errors.push_back(std::format(
            "{}: schema version {} is not supported (this gtopt reads {})",
            at,
            *v,
            k_defaults_schema_version));
      } else {
        table.m_schema_version_ = *v;
        have_schema = true;
      }
      continue;
    }
    if (!sections.contains(e.section)) {
      errors.push_back(std::format("{}: unknown section [{}]",
                                   std::format("{}:{}", where, e.line),
                                   e.section));
      continue;
    }
    const auto idx = table.find(e.section, e.key);
    if (!idx) {
      errors.push_back(std::format("{}: unknown key", at));
      continue;
    }
    seen[*idx] = true;
    auto v = parse_value(specs[*idx], e.value);
    if (!v) {
      errors.push_back(std::format("{}: {}", at, v.error()));
      continue;
    }
    table.m_values_[*idx] = std::move(*v);
    table.m_texts_[*idx] = e.value;
  }

  if (!have_schema && errors.empty()) {
    errors.push_back(std::format(
        "{}: missing [{}] {}", where, k_meta_section, k_meta_schema_key));
  }
  for (std::size_t i = 0; i < specs.size(); ++i) {
    if (!seen[i]) {
      errors.push_back(std::format("{}: missing key [{}] {} ({})",
                                   where,
                                   specs[i].section,
                                   specs[i].key,
                                   default_type_name(specs[i].type)));
    }
  }

  if (!errors.empty()) {
    std::string msg = "invalid defaults file:";
    for (const auto& err : errors) {
      msg += "\n  ";
      msg += err;
    }
    return std::unexpected(std::move(msg));
  }
  return table;
}

std::expected<DefaultsLocation, std::string> locate_defaults_file(
    const fs::path& exe_dir,
    const fs::path& install_relpath,
    const fs::path& build_root,
    const fs::path& build_file)
{
  std::error_code ec;
  if (exe_dir.empty()) {
    return std::unexpected(std::string {
        "cannot locate the defaults file: the directory of the running "
        "executable is unknown"});
  }
  // An executable inside its own build tree reads the build-tree copy
  // (checked first: for <build>/standalone/gtopt the install-relative path
  // is that same file, and it must be reported as the build-tree copy).
  if (!build_root.empty() && !build_file.empty()) {
    const auto root = fs::weakly_canonical(build_root, ec);
    const auto dir = fs::weakly_canonical(exe_dir, ec);
    const auto rel = dir.lexically_relative(root);
    const bool inside = !root.empty() && !rel.empty() && *rel.begin() != "..";
    if (inside && fs::is_regular_file(build_file, ec)) {
      return DefaultsLocation {
          .path = build_file,
          .source = DefaultsSource::build_tree,
      };
    }
  }

  const auto installed = (exe_dir / install_relpath).lexically_normal();
  if (fs::is_regular_file(installed, ec)) {
    return DefaultsLocation {
        .path = installed,
        .source = DefaultsSource::install,
    };
  }

  return std::unexpected(std::format(
      "defaults file '{}' not found (gtopt reads its built-in option "
      "defaults only from this install-relative path; reinstall gtopt)",
      installed.string()));
}

std::string_view embedded_defaults_sha256() noexcept
{
  return k_defaults_file_sha256;
}

const std::expected<DefaultsTable, std::string>& try_builtin_defaults()
{
  static const auto result = [] -> std::expected<DefaultsTable, std::string>
  {
    DefaultsLoadOptions opts;
    opts.expected_sha256 = std::string {k_defaults_file_sha256};
    opts.allow_hash_mismatch =
        test_hooks_enabled() && env_flag("GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH");

    if constexpr (test_hooks_enabled()) {
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      if (const char* const ovr = std::getenv("GTOPT_TEST_DEFAULTS_FILE");
          ovr != nullptr && *ovr != '\0')
      {
        opts.expected_sha256.reset();
        opts.source = DefaultsSource::test_override;
        return load_defaults_file(fs::path {ovr}, opts);
      }
    }

    auto loc = locate_defaults_file(executable_directory(),
                                    fs::path {k_defaults_install_relpath},
                                    fs::path {k_defaults_build_root},
                                    fs::path {k_defaults_build_file});
    if (!loc) {
      return std::unexpected(std::move(loc.error()));
    }
    opts.source = loc->source;
    return load_defaults_file(loc->path, opts);
  }();
  return result;
}

namespace
{
/// Print `gtopt: fatal: <message><detail>` to stderr and exit with code 2.
[[noreturn]] void fatal_exit(std::string_view message,
                             std::string_view detail = {}) noexcept
{
  try {
    std::println(stderr, "gtopt: fatal: {}{}", message, detail);
  } catch (...) {  // NOLINT(bugprone-empty-catch): exiting anyway
  }
  std::_Exit(2);
}
}  // namespace

const DefaultsTable& builtin_defaults() noexcept
{
  try {
    const auto& r = try_builtin_defaults();
    if (r) {
      return *r;
    }
    fatal_exit(r.error());
  } catch (const std::exception& e) {
    fatal_exit("cannot load the defaults file: ", e.what());
  } catch (...) {
    fatal_exit("cannot load the defaults file");
  }
}

namespace detail
{
void defaults_type_error(std::size_t index, std::string_view expected) noexcept
{
  try {
    const auto& spec = k_default_specs.at(index);
    fatal_exit(std::format("defaults entry [{}] {} does not hold a {} value",
                           spec.section,
                           spec.key,
                           expected));
  } catch (...) {
    fatal_exit("defaults entry of the wrong type");
  }
}
}  // namespace detail

}  // namespace gtopt
