/**
 * @file      units.hpp
 * @brief     Strict SI unit catalog + unit engine
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `share/gtopt/units_catalog.json` is the single source of truth for
 * every unit string that crosses a file boundary (cut files, inputs,
 * outputs, converter data).  It is compiled into the binary (same
 * wiring as the dialect dictionaries) and mirrored, algorithm for
 * algorithm, by the Python module `gtopt_shared.units`, so both
 * languages give bit-identical factors for every expression
 * (`test/fixtures/units_parity_golden.json` pins them).
 *
 * Grammar (case-sensitive, no whitespace, no automatic SI prefixes):
 *
 *     unit    := "" | product
 *     product := power (("*" | "." | "/") power)*
 *     power   := primary ("^" ["-"] digits)?
 *     primary := SYMBOL | "(" product ")"
 *
 * `/` divides by the next power only (`USD/MW/year` = USD/(MW*year)).
 * A run of characters that is not itself a catalog symbol is split at
 * `.` (`MW.s` = `MW*s`; `p.u.` is a symbol).  `1` and the empty string
 * are dimensionless.
 *
 * Modes:
 *   * `UnitMode::strict` (default, for every new file format): an
 *     unknown symbol, a case-variant of a catalog symbol (`KWh`,
 *     `kwh` — `K` is kelvin) or a deprecated alias is an error;
 *   * `UnitMode::lenient`: deprecated aliases are accepted with a
 *     warning and normalized to the catalog symbol.  Case-variants are
 *     errors in both modes unless the catalog lists them explicitly.
 *
 * Scale certification: a stored quantity carries a `ScaledUnit
 * {unit, scale}` with  physical = stored × scale  (in `unit`).
 * `rescale_factor()` maps stored values between two (unit, scale)
 * pairs and refuses incompatible dimensions.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/fmap.hpp>

namespace gtopt::units
{

/// Upper bound on the number of base dimensions a catalog may declare.
inline constexpr std::size_t kMaxBaseDimensions = 12;

/// Longest unit expression `UnitCatalog::parse` accepts (characters);
/// longer input is a syntax error.  Unit strings come from external
/// files (planning JSON, cut files).
inline constexpr std::size_t kMaxUnitExpressionLength = 256;

/// Deepest parenthesis nesting `UnitCatalog::parse` accepts; deeper input
/// is a syntax error (the parser recurses once per level).
inline constexpr int kMaxUnitParenDepth = 16;

/// Exponent vector over the catalog's base dimensions (same order as
/// `UnitCatalog::base_dimensions()`).
struct Dimension
{
  std::array<std::int16_t, kMaxBaseDimensions> exponents {};

  [[nodiscard]] constexpr bool operator==(const Dimension&) const noexcept =
      default;

  [[nodiscard]] constexpr bool is_dimensionless() const noexcept
  {
    for (const auto e : exponents) {
      if (e != 0) {
        return false;
      }
    }
    return true;
  }
};

/// Parsing strictness (see file header).
enum class UnitMode : std::uint8_t
{
  strict,
  lenient,
};

/// `"strict"` / `"lenient"` → mode; nullopt for anything else.
[[nodiscard]] std::optional<UnitMode> parse_unit_mode(
    std::string_view name) noexcept;

[[nodiscard]] constexpr std::string_view to_string(UnitMode mode) noexcept
{
  return mode == UnitMode::lenient ? "lenient" : "strict";
}

/// Name table of UnitMode (the `[model] units-mode` entry of the
/// built-in defaults file is validated against it).
inline constexpr auto unit_mode_entries = std::to_array<EnumEntry<UnitMode>>({
    {.name = "strict", .value = UnitMode::strict},
    {.name = "lenient", .value = UnitMode::lenient},
});

[[nodiscard]] constexpr auto enum_entries(UnitMode /*tag*/) noexcept
{
  return std::span {unit_mode_entries};
}

enum class UnitErrorCode : std::uint8_t
{
  syntax,  ///< malformed expression
  unknown_symbol,  ///< not in the catalog
  case_mismatch,  ///< differs from a catalog symbol only by case
  deprecated_alias,  ///< deprecated alias under `UnitMode::strict`
  offset_unit,  ///< offset unit (degC) inside a compound / linear use
  dimension_mismatch,  ///< incompatible dimensions
  invalid_scale,  ///< scale not finite or zero
};

[[nodiscard]] std::string_view to_string(UnitErrorCode code) noexcept;

struct UnitError
{
  UnitErrorCode code {UnitErrorCode::syntax};
  std::string message;
};

/// A resolved unit expression.
struct Unit
{
  /// Expression with every alias replaced by its catalog symbol; the
  /// operators are kept as written.  `"1"` for dimensionless input.
  std::string canonical;
  /// SI value = value × factor + offset.
  double factor {1.0};
  double offset {0.0};
  Dimension dimension {};
  /// Lenient-mode normalizations (one line per deprecated alias).
  std::vector<std::string> warnings {};
};

enum class AliasStatus : std::uint8_t
{
  accepted,
  deprecated,
};

struct UnitAlias
{
  std::string symbol;
  AliasStatus status {AliasStatus::accepted};
};

/// One `units[]` row of the catalog.
struct CatalogEntry
{
  std::string symbol;
  Dimension dimension {};
  double factor {1.0};
  double offset {0.0};
  std::string description;
  /// Explicit LLNL/units expression (independent test oracle).
  std::string llnl;
  std::vector<UnitAlias> aliases {};
};

/// One `base_dimensions[]` row of the catalog.
struct BaseDimension
{
  std::string name;
  std::string symbol;
};

