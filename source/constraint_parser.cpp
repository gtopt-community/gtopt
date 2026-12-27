/**
 * @file      constraint_parser.cpp
 * @brief     Implementation of the user constraint expression parser
 * @date      Wed Mar 12 03:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include <gtopt/ampl_attribute_aliases.hpp>
#include <gtopt/block_lp.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/time_windows.hpp>

namespace gtopt
{

namespace
{

/// Format a diagnostic error message with caret pointer and optional hint.
///
/// Layout:
/// ```
/// Parse error at column N: <message>
///   <source>
///        ^
///   hint: <hint>
/// ```
[[nodiscard]] std::string format_error_with_caret(std::string_view source,
                                                  std::size_t column,
                                                  std::string_view message,
                                                  std::string_view hint)
{
  std::string out =
      std::format("Parse error at column {}: {}", column + 1, message);
  if (!source.empty()) {
    out += "\n  ";
    // Untrusted text: control bytes are masked and newlines flattened so
    // the caret below stays aligned and no terminal escape is echoed.
    out += printable_for_diagnostic(source);
    out += "\n  ";
    const std::size_t padding = column < source.size() ? column : source.size();
    out.append(padding, ' ');
    out += '^';
  }
  if (!hint.empty()) {
    out += "\n  hint: ";
    out += hint;
  }
  return out;
}

}  // namespace

// ── Comment stripping ───────────────────────────────────────────────────────

std::string ConstraintParser::strip_comments(std::string_view input)
{
  std::string result;
  result.reserve(input.size());

  // Quote character of the string literal being copied ('\0' outside a
  // literal).  Comment markers inside a literal are part of the string —
  // element names such as "TARONG#2" are legal.
  char quote = '\0';
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (quote != '\0') {
      result += input[i];
      if (input[i] == '\\' && i + 1 < input.size()) {
        result += input[++i];  // escaped character stays verbatim
      } else if (input[i] == quote) {
        quote = '\0';
      }
      continue;
    }
    if (input[i] == '"' || input[i] == '\'') {
      quote = input[i];
      result += input[i];
      continue;
    }
    // Line comment: # or // — blanked byte for byte (not removed) so a
    // diagnostic column of the stripped text is a column of the input.
    if (input[i] == '#'
        || (input[i] == '/' && i + 1 < input.size() && input[i + 1] == '/'))
    {
      while (i < input.size() && input[i] != '\n') {
        result += ' ';
        ++i;
      }
      if (i < input.size()) {
        result += input[i];  // keep the newline
      }
      continue;
    }
    result += input[i];
  }
  return result;
}

// ── Numeric literals ────────────────────────────────────────────────────────

namespace
{
[[nodiscard]] constexpr bool is_digit_char(char c) noexcept
{
  return c >= '0' && c <= '9';
}

/// True when @p c is a control byte (C0 range or DEL).
[[nodiscard]] constexpr bool is_control_char(char c) noexcept
{
  const auto u = static_cast<unsigned char>(c);
  return u < 0x20 || u == 0x7F;
}

/// A character for a diagnostic: itself when printable ASCII, else
/// `\xNN`.
[[nodiscard]] std::string char_for_diagnostic(char c)
{
  const auto u = static_cast<unsigned char>(c);
  if (u >= 0x20 && u < 0x7F) {
    std::string out(1, c);
    return out;
  }
  return std::format("\\x{:02X}", static_cast<unsigned>(u));
}

}  // namespace

std::expected<std::size_t, std::string> scan_numeric_literal(
    std::string_view src, std::size_t pos)
{
  const auto start = pos;
  const auto n = src.size();
  const auto digit_at = [&](std::size_t i)
  { return i < n && is_digit_char(src[i]); };
  const auto skip_digits = [&](std::size_t i)
  {
    while (digit_at(i)) {
      ++i;
    }
    return i;
  };

  pos = skip_digits(pos);
  const bool int_digits = pos > start;
  bool frac_digits = false;
  // A '.' belongs to the literal unless it opens a `..` range token.
  if (pos < n && src[pos] == '.' && (pos + 1 >= n || src[pos + 1] != '.')) {
    const auto frac_start = pos + 1;
    pos = skip_digits(frac_start);
    frac_digits = pos > frac_start;
  }
  if (!int_digits && !frac_digits) {
    return std::unexpected(std::string {"expected a number"});
  }
  if (pos < n && (src[pos] == 'e' || src[pos] == 'E')) {
    auto exp_pos = pos + 1;
    if (exp_pos < n && (src[exp_pos] == '+' || src[exp_pos] == '-')) {
      ++exp_pos;
    }
    if (!digit_at(exp_pos)) {
      return std::unexpected(
          std::format("malformed number '{}': exponent needs digits after '{}'",
                      src.substr(start, exp_pos - start),
                      src.substr(pos, exp_pos - pos)));
    }
    pos = skip_digits(exp_pos);
  }
  if (pos + 1 < n && src[pos] == '.' && is_digit_char(src[pos + 1])) {
    const auto end = skip_digits(pos + 1);
    return std::unexpected(
        std::format("malformed number '{}': more than one decimal point",
                    src.substr(start, end - start)));
  }
  return pos;
}

std::expected<double, std::string> parse_numeric_literal(std::string_view text)
{
  double value = 0.0;
  const auto* const first = text.data();
  const auto* const last = first + text.size();
  const auto [ptr, ec] =
      std::from_chars(first, last, value, std::chars_format::general);
  if (ec == std::errc::result_out_of_range) {
    return std::unexpected(std::format(
        "numeric literal '{}' is out of the double-precision range", text));
  }
  if (ec != std::errc {} || ptr != last) {
    return std::unexpected(std::format("malformed numeric literal '{}'", text));
  }
  return value;
}

std::string printable_for_diagnostic(std::string_view text)
{
  std::string out {text};
  for (auto& c : out) {
    if (c == '\n' || c == '\r' || c == '\t') {
      c = ' ';
    } else if (is_control_char(c)) {
      c = '?';
    }
  }
  return out;
}

namespace
{
/// Value of a NUMBER token.  The lexer already validated the literal, so
/// the error branch is a defensive guard, never a silent fallback.
[[nodiscard]] double number_token_value(const std::string& text)
{
  const auto value = parse_numeric_literal(text);
  if (!value) {
    throw std::invalid_argument(value.error());
  }
  return *value;
}

/// True when @p text is a plain unsigned integer literal (digits only).
[[nodiscard]] bool is_integer_literal(std::string_view text) noexcept
{
  return !text.empty() && std::ranges::all_of(text, is_digit_char);
}
}  // namespace

// ── Lexer implementation ────────────────────────────────────────────────────

ConstraintParser::Lexer::Lexer(std::string_view input,
                               std::size_t max_identifier_length,
                               std::size_t max_string_length) noexcept
    : m_input_(input)
    , m_max_identifier_length_(max_identifier_length)
    , m_max_string_length_(max_string_length)
{
}

void ConstraintParser::Lexer::skip_whitespace_and_comments() noexcept
{
  while (m_pos_ < m_input_.size()
         && std::isspace(static_cast<unsigned char>(m_input_[m_pos_])) != 0)
  {
    ++m_pos_;
  }
}

ConstraintParser::Token ConstraintParser::Lexer::scan_number()
{
  const auto start = m_pos_;
  const auto fail = [&](const std::string& msg)
  {
    constexpr std::string_view kHint =
        "write numbers as 12, 1.5, .5, 2.5e3, 1e-06 or 1E+3";
    throw ConstraintParseError(
        format_error_with_caret(m_input_, start, msg, kHint),
        msg,
        std::string {kHint},
        start);
  };
  const auto end = scan_numeric_literal(m_input_, start);
  if (!end) {
    fail(end.error());
  }
  m_pos_ = *end;
  auto text = std::string {m_input_.substr(start, m_pos_ - start)};
  if (const auto value = parse_numeric_literal(text); !value) {
    fail(value.error());
  }
  return Token {
      .type = TokenType::NUMBER,
      .value = std::move(text),
      .start_pos = start,
  };
}

ConstraintParser::Token ConstraintParser::Lexer::scan_string()
{
  const auto start = m_pos_;
  const char quote = m_input_[m_pos_];  // remember opening quote (" or ')
  ++m_pos_;  // skip opening quote
  std::string result;
  const auto fail = [&](std::size_t column, const std::string& msg)
  {
    constexpr std::string_view kHint =
        "element names and descriptions are printable text on one line";
    throw ConstraintParseError(
        format_error_with_caret(m_input_, column, msg, kHint),
        msg,
        std::string {kHint},
        column);
  };
  while (m_pos_ < m_input_.size() && m_input_[m_pos_] != quote) {
    if (m_input_[m_pos_] == '\\' && m_pos_ + 1 < m_input_.size()) {
      ++m_pos_;  // skip backslash
    }
    // A control byte (NUL, ESC, newline, ...) inside a name is never
    // valid and would leak into LP names, logs and output files.
    if (is_control_char(m_input_[m_pos_]) && m_input_[m_pos_] != '\t') {
      fail(m_pos_,
           std::format("control character '{}' inside a string literal",
                       char_for_diagnostic(m_input_[m_pos_])));
    }
    if (result.size() >= m_max_string_length_) {
      fail(start,
           std::format("string literal longer than the limit of {} bytes "
                       "(pampl_limits.max_string_length)",
                       m_max_string_length_));
    }
    result += m_input_[m_pos_];
    ++m_pos_;
  }
  if (m_pos_ >= m_input_.size()) {
    constexpr std::string_view kMsg = "unterminated string literal";
    constexpr std::string_view kHint = "close the string with a matching quote";
    throw ConstraintParseError(
        format_error_with_caret(m_input_, start, kMsg, kHint),
        std::string {kMsg},
        std::string {kHint},
        start);
  }
  ++m_pos_;  // skip closing quote
  return Token {
      .type = TokenType::STRING,
      .value = std::move(result),
      .start_pos = start,
  };
}

ConstraintParser::Token ConstraintParser::Lexer::scan_ident()
{
  const auto start = m_pos_;
  while (m_pos_ < m_input_.size()
         && (std::isalnum(static_cast<unsigned char>(m_input_[m_pos_])) != 0
             || m_input_[m_pos_] == '_'))
  {
    ++m_pos_;
  }
  if (m_pos_ - start > m_max_identifier_length_) {
    const std::string msg = std::format(
        "identifier longer than the limit of {} characters "
        "(pampl_limits.max_identifier_length)",
        m_max_identifier_length_);
    constexpr std::string_view kHint = "use a shorter name";
    throw ConstraintParseError(
        format_error_with_caret(m_input_, start, msg, kHint),
        msg,
        std::string {kHint},
        start);
  }
  return Token {
      .type = TokenType::IDENT,
      .value = std::string {m_input_.substr(start, m_pos_ - start)},
      .start_pos = start,
  };
}

ConstraintParser::Token ConstraintParser::Lexer::next()
{
  skip_whitespace_and_comments();

  if (m_pos_ >= m_input_.size()) {
    return Token {
        .type = TokenType::END,
        .value = {},
        .start_pos = m_pos_,
    };
  }

  const auto start = m_pos_;
  const char c = m_input_[m_pos_];

  // Two-character operators
  if (m_pos_ + 1 < m_input_.size()) {
    const char next_c = m_input_[m_pos_ + 1];
    if (c == '<' && next_c == '=') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::LEQ,
          .value = "<=",
          .start_pos = start,
      };
    }
    if (c == '>' && next_c == '=') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::GEQ,
          .value = ">=",
          .start_pos = start,
      };
    }
    if (c == '<' && next_c == '>') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::NE,
          .value = "<>",
          .start_pos = start,
      };
    }
    if (c == '!' && next_c == '=') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::NE,
          .value = "!=",
          .start_pos = start,
      };
    }
    if (c == '=' && next_c == '=') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::EQ,
          .value = "==",
          .start_pos = start,
      };
    }
    if (c == '.' && next_c == '.') {
      m_pos_ += 2;
      return Token {
          .type = TokenType::DOTDOT,
          .value = "..",
          .start_pos = start,
      };
    }
  }

  // Leading-dot number `.5` (an attribute after `.` is an identifier, so a
  // digit after `.` can only start a fraction).
  if (c == '.' && m_pos_ + 1 < m_input_.size()
      && std::isdigit(static_cast<unsigned char>(m_input_[m_pos_ + 1])) != 0)
  {
    return scan_number();
  }

  // Single-character tokens
  switch (c) {
    case '(':
      ++m_pos_;
      return Token {
          .type = TokenType::LPAREN,
          .value = "(",
          .start_pos = start,
      };
    case ')':
      ++m_pos_;
      return Token {
          .type = TokenType::RPAREN,
          .value = ")",
          .start_pos = start,
      };
    case '{':
      ++m_pos_;
      return Token {
          .type = TokenType::LBRACE,
          .value = "{",
          .start_pos = start,
      };
    case '}':
      ++m_pos_;
      return Token {
          .type = TokenType::RBRACE,
          .value = "}",
          .start_pos = start,
      };
    case '[':
      ++m_pos_;
      return Token {
          .type = TokenType::LBRACKET,
          .value = "[",
          .start_pos = start,
      };
    case ']':
      ++m_pos_;
      return Token {
          .type = TokenType::RBRACKET,
          .value = "]",
          .start_pos = start,
      };
    case '.':
      ++m_pos_;
      return Token {
          .type = TokenType::DOT,
          .value = ".",
          .start_pos = start,
      };
    case '*':
      ++m_pos_;
      return Token {
          .type = TokenType::STAR,
          .value = "*",
          .start_pos = start,
      };
    case '/':
      // `//` line comments are stripped before lexing, so a bare `/`
      // is always division.
      ++m_pos_;
      return Token {
          .type = TokenType::SLASH,
          .value = "/",
          .start_pos = start,
      };
    case '+':
      ++m_pos_;
      return Token {
          .type = TokenType::PLUS,
          .value = "+",
          .start_pos = start,
      };
    case '-':
      ++m_pos_;
      return Token {
          .type = TokenType::MINUS,
          .value = "-",
          .start_pos = start,
      };
    case '=':
      ++m_pos_;
      return Token {
          .type = TokenType::EQ,
          .value = "=",
          .start_pos = start,
      };
    case '<':
      ++m_pos_;
      return Token {
          .type = TokenType::LT,
          .value = "<",
          .start_pos = start,
      };
    case '>':
      ++m_pos_;
      return Token {
          .type = TokenType::GT,
          .value = ">",
          .start_pos = start,
      };
    case ',':
      ++m_pos_;
      return Token {
          .type = TokenType::COMMA,
          .value = ",",
          .start_pos = start,
      };
    case ':':
      ++m_pos_;
      return Token {
          .type = TokenType::COLON,
          .value = ":",
          .start_pos = start,
      };
    case '"':
    case '\'':
      return scan_string();
    default:
      break;
  }

  // Numbers
  if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
    return scan_number();
  }

  // Identifiers
  if (std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_') {
    return scan_ident();
  }

  const std::string msg =
      std::format("unexpected character '{}'", char_for_diagnostic(c));
  constexpr std::string_view kHint =
      "remove the stray character or quote it as a string literal";
  throw ConstraintParseError(
      format_error_with_caret(m_input_, start, msg, kHint),
      msg,
      std::string {kHint},
      start);
}

ConstraintParser::Token ConstraintParser::Lexer::peek()
{
  const auto saved_pos = m_pos_;
  auto token = next();
  m_pos_ = saved_pos;
  return token;
}

// ── Parser implementation ─────────────────────────────────────────────────

ConstraintParser::Parser::Parser(Lexer lexer,
                                 std::string_view raw_source,
                                 const PamplLimits& limits)
    : m_lexer_(lexer)
    , m_raw_source_(raw_source)
    , m_max_depth_(limits.effective_max_nesting_depth())
    , m_max_expansion_(limits.effective_max_expansion_size())
    , m_max_tokens_(limits.effective_max_expression_tokens())
    , m_max_abs_value_(limits.effective_max_abs_value())
    , m_reject_trivial_(limits.effective_reject_trivial_constraints())
{
  advance();
}

void ConstraintParser::Parser::advance()
{
  m_current_ = m_lexer_.next();
  if (++m_token_count_ > m_max_tokens_) {
    error_at_current(std::format("expression has more than {} tokens "
                                 "(pampl_limits.max_expression_tokens)",
                                 m_max_tokens_),
                     "split the constraint, or aggregate with sum(...)");
  }
}

void ConstraintParser::Parser::check_value(double value,
                                           std::size_t column,
                                           std::string_view what) const
{
  if (!std::isfinite(value)) {
    error_at(column,
             std::format("{} is not a finite number ({}): it would poison "
                         "the LP",
                         what,
                         value),
             "check for overflowing products or divisions by tiny numbers");
  }
  if (std::abs(value) > m_max_abs_value_) {
    error_at(column,
             std::format("{} {:g} exceeds the magnitude limit {:g} "
                         "(pampl_limits.max_abs_value)",
                         what,
                         value,
                         m_max_abs_value_),
             "rescale the constraint (e.g. MW instead of W, M$ instead of $)");
  }
}

void ConstraintParser::Parser::check_term_values(
    const std::vector<ConstraintTerm>& terms, std::size_t fallback_column) const
{
  for (const auto& t : terms) {
    const auto col = t.column > 0 ? t.column - 1 : fallback_column;
    check_value(t.coefficient, col, "coefficient");
    if (t.coeff_profile) {
      for (const double v : *t.coeff_profile) {
        check_value(v, col, "coefficient profile entry");
      }
    }
    if (t.abs_expr) {
      check_term_values(t.abs_expr->inner, col);
    }
    if (t.minmax_expr) {
      for (const auto& arg : t.minmax_expr->args) {
        check_term_values(arg, col);
      }
    }
    if (t.if_expr) {
      check_term_values(t.if_expr->then_branch, col);
      check_term_values(t.if_expr->else_branch, col);
    }
    if (t.time_agg) {
      check_term_values(t.time_agg->inner, col);
    }
  }
}

void ConstraintParser::Parser::check_values(const ConstraintExpr& expr) const
{
  check_term_values(expr.terms, 0);
  const auto col = m_current_.start_pos;
  check_value(expr.rhs, col, "right-hand side");
  if (expr.lower_bound) {
    check_value(*expr.lower_bound, col, "range lower bound");
  }
  if (expr.upper_bound) {
    check_value(*expr.upper_bound, col, "range upper bound");
  }
}

std::string_view ConstraintParser::Parser::token_type_name(
    TokenType type) noexcept
{
  switch (type) {
    case TokenType::END:
      return "end of input";
    case TokenType::NUMBER:
      return "number";
    case TokenType::STRING:
      return "string literal";
    case TokenType::IDENT:
      return "identifier";
    case TokenType::LPAREN:
      return "'('";
    case TokenType::RPAREN:
      return "')'";
    case TokenType::LBRACE:
      return "'{'";
    case TokenType::RBRACE:
      return "'}'";
    case TokenType::LBRACKET:
      return "'['";
    case TokenType::RBRACKET:
      return "']'";
    case TokenType::DOT:
      return "'.'";
    case TokenType::STAR:
      return "'*'";
    case TokenType::SLASH:
      return "'/'";
    case TokenType::PLUS:
      return "'+'";
    case TokenType::MINUS:
      return "'-'";
    case TokenType::LEQ:
      return "'<='";
    case TokenType::GEQ:
      return "'>='";
    case TokenType::EQ:
      return "'='";
    case TokenType::LT:
      return "'<'";
    case TokenType::GT:
      return "'>'";
    case TokenType::NE:
      return "'!='";
    case TokenType::COMMA:
      return "','";
    case TokenType::COLON:
      return "':'";
    case TokenType::DOTDOT:
      return "'..'";
  }
  return "unknown token";
}

void ConstraintParser::Parser::error_at(std::size_t column,
                                        const std::string& message,
                                        std::string_view hint) const
{
  throw ConstraintParseError(
      format_error_with_caret(m_raw_source_, column, message, hint),
      message,
      std::string {hint},
      column);
}

void ConstraintParser::Parser::error_at_current(const std::string& message,
                                                std::string_view hint) const
{
  error_at(m_current_.start_pos, message, hint);
}

void ConstraintParser::Parser::expect(TokenType type)
{
  expect(type, {});
}

void ConstraintParser::Parser::expect(TokenType type, std::string_view hint)
{
  if (m_current_.type != type) {
    error_at_current(std::format("expected {}, got '{}'",
                                 token_type_name(type),
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     hint);
  }
  advance();
}

bool ConstraintParser::Parser::match(TokenType type)
{
  if (m_current_.type == type) {
    advance();
    return true;
  }
  return false;
}

/// Deprecated element-type spellings folded onto their canonical type:
/// ``simple_commitment`` elements are Commitments since the merge, so
/// ``simple_commitment("x").status`` reads ``commitment("x").status``.
// cppcheck-suppress passedByValue ; sink parameter, returned by move
std::string ConstraintParser::Parser::canonical_element_type(std::string name)
{
  for (const auto& [alias, canonical] : ampl_class_aliases) {
    if (name == alias) {
      return std::string {canonical};
    }
  }
  return name;
}

/// Accepted attribute spellings folded onto the registered LP-variable
/// attribute (`bus.angle` → `theta`, `reserve_provision.down` → `dn`,
/// `battery.spill` → `drain`, … — see ampl_attribute_aliases.hpp).  A
/// `_prev` suffix is kept: `bus("b").angle_prev` → `theta_prev`.
// cppcheck-suppress passedByValue ; sink parameter, returned by move
std::string ConstraintParser::canonical_attribute(std::string_view type,
                                                  std::string attribute)
{
  constexpr std::string_view prev_suffix {"_prev"};
  if (const auto canonical = canonical_ampl_attribute(type, attribute)) {
    return std::string {*canonical};
  }
  if (attribute.ends_with(prev_suffix)) {
    const auto base = std::string_view {attribute}.substr(
        0, attribute.size() - prev_suffix.size());
    if (const auto canonical = canonical_ampl_attribute(type, base)) {
      return std::string {*canonical} + std::string {prev_suffix};
    }
  }
  return attribute;
}

namespace
{
[[nodiscard]] bool is_element_type_name(std::string_view name) noexcept
{
  return name == "generator" || name == "demand" || name == "line"
      || name == "battery" || name == "converter" || name == "reservoir"
      || name == "bus" || name == "waterway" || name == "turbine"
      || name == "junction" || name == "flow" || name == "seepage"
      || name == "reserve_provision" || name == "reserve_zone"
      || name == "flow_right" || name == "volume_right"
      || name == "lng_terminal" || name == "fuel" || name == "fuel_group"
      || name == "emission_zone" || name == "emission_source"
      || name == "commitment" || name == "simple_commitment"
      || name == "filtration" || name == "decision_variable"
      || name == "flowgate"
      // OperationTable: its outputs are data of the right-hand side.
      || name == "operation_table"
      // Multi-carrier family (hydrogen economy): electrolyser input,
      // hydrogen storage flows and hydrogen offtake columns.
      || name == "carrier_converter" || name == "hydrogen_storage"
      || name == "hydrogen_demand"
      // Generic commodities: technology activity / capacity, commodity
      // offtakes and stocks.
      || name == "carrier_process"
      || name == "commodity_demand"
      // OperatingMap: per-block ratio / state parameters (#1147).
      || name == "operating_map" || name == "commodity_storage"
      || name == "commodity_node"
      // Gas network: node pressure, supply / pipe / compressor
      // flows and shedding columns.
      || name == "gas_node" || name == "gas_supply" || name == "gas_demand"
      || name == "gas_pipe"
      || name == "gas_compressor"
      // Gas turbine: linked generation / fuel draw + heat_rate param.
      || name == "gas_turbine"
      // Diesel carrier (node balance, tank, route / supply flows,
      // shedding, generator fuel draw).
      || name == "diesel_node" || name == "diesel_tank"
      || name == "diesel_route" || name == "diesel_supply"
      || name == "diesel_demand"
      || name == "diesel_generator_link"
      // Fuel-oil carrier (node balance, tank, route / supply flows,
      // shedding, generator fuel draw).
      || name == "fuel_oil_node" || name == "fuel_oil_tank"
      || name == "fuel_oil_route" || name == "fuel_oil_supply"
      || name == "fuel_oil_demand"
      || name == "fuel_oil_generator_link"
      // Thermal-use fuels (node, supply, offtake, biomass burner) and
      // the useful-heat demand.
      || name == "firewood_node" || name == "firewood_supply"
      || name == "firewood_demand" || name == "firewood_generator_link"
      || name == "lpg_node" || name == "lpg_supply" || name == "lpg_demand"
      || name == "kerosene_node" || name == "kerosene_supply"
      || name == "kerosene_demand"
      || name == "thermal_demand"
      // Coal carrier (grade nodes, stockpiles, routes, supplies,
      // offtake, burner blend).
      || name == "coal_node" || name == "coal_stockpile" || name == "coal_route"
      || name == "coal_supply" || name == "coal_demand"
      || name == "coal_generator_link"
      // Remaining classes with registered AMPL variables, parameters
      // or iterators (`ampl_dispatch_registry.cpp`); without them here
      // their `class("x").attr` references could not be parsed at all.
      || name == "thermal_node" || name == "thermal_storage"
      || name == "hydrogen_node" || name == "ammonia_node"
      || name == "ammonia_storage" || name == "allowance_pool"
      || name == "inertia_zone" || name == "inertia_provision"
      || name == "reliability_zone" || name == "line_commitment"
      || name == "reservoir_discharge_limit" || name == "user_constraint"
      || name == "capacitor";
}

[[nodiscard]] bool is_singleton_class_name(std::string_view name) noexcept
{
  return name == "options" || name == "system" || name == "stage"
      || name == "block";
}
}  // namespace

bool ConstraintParser::Parser::is_element_type(const std::string& name)
{
  return is_element_type_name(name);
}

bool ConstraintParser::is_element_class(std::string_view name) noexcept
{
  return is_element_type_name(name);
}

bool ConstraintParser::is_reserved_name(std::string_view name) noexcept
{
  // Words with a meaning inside an expression: a param / set of that
  // name would be unreachable or change how the expression parses.
  static constexpr std::array<std::string_view, 17> kKeywords {
      "sum",
      "abs",
      "state",
      "prev",
      "max",
      "min",
      "if",
      "then",
      "else",
      "for",
      "in",
      "all",
      "and",
      "dur",
      "day",
      "scenario",
      "month",
  };
  return std::ranges::contains(kKeywords, name) || is_element_type_name(name)
      || is_singleton_class_name(name);
}

bool ConstraintParser::Parser::is_singleton_class(const std::string& name)
{
  // Singleton classes expose globally-scoped read-only scalars and are
  // parsed as `class.attribute` (no parens, no element id).  The set of
  // legal scalars is enforced by the resolver against the allow-list
  // registered in `system_lp.cpp::register_all_ampl_element_names`,
  // except for `stage.*` whose values come from the active StageLP at
  // resolution time (calendar metadata of the stage being assembled).
  // `block.*` likewise reads the active BlockLP (currently `block.duration`),
  // and additionally folds into a term's `duration_weighted` Δt factor when
  // it multiplies a variable (see `multiply_terms`).
  return is_singleton_class_name(name);
}

ConstraintExpr ConstraintParser::Parser::parse_constraint()
{
  ConstraintExpr result;

  // Parse the left-hand side expression
  auto lhs_terms = parse_add_expr();

  // Determine constraint type
  ConstraintType ctype {};
  if (m_current_.type == TokenType::LEQ) {
    ctype = ConstraintType::LESS_EQUAL;
    advance();
  } else if (m_current_.type == TokenType::GEQ) {
    ctype = ConstraintType::GREATER_EQUAL;
    advance();
  } else if (m_current_.type == TokenType::EQ) {
    ctype = ConstraintType::EQUAL;
    advance();
  } else {
    error_at_current(
        std::format(
            "expected constraint operator (<=, >=, =), got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "use '=' for equality (not '==')");
  }

  // Parse the right-hand side expression
  auto rhs_terms = parse_add_expr();

  // Check for range constraint: lhs <= mid <= rhs
  if ((ctype == ConstraintType::LESS_EQUAL && m_current_.type == TokenType::LEQ)
      || (ctype == ConstraintType::GREATER_EQUAL
          && m_current_.type == TokenType::GEQ))
  {
    // This is a range constraint
    advance();
    const auto rhs2_terms = parse_add_expr();

    // For range: lower <= expr <= upper
    // lhs_terms should be a constant (the lower bound)
    // rhs_terms is the expression
    // rhs2_terms is the upper bound (constant)
    double lower_val = 0.0;
    double upper_val = 0.0;

    const auto is_non_const = [](const ConstraintTerm& t)
    {
      return t.element.has_value() || t.sum_ref.has_value()
          || t.param_name.has_value() || t.abs_expr || t.minmax_expr
          || t.if_expr || t.time_agg || t.coeff_profile.has_value()
          || !t.interp_factors.empty();
    };

    // Extract lower bound from lhs_terms
    for (const auto& term : lhs_terms) {
      if (is_non_const(term)) {
        error_at_current(
            "range constraint bounds must be numeric constants",
            "use `lower <= expr <= upper` with constant lower and upper");
      }
      lower_val += term.coefficient;
    }

    // Extract upper bound from rhs2_terms
    for (const auto& term : rhs2_terms) {
      if (is_non_const(term)) {
        error_at_current(
            "range constraint bounds must be numeric constants",
            "use `lower <= expr <= upper` with constant lower and upper");
      }
      upper_val += term.coefficient;
    }

    // abs / min / max are convex on ONE side only: a two-sided range
    // around them is non-convex.  Reject here, with the caret, instead
    // of at LP build (where it surfaced as a generic convexity error).
    for (const auto& term : rhs_terms) {
      if (term.abs_expr || term.minmax_expr) {
        error_at(term.column > 0 ? term.column - 1 : 0,
                 "abs / max / min cannot appear in a range constraint "
                 "(`lower <= expr <= upper`): the envelope is convex on one "
                 "side only",
                 "split it into two single-sided constraints, keeping the "
                 "wrapper on its convex side (`abs(x) <= hi`)");
      }
    }

    // The middle expression (rhs_terms) becomes the constraint terms
    // Adjust bounds for any constants in the middle expression
    double mid_const = 0.0;
    std::vector<ConstraintTerm> var_terms;
    for (auto& term : rhs_terms) {
      if (is_non_const(term)) {
        var_terms.push_back(std::move(term));
      } else {
        mid_const += term.coefficient;
      }
    }

    if (ctype == ConstraintType::GREATER_EQUAL) {
      // >= range: upper >= expr >= lower
      std::swap(lower_val, upper_val);
    }

    result.terms = std::move(var_terms);
    result.constraint_type = ConstraintType::RANGE;
    result.lower_bound = lower_val - mid_const;
    result.upper_bound = upper_val - mid_const;
  } else {
    // Single constraint: move all variables to LHS, constants to RHS
    double rhs_const = 0.0;
    std::vector<ConstraintTerm> all_terms;

    // Helper: true if a term references a variable, named parameter,
    // or nonlinear wrapper (abs/min/max/if).
    const auto is_non_constant = [](const ConstraintTerm& t)
    {
      return t.element.has_value() || t.sum_ref.has_value()
          || t.param_name.has_value() || t.abs_expr || t.minmax_expr
          || t.if_expr || t.time_agg || t.coeff_profile.has_value()
          || !t.interp_factors.empty();
    };

    // LHS terms stay as-is
    for (auto& term : lhs_terms) {
      if (is_non_constant(term)) {
        all_terms.push_back(std::move(term));
      } else {
        rhs_const -= term.coefficient;  // move constant to RHS
      }
    }

    // RHS terms get negated and moved to LHS
    for (auto& term : rhs_terms) {
      if (is_non_constant(term)) {
        term.coefficient = -term.coefficient;
        all_terms.push_back(std::move(term));
      } else {
        rhs_const += term.coefficient;
      }
    }

    result.terms = std::move(all_terms);
    result.constraint_type = ctype;
    result.rhs = rhs_const;
  }

  // A per-block coefficient profile must always be attached to a
  // variable-bearing term (via `[...] * variable`).  A profile that
  // survived parsing without a variable (e.g. a bare `[1,2,3] <= 0`)
  // would silently contribute nothing at LP assembly — reject it here.
  for (const auto& t : result.terms) {
    if (!t.interp_factors.empty()
        && !(t.element || t.sum_ref || t.abs_expr || t.minmax_expr || t.if_expr
             || t.time_agg))
    {
      error_at_current(
          "interp() / pwl() must multiply a variable term",
          "write `interp(cop, tg, tc) * carrier_process(\"ads\").activity`; "
          "a data-only interp on the right-hand side is not supported yet");
    }
    if (t.coeff_profile
        && !(t.element || t.sum_ref || t.param_name || t.abs_expr
             || t.minmax_expr || t.if_expr || t.time_agg))
    {
      error_at_current(
          "a per-block coefficient profile must multiply a variable term",
          "write `[1,2,3] * generator(\"G1\").generation`, not a bare "
          "profile");
    }
  }

  check_window_places(result.terms, /*nested=*/false);

  // Parse optional for clause
  if (m_current_.type == TokenType::COMMA) {
    advance();
    if (m_current_.type != TokenType::IDENT || m_current_.value != "for") {
      error_at_current(std::format("expected 'for' after ',', got '{}'",
                                   m_current_.value.empty() ? "end of input"
                                                            : m_current_.value),
                       "write `<expr> <= rhs, for(stage in {1,2})`");
    }
    advance();
    result.domain = parse_for_clause();
  } else if (m_current_.type == TokenType::IDENT && m_current_.value == "for") {
    advance();
    result.domain = parse_for_clause();
  }

  // Nothing may follow: input after a complete constraint (`x = 1 = 2`,
  // `x <= 5 y`, `x <= 5 >= 3`) used to be dropped silently, turning a
  // typo into a different constraint.
  if (m_current_.type != TokenType::END) {
    error_at_current(
        std::format("unexpected '{}' after the end of the constraint",
                    m_current_.value),
        "a constraint is `lhs <op> rhs [, for(...)]`; chained comparisons "
        "are only `lower <= expr <= upper`");
  }

  check_values(result);

  if (m_reject_trivial_) {
    if (result.terms.empty()) {
      error_at(0,
               "constraint has no variable or parameter term: it is a "
               "constant relation (always true or always false)",
               "reference at least one element attribute or parameter; "
               "pampl_limits.reject_trivial_constraints = false accepts it");
    }
    if (result.lower_bound && result.upper_bound
        && *result.lower_bound > *result.upper_bound)
    {
      error_at(0,
               std::format("range constraint lower bound {:g} exceeds its "
                           "upper bound {:g}: always infeasible",
                           *result.lower_bound,
                           *result.upper_bound),
               "swap the bounds");
    }
  }

  return result;
}

