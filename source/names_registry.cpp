/**
 * @file      names_registry.cpp
 * @brief     Implementation of the runtime-loadable naming dictionary
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/names_builtin.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/path_sandbox.hpp>

namespace gtopt::names_registry_detail
{

/// One row of `share/gtopt/naming_dialects.json` -> `aliases[]`.
///
/// Lives at namespace scope (not anonymous) so the
/// `daw::json::json_data_contract` specializations below can bind to
/// it across translation units.
///
/// Fields beginning with `_` (currently only `_note`) are documentary
/// annotations consumed by humans / `--list-dialects` and ignored at
/// runtime.  They are declared in the contract so the StrictParsePolicy
/// accepts the JSON; `_class_aliases_doc` at the file level follows the
/// same pattern (see `NamesFile` below).
//
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct NameAliasEntry
{
  std::string klass;  // "class" field (renamed to avoid C++ keyword)
  std::string canonical;
  std::string alt;
  std::string dialect;
  std::string note;  // "_note" field — informational, ignored at runtime
  /// `true` for a renamed gtopt key kept only for back-compat: the
  /// canonicaliser still rewrites it but warns once and rejects an
  /// object that also sets the canonical key.
  std::optional<bool> deprecated;
};

/// One row of `share/gtopt/naming_dialects.json` -> `passthrough[]`:
/// the fields of `class` that `dialect` spells exactly like gtopt (no
/// alias), or `["*"]` when the dialect has no counterpart of the class
/// at all.  Consumed only by `NamesRegistry::is_passthrough` (the
/// dictionary-completeness check); the alias rewrite ignores it.
//
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct PassthroughEntry
{
  std::string dialect;
  std::string klass;  // "class" field (renamed to avoid C++ keyword)
  std::vector<std::string> fields;
};

/// The whole file. We consume `aliases` (global) and `class_aliases`
/// (class-scoped); the `version` / `doc` / `_class_aliases_doc`
/// fields are accepted (so strict parsing doesn't reject them) but
/// otherwise ignored at runtime.  Field order must match the
/// `json_data_contract` member-list order below.
//
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct NamesFile
{
  int version = 0;
  std::string doc;
  std::vector<NameAliasEntry> aliases;
  std::string class_aliases_doc;
  std::vector<NameAliasEntry> class_aliases;
  std::string passthrough_doc;
  std::vector<PassthroughEntry> passthrough;
};

}  // namespace gtopt::names_registry_detail

namespace daw::json
{

template<>
struct json_data_contract<gtopt::names_registry_detail::NameAliasEntry>
{
  using type =
      json_member_list<json_string<"class", std::string>,
                       json_string<"canonical", std::string>,
                       json_string<"alt", std::string>,
                       json_string_null<"dialect", std::string>,
                       json_string_null<"_note", std::string>,
                       json_bool_null<"deprecated", std::optional<bool>>>;

  constexpr static auto to_json_data(
      gtopt::names_registry_detail::NameAliasEntry const& e)
  {
    return std::forward_as_tuple(
        e.klass, e.canonical, e.alt, e.dialect, e.note, e.deprecated);
  }
};

template<>
struct json_data_contract<gtopt::names_registry_detail::PassthroughEntry>
{
  using type = json_member_list<
      json_string<"dialect", std::string>,
      json_string<"class", std::string>,
      json_array<"fields", std::string, std::vector<std::string>>>;

  constexpr static auto to_json_data(
      gtopt::names_registry_detail::PassthroughEntry const& e)
  {
    return std::forward_as_tuple(e.dialect, e.klass, e.fields);
  }
};

template<>
struct json_data_contract<gtopt::names_registry_detail::NamesFile>
{
  using type = json_member_list<
      json_number<"version", int>,
      json_string_null<"doc", std::string>,
      json_array<"aliases",
                 gtopt::names_registry_detail::NameAliasEntry,
                 std::vector<gtopt::names_registry_detail::NameAliasEntry>>,
      json_string_null<"_class_aliases_doc", std::string>,
      json_array_null<"class_aliases",
                      std::vector<gtopt::names_registry_detail::NameAliasEntry>,
                      gtopt::names_registry_detail::NameAliasEntry>,
      json_string_null<"_passthrough_doc", std::string>,
      json_array_null<
          "passthrough",
          std::vector<gtopt::names_registry_detail::PassthroughEntry>,
          gtopt::names_registry_detail::PassthroughEntry>>;

  constexpr static auto to_json_data(
      gtopt::names_registry_detail::NamesFile const& f)
  {
    return std::forward_as_tuple(f.version,
                                 f.doc,
                                 f.aliases,
                                 f.class_aliases_doc,
                                 f.class_aliases,
                                 f.passthrough_doc,
                                 f.passthrough);
  }
};

}  // namespace daw::json

namespace gtopt
{

void NamesRegistry::check_alias_uniqueness(std::string_view alias,
                                           std::string_view canonical) const
{
  if (const auto it = m_alias_to_canonical_.find(std::string {alias});
      it != m_alias_to_canonical_.end())
  {
    if (it->second != canonical) {
      throw std::runtime_error(
          std::format("naming_dialects.json: alias '{}' is registered for two "
                      "different canonical names: '{}' and '{}'",
                      alias,
                      it->second,
                      canonical));
    }
  }
}

void NamesRegistry::build_from_json(std::string_view json_content)
{
  // Parse the flat-list dictionary.  Use the standard StrictParsePolicy
  // so unknown fields surface as an error during loader development.
  using names_registry_detail::NamesFile;
  NamesFile file;
  try {
    // Own, NUL-backed copy: daw's number scanner may read one byte past
    // the end of a view that is not (audit D-02); json_document() adds the
    // comment sentinel (D-13) and keeps the bounded (runtime) scanner.
    std::string text {json_content};
    // Raw invalid UTF-8 would make daw's writer over-read the string
    // buffer (validate_json_utf8).
    if (auto err = validate_json_utf8(text)) {
      throw std::runtime_error(*err);
    }
    file =
        daw::json::from_json<NamesFile>(json_document(text), StrictParsePolicy);
  } catch (const std::exception& ex) {
    throw std::runtime_error(
        std::format("naming_dialects.json: parse error: {}", ex.what()));
  }

  if (file.version != 1) {
    throw std::runtime_error(
        std::format("naming_dialects.json: unsupported version {} (expected 1)",
                    file.version));
  }

  std::size_t skipped_dupes = 0;
  for (const auto& entry : file.aliases) {
    if (entry.canonical.empty() || entry.alt.empty()) {
      continue;
    }
    if (entry.alt == entry.canonical) {
      continue;
    }
    check_alias_uniqueness(entry.alt, entry.canonical);
    auto [it, inserted] =
        m_alias_to_canonical_.emplace(entry.alt, entry.canonical);
    if (!inserted) {
      ++skipped_dupes;
      continue;
    }
    m_canonical_to_aliases_[entry.canonical].emplace_back(entry.alt);
    if (entry.deprecated.value_or(false)) {
      m_deprecated_aliases_.emplace(entry.alt, std::uint8_t {1});
    }
    if (!entry.dialect.empty()) {
      m_dialects_.emplace(entry.dialect, std::uint8_t {1});
      m_alias_to_dialect_.emplace(entry.alt, entry.dialect);
      // First (canonical, dialect) pair wins.  Subsequent entries with
      // the same pair are dropped silently — they would represent two
      // aliases for the same canonical in the same dialect, an unusual
      // shape that the output rewriter has no way to disambiguate.
      m_canonical_dialect_to_alias_.emplace(
          std::make_pair(entry.canonical, entry.dialect), entry.alt);
    }
  }

  std::size_t class_skipped_dupes = 0;
  for (const auto& entry : file.class_aliases) {
    if (entry.klass.empty() || entry.canonical.empty() || entry.alt.empty()) {
      continue;
    }
    if (entry.alt == entry.canonical) {
      continue;
    }
    // Class-scoped uniqueness: within a given class, an alias must
    // map to exactly one canonical.  An alias that exists both
    // globally and class-scoped is allowed; the class-scoped entry
    // takes precedence in `canonical_for(class, alias)`.
    auto key = std::make_pair(entry.klass, entry.alt);
    if (const auto it = m_class_alias_to_canonical_.find(key);
        it != m_class_alias_to_canonical_.end())
    {
      if (it->second != entry.canonical) {
        throw std::runtime_error(std::format(
            "naming_dialects.json: class-scoped alias ({}, '{}') is "
            "registered for two different canonicals: '{}' and '{}'",
            entry.klass,
            entry.alt,
            it->second,
            entry.canonical));
      }
      ++class_skipped_dupes;
      continue;
    }
    if (!entry.dialect.empty()) {
      m_dialects_.emplace(entry.dialect, std::uint8_t {1});
      m_class_alias_dialects_.emplace(
          std::make_pair(entry.dialect,
                         std::format("{}.{}", entry.klass, entry.canonical)),
          std::uint8_t {1});
    }
    m_class_alias_to_canonical_.emplace(std::move(key), entry.canonical);
  }

  for (const auto& entry : file.passthrough) {
    if (entry.dialect.empty() || entry.klass.empty()) {
      throw std::runtime_error(
          "naming_dialects.json: passthrough entry needs 'dialect' and "
          "'class'");
    }
    auto& fields = m_passthrough_[std::make_pair(entry.dialect, entry.klass)];
    if (!fields.empty()) {
      throw std::runtime_error(std::format(
          "naming_dialects.json: passthrough ({}, {}) declared twice",
          entry.dialect,
          entry.klass));
    }
    if (entry.fields.empty()) {
      throw std::runtime_error(std::format(
          "naming_dialects.json: passthrough ({}, {}) lists no fields",
          entry.dialect,
          entry.klass));
    }
    for (const auto& field : entry.fields) {
      if (field.empty() || std::ranges::contains(fields, field)) {
        throw std::runtime_error(std::format(
            "naming_dialects.json: passthrough ({}, {}) has an empty or "
            "repeated field '{}'",
            entry.dialect,
            entry.klass,
            field));
      }
      fields.push_back(field);
    }
    if (std::ranges::contains(fields, kPassthroughAll) && fields.size() > 1) {
      throw std::runtime_error(std::format(
          "naming_dialects.json: passthrough ({}, {}) mixes '*' with field "
          "names",
          entry.dialect,
          entry.klass));
    }
    m_dialects_.emplace(entry.dialect, std::uint8_t {1});
  }

  SPDLOG_DEBUG(
      "names_registry: loaded {} global aliases (skipped {} dupes) + "
      "{} class-scoped aliases (skipped {} dupes)",
      m_alias_to_canonical_.size(),
      skipped_dupes,
      m_class_alias_to_canonical_.size(),
      class_skipped_dupes);
}

NamesRegistry::NamesRegistry(std::string_view json_content)
{
  build_from_json(json_content);
}

NamesRegistry::NamesRegistry(const std::filesystem::path& json_path)
{
  // An operator dialects override is a small JSON; the cap stops a
  // pathological ${GTOPT_NAMING_DIALECTS_FILE} target before the slurp.
  constexpr std::uintmax_t max_dialects_file_bytes =
      std::uintmax_t {8} * 1024 * 1024;
  // Under --sandbox-root the override is a read like every other input:
  // a path outside the sandbox is refused (the caller falls back to the
  // compiled-in dictionary).  It was opened unchecked (options fuzz,
  // secure mode).  No-op without a sandbox.
  sandbox_require(json_path, SandboxAccess::read, "naming-dialects file");
  std::error_code ec;
  const auto size = std::filesystem::file_size(json_path, ec);
  if (!ec && size > max_dialects_file_bytes) {
    throw std::runtime_error(std::format(
        "names_registry: naming-dialects file '{}' is {} bytes, over the "
        "{}-byte limit",
        json_path.string(),
        size,
        max_dialects_file_bytes));
  }
  const auto result = daw::read_file(json_path.string());
  if (!result) {
    throw std::runtime_error(
        std::format("names_registry: cannot read naming-dialects file '{}'",
                    json_path.string()));
  }
  build_from_json(result.value());
  m_source_path_ = json_path;
}

std::optional<std::string_view> NamesRegistry::canonical_for(
    std::string_view alias) const noexcept
{
  const auto it = m_alias_to_canonical_.find(std::string {alias});
  if (it == m_alias_to_canonical_.end()) {
    return std::nullopt;
  }
  return std::string_view {it->second};
}

std::optional<std::string_view> NamesRegistry::canonical_for(
    std::string_view class_name, std::string_view alias) const noexcept
{
  // Class-scoped first.  An entry here takes precedence over a
  // matching global alias — necessary for cases like `discharge`
  // which is canonical for `flow` globally but a legacy alias for
  // `flow_right.target` when scoped.
  if (const auto it = m_class_alias_to_canonical_.find(
          std::make_pair(std::string {class_name}, std::string {alias}));
      it != m_class_alias_to_canonical_.end())
  {
    return std::string_view {it->second};
  }
  // Fall back to global aliases.
  return canonical_for(alias);
}

std::vector<std::string_view> NamesRegistry::dialects() const
{
  std::vector<std::string_view> out;
  out.reserve(m_dialects_.size());
  for (const auto& [dialect, _] : m_dialects_) {
    out.emplace_back(dialect);
  }
  return out;
}

bool NamesRegistry::has_dialect(std::string_view dialect) const noexcept
{
  return m_dialects_.contains(std::string {dialect});
}

bool NamesRegistry::has_class_alias(std::string_view dialect,
                                    std::string_view class_name,
                                    std::string_view canonical) const noexcept
{
  std::string key {class_name};
  key += '.';
  key += canonical;
  return m_class_alias_dialects_.contains(
      std::make_pair(std::string {dialect}, std::move(key)));
}

bool NamesRegistry::is_passthrough(std::string_view dialect,
                                   std::string_view class_name,
                                   std::string_view field) const noexcept
{
  const auto it = m_passthrough_.find(
      std::make_pair(std::string {dialect}, std::string {class_name}));
  if (it == m_passthrough_.end()) {
    return false;
  }
  return std::ranges::any_of(it->second,
                             [field](const std::string& f)
                             { return f == field || f == kPassthroughAll; });
}

bool NamesRegistry::is_deprecated(std::string_view alias) const noexcept
{
  return m_deprecated_aliases_.contains(std::string {alias});
}

std::optional<std::string_view> NamesRegistry::dialect_for(
    std::string_view alias) const noexcept
{
  const auto it = m_alias_to_dialect_.find(std::string {alias});
  if (it == m_alias_to_dialect_.end()) {
    return std::nullopt;
  }
  return std::string_view {it->second};
}

std::optional<std::string_view> NamesRegistry::alias_for(
    std::string_view canonical, std::string_view dialect) const noexcept
{
  const auto it = m_canonical_dialect_to_alias_.find(
      std::make_pair(std::string {canonical}, std::string {dialect}));
  if (it == m_canonical_dialect_to_alias_.end()) {
    return std::nullopt;
  }
  return std::string_view {it->second};
}

std::optional<std::string> unknown_naming_dialect_error(
    std::string_view dialect, const NamesRegistry& registry)
{
  if (dialect.empty() || registry.has_dialect(dialect)) {
    return std::nullopt;
  }
  std::string known;
  for (const auto d : registry.dialects()) {
    known += known.empty() ? "" : ", ";
    known += d;
  }
  return std::format(
      "Invalid option: unknown naming dialect '{}' "
      "(model_options.naming_dialect / "
      "--naming-dialect); known dialects: {}",
      dialect,
      known);
}

std::optional<std::string> unknown_naming_dialect_error(
    std::string_view dialect)
{
  return unknown_naming_dialect_error(dialect, NamesRegistry::instance());
}

std::optional<std::filesystem::path> find_names_file()
{
  namespace fs = std::filesystem;

  // Only an explicit override is ever read from disk.  The default
  // dictionary is the copy compiled into this binary, so a stale
  // `naming_dialects.json` in an install / user share dir (e.g. an old
  // `~/.local/share/gtopt/`) can never shadow the running version.
  if (const char* env = std::getenv("GTOPT_NAMING_DIALECTS_FILE");
      env != nullptr && *env != '\0')
  {
    fs::path p {env};
    if (fs::exists(p)) {
      return p;
    }
    SPDLOG_WARN(
        "names_registry: $GTOPT_NAMING_DIALECTS_FILE='{}' set but path does "
        "not exist; using the compiled-in dictionary",
        env);
  }
  return std::nullopt;
}

NamesRegistry load_names_registry()
{
  std::optional<NamesRegistry> builtin;
  try {
    builtin.emplace(std::string_view {builtin_names_json()});
  } catch (const std::exception& ex) {
    SPDLOG_ERROR("names_registry: compiled-in dictionary failed to parse: {}",
                 ex.what());
  }

  if (const auto path = find_names_file(); path.has_value()) {
    try {
      NamesRegistry r {*path};
      // Version-safety check: an override that lacks aliases this
      // binary knows about is most likely an outdated copy.
      std::size_t missing = 0;
      std::string first_missing;
      if (builtin.has_value()) {
        for (const auto& [canonical, aliases] : builtin->canonical_to_aliases())
        {
          for (const auto& alias : aliases) {
            if (r.canonical_for(alias).value_or("") != canonical) {
              if (missing == 0) {
                first_missing = std::format("{} -> {}", alias, canonical);
              }
              ++missing;
            }
          }
        }
      }
      SPDLOG_INFO(
          "names_registry: loaded override '{}' "
          "($GTOPT_NAMING_DIALECTS_FILE)",
          path->string());
      if (missing > 0) {
        SPDLOG_WARN(
            "names_registry: override '{}' lacks {} alias(es) of this "
            "binary's dictionary (e.g. '{}') — probably a stale copy; "
            "unset $GTOPT_NAMING_DIALECTS_FILE to use the compiled-in one",
            path->string(),
            missing,
            first_missing);
      }
      return r;
    } catch (const std::exception& ex) {
      SPDLOG_WARN(
          "names_registry: failed to load '{}': {} — using the "
          "compiled-in dictionary",
          path->string(),
          ex.what());
    }
  }

  if (builtin.has_value()) {
    SPDLOG_DEBUG("names_registry: using the compiled-in dictionary");
    return std::move(*builtin);
  }
  // Empty registry: canonicalize_json_keys becomes a verbatim copy.
  // This makes the system degrade gracefully to the pre-feature
  // behaviour (no alias support) rather than aborting startup.
  SPDLOG_ERROR("names_registry: disabling JSON key canonicalisation");
  return NamesRegistry {std::string_view {R"({"version": 1, "aliases": []})"}};
}

const NamesRegistry& NamesRegistry::instance()
{
  static const NamesRegistry registry = load_names_registry();
  return registry;
}

}  // namespace gtopt
