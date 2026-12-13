/**
 * @file      units.cpp
 * @brief     Strict SI unit catalog + unit engine — see units.hpp.
 *
 * Keep the arithmetic in lock-step with `scripts/gtopt_shared/units.py`:
 * left-to-right products / quotients, integer powers by repeated
 * multiplication (never `std::pow`), so C++ and Python factors are
 * bit-identical.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/units.hpp>
#include <gtopt/units_catalog_builtin.hpp>

namespace gtopt::units_detail
{

// External linkage is required so the daw::json::json_data_contract
// specializations below can bind to these types.
// NOLINTBEGIN(misc-use-internal-linkage)
struct JsonAlias
{
  std::string symbol;
  std::string status;
};

struct JsonUnit
{
  std::string symbol;
  std::map<std::string, int> dimension;
  double factor {1.0};
  std::optional<double> offset;
  std::string description;
  std::optional<std::string> llnl;
  std::vector<JsonAlias> aliases;
};

struct JsonBase
{
  std::string name;
  std::string symbol;
};

struct JsonCatalog
{
  int version {0};
  std::optional<std::string> doc;
  std::vector<JsonBase> base_dimensions;
  std::vector<JsonUnit> units;
};
// NOLINTEND(misc-use-internal-linkage)

}  // namespace gtopt::units_detail

namespace daw::json
{

template<>
struct json_data_contract<gtopt::units_detail::JsonAlias>
{
  using type = json_member_list<json_string<"symbol", std::string>,
                                json_string<"status", std::string>>;

  constexpr static auto to_json_data(gtopt::units_detail::JsonAlias const& a)
  {
    return std::forward_as_tuple(a.symbol, a.status);
  }
};

template<>
struct json_data_contract<gtopt::units_detail::JsonUnit>
{
  using type = json_member_list<
      json_string<"symbol", std::string>,
      json_key_value<"dimension", std::map<std::string, int>, int>,
      json_number<"factor", double>,
      json_number_null<"offset", std::optional<double>>,
      json_string<"description", std::string>,
      json_string_null<"llnl", std::optional<std::string>>,
      json_array<"aliases",
                 gtopt::units_detail::JsonAlias,
                 std::vector<gtopt::units_detail::JsonAlias>>>;

  constexpr static auto to_json_data(gtopt::units_detail::JsonUnit const& u)
  {
    return std::forward_as_tuple(u.symbol,
                                 u.dimension,
                                 u.factor,
                                 u.offset,
                                 u.description,
                                 u.llnl,
                                 u.aliases);
  }
};

template<>
struct json_data_contract<gtopt::units_detail::JsonBase>
{
  using type = json_member_list<json_string<"name", std::string>,
                                json_string<"symbol", std::string>>;

  constexpr static auto to_json_data(gtopt::units_detail::JsonBase const& b)
  {
    return std::forward_as_tuple(b.name, b.symbol);
  }
};

template<>
struct json_data_contract<gtopt::units_detail::JsonCatalog>
{
  using type =
      json_member_list<json_number<"version", int>,
                       json_string_null<"doc", std::optional<std::string>>,
                       json_array<"base_dimensions",
                                  gtopt::units_detail::JsonBase,
                                  std::vector<gtopt::units_detail::JsonBase>>,
                       json_array<"units",
                                  gtopt::units_detail::JsonUnit,
                                  std::vector<gtopt::units_detail::JsonUnit>>>;

  constexpr static auto to_json_data(gtopt::units_detail::JsonCatalog const& c)
  {
    return std::forward_as_tuple(c.version, c.doc, c.base_dimensions, c.units);
  }
};

}  // namespace daw::json

namespace gtopt::units
{

namespace
{

/// Characters that always end a symbol run.
constexpr std::string_view kOperatorChars = "*/^()";

/// Largest |exponent| accepted after `^` and in a resolved dimension.
constexpr int kMaxExponent = 99;

