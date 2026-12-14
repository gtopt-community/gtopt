/**
 * @file      unit_registry.cpp
 * @brief     Implementation of UnitRegistry — see header for the design.
 */

#include <cstdlib>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/unit_registry.hpp>
#include <gtopt/units.hpp>
#include <gtopt/units_builtin.hpp>

namespace gtopt::unit_registry_detail
{

/// One JSON entry as it appears in `unit_dialects.json::units[]`.
//
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct UnitEntry
{
  std::string klass;
  std::string canonical;
  std::string dialect;
  std::string unit;
};

/// Top-level document shape.
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct UnitsFile
{
  int version = 0;
  std::string doc;
  std::vector<UnitEntry> units;
};

}  // namespace gtopt::unit_registry_detail

namespace daw::json
{

template<>
struct json_data_contract<gtopt::unit_registry_detail::UnitEntry>
{
  using type = json_member_list<json_string<"class", std::string>,
                                json_string<"canonical", std::string>,
                                json_string<"dialect", std::string>,
                                json_string<"unit", std::string>>;

  constexpr static auto to_json_data(
      gtopt::unit_registry_detail::UnitEntry const& e)
  {
    return std::forward_as_tuple(e.klass, e.canonical, e.dialect, e.unit);
  }
};

template<>
struct json_data_contract<gtopt::unit_registry_detail::UnitsFile>
{
  using type = json_member_list<
      json_number<"version", int>,
      json_string_null<"doc", std::string>,
      json_array<"units",
                 gtopt::unit_registry_detail::UnitEntry,
                 std::vector<gtopt::unit_registry_detail::UnitEntry>>>;

  constexpr static auto to_json_data(
      gtopt::unit_registry_detail::UnitsFile const& f)
  {
    return std::forward_as_tuple(f.version, f.doc, f.units);
  }
};

}  // namespace daw::json

namespace gtopt
{

void UnitRegistry::build_from_json(std::string_view json_content)
{
  using unit_registry_detail::UnitsFile;
  UnitsFile file;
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
        daw::json::from_json<UnitsFile>(json_document(text), StrictParsePolicy);
  } catch (const std::exception& ex) {
    throw std::runtime_error(
        std::format("unit_registry: parse error: {}", ex.what()));
  }

  if (file.version != 1) {
    throw std::runtime_error(std::format(
        "unit_registry: unsupported version {} (expected 1)", file.version));
  }

  std::size_t skipped_dupes = 0;
  for (auto& entry : file.units) {
    // Skip entries with empty class / canonical / dialect — those are
    // structurally meaningless and would collide on the empty-string
    // key.  Empty `unit` is fine (= "dimensionless / unitless").
    if (entry.klass.empty() || entry.canonical.empty() || entry.dialect.empty())
    {
      continue;
    }
    auto [it, inserted] = m_units_.emplace(Key {std::move(entry.klass),
                                                std::move(entry.canonical),
                                                std::move(entry.dialect)},
                                           std::move(entry.unit));
    if (!inserted) {
      ++skipped_dupes;
    }
  }

  SPDLOG_DEBUG(
      "unit_registry: loaded {} (class, canonical, dialect) entries "
      "(skipped {} dupes)",
      m_units_.size(),
      skipped_dupes);
}

UnitRegistry::UnitRegistry(std::string_view json_content)
{
  build_from_json(json_content);
}

UnitRegistry::UnitRegistry(const std::filesystem::path& json_path)
{
  // An operator units override is a small JSON; the cap stops a
  // pathological ${GTOPT_UNITS_CATALOG_FILE} target before the slurp.
  constexpr std::uintmax_t max_units_file_bytes =
      std::uintmax_t {8} * 1024 * 1024;
  std::error_code ec;
  const auto size = std::filesystem::file_size(json_path, ec);
  if (!ec && size > max_units_file_bytes) {
    throw std::runtime_error(std::format(
        "unit_registry: units file '{}' is {} bytes, over the {}-byte limit",
        json_path.string(),
        size,
        max_units_file_bytes));
  }
  const auto result = daw::read_file(json_path.string());
  if (!result) {
    throw std::runtime_error(std::format(
        "unit_registry: cannot read units file '{}'", json_path.string()));
  }
  build_from_json(result.value());
  m_source_path_ = json_path;
}

std::optional<std::string_view> UnitRegistry::unit_for(
    std::string_view class_name,
    std::string_view canonical,
    std::string_view dialect) const noexcept
{
  const auto it = m_units_.find(Key {std::string {class_name},
                                     std::string {canonical},
                                     std::string {dialect}});
  if (it == m_units_.end()) {
    return std::nullopt;
  }
  return std::string_view {it->second};
}