namespace
{

// ── Linear-expression helpers ──────────────────────────────────────────────
//
// Expressions are represented as `std::vector<ConstraintTerm>`.  A term
// that has none of `element`, `sum_ref`, or `param_name` set is a pure
// constant contributing `coefficient` to the expression value.  The helpers
// below manipulate such vectors while preserving linearity.

/// Return the sum of coefficients if every term is a pure constant;
/// return nullopt if any term references a variable, parameter,
/// nonlinear wrapper (`abs`, `min`/`max`, `if`), or carries a per-block
/// coefficient profile (a profile is not a plain scalar constant).
std::optional<double> extract_constant(
    const std::vector<ConstraintTerm>& terms) noexcept
{
  double acc = 0.0;
  for (const auto& t : terms) {
    if (t.element || t.sum_ref || t.param_name || t.abs_expr || t.minmax_expr
        || t.if_expr || t.time_agg || t.coeff_profile
        || !t.interp_factors.empty())
    {
      return std::nullopt;
    }
    acc += t.coefficient;
  }
  return acc;
}

/// If @p terms is exactly one pure-profile term (a per-block coefficient
/// profile with no element/sum/param/wrapper), return its profile values;
/// otherwise nullopt.  Used by `multiply_terms` to detect the
/// `[v0, v1, ...] * variable` form.  A pure-profile term's scalar
/// `coefficient` is always 1.0 (any scaling is folded into the profile
/// entries by `scale_terms`), so the profile alone is authoritative.
std::optional<std::vector<double>> extract_profile(
    const std::vector<ConstraintTerm>& terms)
{
  if (terms.size() != 1) {
    return std::nullopt;
  }
  const auto& t = terms.front();
  if (t.element || t.sum_ref || t.param_name || t.abs_expr || t.minmax_expr
      || t.if_expr || t.time_agg || !t.coeff_profile)
  {
    return std::nullopt;
  }
  // `t.coeff_profile` is the same `std::optional<std::vector<double>>` as
  // the return type and is guaranteed engaged here — return it directly
  // (a `*`-dereference + re-wrap would be flagged as an error-prone
  // optional round-trip).
  return t.coeff_profile;
}

void scale_terms(std::vector<ConstraintTerm>& terms, double k) noexcept
{
  for (auto& t : terms) {
    if (t.coeff_profile) {
      // Profile terms keep `coefficient == 1.0` and fold the scalar into
      // every profile entry so the profile remains authoritative (and
      // `extract_profile` need not re-apply `coefficient`).
      for (auto& v : *t.coeff_profile) {
        v *= k;
      }
    } else {
      t.coefficient *= k;
    }
  }
}

/// If `ts` is a single bare `block.duration` singleton scalar (no profile,
/// no prior Δt weight, no aggregate/wrapper), return its coefficient; else
/// nullopt.  Used by `multiply_terms` to recognise the one param×variable
/// product that is allowed — `block.duration * <var>` — and fold it into a
/// per-block Δt weight on the variable term.
[[nodiscard]] std::optional<double> as_block_duration_coef(
    const std::vector<ConstraintTerm>& ts)
{
  if (ts.size() != 1) {
    return std::nullopt;
  }
  const auto& t = ts.front();
  if (t.element && t.element->element_id.empty()
      && t.element->element_type == BlockLP::ClassName
      && t.element->attribute == BlockLP::DurationName && !t.coeff_profile
      && !t.duration_weighted && !t.sum_ref && !t.param_name && !t.abs_expr
      && !t.minmax_expr && !t.if_expr && !t.time_agg)
  {
    return t.coefficient;
  }
  return std::nullopt;
}

/// True when @p t carries no decision variable: a pure constant, a
/// per-block profile, or a named-param term (params are coefficients,
/// resolved per stage at LP assembly).
[[nodiscard]] bool is_variable_free_term(const ConstraintTerm& t) noexcept
{
  return !(t.element || t.sum_ref || t.abs_expr || t.minmax_expr || t.if_expr
           || t.time_agg);
}

/// True when every term of @p ts is variable-free (see above).
[[nodiscard]] bool is_variable_free(
    const std::vector<ConstraintTerm>& ts) noexcept
{
  return !ts.empty() && std::ranges::all_of(ts, is_variable_free_term);
}

/// True when @p ts is one bare element reference (`class('id').attr`,
/// with its coefficient, params, profile or Δt weight, but no sum or
/// wrapper): a candidate element-parameter coefficient of a product.
/// The singleton scalars (`stage.X`, `options.X`, ...; empty element id)
/// are not elements and stay rejected as factors.
[[nodiscard]] bool is_element_factor(
    const std::vector<ConstraintTerm>& ts) noexcept
{
  if (ts.size() != 1) {
    return false;
  }
  const auto& t = ts.front();
  return t.element && !t.element->element_id.empty() && !t.sum_ref
      && !t.param_name && !t.abs_expr && !t.minmax_expr && !t.if_expr
      && !t.time_agg;
}

/// Product of a variable-free @p factor term (constant, profile or param)
/// and any term @p t: scales @p t by the factor's coefficient / profile,
/// carries over its Δt weight and appends its params as coefficient
/// factors of @p t.  Linear because @p factor holds no decision variable.
[[nodiscard]] ConstraintTerm multiply_by_param_factor(
    const ConstraintTerm& factor, ConstraintTerm t)
{
  if (factor.coeff_profile && t.coeff_profile) {
    throw std::invalid_argument(
        "Non-linear product: both sides of '*' carry a per-block "
        "coefficient profile; a profile must multiply a single variable "
        "term");
  }
  if (factor.duration_weighted && t.duration_weighted) {
    throw std::invalid_argument(
        "`block.duration` applied twice to the same term");
  }
  if (factor.coeff_profile) {
    // The factor's profile becomes the term's: fold the term's scalar in.
    auto profile = *factor.coeff_profile;
    for (auto& v : profile) {
      v *= t.coefficient;
    }
    t.coefficient = 1.0;
    t.coeff_profile = std::move(profile);
  } else if (t.coeff_profile) {
    for (auto& v : *t.coeff_profile) {
      v *= factor.coefficient;
    }
  } else {
    t.coefficient *= factor.coefficient;
  }
  t.duration_weighted = t.duration_weighted || factor.duration_weighted;

  std::vector<std::string> names;
  names.reserve(1 + factor.param_factors.size());
  if (factor.param_name) {
    names.push_back(*factor.param_name);
  }
  names.insert(
      names.end(), factor.param_factors.begin(), factor.param_factors.end());
  auto first = names.begin();
  if (first != names.end() && is_variable_free_term(t) && !t.param_name) {
    // A constant (or profile) times a param is a param term.
    t.param_name = std::move(*first);
    ++first;
  }
  t.param_factors.insert(t.param_factors.end(),
                         std::make_move_iterator(first),
                         std::make_move_iterator(names.end()));
  t.month_indexed_params.insert(t.month_indexed_params.end(),
                                factor.month_indexed_params.begin(),
                                factor.month_indexed_params.end());
  t.interp_factors.insert(t.interp_factors.end(),
                          factor.interp_factors.begin(),
                          factor.interp_factors.end());
  if (t.column == 0) {
    t.column = factor.column;
  }
  return t;
}

/// Multiply two linear expressions.  A product is linear when at most one
/// side holds a decision variable: the other side must be a pure constant,
/// a per-block coefficient profile, or an expression of named params
/// (coefficients resolved per stage at LP assembly), which is distributed
/// over the terms of the variable side.  A single element reference may
/// be an element parameter (a coefficient): a product with one is
/// recorded in `ConstraintTerm::element_param_factors` and classified at
/// LP assembly, which rejects two variables.  Any other product of two
/// variable-bearing expressions is non-linear and rejected here.
std::vector<ConstraintTerm> multiply_terms(std::vector<ConstraintTerm> lhs,
                                           std::vector<ConstraintTerm> rhs)
{
  const auto l_const = extract_constant(lhs);
  const auto r_const = extract_constant(rhs);
  if (l_const && r_const) {
    return {
        ConstraintTerm {
            .coefficient = *l_const * *r_const,
        },
    };
  }

  // Per-block coefficient profile `[...]` on one side (F9).  Two cases:
  //   - constant × profile  → scaled profile (still a pure profile),
  //   - profile  × variable → profile attaches to the single variable
  //                           term.
  // A profile times a sum of several terms, or two profiles, is rejected
  // (the profile-to-term mapping would be ambiguous or non-linear).
  auto l_prof = extract_profile(lhs);
  auto r_prof = extract_profile(rhs);
  if (l_prof || r_prof) {
    if (l_prof && r_prof) {
      throw std::invalid_argument(
          "Non-linear product: both sides of '*' are per-block coefficient "
          "profiles; a profile must multiply a single variable term");
    }
    std::vector<double> profile =
        l_prof ? std::move(*l_prof) : std::move(*r_prof);
    // constant × profile → scale the profile, keep it a pure-profile term.
    if (const auto other_const = l_prof ? r_const : l_const) {
      for (auto& v : profile) {
        v *= *other_const;
      }
      return {
          ConstraintTerm {
              .coeff_profile = std::move(profile),
          },
      };
    }
    // profile × (single variable term) → attach the profile to it.
    auto& var_terms = l_prof ? rhs : lhs;
    if (var_terms.size() != 1) {
      throw std::invalid_argument(
          "A per-block coefficient profile must multiply a single variable "
          "term (e.g. `[1,2,3] * generator(\"G1\").generation`); it cannot "
          "multiply a sum of terms or another profile");
    }
    auto& vt = var_terms.front();
    if (!(vt.element || vt.sum_ref || vt.param_name || vt.abs_expr
          || vt.minmax_expr || vt.if_expr))
    {
      throw std::invalid_argument(
          "A per-block coefficient profile must multiply a variable, sum, "
          "or parameter term, not a bare constant");
    }
    // Fold the variable term's scalar coefficient into the profile so the
    // profile carries the full per-block multiplier.
    for (auto& v : profile) {
      v *= vt.coefficient;
    }
    vt.coefficient = 1.0;
    vt.coeff_profile = std::move(profile);
    // cppcheck-suppress returnStdMoveLocal ; a reference to a by-value param
    return std::move(var_terms);
  }

  if (r_const) {
    scale_terms(lhs, *r_const);
    return lhs;
  }
  if (l_const) {
    scale_terms(rhs, *l_const);
    return rhs;
  }

  // `block.duration` × (variable expression): the singleton scalar
  // `block.duration` is resolved per-block at row-assembly, so it cannot be
  // folded into a numeric coefficient at parse time the way a constant is.
  // Instead, record a per-block Δt weight on the variable terms — turning a
  // rate (power/flow) into the energy/volume it contributes over the block,
  // exactly as the native StorageLP balance scales flow columns by
  // `block.duration()`.  This is the ONLY param×variable product allowed.
  const auto l_dur = as_block_duration_coef(lhs);
  const auto r_dur = as_block_duration_coef(rhs);
  if (l_dur && r_dur) {
    throw std::invalid_argument(
        "Non-linear product: `block.duration * block.duration` is not a "
        "linear term");
  }
  if (l_dur || r_dur) {
    // `var_terms` is a reference to the by-value parameter (`lhs`/`rhs`) that
    // is NOT `block.duration`; valid through the `std::move(var_terms)` return.
    auto& var_terms = l_dur ? rhs : lhs;
    const double k = l_dur ? *l_dur : *r_dur;
    for (auto& t : var_terms) {
      if (t.duration_weighted) {
        throw std::invalid_argument(
            "`block.duration` applied twice to the same term");
      }
      t.coefficient *= k;
      t.duration_weighted = true;
    }
    // cppcheck-suppress returnStdMoveLocal ; a reference to a by-value param
    return std::move(var_terms);
  }

  // A variable-free side made of named params (and constants): params are
  // coefficients, so `a * b`, `a * b * x` and `(a + 2) * (x + y)` stay
  // linear.  Distribute the param side over the terms of the other side;
  // each param factor is resolved per stage at LP assembly.
  const bool l_free = is_variable_free(lhs);
  if (l_free || is_variable_free(rhs)) {
    const auto& factors = l_free ? lhs : rhs;
    const auto& others = l_free ? rhs : lhs;
    std::vector<ConstraintTerm> out;
    out.reserve(factors.size() * others.size());
    for (const auto& f : factors) {
      for (const auto& o : others) {
        out.push_back(multiply_by_param_factor(f, o));
      }
    }
    return out;
  }

  // One side is a single element reference (`operating_map('m').ratio_2`,
  // `generator('g').heat_rate`, ...): it may be an element PARAMETER, a
  // per-block coefficient.  Whether an element attribute is a parameter
  // or an LP variable is known only at LP assembly (the AMPL registries),
  // so the reference is recorded as a coefficient factor of every term of
  // the other side (`ConstraintTerm::element_param_factors`); the LP
  // assembly keeps at most one variable per term and rejects the product
  // of two variables there.
  // A singleton scalar (`stage.month`, `options.X`) on the other side is
  // not an element parameter: still a parse-time non-linear product.
  const auto has_singleton = [](const std::vector<ConstraintTerm>& ts)
  {
    return std::ranges::any_of(
        ts,
        [](const ConstraintTerm& t)
        { return t.element && t.element->element_id.empty(); });
  };
  const bool r_elem = is_element_factor(rhs);
  if ((r_elem || is_element_factor(lhs)) && !has_singleton(lhs)
      && !has_singleton(rhs))
  {
    auto factor = r_elem ? std::move(rhs.front()) : std::move(lhs.front());
    const auto& others = r_elem ? lhs : rhs;
    // `factor.element` is engaged (`is_element_factor`).
    const auto ref = std::move(factor.element).value_or(ElementRef {});
    factor.element.reset();
    auto extra = std::move(factor.element_param_factors);
    factor.element_param_factors.clear();
    std::vector<ConstraintTerm> out;
    out.reserve(others.size());
    for (const auto& o : others) {
      const bool data_only = is_variable_free_term(o);
      auto t = multiply_by_param_factor(factor, o);
      if (data_only) {
        // A constant / param / profile times the element reference: the
        // reference is the term's own element (a parameter shift or a
        // scaled variable); a named param becomes a coefficient factor.
        if (t.param_name) {
          t.param_factors.insert(t.param_factors.begin(),
                                 std::move(*t.param_name));
          t.param_name.reset();
        }
        t.element = ref;
      } else {
        t.element_param_factors.push_back(ref);
      }
      t.element_param_factors.insert(
          t.element_param_factors.end(), extra.begin(), extra.end());
      out.push_back(std::move(t));
    }
    return out;
  }

  throw std::invalid_argument(
      "Non-linear product: both sides of '*' contain decision variables; a "
      "product is linear only when at most one factor is a variable "
      "(constants and params are coefficients)");
}

/// Divide a linear expression by a pure-constant expression.  The divisor
/// must collapse to a single numeric value; dividing by a variable or
/// parameter reference is rejected as non-linear.
std::vector<ConstraintTerm> divide_terms(std::vector<ConstraintTerm> lhs,
                                         const std::vector<ConstraintTerm>& rhs)
{
  const auto r_const = extract_constant(rhs);
  if (!r_const) {
    throw std::invalid_argument(
        "Division by a non-constant expression is not allowed; "
        "the divisor must evaluate to a numeric literal");
  }
  if (*r_const == 0.0) {
    throw std::invalid_argument("Division by zero in constraint expression");
  }
  scale_terms(lhs, 1.0 / *r_const);
  return lhs;
}

}  // namespace

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_add_expr()
{
  auto terms = parse_mul_expr();

  while (m_current_.type == TokenType::PLUS
         || m_current_.type == TokenType::MINUS)
  {
    const bool neg = (m_current_.type == TokenType::MINUS);
    advance();
    auto rhs = parse_mul_expr();
    if (neg) {
      scale_terms(rhs, -1.0);
    }
    terms.insert(terms.end(),
                 std::make_move_iterator(rhs.begin()),
                 std::make_move_iterator(rhs.end()));
  }

  return terms;
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_mul_expr()
{
  auto terms = parse_unary();

  while (m_current_.type == TokenType::STAR
         || m_current_.type == TokenType::SLASH)
  {
    const bool is_div = (m_current_.type == TokenType::SLASH);
    const auto op_col = m_current_.start_pos;
    advance();
    auto rhs = parse_unary();
    try {
      terms = is_div ? divide_terms(std::move(terms), rhs)
                     : multiply_terms(std::move(terms), std::move(rhs));
    } catch (const std::invalid_argument& e) {
      error_at(op_col,
               e.what(),
               is_div ? "divisor must be a numeric constant (no variables)"
                      : "at least one operand of '*' must be a constant "
                        "or a param (no decision variable)");
    }
    // A folded product / quotient can overflow (1e200 * 1e200) or, under
    // a tiny divisor, explode: reject a non-finite constant at the
    // operator (the magnitude limit applies to the final values only,
    // see check_values).  Only the single-term result of a constant
    // fold is checked here, which keeps a long product chain linear.
    if (terms.size() == 1 && !std::isfinite(terms.front().coefficient)) {
      check_value(terms.front().coefficient, op_col, "folded constant");
    }
  }

  return terms;
}

ConstraintParser::Parser::DepthGuard::DepthGuard(Parser& parser)
    : m_parser_(parser)
{
  if (++m_parser_.m_depth_ > m_parser_.m_max_depth_) {
    const auto message =
        std::format("expression nested too deeply (more than {} levels)",
                    m_parser_.m_max_depth_);
    --m_parser_.m_depth_;
    m_parser_.error_at_current(message,
                               "simplify the expression or split it into "
                               "several constraints");
  }
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_unary()
{
  // Every recursive cycle of the grammar (parentheses, unary signs and
  // the abs/min/max/if/sum bodies) passes through here.
  const DepthGuard depth_guard(*this);
  if (m_current_.type == TokenType::PLUS) {
    advance();
    return parse_unary();
  }
  if (m_current_.type == TokenType::MINUS) {
    advance();
    auto terms = parse_unary();
    scale_terms(terms, -1.0);
    return terms;
  }
  return parse_primary();
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_primary()
{
  // Capture the column of the term's anchor token BEFORE any
  // advance() consumes it.  Stored 1-BASED so ``column == 0`` stays
  // free as the "unset" sentinel — see ``ConstraintTerm::column``
  // docstring.  Every ConstraintTerm we construct from here on gets
  // ``term.column = anchor_col`` so resolver-time diagnostics
  // ("unknown generator 'GX'") can report a ``at column N`` source
  // location instead of just the constraint name — task #55, the P1
  // safety win.
  const auto anchor_col = m_current_.start_pos + 1;

  // Parenthesized subexpression
  if (m_current_.type == TokenType::LPAREN) {
    advance();
    auto inner = parse_add_expr();
    expect(TokenType::RPAREN);
    return inner;
  }

  // Numeric literal
  if (m_current_.type == TokenType::NUMBER) {
    ConstraintTerm t {
        .coefficient = number_token_value(m_current_.value),
        .column = anchor_col,
    };
    check_value(t.coefficient, m_current_.start_pos, "numeric literal");
    advance();
    return {
        std::move(t),
    };
  }

  // Per-block coefficient profile `[v0, v1, ...]` (F9).  Stands in for a
  // leading scalar multiplier of a single variable-bearing term.  Parsed
  // here as a pure-profile term (no element/sum/param/wrapper); the
  // multiplicative fold in `multiply_terms` attaches it to the variable
  // term on the other side of the `*`.  A profile may not be combined
  // (added/multiplied) with another profile — that is rejected at fold
  // time.
  if (m_current_.type == TokenType::LBRACKET) {
    return parse_coeff_profile();
  }

  // `sum` — TWO distinct operators selected by the following bracket:
  //   sum{ idx in window } ...   → TIME aggregation  (LBRACE) → TimeAggRef
  //   sum( type(ids).attr )      → ELEMENT aggregation (LPAREN) → SumElementRef
  // See constraint_expr.hpp's grammar block for the full distinction.
  if (m_current_.type == TokenType::IDENT && m_current_.value == "sum") {
    if (m_lexer_.peek().type == TokenType::LBRACE) {
      return parse_time_agg_expr();
    }
    return {
        parse_sum_expr(),
    };
  }

  // `mean{ idx in window } ...` — the mean over the hours of a window.  Only
  // with `{`: a param or variable may be called `mean`.
  if (m_current_.type == TokenType::IDENT && m_current_.value == "mean"
      && m_lexer_.peek().type == TokenType::LBRACE)
  {
    return parse_time_agg_expr();
  }

  // abs(linear_expr) — F5 auto-linearization
  if (m_current_.type == TokenType::IDENT && m_current_.value == "abs") {
    return parse_abs_expr();
  }

  // interp(T, x1, ...) / pwl(x, T) — table interpolation at data
  // arguments, a per-block coefficient factor (OperatingMap §15.4).
  if (m_current_.type == TokenType::IDENT
      && (m_current_.value == "interp" || m_current_.value == "pwl")
      && m_lexer_.peek().type == TokenType::LPAREN)
  {
    return parse_interp_expr();
  }

  // state(element_ref) — Phase 1e cross-phase state-variable wrapper
  if (m_current_.type == TokenType::IDENT && m_current_.value == "state") {
    return parse_state_expr();
  }

  // prev(element_ref) — lagged (previous-block) reference; at the first
  // block of a stage it resolves to the cross-phase incoming column.
  if (m_current_.type == TokenType::IDENT && m_current_.value == "prev") {
    return parse_prev_expr();
  }

  // max(arg1, arg2, ...) / min(arg1, arg2, ...) — F7 auto-linearization
  if (m_current_.type == TokenType::IDENT
      && (m_current_.value == "max" || m_current_.value == "min"))
  {
    const auto kind =
        m_current_.value == "max" ? MinMaxKind::Max : MinMaxKind::Min;
    return parse_minmax_expr(kind);
  }

  // if <cond> then (<expr>) [ else (<expr>) ] — F8 data conditional
  if (m_current_.type == TokenType::IDENT && m_current_.value == "if") {
    return parse_if_expr();
  }

  // Element reference or bare parameter
  if (m_current_.type == TokenType::IDENT) {
    if (is_element_type(m_current_.value)) {
      auto type_name = canonical_element_type(std::move(m_current_.value));
      auto ref = parse_element_ref(std::move(type_name));
      return {
          ConstraintTerm {
              .coefficient = 1.0,
              .element = std::move(ref),
              .column = anchor_col,
          },
      };
    }
    // Singleton class scalar: `options.attribute`, `system.attribute`.
    // No element id, no parens — encoded as an ElementRef with empty
    // element_id and resolved at row-assembly time via the AMPL scalar
    // registry (see element_column_resolver.cpp::resolve_single_param).
    if (is_singleton_class(m_current_.value)) {
      auto class_name = std::move(m_current_.value);
      advance();
      expect(TokenType::DOT,
             "follow a singleton class with '.attribute' (no parens)");
      if (m_current_.type != TokenType::IDENT) {
        error_at_current(
            std::format(
                "expected scalar attribute name after '{}.', got '{}'",
                class_name,
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "scalar attribute is an identifier, e.g. options.scale_objective");
      }
      ElementRef ref {
          .element_type = std::move(class_name),
          .element_id = {},
          .attribute = std::move(m_current_.value),
      };
      advance();
      return {
          ConstraintTerm {
              .coefficient = 1.0,
              .element = std::move(ref),
              .column = anchor_col,
          },
      };
    }
    // Bare identifier → named parameter reference
    ConstraintTerm t {
        .coefficient = 1.0,
        .param_name = std::move(m_current_.value),
        .column = anchor_col,
    };
    advance();
    // `p[month]` — explicit spelling of a monthly param, a synonym of the
    // bare `p` (the stage's calendar month picks the entry either way).
    // Only `month` may index a param here; the resolver checks that `p`
    // is monthly.
    if (m_current_.type == TokenType::LBRACKET) {
      advance();
      if (m_current_.type != TokenType::IDENT || m_current_.value != "month") {
        error_at_current(
            std::format(
                "only '[month]' may index parameter '{}' in a "
                "constraint, got '{}'",
                t.param_name.value_or(""),
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "write `p[month]` (or the bare `p`) for a monthly param; a "
            "stage-indexed param is referenced by its bare name");
      }
      advance();
      expect(TokenType::RBRACKET, "close the index with ']': `p[month]`");
      t.month_indexed_params.push_back(t.param_name.value_or(""));
    }
    return {
        std::move(t),
    };
  }

  error_at_current(
      std::format("expected number, '(', element reference, 'sum', "
                  "or parameter name, got '{}'",
                  m_current_.value.empty() ? "end of input" : m_current_.value),
      "valid primary: a number, `(expr)`, `element('id').attr`, `sum(...)`, "
      "or a parameter name");
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_interp_expr()
{
  // Current token is 'interp' or 'pwl'.
  const auto anchor_col = m_current_.start_pos + 1;
  const bool is_pwl = m_current_.value == "pwl";
  advance();
  expect(TokenType::LPAREN);

  InterpCall call;
  std::vector<InterpArg> args;
  const auto read_table = [&]
  {
    if (m_current_.type != TokenType::IDENT) {
      error_at_current(
          std::format("expected the table (param) name in {}(), got '{}'",
                      is_pwl ? "pwl" : "interp",
                      m_current_.value),
          "interp(T, x1, ...) / pwl(x, T): T is a multi-dimensional param");
    }
    call.table = m_current_.value;
    advance();
  };
  const auto read_arg = [&]
  {
    InterpArg arg;
    double sign = 1.0;
    while (m_current_.type == TokenType::PLUS
           || m_current_.type == TokenType::MINUS)
    {
      if (m_current_.type == TokenType::MINUS) {
        sign = -sign;
      }
      advance();
    }
    if (m_current_.type == TokenType::NUMBER) {
      arg.value = sign * number_token_value(m_current_.value);
      check_value(*arg.value, m_current_.start_pos, "interp argument");
      advance();
    } else if (m_current_.type == TokenType::LBRACKET) {
      auto prof = parse_coeff_profile();
      auto values = prof.front().coeff_profile.value_or(std::vector<double> {});
      for (auto& v : values) {
        v *= sign;
      }
      arg.profile = std::move(values);
    } else if (m_current_.type == TokenType::IDENT && sign > 0.0
               && m_lexer_.peek().type != TokenType::LPAREN
               && m_lexer_.peek().type != TokenType::DOT)
    {
      arg.param = m_current_.value;
      advance();
    } else {
      error_at_current(
          std::format("unsupported interp argument '{}'", m_current_.value),
          "stage 1 interp arguments are data: a number, a param name or a "
          "per-block profile [v0, v1, ...]; a variable argument (the λ "
          "lowering) comes with stage 2 of the OperatingMap (#1147)");
    }
    args.push_back(std::move(arg));
  };

  if (is_pwl) {
    read_arg();
    expect(TokenType::COMMA);
    read_table();
  } else {
    read_table();
    while (m_current_.type == TokenType::COMMA) {
      advance();
      read_arg();
    }
    if (args.empty()) {
      error_at_current("interp() needs at least one argument after the table",
                       "interp(T, x1, ..., xn) with n = dimensions of T");
    }
  }
  expect(TokenType::RPAREN);
  call.args = std::move(args);
  ConstraintTerm t {
      .column = anchor_col,
  };
  t.interp_factors.push_back(std::move(call));
  return {
      std::move(t),
  };
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_coeff_profile()
{
  // Current token is '['.  Parse a comma-separated list of (optionally
  // signed) numeric literals, with an optional trailing comma, e.g.
  // `[1, 2, 3]` or `[1.5, -0.5,]`.
  const auto open_col = m_current_.start_pos;
  advance();  // consume '['

  std::vector<double> profile;
  while (m_current_.type != TokenType::RBRACKET) {
    double sign = 1.0;
    // Allow a unary +/- in front of each profile entry.
    while (m_current_.type == TokenType::PLUS
           || m_current_.type == TokenType::MINUS)
    {
      if (m_current_.type == TokenType::MINUS) {
        sign = -sign;
      }
      advance();
    }
    if (m_current_.type != TokenType::NUMBER) {
      error_at_current(
          std::format(
              "expected number in coefficient profile, got '{}'",
              m_current_.value.empty() ? "end of input" : m_current_.value),
          "a profile is a bracketed list of numbers, e.g. [1, 2, 3]");
    }
    profile.push_back(sign * number_token_value(m_current_.value));
    check_value(
        profile.back(), m_current_.start_pos, "coefficient profile entry");
    if (profile.size() > m_max_expansion_) {
      error_at(open_col,
               std::format("coefficient profile has more than {} entries "
                           "(pampl_limits.max_expansion_size)",
                           m_max_expansion_),
               "a profile holds one entry per block");
    }
    advance();
    if (m_current_.type == TokenType::COMMA) {
      advance();  // consume ',' (trailing comma tolerated)
    } else if (m_current_.type != TokenType::RBRACKET) {
      error_at_current(
          std::format(
              "expected ',' or ']' in coefficient profile, got '{}'",
              m_current_.value.empty() ? "end of input" : m_current_.value),
          "separate profile entries with ',' and close with ']'");
    }
  }
  advance();  // consume ']'

  if (profile.empty()) {
    error_at(open_col,
             "empty coefficient profile '[]'",
             "a profile must list at least one number, e.g. [1, 2, 3]");
  }

  // Encode as a pure-profile term: no element/sum/param/wrapper, but
  // `coeff_profile` set.  `coefficient` is left at its default 1.0 so the
  // scalar path (when this profile is *not* multiplied by a variable, an
  // error caught at fold time) stays well-defined.
  return {
      ConstraintTerm {
          .coeff_profile = std::move(profile),
      },
  };
}

ConstraintTerm ConstraintParser::Parser::parse_sum_expr()
{
  // Current token is 'sum', advance past it
  advance();
  expect(TokenType::LPAREN);

  // Expect: element_type ( id_list ) . attribute )
  if (m_current_.type != TokenType::IDENT || !is_element_type(m_current_.value))
  {
    error_at_current(
        std::format(
            "expected element type in sum(), got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "element types: generator, demand, line, battery, reservoir, ...");
  }

  SumElementRef sum_ref;
  sum_ref.element_type = canonical_element_type(std::move(m_current_.value));
  advance();

  expect(TokenType::LPAREN);

  // Parse element list: "id1", "id2", ...  or  3, 5, ...  or  all
  if (m_current_.type == TokenType::IDENT && m_current_.value == "all") {
    sum_ref.all_elements = true;
    advance();
    // Back-compat shortcut: `, type="..."` (legacy v0 single-filter form)
    // is lowered to a one-element `filters` entry.
    if (m_current_.type == TokenType::COMMA) {
      advance();
      if (m_current_.type == TokenType::IDENT && m_current_.value == "type") {
        advance();
        expect(TokenType::EQ);
        if (m_current_.type != TokenType::STRING) {
          error_at_current(
              std::format(
                  "expected quoted string after 'type=' in sum(), "
                  "got '{}'",
                  m_current_.value.empty() ? "end of input" : m_current_.value),
              "use a string literal, e.g. type=\"thermal\"");
        }
        SumPredicate pred;
        pred.attr = "type";
        pred.op = SumPredicate::Op::Eq;
        pred.string_value = std::move(m_current_.value);
        sum_ref.filters.push_back(std::move(pred));
        advance();
      } else {
        error_at_current(
            std::format(
                "expected 'type=...' after comma in sum(all,...), "
                "got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "use the predicate form, e.g. "
            "sum(generator(all: type=\"thermal\" and bus=\"B1\").generation)");
      }
    }
    // New multi-predicate form: `all : pred1 and pred2 and ...`
    if (m_current_.type == TokenType::COLON) {
      advance();
      parse_sum_predicates(sum_ref);
    }
  } else {
    // Parse comma-separated string or number list
    while (true) {
      if (m_current_.type == TokenType::STRING) {
        // Quoted name: "G1" or "uid:3"
        sum_ref.element_ids.push_back(std::move(m_current_.value));
        advance();
      } else if (m_current_.type == TokenType::NUMBER) {
        // Bare numeric UID: 3 → stored as "uid:3"
        if (!is_integer_literal(m_current_.value)) {
          error_at_current(std::format("numeric UID '{}' must be an integer",
                                       m_current_.value),
                           "use bare integer UIDs like 3, or quote the name");
        }
        sum_ref.element_ids.push_back("uid:" + m_current_.value);
        advance();
      } else {
        error_at_current(
            std::format(
                "expected element name (quoted) or numeric UID in "
                "sum(), got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "use quoted names like 'G1' or bare UIDs like 3");
      }

      if (m_current_.type == TokenType::COMMA) {
        advance();
      } else {
        break;
      }
    }
  }

  expect(TokenType::RPAREN, "close the id list with ')'");
  expect(TokenType::DOT, "follow the id list with '.attribute'");

  if (m_current_.type != TokenType::IDENT) {
    error_at_current(std::format("expected attribute name after '.', got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "attribute is an identifier like 'generation' or 'load'");
  }
  sum_ref.attribute =
      canonical_attribute(sum_ref.element_type, std::move(m_current_.value));
  advance();

  expect(TokenType::RPAREN, "close sum(...) with ')'");

  ConstraintTerm term;
  term.coefficient = 1.0;
  term.sum_ref = std::move(sum_ref);
  return term;
}

void ConstraintParser::Parser::parse_time_window(TimeAggRef& agg)
{
  constexpr std::string_view hint =
      "valid windows: stage, day, week, month, rolling(<hours>)";
  if (m_current_.type != TokenType::IDENT) {
    error_at_current(std::format("expected a time window, got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     hint);
  }
  if (m_current_.value == "rolling") {
    advance();
    expect(TokenType::LPAREN, "write the hours: `rolling(12)`");
    const auto hours = m_current_.type == TokenType::NUMBER
        ? number_token_value(m_current_.value)
        : 0.0;
    if (!(hours > 0.0) || hours > max_rolling_hours) {
      error_at_current(
          std::format("`rolling(...)` needs a number of hours in (0, {}]",
                      max_rolling_hours),
          "e.g. `sum{b in rolling(12)} commitment('U1').startup <= 3`");
    }
    agg.window = TimeWindow::Rolling;
    agg.window_hours = hours;
    advance();
    expect(TokenType::RPAREN, "write the hours: `rolling(12)`");
    return;
  }
  constexpr auto named = std::to_array<TimeWindow>({
      TimeWindow::Stage,
      TimeWindow::Day,
      TimeWindow::Week,
      TimeWindow::Month,
  });
  const auto* const it =
      std::ranges::find(named, m_current_.value, time_window_name);
  if (it == named.end()) {
    error_at_current(std::format("unknown time window '{}'", m_current_.value),
                     hint);
  }
  agg.window = *it;
  advance();
}

void ConstraintParser::Parser::check_window_places(
    const std::vector<ConstraintTerm>& terms, bool nested) const
{
  for (const auto& t : terms) {
    if (t.time_agg) {
      if (is_multi_stage_window(t.time_agg->window) && nested) {
        error_at(t.column > 0 ? t.column - 1 : 0,
                 std::format("a `{}` window must be a term of the constraint",
                             time_window_name(t.time_agg->window)),
                 "it may not be inside abs / min / max / if or another "
                 "`sum{...}`; use a for(...) clause instead of `if`");
      }
      // A `stage` / `day` sum inside a window would count its blocks once
      // per block of the window.
      if (is_multi_stage_window(t.time_agg->window)
          && detail::finest_time_window_in_terms(t.time_agg->inner))
      {
        error_at(t.column > 0 ? t.column - 1 : 0,
                 std::format("a `{}` window cannot hold another time window",
                             time_window_name(t.time_agg->window)),
                 "write one `sum{...}` or `mean{...}` per term");
      }
      check_window_places(t.time_agg->inner, /*nested=*/true);
    }
    if (t.abs_expr) {
      check_window_places(t.abs_expr->inner, /*nested=*/true);
    }
    if (t.minmax_expr) {
      for (const auto& arg : t.minmax_expr->args) {
        check_window_places(arg, /*nested=*/true);
      }
    }
    if (t.if_expr) {
      check_window_places(t.if_expr->then_branch, /*nested=*/true);
      check_window_places(t.if_expr->else_branch, /*nested=*/true);
    }
  }
  if (nested) {
    return;
  }
  // `week` / `month` write one row per window, at its last block: every
  // time aggregate of the row must be over the same window.
  std::optional<TimeWindow> calendar;
  for (const auto& t : terms) {
    if (t.time_agg && is_calendar_window(t.time_agg->window)) {
      calendar = t.time_agg->window;
    }
  }
  if (!calendar) {
    return;
  }
  for (const auto& t : terms) {
    if ((t.time_agg && t.time_agg->window != *calendar)
        || (!t.time_agg
            && detail::finest_time_window_in_terms({
                t,
            })))
    {
      error_at(t.column > 0 ? t.column - 1 : 0,
               std::format("a constraint with a `{}` window has one row per "
                           "{}: it cannot have another time window",
                           time_window_name(*calendar),
                           time_window_name(*calendar)),
               "write one constraint per window");
    }
  }
}

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_time_agg_expr()
{
  // Current token is `sum` or `mean`; the next is `{` (checked by the
  // caller).
  //   sum{ idx in window } [dur[idx] *] inner_expr
  //   mean{ idx in window } inner_expr
  const auto sum_col = m_current_.start_pos;
  const bool is_mean = m_current_.value == "mean";
  advance();  // consume `sum` / `mean`
  expect(TokenType::LBRACE, "use `sum{ idx in stage } ...`");

  // Bound index name (e.g. `b`).
  if (m_current_.type != TokenType::IDENT) {
    error_at_current(
        std::format(
            "expected an index name after `sum{{`, got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "use `sum{ b in stage } ...`");
  }
  TimeAggRef agg;
  agg.index_name = std::move(m_current_.value);
  advance();

  // `in`
  if (m_current_.type != TokenType::IDENT || m_current_.value != "in") {
    error_at_current(std::format("expected `in` after the index name, got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "use `sum{ b in stage } ...`");
  }
  advance();

  parse_time_window(agg);

  expect(TokenType::RBRACE, "close the index set with '}'");

  // Optional `dur[idx] *` prefix → duration (Δt) weighting (energy form).
  // Required for RATE variables (flow [m³/s]) so the time-sum is energy.
  if (is_mean) {
    if (m_current_.type == TokenType::IDENT && m_current_.value == "dur") {
      error_at_current("`mean{...}` already weights every block by its hours",
                       "write `mean{b in month} flow('Q').flow`, or "
                       "`sum{b in month} dur[b] * ...` for the integral");
    }
    agg.weight = TimeAggWeight::Mean;
  } else if (m_current_.type == TokenType::IDENT && m_current_.value == "dur") {
    advance();
    expect(TokenType::LBRACKET, "use `dur[<index>] * ...`");
    if (m_current_.type != TokenType::IDENT) {
      error_at_current(
          std::format(
              "expected the bound index inside `dur[...]`, got '{}'",
              m_current_.value.empty() ? "end of input" : m_current_.value),
          std::format("use `dur[{}]`", agg.index_name));
    }
    if (m_current_.value != agg.index_name) {
      error_at_current(
          std::format("`dur[{}]` does not match the bound index `{}`",
                      m_current_.value,
                      agg.index_name),
          std::format("use `dur[{}]`", agg.index_name));
    }
    advance();
    expect(TokenType::RBRACKET, "close `dur[` with ']'");
    expect(TokenType::STAR, "`dur[idx]` must multiply the inner expression");
    agg.weight = TimeAggWeight::Duration;
  }

  // Inner linear expression — aggregated over the window's blocks.
  agg.inner = parse_mul_expr();
  if (agg.inner.empty()) {
    error_at(sum_col,
             "empty inner expression in `sum{...}`",
             "supply a linear expression, e.g. `sum{b in stage} "
             "generator('g').generation`");
  }
  // A time-agg over a pure constant carries no LP columns — reject so the
  // author doesn't silently get a constant masquerading as an aggregation.
  if (extract_constant(agg.inner)) {
    error_at(sum_col,
             "`sum{...}` over a constant has no variables to aggregate",
             "the inner expression must reference a per-block variable");
  }

  ConstraintTerm term;
  term.coefficient = 1.0;
  term.time_agg =
      std::make_shared<const TimeAggRef>(TimeAggRef {std::move(agg)});
  term.column = sum_col + 1;
  return {
      std::move(term),
  };
}

void ConstraintParser::Parser::parse_sum_predicates(SumElementRef& sum_ref)
{
  // Grammar (inside `sum(type(all : ... ).attr)`):
  //   predicates := predicate ( ("and" | "&&") predicate )*
  //   predicate  := IDENT op value
  //   op         := "=" | "==" | "!=" | "<>" | "<" | "<=" | ">" | ">=" | "in"
  //   value      := NUMBER | STRING | "{" value_list "}"
  sum_ref.filters.push_back(parse_one_predicate());
  while (m_current_.type == TokenType::IDENT
         && (m_current_.value == "and" || m_current_.value == "&&"))
  {
    advance();
    sum_ref.filters.push_back(parse_one_predicate());
  }
}

SumPredicate ConstraintParser::Parser::parse_one_predicate()
{
  SumPredicate pred;

  if (m_current_.type != TokenType::IDENT) {
    error_at_current(
        std::format(
            "expected filter attribute name, got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "filter predicates look like `type=\"thermal\"` or `bus>=2`");
  }
  pred.attr = std::move(m_current_.value);
  advance();

  // Operator
  if (m_current_.type == TokenType::EQ) {
    pred.op = SumPredicate::Op::Eq;
    advance();
  } else if (m_current_.type == TokenType::NE) {
    pred.op = SumPredicate::Op::Ne;
    advance();
  } else if (m_current_.type == TokenType::LT) {
    pred.op = SumPredicate::Op::Lt;
    advance();
  } else if (m_current_.type == TokenType::LEQ) {
    pred.op = SumPredicate::Op::Le;
    advance();
  } else if (m_current_.type == TokenType::GT) {
    pred.op = SumPredicate::Op::Gt;
    advance();
  } else if (m_current_.type == TokenType::GEQ) {
    pred.op = SumPredicate::Op::Ge;
    advance();
  } else if (m_current_.type == TokenType::IDENT && m_current_.value == "in") {
    pred.op = SumPredicate::Op::In;
    advance();
    expect(TokenType::LBRACE, "use `in { a, b, c }` for set membership");
    while (true) {
      if (m_current_.type != TokenType::STRING
          && m_current_.type != TokenType::NUMBER)
      {
        error_at_current(
            std::format(
                "expected string or number in set, got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "set members must be numeric or quoted string literals");
      }
      pred.set_values.push_back(std::move(m_current_.value));
      advance();
      if (m_current_.type != TokenType::COMMA) {
        break;
      }
      advance();
    }
    expect(TokenType::RBRACE, "close the set with '}'");
    return pred;
  } else {
    error_at_current(std::format("expected comparison operator, got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "valid ops: = == != <> < <= > >= in");
  }

  // Value: number or string literal
  if (m_current_.type == TokenType::NUMBER) {
    double val = 0.0;
    const auto& s = m_current_.value;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc {}) {
      error_at_current(std::format("invalid numeric value '{}'", s),
                       "expected a decimal number on the RHS of the predicate");
    }
    pred.number_value = val;
    advance();
  } else if (m_current_.type == TokenType::STRING
             || m_current_.type == TokenType::IDENT)
  {
    // STRING literal or bare identifier (e.g. `bus=B1`) — treat as string.
    pred.string_value = std::move(m_current_.value);
    advance();
  } else {
    error_at_current(
        std::format(
            "expected number or string on RHS of predicate, got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "use a number (e.g. 50), a quoted string (e.g. \"thermal\"), "
        "or a bare identifier for a literal");
  }

  return pred;
}

// ── F5: abs(linear_expr) ───────────────────────────────────────────────────

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_abs_expr()
{
  // Current token is 'abs'
  const auto abs_col = m_current_.start_pos;
  advance();
  expect(TokenType::LPAREN, "use `abs(<linear_expr>)`");

  auto inner = parse_add_expr();

  expect(TokenType::RPAREN, "close `abs(` with ')'");

  // Reject nested abs(abs(...)).
  for (const auto& t : inner) {
    if (t.abs_expr) {
      error_at(abs_col,
               "nested abs(abs(...)) is not allowed",
               "rewrite to remove the inner abs, or introduce a "
               "helper constraint for the inner magnitude");
    }
  }

  // Constant-folding: abs(pure constant) → |sum|
  if (const auto c = extract_constant(inner)) {
    return {
        ConstraintTerm {
            .coefficient = std::abs(*c),
        },
    };
  }

  ConstraintTerm term;
  term.coefficient = 1.0;
  term.abs_expr =
      std::make_shared<const AbsExpr>(AbsExpr {.inner = std::move(inner)});
  return {
      std::move(term),
  };
}

// ── Phase 1e: state(element_ref) ───────────────────────────────────────────

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_state_expr()
{
  // Current token is `state`
  const auto state_col = m_current_.start_pos;
  advance();
  expect(TokenType::LPAREN, "use `state(<element_ref>)`");

  // The argument must be a single element reference: `type("id").attr`.
  // Reject nested `state(state(...))`, sums, numbers, parens, and any
  // other compound construct — Phase 1e is intentionally narrow.
  if (m_current_.type != TokenType::IDENT || !is_element_type(m_current_.value))
  {
    error_at(state_col,
             std::format(
                 "state(...) expects a single element reference, "
                 "got '{}'",
                 m_current_.value.empty() ? "end of input" : m_current_.value),
             "use `state(<element>(\"id\").attr)`, e.g. "
             "state(reservoir(\"R1\").efin)");
  }
  auto type_name = canonical_element_type(std::move(m_current_.value));
  auto ref = parse_element_ref(std::move(type_name));
  ref.state_wrapped = true;

  expect(TokenType::RPAREN, "close `state(` with ')'");

  return {
      ConstraintTerm {
          .coefficient = 1.0,
          .element = std::move(ref),
      },
  };
}

// ── prev(element_ref): lagged (previous-block) reference ───────────────────

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_prev_expr()
{
  // Current token is `prev`.  Mirrors parse_state_expr: a single element
  // reference, no nesting.  The resolver lowers it to the previous block's
  // column within the stage (or, at the first block, the cross-phase
  // incoming column).
  const auto prev_col = m_current_.start_pos;
  advance();
  expect(TokenType::LPAREN, "use `prev(<element_ref>)`");

  if (m_current_.type != TokenType::IDENT || !is_element_type(m_current_.value))
  {
    error_at(prev_col,
             std::format(
                 "prev(...) expects a single element reference, "
                 "got '{}'",
                 m_current_.value.empty() ? "end of input" : m_current_.value),
             "use `prev(<element>(\"id\").attr)`, e.g. "
             "prev(decision_variable(\"vol\").value)");
  }
  auto type_name = canonical_element_type(std::move(m_current_.value));
  auto ref = parse_element_ref(std::move(type_name));
  ref.prev_wrapped = true;

  expect(TokenType::RPAREN, "close `prev(` with ')'");

  return {
      ConstraintTerm {
          .coefficient = 1.0,
          .element = std::move(ref),
      },
  };
}

// ── F7: min/max(arg1, arg2, ...) ───────────────────────────────────────────

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_minmax_expr(
    MinMaxKind kind)
{
  // Current token is 'min' or 'max'
  const auto mm_col = m_current_.start_pos;
  advance();
  expect(TokenType::LPAREN,
         kind == MinMaxKind::Max ? "use `max(arg1, arg2, ...)`"
                                 : "use `min(arg1, arg2, ...)`");

  std::vector<std::vector<ConstraintTerm>> args;
  args.push_back(parse_add_expr());
  while (m_current_.type == TokenType::COMMA) {
    advance();
    args.push_back(parse_add_expr());
  }

  expect(TokenType::RPAREN,
         kind == MinMaxKind::Max ? "close `max(` with ')'"
                                 : "close `min(` with ')'");

  if (args.size() < 2) {
    error_at(mm_col,
             kind == MinMaxKind::Max
                 ? "max(...) requires at least two arguments"
                 : "min(...) requires at least two arguments",
             "use `max(a, b[, c, ...])` or `min(a, b[, c, ...])`");
  }

  // If every argument is a pure constant, fold at parse time.
  bool all_const = true;
  std::vector<double> const_vals;
  const_vals.reserve(args.size());
  for (const auto& a : args) {
    if (const auto c = extract_constant(a)) {
      // max/min over a NaN would silently pick a neighbour.
      if (!std::isfinite(*c)) {
        check_value(*c, mm_col, "min/max argument");
      }
      const_vals.push_back(*c);
    } else {
      all_const = false;
      break;
    }
  }
  if (all_const) {
    const double folded = kind == MinMaxKind::Max
        ? *std::ranges::max_element(const_vals)
        : *std::ranges::min_element(const_vals);
    return {
        ConstraintTerm {
            .coefficient = folded,
        },
    };
  }

  ConstraintTerm term;
  term.coefficient = 1.0;
  term.minmax_expr = std::make_shared<const MinMaxExpr>(MinMaxExpr {
      .kind = kind,
      .args = std::move(args),
  });
  return {
      std::move(term),
  };
}

// ── F8: if <cond> then (<expr>) [ else (<expr>) ] ──────────────────────────

std::vector<ConstraintTerm> ConstraintParser::Parser::parse_if_expr()
{
  // Current token is 'if'
  advance();

  auto cond = parse_if_cond();

  if (m_current_.type != TokenType::IDENT || m_current_.value != "then") {
    error_at_current(std::format("expected 'then' after if-condition, got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "use `if <cond> then (<expr>) [ else (<expr>) ]`");
  }
  advance();

  expect(TokenType::LPAREN, "wrap the `then` branch in parentheses");
  auto then_branch = parse_add_expr();
  expect(TokenType::RPAREN, "close the `then` branch with ')'");

  std::vector<ConstraintTerm> else_branch;
  if (m_current_.type == TokenType::IDENT && m_current_.value == "else") {
    advance();
    expect(TokenType::LPAREN, "wrap the `else` branch in parentheses");
    else_branch = parse_add_expr();
    expect(TokenType::RPAREN, "close the `else` branch with ')'");
  }

  ConstraintTerm term;
  term.coefficient = 1.0;
  term.if_expr = std::make_shared<const IfExpr>(IfExpr {
      .cond = std::move(cond),
      .then_branch = std::move(then_branch),
      .else_branch = std::move(else_branch),
  });
  return {
      std::move(term),
  };
}

std::vector<IfCondAtom> ConstraintParser::Parser::parse_if_cond()
{
  std::vector<IfCondAtom> atoms;
  atoms.push_back(parse_if_cond_atom());
  while (m_current_.type == TokenType::IDENT
         && (m_current_.value == "and" || m_current_.value == "&&"))
  {
    advance();
    atoms.push_back(parse_if_cond_atom());
  }
  return atoms;
}

// Parse an integer literal from a NUMBER token into a `uid_t`
// (the shared backing type of all strong uids: StageUid, ScenarioUid,
// BlockUid).  Uses `std::from_chars` so no locale / exceptions / allocs,
// and emits a parser-friendly diagnostic on failure or overflow.
uid_t ConstraintParser::Parser::parse_if_cond_integer(const std::string& s)
{
  uid_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  if (ec != std::errc {} || ptr != s.data() + s.size()) {
    error_at_current(
        std::format("invalid integer literal '{}' in if-condition", s),
        "if-condition RHS must fit in a 32-bit signed integer");
  }
  return val;
}

IfCondAtom ConstraintParser::Parser::parse_if_cond_atom()
{
  IfCondAtom atom;

  if (m_current_.type != TokenType::IDENT) {
    error_at_current(
        std::format(
            "expected coordinate name (scenario/stage/block), got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "if-conditions compare loop coordinates to integer literals");
  }

  const auto coord_col = m_current_.start_pos;
  const std::string coord_name = std::move(m_current_.value);
  if (coord_name == "scenario") {
    atom.coord = IfCondAtom::Coord::Scenario;
  } else if (coord_name == "stage") {
    atom.coord = IfCondAtom::Coord::Stage;
  } else if (coord_name == "block") {
    atom.coord = IfCondAtom::Coord::Block;
  } else {
    error_at(coord_col,
             std::format("unknown if-condition coordinate '{}'", coord_name),
             "use 'scenario', 'stage', or 'block'");
  }
  advance();

  // Operator
  if (m_current_.type == TokenType::EQ) {
    atom.op = IfCondAtom::Op::Eq;
    advance();
  } else if (m_current_.type == TokenType::NE) {
    atom.op = IfCondAtom::Op::Ne;
    advance();
  } else if (m_current_.type == TokenType::LT) {
    atom.op = IfCondAtom::Op::Lt;
    advance();
  } else if (m_current_.type == TokenType::LEQ) {
    atom.op = IfCondAtom::Op::Le;
    advance();
  } else if (m_current_.type == TokenType::GT) {
    atom.op = IfCondAtom::Op::Gt;
    advance();
  } else if (m_current_.type == TokenType::GEQ) {
    atom.op = IfCondAtom::Op::Ge;
    advance();
  } else if (m_current_.type == TokenType::IDENT && m_current_.value == "in") {
    atom.op = IfCondAtom::Op::In;
    advance();
    if (atom.coord == IfCondAtom::Coord::Stage) {
      atom.stage_kind = parse_stage_kind();
      if (atom.stage_kind.has_value()) {
        return atom;
      }
    }
    expect(TokenType::LBRACE, "use `in { n1, n2, n1..nN }`");
    while (true) {
      if (m_current_.type != TokenType::NUMBER) {
        error_at_current(
            std::format(
                "expected integer in condition set, got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "if-condition sets are integer literals or ranges");
      }
      const uid_t start = parse_if_cond_integer(m_current_.value);
      advance();
      if (m_current_.type == TokenType::DOTDOT) {
        advance();
        if (m_current_.type != TokenType::NUMBER) {
          error_at_current(
              std::format(
                  "expected integer after '..', got '{}'",
                  m_current_.value.empty() ? "end of input" : m_current_.value),
              "range form is `start..end`");
        }
        const auto end_col = m_current_.start_pos;
        const uid_t end = parse_if_cond_integer(m_current_.value);
        advance();
        if (!detail::expand_range(
                atom.set_values, start, end, m_max_expansion_))
        {
          error_at(end_col,
                   std::format("condition set too large ({}..{} expands "
                               "past the limit of {} values)",
                               start,
                               end,
                               m_max_expansion_),
                   "use a comparison such as `stage >= N` instead");
        }
      } else {
        if (atom.set_values.size() >= m_max_expansion_) {
          error_at_current(std::format("condition set has more than {} "
                                       "values",
                                       m_max_expansion_),
                           "use a comparison such as `stage >= N` instead");
        }
        atom.set_values.push_back(start);
      }
      if (m_current_.type != TokenType::COMMA) {
        break;
      }
      advance();
    }
    expect(TokenType::RBRACE, "close the set with '}'");
    return atom;
  } else {
    error_at_current(std::format("expected comparison operator, got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "valid ops: = == != <> < <= > >= in");
  }

  // Integer literal on RHS (scalar compare)
  if (m_current_.type != TokenType::NUMBER) {
    error_at_current(
        std::format(
            "expected integer literal in if-condition, got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "RHS of an if-condition must be an integer literal");
  }
  atom.number = parse_if_cond_integer(m_current_.value);
  advance();
  return atom;
}

ElementRef ConstraintParser::Parser::parse_element_ref(std::string type_name)
{
  ElementRef ref;
  ref.element_type = std::move(type_name);

  // Expect: ( "id" ) . attribute  or  ( number ) . attribute
  advance();  // skip element type identifier
  expect(TokenType::LPAREN);

  if (m_current_.type == TokenType::STRING) {
    // Quoted name: generator("G1") or generator("uid:3")
    ref.element_id = std::move(m_current_.value);
    advance();
  } else if (m_current_.type == TokenType::NUMBER) {
    // Bare numeric UID: generator(3) → stored as "uid:3"
    if (!is_integer_literal(m_current_.value)) {
      error_at_current(
          std::format("numeric UID '{}' must be an integer", m_current_.value),
          "use 'name' for named refs or bare integer UIDs, e.g. generator(3)");
    }
    ref.element_id = "uid:" + m_current_.value;
    advance();
  } else {
    error_at_current(
        std::format(
            "expected element name (quoted string) or numeric UID, "
            "got '{}'",
            m_current_.value.empty() ? "end of input" : m_current_.value),
        "use 'name' for named refs or bare integer UIDs, e.g. generator(3)");
  }

  expect(TokenType::RPAREN, "close the element id with ')'");
  expect(TokenType::DOT, "follow the element with '.attribute'");

  if (m_current_.type != TokenType::IDENT) {
    error_at_current(std::format("expected attribute name after '.', got '{}'",
                                 m_current_.value.empty() ? "end of input"
                                                          : m_current_.value),
                     "attribute is an identifier like 'generation' or 'load'");
  }
  ref.attribute =
      canonical_attribute(ref.element_type, std::move(m_current_.value));
  advance();

  return ref;
}

ConstraintDomain ConstraintParser::Parser::parse_for_clause()
{
  ConstraintDomain domain;

  // Set defaults to "all" for unspecified dimensions
  domain.scenarios = IndexRange {
      .is_all = true,
      .values = {},
  };
  domain.stages = IndexRange {
      .is_all = true,
      .values = {},
  };
  domain.blocks = IndexRange {
      .is_all = true,
      .values = {},
  };

  expect(TokenType::LPAREN);

  std::vector<std::string> seen_dims;
  while (m_current_.type != TokenType::RPAREN
         && m_current_.type != TokenType::END)
  {
    if (m_current_.type != TokenType::IDENT) {
      error_at_current(
          std::format(
              "expected dimension name in for clause, got '{}'",
              m_current_.value.empty() ? "end of input" : m_current_.value),
          "dimensions are 'scenario', 'stage', or 'block'");
    }

    const auto dim_col = m_current_.start_pos;
    std::string dim = std::move(m_current_.value);
    advance();

    // Accept 'in' or '='
    if ((m_current_.type == TokenType::IDENT && m_current_.value == "in")
        || m_current_.type == TokenType::EQ)
    {
      advance();
    } else {
      error_at_current(
          std::format(
              "expected 'in' or '=' after dimension '{}', got '{}'",
              dim,
              m_current_.value.empty() ? "end of input" : m_current_.value),
          "use `dim in {1,2,3}` or `dim = 3`");
    }

    // `stage in chronological` (typical_period, load_blocks): every stage
    // of that kind, whatever its uid.
    const auto kind =
        (dim == "stage") ? parse_stage_kind() : std::optional<StageKind> {};
    auto index_set = kind.has_value() ? IndexRange {} : parse_index_set();

    if (std::ranges::contains(seen_dims, dim)) {
      error_at(dim_col,
               std::format("dimension '{}' given twice in for clause", dim),
               "list each of scenario, stage, block at most once");
    }
    seen_dims.push_back(dim);

    if (dim == "scenario") {
      domain.scenarios = std::move(index_set);
    } else if (dim == "stage") {
      domain.stages = std::move(index_set);
      domain.stage_kind = kind;
    } else if (dim == "block") {
      domain.blocks = std::move(index_set);
    } else {
      error_at(dim_col,
               std::format("unknown dimension '{}' in for clause", dim),
               "use 'scenario', 'stage', or 'block'");
    }

    // Skip comma between dimension specs
    if (m_current_.type == TokenType::COMMA) {
      advance();
    }
  }

  expect(TokenType::RPAREN);
  return domain;
}

int ConstraintParser::Parser::parse_index_value()
{
  const auto& text = m_current_.value;
  int value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec == std::errc::result_out_of_range) {
    error_at_current(std::format("index '{}' is out of range", text),
                     "indices must fit in a 32-bit signed integer");
  }
  if (ec != std::errc {} || ptr != text.data() + text.size()) {
    error_at_current(std::format("invalid index '{}'", text),
                     "use integer indices like `{1, 2, 5..8}`");
  }
  return value;
}

void ConstraintParser::Parser::append_index_range(IndexRange& range,
                                                  int start,
                                                  int end,
                                                  std::size_t column)
{
  // An empty range (end < start) appends nothing (historical behaviour).
  if (!detail::expand_range(range.values, start, end, m_max_expansion_)) {
    error_at(column,
             std::format("index set too large ({}..{} expands past the "
                         "limit of {} indices)",
                         start,
                         end,
                         m_max_expansion_),
             "use a smaller range or `all`");
  }
}

std::optional<StageKind> ConstraintParser::Parser::parse_stage_kind()
{
  if (m_current_.type != TokenType::IDENT) {
    return std::nullopt;
  }
  if (m_current_.value == "chronological") {
    advance();
    return StageKind::Chronological;
  }
  if (m_current_.value == "typical_period") {
    advance();
    return StageKind::TypicalPeriod;
  }
  if (m_current_.value == "load_blocks") {
    advance();
    return StageKind::LoadBlocks;
  }
  return std::nullopt;
}

IndexRange ConstraintParser::Parser::parse_index_set()
{
  IndexRange range;

  // Check for 'all' keyword
  if (m_current_.type == TokenType::IDENT && m_current_.value == "all") {
    range.is_all = true;
    advance();
    return range;
  }

  range.is_all = false;

  // Check for brace-enclosed set: {1, 3..5, 8}
  if (m_current_.type == TokenType::LBRACE) {
    advance();

    while (m_current_.type != TokenType::RBRACE
           && m_current_.type != TokenType::END)
    {
      if (m_current_.type != TokenType::NUMBER) {
        error_at_current(
            std::format(
                "expected number in index set, got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "use integer indices like `{1, 2, 5..8}`");
      }
      const auto start_col = m_current_.start_pos;
      const int start = parse_index_value();
      advance();

      if (m_current_.type == TokenType::DOTDOT) {
        // Range: start..end
        advance();
        if (m_current_.type != TokenType::NUMBER) {
          error_at_current(
              std::format(
                  "expected number after '..', got '{}'",
                  m_current_.value.empty() ? "end of input" : m_current_.value),
              "range requires upper bound, e.g. `1..10`");
        }
        const int end = parse_index_value();
        advance();
        append_index_range(range, start, end, start_col);
      } else {
        append_index_range(range, start, start, start_col);
      }

      if (m_current_.type == TokenType::COMMA) {
        advance();
      }
    }

    expect(TokenType::RBRACE);
    return range;
  }

  // Single number or bare range: N or N..M
  if (m_current_.type == TokenType::NUMBER) {
    const auto start_col = m_current_.start_pos;
    const int start = parse_index_value();
    advance();

    if (m_current_.type == TokenType::DOTDOT) {
      // Bare range: N..M
      advance();
      if (m_current_.type != TokenType::NUMBER) {
        error_at_current(
            std::format(
                "expected number after '..', got '{}'",
                m_current_.value.empty() ? "end of input" : m_current_.value),
            "range requires upper bound, e.g. `1..10`");
      }
      const int end = parse_index_value();
      advance();
      append_index_range(range, start, end, start_col);
    } else {
      range.values.push_back(start);
    }
    return range;
  }

  error_at_current(
      std::format("expected index set (number, range, or 'all'), got '{}'",
                  m_current_.value.empty() ? "end of input" : m_current_.value),
      "valid forms: `all`, `N`, `N..M`, `{N, M..P}`");
}

// ── Public API ──────────────────────────────────────────────────────────────

ConstraintExpr ConstraintParser::parse(std::string_view name,
                                       std::string_view expression)
{
  return parse(name, expression, PamplLimits {});
}

ConstraintExpr ConstraintParser::parse(std::string_view name,
                                       std::string_view expression,
                                       const PamplLimits& limits)
{
  if (expression.empty()) {
    throw ConstraintParseError("Parse error: empty constraint expression",
                               "empty constraint expression",
                               "provide at least one term and a comparison",
                               0);
  }

  if (limits.effective_require_utf8()) {
    if (const auto bad = find_invalid_utf8(expression)) {
      const std::string msg = "invalid UTF-8 byte sequence";
      constexpr std::string_view kHint = "save the file as UTF-8";
      throw ConstraintParseError(
          format_error_with_caret(expression, *bad, msg, kHint),
          msg,
          std::string {kHint},
          *bad);
    }
  }

  // Strip comments before tokenizing (length-preserving: columns of the
  // cleaned text are columns of `expression`).
  const std::string cleaned = strip_comments(expression);

  const Lexer lexer(cleaned,
                    limits.effective_max_identifier_length(),
                    limits.effective_max_string_length());
  Parser parser(lexer, cleaned, limits);
  auto result = parser.parse_constraint();
  result.name = std::string {name};
  // Compound attributes (e.g. `line.flow` → `+flowp - flown`) are now
  // expanded lazily at row-assembly time via the decentralized AMPL
  // registry — see `resolve_col_to_row` in element_column_resolver.cpp.
  return result;
}

ConstraintExpr ConstraintParser::parse(std::string_view expression)
{
  return parse("", expression);
}

}  // namespace gtopt