/// A-Z lower-cased, every other byte kept: locale-independent, as the
/// Python mirror (`_ascii_lower`).  `std::tolower` follows the C locale
/// of the process, and under a single-byte locale (es_CL.ISO-8859-1) it
/// rewrote UTF-8 lead bytes (0xC2 of "°", 0xCE of "Ω"), so the folded
/// key of a non-ASCII symbol and the case-typo hint depended on LC_CTYPE.
[[nodiscard]] std::string ascii_lower(std::string_view s)
{
  std::string out {s};
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

[[nodiscard]] UnitError make_error(UnitErrorCode code, std::string message)
{
  return UnitError {
      .code = code,
      .message = std::move(message),
  };
}

/// x^n by repeated multiplication (Python mirror: `_ipow`).
[[nodiscard]] double ipow(double x, int n) noexcept
{
  if (n == 0) {
    return 1.0;
  }
  const int m = n < 0 ? -n : n;
  double r = x;
  for (int i = 1; i < m; ++i) {
    r *= x;
  }
  return n < 0 ? 1.0 / r : r;
}

[[nodiscard]] bool valid_symbol_text(std::string_view s) noexcept
{
  if (s.empty()) {
    return false;
  }
  return std::ranges::none_of(s,
                              [](char c)
                              {
                                return kOperatorChars.contains(c) || c == ' '
                                    || c == '\t' || c == '\n' || c == '\r';
                              });
}

}  // namespace

std::optional<UnitMode> parse_unit_mode(std::string_view name) noexcept
{
  if (name == "strict") {
    return UnitMode::strict;
  }
  if (name == "lenient") {
    return UnitMode::lenient;
  }
  return std::nullopt;
}