std::optional<std::string_view> UnitRegistry::class_agnostic_unit_for(
    std::string_view canonical, std::string_view dialect) const noexcept
{
  // Walk every entry (small dictionary, O(N) is fine).  Two passes
  // would also work but a single sweep with an early-divergence break
  // is simpler.  Treat the empty string as a real value: a canonical
  // that is dimensionless in one dialect but kV in another is a
  // mismatch, not "compatible".
  std::optional<std::string_view> found;
  for (const auto& [key, unit] : m_units_) {
    const auto& [k_class, k_canonical, k_dialect] = key;
    if (k_canonical != canonical || k_dialect != dialect) {
      continue;
    }
    const std::string_view u {unit};
    if (!found.has_value()) {
      found = u;
    } else if (*found != u) {
      // Distinct classes disagree on the unit for this canonical name —
      // caller cannot resolve without class context.
      return std::nullopt;
    }
  }
  return found;
}

std::optional<units::Unit> UnitRegistry::resolve(std::string_view class_name,
                                                 std::string_view canonical,
                                                 std::string_view dialect,
                                                 units::UnitMode mode) const
{
  const auto unit = unit_for(class_name, canonical, dialect);
  if (!unit.has_value()) {
    return std::nullopt;
  }
  auto parsed = units::UnitCatalog::instance().parse(*unit, mode);
  if (!parsed) {
    return std::nullopt;
  }
  return std::move(*parsed);
}

std::vector<std::string> UnitRegistry::validate(
    const units::UnitCatalog& catalog, units::UnitMode mode) const
{
  std::vector<std::string> errors;
  for (const auto& [key, unit] : m_units_) {
    const auto& [k_class, k_canonical, k_dialect] = key;
    if (const auto parsed = catalog.parse(unit, mode); !parsed) {
      errors.push_back(std::format("({}, {}, {}): {}",
                                   k_class,
                                   k_canonical,
                                   k_dialect,
                                   parsed.error().message));
    }
  }
  return errors;
}

std::optional<std::filesystem::path> find_units_file()
{
  namespace fs = std::filesystem;

  // Only an explicit override is ever read from disk; the default is
  // the copy compiled into this binary (see `find_names_file()`).
  if (const char* env = std::getenv("GTOPT_UNIT_DIALECTS_FILE");
      env != nullptr && *env != '\0')
  {
    fs::path p {env};
    if (fs::exists(p)) {
      return p;
    }
    SPDLOG_WARN(
        "unit_registry: $GTOPT_UNIT_DIALECTS_FILE='{}' set but path does "
        "not exist; using the compiled-in dictionary",
        env);
  }
  return std::nullopt;
}

UnitRegistry load_unit_registry()
{
  std::optional<UnitRegistry> builtin;
  try {
    builtin.emplace(kBuiltinUnitsJson);
  } catch (const std::exception& ex) {
    SPDLOG_ERROR("unit_registry: compiled-in dictionary failed to parse: {}",
                 ex.what());
  }

  if (const auto path = find_units_file(); path.has_value()) {
    try {
      UnitRegistry r {*path};
      for (const auto& err : r.validate(units::UnitCatalog::instance())) {
        SPDLOG_WARN("unit_registry: override '{}': {}", path->string(), err);
      }
      SPDLOG_INFO(
          "unit_registry: loaded override '{}' ($GTOPT_UNIT_DIALECTS_FILE, "
          "{} entries)",
          path->string(),
          r.size());
      if (builtin.has_value() && r.size() < builtin->size()) {
        SPDLOG_WARN(
            "unit_registry: override '{}' has {} entries, fewer than the "
            "{} of this binary's dictionary — probably a stale copy; unset "
            "$GTOPT_UNIT_DIALECTS_FILE to use the compiled-in one",
            path->string(),
            r.size(),
            builtin->size());
      }
      return r;
    } catch (const std::exception& ex) {
      SPDLOG_WARN(
          "unit_registry: failed to load '{}': {} — using the compiled-in "
          "dictionary",
          path->string(),
          ex.what());
    }
  }

  if (builtin.has_value()) {
    SPDLOG_DEBUG("unit_registry: using the compiled-in dictionary");
    return std::move(*builtin);
  }
  // Empty registry: every unit_for() returns nullopt and no
  // unit-driven behaviour fires (graceful degradation to the
  // pre-feature behaviour).
  SPDLOG_ERROR("unit_registry: disabling unit-aware diagnostics");
  return UnitRegistry {std::string_view {R"({"version": 1, "units": []})"}};
}

const UnitRegistry& UnitRegistry::instance()
{
  static const UnitRegistry registry = load_unit_registry();
  return registry;
}

}  // namespace gtopt