/// A stored quantity's unit certificate: physical = stored × scale,
/// expressed in `unit`.
struct ScaledUnit
{
  std::string unit;
  double scale {1.0};
};

class UnitCatalog
{
public:
  /// Process-wide catalog built from the compiled-in
  /// `share/gtopt/units_catalog.json`.  Never reads the environment:
  /// the binary's catalog always matches the binary.
  [[nodiscard]] static const UnitCatalog& instance();

  /// Build from JSON text.  Throws `std::runtime_error` on a parse
  /// error or an inconsistent catalog (unknown dimension name, factor
  /// not finite / not positive, duplicate symbol, two different units
  /// colliding case-insensitively, …).
  explicit UnitCatalog(std::string_view json_content);

  /// Resolve a unit expression.
  [[nodiscard]] std::expected<Unit, UnitError> parse(
      std::string_view expr, UnitMode mode = UnitMode::strict) const;

  /// True when `expr` resolves without error in `mode`.
  [[nodiscard]] bool is_valid(std::string_view expr,
                              UnitMode mode = UnitMode::strict) const
  {
    return parse(expr, mode).has_value();
  }

  /// Multiplier k with  value_in_to = value_in_from × k.  Errors on a
  /// dimension mismatch or an offset unit.
  [[nodiscard]] std::expected<double, UnitError> conversion_factor(
      std::string_view from,
      std::string_view to,
      UnitMode mode = UnitMode::strict) const;

  /// Convert one value (offset units allowed when standalone).
  [[nodiscard]] std::expected<double, UnitError> convert(
      double value,
      std::string_view from,
      std::string_view to,
      UnitMode mode = UnitMode::strict) const;

  /// Multiplier r with  stored_to = stored_from × r, where
  /// physical = stored × scale on each side:  r = from.scale × k /
  /// to.scale.  Errors on a dimension mismatch or a bad scale.
  [[nodiscard]] std::expected<double, UnitError> rescale_factor(
      const ScaledUnit& from,
      const ScaledUnit& to,
      UnitMode mode = UnitMode::strict) const;

  /// Physical value of `stored` (certified by `from`) expressed in
  /// `target_unit`:  stored × from.scale converted to `target_unit`.
  [[nodiscard]] std::expected<double, UnitError> to_physical(
      double stored,
      const ScaledUnit& from,
      std::string_view target_unit,
      UnitMode mode = UnitMode::strict) const;

  /// Success when `expr` resolves and has the dimension of `reference`.
  [[nodiscard]] std::expected<void, UnitError> check_dimension(
      std::string_view expr,
      std::string_view reference,
      UnitMode mode = UnitMode::strict) const;

  /// Human-readable dimension, e.g. `"length^2.mass.time^-3"`
  /// (`"1"` when dimensionless).
  [[nodiscard]] std::string dimension_string(const Dimension& dim) const;

  [[nodiscard]] const std::vector<BaseDimension>& base_dimensions()
      const noexcept
  {
    return m_base_;
  }

  [[nodiscard]] const std::vector<CatalogEntry>& entries() const noexcept
  {
    return m_entries_;
  }

  /// Catalog entry whose symbol (not alias) is exactly `symbol`.
  [[nodiscard]] const CatalogEntry* find_symbol(
      std::string_view symbol) const noexcept;

  [[nodiscard]] int version() const noexcept { return m_version_; }

private:
  struct Lookup
  {
    std::size_t entry {};
    /// nullopt = the entry's own symbol.
    std::optional<AliasStatus> alias {};
  };

  void build(std::string_view json_content);
  void add_lookup(const std::string& name, Lookup lookup);

  int m_version_ {0};
  std::vector<BaseDimension> m_base_;
  std::vector<CatalogEntry> m_entries_;
  /// Exact (case-sensitive) symbol / alias → entry.
  gtopt::flat_map<std::string, Lookup> m_lookup_;
  /// ASCII-lower-cased symbol / alias → catalog symbol (hints and the
  /// collision check).
  gtopt::flat_map<std::string, std::string> m_folded_;
};

/// Convenience wrappers over `UnitCatalog::instance()`.
[[nodiscard]] inline std::expected<Unit, UnitError> parse_unit(
    std::string_view expr, UnitMode mode = UnitMode::strict)
{
  return UnitCatalog::instance().parse(expr, mode);
}

[[nodiscard]] inline std::expected<double, UnitError> conversion_factor(
    std::string_view from,
    std::string_view to,
    UnitMode mode = UnitMode::strict)
{
  return UnitCatalog::instance().conversion_factor(from, to, mode);
}

[[nodiscard]] inline std::expected<double, UnitError> convert(
    double value,
    std::string_view from,
    std::string_view to,
    UnitMode mode = UnitMode::strict)
{
  return UnitCatalog::instance().convert(value, from, to, mode);
}

[[nodiscard]] inline std::expected<double, UnitError> rescale_factor(
    const ScaledUnit& from,
    const ScaledUnit& to,
    UnitMode mode = UnitMode::strict)
{
  return UnitCatalog::instance().rescale_factor(from, to, mode);
}

/// Multiplier between two already-resolved units (linear units only).
[[nodiscard]] std::expected<double, UnitError> conversion_factor(
    const Unit& from, const Unit& to);

/// Load a catalog the way the test suite may override it:
/// `$GTOPT_UNITS_CATALOG_FILE` when set (tests only; production code
/// uses `UnitCatalog::instance()`, which never reads the environment),
/// else the compiled-in catalog.
[[nodiscard]] UnitCatalog load_units_catalog_for_tests();

}  // namespace gtopt::units