std::string_view to_string(UnitErrorCode code) noexcept
{
  switch (code) {
    case UnitErrorCode::syntax:
      return "syntax";
    case UnitErrorCode::unknown_symbol:
      return "unknown_symbol";
    case UnitErrorCode::case_mismatch:
      return "case_mismatch";
    case UnitErrorCode::deprecated_alias:
      return "deprecated_alias";
    case UnitErrorCode::offset_unit:
      return "offset_unit";
    case UnitErrorCode::dimension_mismatch:
      return "dimension_mismatch";
    case UnitErrorCode::invalid_scale:
      return "invalid_scale";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// Catalog construction
// ---------------------------------------------------------------------------

UnitCatalog::UnitCatalog(std::string_view json_content)
{
  build(json_content);
}

void UnitCatalog::add_lookup(const std::string& name, Lookup lookup)
{
  if (!valid_symbol_text(name)) {
    throw std::runtime_error(std::format(
        "units_catalog: invalid symbol '{}' (empty, whitespace or one of "
        "'{}')",
        name,
        kOperatorChars));
  }
  if (m_lookup_.contains(name)) {
    throw std::runtime_error(
        std::format("units_catalog: symbol / alias '{}' listed twice", name));
  }
  const auto& owner = m_entries_[lookup.entry].symbol;
  auto folded = ascii_lower(name);
  if (const auto it = m_folded_.find(folded);
      it != m_folded_.end() && it->second != owner)
  {
    throw std::runtime_error(std::format(
        "units_catalog: '{}' (unit '{}') collides case-insensitively with "
        "unit '{}' — a case typo must never land on a different unit",
        name,
        owner,
        it->second));
  }
  m_folded_.emplace(std::move(folded), owner);
  m_lookup_.emplace(name, lookup);
}

void UnitCatalog::build(std::string_view json_content)
{
  using units_detail::JsonCatalog;
  JsonCatalog file;
  try {
    // Own, NUL-backed copy ending in '\n' (json_document): daw's number
    // scanner may read one byte past a bare view (audit D-02) and a
    // trailing `#` comment scans for a newline (D-13).
    std::string text {json_content};
    // Raw invalid UTF-8 would make daw's writer over-read the string
    // buffer (validate_json_utf8).
    if (auto err = validate_json_utf8(text)) {
      throw std::runtime_error(*err);
    }
    file = daw::json::from_json<JsonCatalog>(json_document(text),
                                             StrictParsePolicy);
  } catch (const std::exception& ex) {
    throw std::runtime_error(
        std::format("units_catalog: parse error: {}", ex.what()));
  }
  if (file.version != 1) {
    throw std::runtime_error(std::format(
        "units_catalog: unsupported version {} (expected 1)", file.version));
  }
  m_version_ = file.version;

  if (file.base_dimensions.empty()
      || file.base_dimensions.size() > kMaxBaseDimensions)
  {
    throw std::runtime_error(
        std::format("units_catalog: needs 1..{} base dimensions, got {}",
                    kMaxBaseDimensions,
                    file.base_dimensions.size()));
  }
  for (auto& b : file.base_dimensions) {
    if (b.name.empty()
        || std::ranges::any_of(
            m_base_, [&](const BaseDimension& o) { return o.name == b.name; }))
    {
      throw std::runtime_error(std::format(
          "units_catalog: empty or duplicate base dimension '{}'", b.name));
    }
    m_base_.push_back(BaseDimension {
        .name = std::move(b.name),
        .symbol = std::move(b.symbol),
    });
  }

  m_entries_.reserve(file.units.size());
  for (auto& u : file.units) {
    CatalogEntry entry {
        .symbol = std::move(u.symbol),
        .factor = u.factor,
        .offset = u.offset.value_or(0.0),
        .description = std::move(u.description),
        .llnl = u.llnl.value_or(""),
    };
    if (!std::isfinite(entry.factor) || entry.factor <= 0.0) {
      throw std::runtime_error(
          std::format("units_catalog: unit '{}' has a non-positive or "
                      "non-finite factor",
                      entry.symbol));
    }
    if (!std::isfinite(entry.offset)) {
      throw std::runtime_error(std::format(
          "units_catalog: unit '{}' has a non-finite offset", entry.symbol));
    }
    for (const auto& [name, exp] : u.dimension) {
      const auto it = std::ranges::find_if(
          m_base_, [&](const BaseDimension& b) { return b.name == name; });
      if (it == m_base_.end()) {
        throw std::runtime_error(
            std::format("units_catalog: unit '{}' uses unknown dimension '{}'",
                        entry.symbol,
                        name));
      }
      if (exp < -kMaxExponent || exp > kMaxExponent) {
        throw std::runtime_error(
            std::format("units_catalog: unit '{}' has exponent {} out of "
                        "range",
                        entry.symbol,
                        exp));
      }
      const auto idx = static_cast<std::size_t>(it - m_base_.begin());
      entry.dimension.exponents.at(idx) = static_cast<std::int16_t>(exp);
    }
    for (auto& a : u.aliases) {
      AliasStatus status {};
      if (a.status == "accepted") {
        status = AliasStatus::accepted;
      } else if (a.status == "deprecated") {
        status = AliasStatus::deprecated;
      } else {
        throw std::runtime_error(
            std::format("units_catalog: alias '{}' of '{}' has status '{}' "
                        "(expected 'accepted' or 'deprecated')",
                        a.symbol,
                        entry.symbol,
                        a.status));
      }
      entry.aliases.push_back(UnitAlias {
          .symbol = std::move(a.symbol),
          .status = status,
      });
    }
    m_entries_.push_back(std::move(entry));
  }

  for (std::size_t i = 0; i < m_entries_.size(); ++i) {
    const auto& e = m_entries_[i];
    add_lookup(e.symbol, Lookup {.entry = i});
    for (const auto& a : e.aliases) {
      add_lookup(a.symbol,
                 Lookup {
                     .entry = i,
                     .alias = a.status,
                 });
    }
  }
  SPDLOG_DEBUG("units_catalog: {} units, {} symbols + aliases",
               m_entries_.size(),
               m_lookup_.size());
}

const CatalogEntry* UnitCatalog::find_symbol(
    std::string_view symbol) const noexcept
{
  const auto it = std::ranges::find_if(
      m_entries_, [&](const CatalogEntry& e) { return e.symbol == symbol; });
  return it == m_entries_.end() ? nullptr : &*it;
}

std::string UnitCatalog::dimension_string(const Dimension& dim) const
{
  std::string out;
  for (std::size_t i = 0; i < m_base_.size(); ++i) {
    const int e = dim.exponents.at(i);
    if (e == 0) {
      continue;
    }
    if (!out.empty()) {
      out += '.';
    }
    out += m_base_[i].name;
    if (e != 1) {
      out += std::format("^{}", e);
    }
  }
  return out.empty() ? std::string {"1"} : out;
}

// ---------------------------------------------------------------------------
// Expression parser
// ---------------------------------------------------------------------------

std::expected<Unit, UnitError> UnitCatalog::parse(std::string_view expr,
                                                  UnitMode mode) const
{
  // Local class: has the access of this member function.
  struct Parser
  {
    const UnitCatalog* cat;
    std::string_view text;
    UnitMode mode;

    enum class Kind : std::uint8_t
    {
      atom,
      mul,
      div,
      pow,
      lparen,
      rparen,
    };

    struct Token
    {
      Kind kind {Kind::atom};
      std::string text;  ///< atom text, or the operator as written
      int exponent {0};
    };

    std::vector<Token> tokens {};
    std::size_t pos {0};
    int depth {0};  ///< current '(' nesting (capped: kMaxUnitParenDepth)
    std::vector<std::string> warnings {};
    bool saw_offset_unit {false};

    [[nodiscard]] UnitError syntax(std::string_view why) const
    {
      return make_error(UnitErrorCode::syntax,
                        std::format("unit '{}': {}", text, why));
    }

    [[nodiscard]] bool known_run(const std::string& run) const
    {
      return cat->m_lookup_.contains(run)
          || cat->m_folded_.contains(ascii_lower(run));
    }

    [[nodiscard]] std::expected<void, UnitError> lex()
    {
      std::size_t i = 0;
      while (i < text.size()) {
        const char c = text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
          return std::unexpected(syntax("whitespace is not allowed"));
        }
        if (c == '*') {
          tokens.push_back(Token {.kind = Kind::mul, .text = "*"});
          ++i;
          continue;
        }
        if (c == '/') {
          tokens.push_back(Token {.kind = Kind::div, .text = "/"});
          ++i;
          continue;
        }
        if (c == '(') {
          tokens.push_back(Token {.kind = Kind::lparen, .text = "("});
          ++i;
          continue;
        }
        if (c == ')') {
          tokens.push_back(Token {.kind = Kind::rparen, .text = ")"});
          ++i;
          continue;
        }
        if (c == '^') {
          ++i;
          bool negative = false;
          if (i < text.size() && text[i] == '-') {
            negative = true;
            ++i;
          }
          const std::size_t start = i;
          while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ++i;
          }
          const auto digits = text.substr(start, i - start);
          if (digits.empty() || digits.size() > 2) {
            return std::unexpected(
                syntax("'^' must be followed by an integer in [-99, 99]"));
          }
          int n = 0;
          for (const char d : digits) {
            n = (n * 10) + (d - '0');
          }
          tokens.push_back(Token {
              .kind = Kind::pow,
              .text = "^",
              .exponent = negative ? -n : n,
          });
          continue;
        }
        // Symbol run: up to the next operator.
        const std::size_t start = i;
        while (i < text.size() && !kOperatorChars.contains(text[i])
               && text[i] != ' ' && text[i] != '\t' && text[i] != '\n'
               && text[i] != '\r')
        {
          ++i;
        }
        std::string run {text.substr(start, i - start)};
        if (!run.contains('.') || known_run(run)) {
          tokens.push_back(Token {.kind = Kind::atom, .text = std::move(run)});
          continue;
        }
        // `MW.s` → MW * s  ('.' as a product operator).
        std::size_t p = 0;
        while (true) {
          const auto dot = run.find('.', p);
          auto piece = run.substr(p, dot == std::string::npos ? dot : dot - p);
          if (piece.empty()) {
            return std::unexpected(syntax("empty symbol around '.'"));
          }
          tokens.push_back(
              Token {.kind = Kind::atom, .text = std::move(piece)});
          if (dot == std::string::npos) {
            break;
          }
          tokens.push_back(Token {.kind = Kind::mul, .text = "."});
          p = dot + 1;
        }
      }
      return {};
    }

    [[nodiscard]] std::expected<Unit, UnitError> resolve_atom(
        const std::string& name)
    {
      if (name == "1") {
        return Unit {.canonical = "1"};
      }
      const auto it = cat->m_lookup_.find(name);
      if (it == cat->m_lookup_.end()) {
        if (const auto f = cat->m_folded_.find(ascii_lower(name));
            f != cat->m_folded_.end())
        {
          return std::unexpected(make_error(
              UnitErrorCode::case_mismatch,
              std::format("unit '{}': '{}' is not a catalog symbol (symbols "
                          "are case-sensitive); did you mean '{}'?",
                          text,
                          name,
                          f->second)));
        }
        return std::unexpected(
            make_error(UnitErrorCode::unknown_symbol,
                       std::format("unit '{}': unknown symbol '{}' (see "
                                   "share/gtopt/units_catalog.json)",
                                   text,
                                   name)));
      }
      const auto& entry = cat->m_entries_[it->second.entry];
      if (it->second.alias == AliasStatus::deprecated) {
        if (mode == UnitMode::strict) {
          return std::unexpected(make_error(
              UnitErrorCode::deprecated_alias,
              std::format("unit '{}': '{}' is a deprecated alias of '{}' "
                          "(rejected in strict mode; write '{}')",
                          text,
                          name,
                          entry.symbol,
                          entry.symbol)));
        }
        warnings.push_back(
            std::format("unit '{}': deprecated alias '{}' normalized to '{}'",
                        text,
                        name,
                        entry.symbol));
      }
      if (entry.offset != 0.0) {
        saw_offset_unit = true;
      }
      return Unit {
          .canonical = entry.symbol,
          .factor = entry.factor,
          .offset = entry.offset,
          .dimension = entry.dimension,
      };
    }

    [[nodiscard]] std::expected<Unit, UnitError> primary()
    {
      if (pos >= tokens.size()) {
        return std::unexpected(syntax("unexpected end of expression"));
      }
      const auto& tok = tokens[pos];
      if (tok.kind == Kind::atom) {
        ++pos;
        return resolve_atom(tok.text);
      }
      if (tok.kind == Kind::lparen) {
        if (depth >= kMaxUnitParenDepth) {
          return std::unexpected(syntax(std::format(
              "parentheses nested deeper than {}", kMaxUnitParenDepth)));
        }
        ++pos;
        ++depth;
        auto inner = product();
        --depth;
        if (!inner) {
          return inner;
        }
        if (pos >= tokens.size() || tokens[pos].kind != Kind::rparen) {
          return std::unexpected(syntax("missing ')'"));
        }
        ++pos;
        inner->canonical = std::format("({})", inner->canonical);
        return inner;
      }
      return std::unexpected(syntax(std::format("unexpected '{}'", tok.text)));
    }

    [[nodiscard]] std::expected<Unit, UnitError> power()
    {
      auto base = primary();
      if (!base) {
        return base;
      }
      if (pos < tokens.size() && tokens[pos].kind == Kind::pow) {
        const int n = tokens[pos].exponent;
        ++pos;
        for (auto& e : base->dimension.exponents) {
          const int v = e * n;
          if (v < -kMaxExponent || v > kMaxExponent) {
            return std::unexpected(syntax("exponent out of range"));
          }
          e = static_cast<std::int16_t>(v);
        }
        base->factor = ipow(base->factor, n);
        base->canonical += std::format("^{}", n);
      }
      return base;
    }

    [[nodiscard]] std::expected<Unit, UnitError> product()
    {
      auto acc = power();
      if (!acc) {
        return acc;
      }
      while (
          pos < tokens.size()
          && (tokens[pos].kind == Kind::mul || tokens[pos].kind == Kind::div))
      {
        const bool divide = tokens[pos].kind == Kind::div;
        const std::string op = tokens[pos].text;
        ++pos;
        auto rhs = power();
        if (!rhs) {
          return rhs;
        }
        for (std::size_t i = 0; i < kMaxBaseDimensions; ++i) {
          const int v = divide
              ? acc->dimension.exponents.at(i) - rhs->dimension.exponents.at(i)
              : acc->dimension.exponents.at(i) + rhs->dimension.exponents.at(i);
          if (v < -kMaxExponent || v > kMaxExponent) {
            return std::unexpected(syntax("exponent out of range"));
          }
          acc->dimension.exponents.at(i) = static_cast<std::int16_t>(v);
        }
        acc->factor =
            divide ? acc->factor / rhs->factor : acc->factor * rhs->factor;
        acc->canonical += op;
        acc->canonical += rhs->canonical;
      }
      return acc;
    }
  };

  if (expr.empty()) {
    return Unit {.canonical = "1"};
  }
  if (expr.size() > kMaxUnitExpressionLength) {
    return std::unexpected(make_error(
        UnitErrorCode::syntax,
        std::format("unit expression of {} characters is longer than {} "
                    "(starts '{}')",
                    expr.size(),
                    kMaxUnitExpressionLength,
                    expr.substr(0, 32))));
  }
  Parser parser {
      .cat = this,
      .text = expr,
      .mode = mode,
  };
  if (auto lexed = parser.lex(); !lexed) {
    return std::unexpected(std::move(lexed.error()));
  }
  auto result = parser.product();
  if (!result) {
    return result;
  }
  if (parser.pos != parser.tokens.size()) {
    return std::unexpected(parser.syntax(
        std::format("unexpected '{}'", parser.tokens[parser.pos].text)));
  }
  if (parser.saw_offset_unit
      && (parser.tokens.size() != 1
          || parser.tokens.front().kind != Parser::Kind::atom))
  {
    return std::unexpected(make_error(
        UnitErrorCode::offset_unit,
        std::format("unit '{}': an offset unit (e.g. degC) may only be used "
                    "on its own, never inside a compound unit",
                    expr)));
  }
  result->offset = parser.saw_offset_unit ? result->offset : 0.0;
  result->warnings = std::move(parser.warnings);
  for (const auto& w : result->warnings) {
    SPDLOG_WARN("units: {}", w);
  }
  return result;
}

// ---------------------------------------------------------------------------
// Conversions
// ---------------------------------------------------------------------------

std::expected<double, UnitError> conversion_factor(const Unit& from,
                                                   const Unit& to)
{
  if (from.offset != 0.0 || to.offset != 0.0) {
    return std::unexpected(make_error(
        UnitErrorCode::offset_unit,
        std::format("'{}' -> '{}': offset units have no conversion factor; "
                    "use convert()",
                    from.canonical,
                    to.canonical)));
  }
  if (from.dimension != to.dimension) {
    return std::unexpected(make_error(
        UnitErrorCode::dimension_mismatch,
        std::format("cannot convert '{}' to '{}': incompatible dimensions",
                    from.canonical,
                    to.canonical)));
  }
  return from.factor / to.factor;
}

std::expected<double, UnitError> UnitCatalog::conversion_factor(
    std::string_view from, std::string_view to, UnitMode mode) const
{
  const auto f = parse(from, mode);
  if (!f) {
    return std::unexpected(f.error());
  }
  const auto t = parse(to, mode);
  if (!t) {
    return std::unexpected(t.error());
  }
  if (f->dimension != t->dimension) {
    return std::unexpected(
        make_error(UnitErrorCode::dimension_mismatch,
                   std::format("cannot convert '{}' [{}] to '{}' [{}]",
                               from,
                               dimension_string(f->dimension),
                               to,
                               dimension_string(t->dimension))));
  }
  return units::conversion_factor(*f, *t);
}

std::expected<double, UnitError> UnitCatalog::convert(double value,
                                                      std::string_view from,
                                                      std::string_view to,
                                                      UnitMode mode) const
{
  const auto f = parse(from, mode);
  if (!f) {
    return std::unexpected(f.error());
  }
  const auto t = parse(to, mode);
  if (!t) {
    return std::unexpected(t.error());
  }
  if (f->dimension != t->dimension) {
    return std::unexpected(
        make_error(UnitErrorCode::dimension_mismatch,
                   std::format("cannot convert '{}' [{}] to '{}' [{}]",
                               from,
                               dimension_string(f->dimension),
                               to,
                               dimension_string(t->dimension))));
  }
  if (f->offset == 0.0 && t->offset == 0.0) {
    return value * (f->factor / t->factor);
  }
  const double si = (value * f->factor) + f->offset;
  return (si - t->offset) / t->factor;
}

std::expected<double, UnitError> UnitCatalog::rescale_factor(
    const ScaledUnit& from, const ScaledUnit& to, UnitMode mode) const
{
  for (const auto* s : {&from, &to}) {
    if (!std::isfinite(s->scale) || s->scale == 0.0) {
      return std::unexpected(make_error(
          UnitErrorCode::invalid_scale,
          std::format("scale {} of unit '{}' must be finite and non-zero",
                      s->scale,
                      s->unit)));
    }
  }
  const auto k = conversion_factor(from.unit, to.unit, mode);
  if (!k) {
    return k;
  }
  return from.scale * *k / to.scale;
}

std::expected<double, UnitError> UnitCatalog::to_physical(
    double stored,
    const ScaledUnit& from,
    std::string_view target_unit,
    UnitMode mode) const
{
  const auto r = rescale_factor(from,
                                ScaledUnit {
                                    .unit = std::string {target_unit},
                                    .scale = 1.0,
                                },
                                mode);
  if (!r) {
    return r;
  }
  return stored * *r;
}

std::expected<void, UnitError> UnitCatalog::check_dimension(
    std::string_view expr, std::string_view reference, UnitMode mode) const
{
  const auto u = parse(expr, mode);
  if (!u) {
    return std::unexpected(u.error());
  }
  const auto r = parse(reference, mode);
  if (!r) {
    return std::unexpected(r.error());
  }
  if (u->dimension != r->dimension) {
    return std::unexpected(make_error(
        UnitErrorCode::dimension_mismatch,
        std::format("unit '{}' has dimension [{}], expected [{}] (like '{}')",
                    expr,
                    dimension_string(u->dimension),
                    dimension_string(r->dimension),
                    reference)));
  }
  return {};
}

// ---------------------------------------------------------------------------
// Singletons / loading
// ---------------------------------------------------------------------------

const UnitCatalog& UnitCatalog::instance()
{
  static const UnitCatalog catalog {kBuiltinUnitsCatalogJson};
  return catalog;
}

UnitCatalog load_units_catalog_for_tests()
{
  if (const char* env = std::getenv("GTOPT_UNITS_CATALOG_FILE");
      env != nullptr && *env != '\0')
  {
    const auto content = daw::read_file(env);
    if (!content) {
      throw std::runtime_error(std::format(
          "units_catalog: cannot read $GTOPT_UNITS_CATALOG_FILE='{}'", env));
    }
    return UnitCatalog {content.value()};
  }
  return UnitCatalog {kBuiltinUnitsCatalogJson};
}

}  // namespace gtopt::units
