/**
 * @file      pampl_parser.cpp
 * @brief     Implementation of the pseudo-AMPL (.pampl) constraint file parser
 * @date      Thu Mar 12 00:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/user_constraint_enums.hpp>

namespace gtopt
{

namespace
{

// ── Character helpers ────────────────────────────────────────────────────────

bool is_ident_start(char c)
{
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool is_ident_cont(char c)
{
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// ── Low-level scanner ────────────────────────────────────────────────────────

/**
 * @brief Minimal scanner for PAMPL header tokens only.
 *
 * The scanner is only responsible for tokenizing the optional header
 * (`[inactive] constraint NAME ["desc"] :`).  The constraint expression
 * itself is extracted as a raw substring (everything up to the next `;`) and
 * passed verbatim to ConstraintParser.
 */
class Scanner
{
public:
  Scanner(std::string_view src, const PamplLimits& limits) noexcept
      : m_src_(src)
      , m_max_depth_(limits.effective_max_nesting_depth())
      , m_max_ident_(limits.effective_max_identifier_length())
      , m_max_string_(limits.effective_max_string_length())
      , m_max_abs_(limits.effective_max_abs_value())
  {
  }

  [[nodiscard]] std::size_t pos() const noexcept { return m_pos_; }
  /// Offset of the start of the last token read (diagnostic location).
  [[nodiscard]] std::size_t mark() const noexcept { return m_mark_; }
  void set_mark(std::size_t pos) noexcept { m_mark_ = pos; }
  [[nodiscard]] std::string_view source() const noexcept { return m_src_; }
  [[nodiscard]] bool at_end() const noexcept { return m_pos_ >= m_src_.size(); }

  /// Move back to a position previously returned by pos().
  void rewind(std::size_t pos) noexcept
  {
    m_pos_ = std::min(pos, m_src_.size());
  }

  /// Skip whitespace and `#` / `//` line comments.
  void skip_ws_comments()
  {
    while (!at_end()) {
      const char c = m_src_[m_pos_];
      if (std::isspace(static_cast<unsigned char>(c)) != 0) {
        ++m_pos_;
        continue;
      }
      // Line comment: # ...
      if (c == '#') {
        while (!at_end() && m_src_[m_pos_] != '\n') {
          ++m_pos_;
        }
        continue;
      }
      // Line comment: // ...
      if (c == '/' && m_pos_ + 1 < m_src_.size() && m_src_[m_pos_ + 1] == '/') {
        while (!at_end() && m_src_[m_pos_] != '\n') {
          ++m_pos_;
        }
        continue;
      }
      break;
    }
  }

  /// Peek at the next non-ws character without advancing.
  [[nodiscard]] char peek_char()
  {
    skip_ws_comments();
    m_mark_ = m_pos_;
    return at_end() ? '\0' : m_src_[m_pos_];
  }

  /// Read an identifier; returns empty if current position is not ident_start.
  [[nodiscard]] std::string read_ident()
  {
    skip_ws_comments();
    m_mark_ = m_pos_;
    if (at_end() || !is_ident_start(m_src_[m_pos_])) {
      return {};
    }
    const std::size_t start = m_pos_;
    while (!at_end() && is_ident_cont(m_src_[m_pos_])) {
      ++m_pos_;
    }
    if (m_pos_ - start > m_max_ident_) {
      throw std::invalid_argument(
          std::format("PAMPL: identifier longer than the limit of {} "
                      "characters (pampl_limits.max_identifier_length)",
                      m_max_ident_));
    }
    return std::string {m_src_.substr(start, m_pos_ - start)};
  }

  /// Read a quoted string literal (`"..."` or `'...'`).  Returns the
  /// unquoted content, or empty if the next token is not a string.
  [[nodiscard]] std::string read_string()
  {
    skip_ws_comments();
    if (at_end()) {
      return {};
    }
    m_mark_ = m_pos_;
    const char quote = m_src_[m_pos_];
    if (quote != '"' && quote != '\'') {
      return {};
    }
    ++m_pos_;  // skip opening quote
    std::string result;
    while (!at_end() && m_src_[m_pos_] != quote) {
      if (m_src_[m_pos_] == '\\' && m_pos_ + 1 < m_src_.size()) {
        ++m_pos_;  // skip backslash
      }
      const auto u = static_cast<unsigned char>(m_src_[m_pos_]);
      if ((u < 0x20 && u != '\t') || u == 0x7F) {
        m_mark_ = m_pos_;
        throw std::invalid_argument(
            std::format("PAMPL: control character 0x{:02X} inside a string "
                        "literal (strings are printable text on one line)",
                        static_cast<unsigned>(u)));
      }
      if (result.size() >= m_max_string_) {
        throw std::invalid_argument(
            std::format("PAMPL: string literal longer than the limit of {} "
                        "bytes (pampl_limits.max_string_length)",
                        m_max_string_));
      }
      result += m_src_[m_pos_++];
    }
    if (at_end()) {
      throw std::invalid_argument("PAMPL: unterminated string literal");
    }
    ++m_pos_;  // skip closing quote
    return result;
  }

  /// Consume a specific character; return true if it matched.
  bool consume(char expected)
  {
    skip_ws_comments();
    m_mark_ = m_pos_;
    if (!at_end() && m_src_[m_pos_] == expected) {
      ++m_pos_;
      return true;
    }
    return false;
  }

  /// Read a numeric literal, possibly negative.  Skips leading
  /// whitespace/comments, then reads `[-]` plus the full floating-point
  /// grammar of scan_numeric_literal() (`12`, `1.5`, `.5`, `2.5e3`,
  /// `1e-06`, `1E+3`).  A malformed literal (`1e`, `2e+`, `1.2.3`) is an
  /// error, never a silently truncated value.
  [[nodiscard]] double read_number()
  {
    skip_ws_comments();
    m_mark_ = m_pos_;
    bool negative = false;
    if (!at_end() && m_src_[m_pos_] == '-') {
      negative = true;
      ++m_pos_;
      skip_ws_comments();
    }
    const std::size_t start = m_pos_;
    const auto end = scan_numeric_literal(m_src_, start);
    if (!end) {
      throw std::invalid_argument(std::format("PAMPL: {}", end.error()));
    }
    m_pos_ = *end;
    const auto val =
        parse_numeric_literal(m_src_.substr(start, m_pos_ - start));
    if (!val) {
      throw std::invalid_argument(std::format("PAMPL: {}", val.error()));
    }
    check_value(*val, "numeric literal");
    return negative ? -*val : *val;
  }

  /// Reject a non-finite value, or one above
  /// pampl_limits.max_abs_value, naming @p what.
  void check_value(double value, std::string_view what) const
  {
    if (!std::isfinite(value)) {
      throw std::invalid_argument(
          std::format("PAMPL: {} is not a finite number ({}): it would "
                      "poison the LP",
                      what,
                      value));
    }
    if (std::abs(value) > m_max_abs_) {
      throw std::invalid_argument(
          std::format("PAMPL: {} {:g} exceeds the magnitude limit {:g} "
                      "(pampl_limits.max_abs_value)",
                      what,
                      value,
                      m_max_abs_));
    }
  }

  /// Return the rest of the source from current position up to (not
  /// including) the next `;` that is outside a string literal and a
  /// comment, advancing past the `;`.  Throws if no `;` is found before
  /// end of input.
  ///
  /// A `;` inside a comment or a quoted name used to end the statement:
  /// `x <= 10 # old; y <= 3;` silently turned the commented-out text
  /// into a live constraint.
  [[nodiscard]] std::string read_until_semicolon()
  {
    const std::size_t start = m_pos_;
    m_mark_ = start;
    while (!at_end() && m_src_[m_pos_] != ';') {
      const char c = m_src_[m_pos_];
      if (c == '#'
          || (c == '/' && m_pos_ + 1 < m_src_.size()
              && m_src_[m_pos_ + 1] == '/'))
      {
        while (!at_end() && m_src_[m_pos_] != '\n') {
          ++m_pos_;
        }
        continue;
      }
      if (c == '"' || c == '\'') {
        const std::size_t quote_pos = m_pos_;
        ++m_pos_;
        while (!at_end() && m_src_[m_pos_] != c) {
          if (m_src_[m_pos_] == '\\' && m_pos_ + 1 < m_src_.size()) {
            ++m_pos_;
          }
          ++m_pos_;
        }
        if (at_end()) {
          m_mark_ = quote_pos;
          throw std::invalid_argument("PAMPL: unterminated string literal");
        }
        ++m_pos_;  // closing quote
        continue;
      }
      ++m_pos_;
    }
    if (at_end()) {
      throw std::invalid_argument(
          "PAMPL: missing ';' at end of constraint expression");
    }
    std::string expr {m_src_.substr(start, m_pos_ - start)};
    ++m_pos_;  // consume ';'
    return expr;
  }

  /// Enter one nesting level of the param value evaluator; throws once
  /// the depth exceeds ConstraintParser::max_nesting_depth.
  void enter_value_nesting()
  {
    if (m_value_depth_ >= m_max_depth_) {
      throw std::invalid_argument(
          std::format("PAMPL: param value expression nested too deeply "
                      "(more than {} levels)",
                      m_max_depth_));
    }
    ++m_value_depth_;
  }
  void leave_value_nesting() noexcept { --m_value_depth_; }

private:
  std::string_view m_src_;
  std::size_t m_pos_ {0};
  std::size_t m_mark_ {0};
  int m_value_depth_ {0};
  int m_max_depth_;
  std::size_t m_max_ident_;
  std::size_t m_max_string_;
  double m_max_abs_;
};

/// RAII recursion guard for the param value evaluator: rejects input nested
/// deeper than ConstraintParser::max_nesting_depth instead of overflowing
/// the stack.
class ValueDepthGuard
{
public:
  explicit ValueDepthGuard(Scanner& sc)
      : m_sc_(sc)
  {
    m_sc_.enter_value_nesting();
  }
  ~ValueDepthGuard() noexcept { m_sc_.leave_value_nesting(); }
  ValueDepthGuard(const ValueDepthGuard&) = delete;
  ValueDepthGuard(ValueDepthGuard&&) = delete;
  auto operator=(const ValueDepthGuard&) -> ValueDepthGuard& = delete;
  auto operator=(ValueDepthGuard&&) -> ValueDepthGuard& = delete;

private:
  Scanner& m_sc_;
};

// ── Param value parsing ──────────────────────────────────────────────────────

/// Params and sets declared so far, with hash indexes: a linear
/// name lookup per declaration / reference was quadratic in the file
/// size.
struct Declarations
{
  std::vector<UserParam> params {};
  std::vector<PamplSet> sets {};
  std::unordered_map<std::string, std::size_t> param_index {};
  std::unordered_map<std::string, std::size_t> set_index {};

  [[nodiscard]] const UserParam* find_param(std::string_view name) const
  {
    const auto it = param_index.find(std::string {name});
    return it == param_index.end() ? nullptr : &params[it->second];
  }
  [[nodiscard]] const PamplSet* find_set(std::string_view name) const
  {
    const auto it = set_index.find(std::string {name});
    return it == set_index.end() ? nullptr : &sets[it->second];
  }
  void add(UserParam param)
  {
    param_index.emplace(param.name, params.size());
    params.push_back(std::move(param));
  }
  void add(PamplSet set)
  {
    set_index.emplace(set.name, sets.size());
    sets.push_back(std::move(set));
  }
};

// ── Scalar arithmetic evaluator for param values ────────────────────────────
//
// Lets a ``param`` value be a small arithmetic expression rather than a bare
// literal, so derived constants document their own derivation, e.g.
//   param fuel_cap_penalty = 1000 / 24 / 7;   # daily-budget per-hour rate
// Grammar (standard precedence, left-associative):
//   expr   := term (('+' | '-') term)*
//   term   := factor (('*' | '/') factor)*
//   factor := NUMBER | IDENT | '(' expr ')'
// ``read_number`` consumes a leading ``-`` and scientific notation,
// so ``1e-5`` is a single literal while ``a - b`` is a subtraction.  An
// ``IDENT`` factor resolves to the scalar value of a param declared EARLIER
// in the file (``param a = 1800; param b = a / 7;``).
double resolve_scalar_param(const Declarations& decl, std::string_view ref)
{
  const auto* param = decl.find_param(ref);
  if (param != nullptr && !param->stage_uids.has_value()) {
    if (const auto& value = param->value) {
      return *value;
    }
  }
  throw std::invalid_argument(
      std::format("PAMPL: value references unknown or non-scalar "
                  "param '{}' (monthly and stage-indexed params have no "
                  "single value)",
                  ref));
}

double parse_value_expr(Scanner& sc, const Declarations& params);

double parse_value_factor(Scanner& sc, const Declarations& params)
{
  const ValueDepthGuard depth_guard(sc);
  sc.skip_ws_comments();
  const char c = sc.peek_char();
  // Unary sign on a factor (covers ``-(a/4)`` and ``-ident`` where
  // ``read_number`` — which only eats ``-<digits>`` — cannot).
  if (c == '-') {
    sc.consume('-');
    return -parse_value_factor(sc, params);
  }
  if (c == '+') {
    sc.consume('+');
    return parse_value_factor(sc, params);
  }
  if (c == '(') {
    sc.consume('(');
    const double inner = parse_value_expr(sc, params);
    if (!sc.consume(')')) {
      throw std::invalid_argument(
          "PAMPL: expected ')' to close param value sub-expression");
    }
    return inner;
  }
  if (std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_') {
    return resolve_scalar_param(params, sc.read_ident());
  }
  return sc.read_number();
}

double parse_value_term(Scanner& sc, const Declarations& params)
{
  double acc = parse_value_factor(sc, params);
  while (true) {
    sc.skip_ws_comments();
    const char op = sc.peek_char();
    if (op == '*') {
      sc.consume('*');
      const auto op_pos = sc.mark();
      acc *= parse_value_factor(sc, params);
      if (!std::isfinite(acc)) {
        sc.set_mark(op_pos);
        sc.check_value(acc, "value expression");
      }
    } else if (op == '/') {
      sc.consume('/');
      const auto op_pos = sc.mark();
      const double divisor = parse_value_factor(sc, params);
      if (divisor == 0.0) {
        sc.set_mark(op_pos);
        throw std::invalid_argument(
            "PAMPL: division by zero in a value "
            "expression");
      }
      acc /= divisor;
      if (!std::isfinite(acc)) {
        sc.set_mark(op_pos);
        sc.check_value(acc, "value expression");
      }
    } else {
      break;
    }
  }
  return acc;
}

double parse_value_expr(Scanner& sc, const Declarations& params)
{
  double acc = parse_value_term(sc, params);
  while (true) {
    sc.skip_ws_comments();
    const char op = sc.peek_char();
    if (op == '+') {
      sc.consume('+');
      acc += parse_value_term(sc, params);
    } else if (op == '-') {
      sc.consume('-');
      acc -= parse_value_term(sc, params);
    } else {
      break;
    }
  }
  return acc;
}

/// A complete value (param value, default, penalty, list entry):
/// parse_value_expr() plus the finite / magnitude check of the result.
double parse_checked_value(Scanner& sc,
                           const Declarations& params,
                           std::string_view what)
{
  sc.skip_ws_comments();
  const auto start = sc.pos();
  const double value = parse_value_expr(sc, params);
  sc.set_mark(start);
  sc.check_value(value, what);
  return value;
}

/// Parse a bracketed, comma-separated value list `[v, v, ...]` (the
/// scanner sits before `[`).  Commas are mandatory between entries:
/// `[40 -10]` used to read as the single entry `30`.
std::vector<double> parse_value_list(Scanner& sc,
                                     const Declarations& params,
                                     std::size_t max_entries,
                                     std::string_view what)
{
  if (!sc.consume('[')) {
    throw std::invalid_argument(
        std::format("PAMPL: expected '[' for {}", what));
  }
  std::vector<double> values;
  while (true) {
    if (sc.peek_char() == ']') {
      (void)sc.consume(']');
      break;
    }
    if (sc.at_end()) {
      throw std::invalid_argument(
          std::format("PAMPL: unterminated '[' list of {}", what));
    }
    if (values.size() >= max_entries) {
      throw std::invalid_argument(
          std::format("PAMPL: {} has more than {} entries "
                      "(pampl_limits.max_expansion_size)",
                      what,
                      max_entries));
    }
    values.push_back(parse_checked_value(sc, params, what));
    const char next = sc.peek_char();
    if (next == ',') {
      (void)sc.consume(',');
    } else if (next != ']') {
      throw std::invalid_argument(std::format(
          "PAMPL: expected ',' or ']' between the entries of {}", what));
    }
  }
  return values;
}

/// Parse a nested value matrix `[[v, ...], [v, ...], ...]` (the scanner
/// sits before the outer `[`): one inner list per stage, as the JSON TB
/// matrix of a `UserConstraint.rhs`.  @p max_entries bounds the total
/// number of values (every row counts against the same budget).  Rows may
/// differ in length (stages with different block counts); an empty row
/// or an empty matrix is an error.
std::vector<std::vector<double>> parse_value_matrix(Scanner& sc,
                                                    const Declarations& params,
                                                    std::size_t max_entries,
                                                    std::string_view what)
{
  if (!sc.consume('[')) {
    throw std::invalid_argument(
        std::format("PAMPL: expected '[' for {}", what));
  }
  std::vector<std::vector<double>> rows;
  std::size_t total = 0;
  while (true) {
    const char c = sc.peek_char();
    if (c == ']') {
      (void)sc.consume(']');
      break;
    }
    if (sc.at_end()) {
      throw std::invalid_argument(
          std::format("PAMPL: unterminated '[' matrix of {}", what));
    }
    if (c != '[') {
      throw std::invalid_argument(std::format(
          "PAMPL: expected '[' for row {} of {} (a nested rhs has one "
          "[block values] list per stage)",
          rows.size() + 1,
          what));
    }
    auto row =
        parse_value_list(sc,
                         params,
                         max_entries - total,
                         std::format("row {} of {}", rows.size() + 1, what));
    if (row.empty()) {
      throw std::invalid_argument(std::format(
          "PAMPL: row {} of {} has no values", rows.size() + 1, what));
    }
    total += row.size();
    rows.push_back(std::move(row));
    const char next = sc.peek_char();
    if (next == ',') {
      (void)sc.consume(',');
    } else if (next != ']') {
      throw std::invalid_argument(std::format(
          "PAMPL: expected ',' or ']' between the rows of {}", what));
    }
  }
  if (rows.empty()) {
    throw std::invalid_argument(std::format("PAMPL: {} has no values", what));
  }
  return rows;
}

// ── Stage sets and stage-indexed params ─────────────────────────────────────

/// Words of the PAMPL statement grammar.  Together with the expression
/// keywords, element types and singleton classes
/// (ConstraintParser::is_reserved_name) they cannot name a param, a set
/// or a var.
[[nodiscard]] bool is_pampl_keyword(std::string_view name) noexcept
{
  static constexpr std::array<std::string_view, 10> kKeywords {
      "param",
      "set",
      "var",
      "constraint",
      "inactive",
      "within",
      "default",
      "penalty",
      "rhs",
      "scope",
  };
  return std::ranges::contains(kKeywords, name);
}

/// Shared state of one parse: the limits and the declared names.
struct ParseContext
{
  PamplLimits limits;
  std::size_t max_expansion {limits.effective_max_expansion_size()};
  bool reject_reserved {limits.effective_reject_reserved_names()};
};

/// Reject a reserved @p name for a declaration of @p kind (the scanner
/// mark sits on the name).
void check_declared_name(const ParseContext& ctx,
                         std::string_view name,
                         std::string_view kind)
{
  if (!ctx.reject_reserved) {
    return;
  }
  if (is_pampl_keyword(name) || ConstraintParser::is_reserved_name(name)) {
    throw std::invalid_argument(
        std::format("PAMPL: '{}' is a reserved word and cannot name a {} "
                    "(keywords, element types such as 'generator' and "
                    "singleton classes such as 'stage' are reserved)",
                    name,
                    kind));
  }
}

/// Read an integer stage uid (AMPL data token).  ``what`` names the
/// statement for the error message.
[[nodiscard]] Uid read_stage_uid(Scanner& sc, std::string_view what)
{
  const double raw = sc.read_number();
  if (raw != std::floor(raw) || raw < 0
      || raw > static_cast<double>(std::numeric_limits<Uid>::max()))
  {
    throw std::invalid_argument(
        std::format("PAMPL: {}: '{}' is not a stage uid (non-negative integer)",
                    what,
                    raw));
  }
  return static_cast<Uid>(raw);
}

/// Skip whitespace, comments and AMPL-data comma separators; true when
/// the next character is the terminating ';' (not consumed).
[[nodiscard]] bool at_data_end(Scanner& sc)
{
  while (sc.consume(',')) {}
  if (sc.at_end()) {
    return false;
  }
  return sc.peek_char() == ';';
}

/// Parse `set NAME within stage := uid uid ... ;` (after the `set`
/// keyword).  Only stage sets exist: an axis is mandatory so the meaning
/// of the elements is explicit.
PamplSet parse_set(Scanner& sc,
                   const ParseContext& ctx,
                   const Declarations& decl)
{
  PamplSet set;
  set.name = sc.read_ident();
  if (set.name.empty()) {
    throw std::invalid_argument(
        "PAMPL: expected identifier (set name) after 'set'");
  }
  check_declared_name(ctx, set.name, "set");
  if (decl.find_set(set.name) != nullptr) {
    throw std::invalid_argument(
        std::format("PAMPL: duplicate set '{}'", set.name));
  }
  if (decl.find_param(set.name) != nullptr) {
    throw std::invalid_argument(
        std::format("PAMPL: set '{}' has the same name as a param", set.name));
  }

  const std::string kw = sc.read_ident();
  if (kw != "within") {
    throw std::invalid_argument(std::format(
        "PAMPL: set '{}' needs an index axis: write `set {} within stage "
        ":= <uid> ...;` (PAMPL sets are sets of stage uids)",
        set.name,
        set.name));
  }
  set.within = sc.read_ident();
  if (set.within != "stage") {
    throw std::invalid_argument(std::format(
        "PAMPL: set '{}': unsupported axis '{}' after 'within' (only "
        "'stage' is supported)",
        set.name,
        set.within));
  }
  if (!sc.consume(':') || !sc.consume('=')) {
    throw std::invalid_argument(std::format(
        "PAMPL: expected ':=' after `set {} within stage`", set.name));
  }

  const auto what = std::format("set '{}'", set.name);
  // Hash set: a membership scan per element was quadratic in the set
  // size (a 2 M-element set took hours).
  std::unordered_set<Uid> seen;
  while (!at_data_end(sc)) {
    if (sc.at_end()) {
      break;
    }
    if (set.elements.size() >= ctx.max_expansion) {
      throw std::invalid_argument(
          std::format("PAMPL: set '{}' has more than {} elements "
                      "(pampl_limits.max_expansion_size)",
                      set.name,
                      ctx.max_expansion));
    }
    const Uid uid = read_stage_uid(sc, what);
    if (!seen.insert(uid).second) {
      throw std::invalid_argument(
          std::format("PAMPL: set '{}' lists stage {} twice", set.name, uid));
    }
    set.elements.push_back(uid);
  }
  if (!sc.consume(';')) {
    throw std::invalid_argument(std::format(
        "PAMPL: expected ';' after set '{}' declaration", set.name));
  }
  return set;
}

/// Parse the rest of `param NAME{SET} [default VALUE_EXPR] := uid value
/// ... ;` (the scanner sits on '{').  Every key must be a member of SET
/// and appear once; stages of SET without an entry take the default.
UserParam parse_indexed_param(Scanner& sc,
                              UserParam param,
                              const Declarations& params)
{
  (void)sc.consume('{');
  const std::string set_name = sc.read_ident();
  if (!sc.consume('}')) {
    throw std::invalid_argument(std::format(
        "PAMPL: expected '}}' after the index set of param '{}'", param.name));
  }
  if (set_name == "month") {
    throw std::invalid_argument(std::format(
        "PAMPL: param '{}': use `param {}[month] = [...]` for monthly "
        "params",
        param.name,
        param.name));
  }
  const PamplSet* set = params.find_set(set_name);
  if (set == nullptr) {
    throw std::invalid_argument(std::format(
        "PAMPL: param '{}' is indexed over undeclared set '{}' (declare "
        "`set {} within stage := ...;` before it)",
        param.name,
        set_name,
        set_name));
  }

  const std::string kw = sc.read_ident();
  if (kw == "default") {
    param.value = parse_checked_value(
        sc, params, std::format("default of param '{}'", param.name));
  } else if (!kw.empty()) {
    throw std::invalid_argument(std::format(
        "PAMPL: param '{}{{{}}}': expected 'default' or ':=', got '{}'",
        param.name,
        set_name,
        kw));
  }
  if (!sc.consume(':') || !sc.consume('=')) {
    throw std::invalid_argument(std::format(
        "PAMPL: expected ':=' after `param {}{{{}}}` (indexed params use "
        "AMPL data syntax: `:= <uid> <value> ...;`)",
        param.name,
        set_name));
  }

  const std::unordered_set<Uid> members(set->elements.begin(),
                                        set->elements.end());
  std::unordered_set<Uid> given;
  std::vector<Uid> uids;
  std::vector<Real> values;
  const auto what = std::format("param '{}'", param.name);
  while (!at_data_end(sc)) {
    if (sc.at_end()) {
      break;
    }
    const Uid uid = read_stage_uid(sc, what);
    if (!members.contains(uid)) {
      throw std::invalid_argument(
          std::format("PAMPL: param '{}': stage {} is not a member of set '{}'",
                      param.name,
                      uid,
                      set_name));
    }
    if (!given.insert(uid).second) {
      throw std::invalid_argument(std::format(
          "PAMPL: param '{}': stage {} is given twice", param.name, uid));
    }
    if (at_data_end(sc) || sc.at_end()) {
      throw std::invalid_argument(std::format(
          "PAMPL: param '{}': stage {} has no value", param.name, uid));
    }
    uids.push_back(uid);
    values.push_back(sc.read_number());
  }
  if (!sc.consume(';')) {
    throw std::invalid_argument(std::format(
        "PAMPL: expected ';' after param '{}' declaration", param.name));
  }
  param.stage_uids = std::move(uids);
  param.stage_values = std::move(values);
  return param;
}

/// Parse `param name = value;`, `param name[month] = [v1, ..., v12];` or
/// the stage-indexed `param name{SET} [default v] := uid v ...;`.
/// ``params`` holds the params declared earlier in the file so a value
/// expression may reference them (``param b = a / 7;``); ``sets`` holds
/// the sets declared earlier.
///
/// Returns ``std::nullopt`` when the declaration re-defines a param that
/// an earlier statement already declared with an IDENTICAL value: the
/// duplicate is swallowed with a warning (legacy converter output
/// re-declares shared penalty tiers per file).  A re-definition with a
/// different value still throws — that one is a genuine conflict.
std::optional<UserParam> parse_param(Scanner& sc,
                                     const ParseContext& ctx,
                                     const Declarations& params)
{
  UserParam param;

  param.name = sc.read_ident();
  if (param.name.empty()) {
    throw std::invalid_argument(
        "PAMPL: expected identifier (param name) after 'param'");
  }
  // Diagnostic location for a duplicate-name rejection below: token
  // reads while parsing the value move the mark off the name.
  const auto name_mark = sc.mark();
  check_declared_name(ctx, param.name, "param");
  if (params.find_set(param.name) != nullptr) {
    throw std::invalid_argument(std::format(
        "PAMPL: param '{}' has the same name as a set", param.name));
  }
  // A redefinition used to be rejected up-front; it is now parsed to
  // completion first so an identical re-declaration can be accepted
  // (see below) — the value expression reads the FIRST definition.
  const UserParam* existing = params.find_param(param.name);

  if (sc.peek_char() == '{') {
    param = parse_indexed_param(sc, std::move(param), params);
  } else {
    // Check for [month] indexing
    bool is_monthly = false;
    sc.skip_ws_comments();
    if (sc.peek_char() == '[') {
      (void)sc.consume('[');
      const std::string index_dim = sc.read_ident();
      if (index_dim != "month") {
        throw std::invalid_argument(std::format(
            "PAMPL: unsupported index dimension '{}' (only 'month' is "
            "supported)",
            index_dim));
      }
      if (!sc.consume(']')) {
        throw std::invalid_argument(
            "PAMPL: expected ']' after 'month' in param declaration");
      }
      is_monthly = true;
    }

    // Expect '='
    if (!sc.consume('=')) {
      throw std::invalid_argument(
          std::format("PAMPL: expected '=' after param name '{}'", param.name));
    }

    if (is_monthly) {
      sc.skip_ws_comments();
      const auto list_pos = sc.pos();
      // 13 entries is enough to report a wrong count.
      auto values = parse_value_list(
          sc,
          params,
          std::min<std::size_t>(ctx.max_expansion, 13),
          std::format("monthly values of param '{}'", param.name));
      if (values.size() != 12) {
        sc.set_mark(list_pos);
        throw std::invalid_argument(
            std::format("PAMPL: param '{}' has {} monthly values (expected 12)",
                        param.name,
                        values.size()));
      }
      param.monthly = std::move(values);
    } else {
      // Scalar value — arithmetic expression over literals + earlier
      // params (e.g. ``1000 / 24 / 7`` or ``a / 7``).
      param.value = parse_checked_value(
          sc, params, std::format("value of param '{}'", param.name));
    }

    // Expect ';'
    sc.skip_ws_comments();
    if (!sc.consume(';')) {
      throw std::invalid_argument(std::format(
          "PAMPL: expected ';' after param '{}' declaration", param.name));
    }
  }

  if (existing != nullptr) {
    if (*existing == param) {
      SPDLOG_WARN(
          "PAMPL: ignoring duplicate declaration of param '{}' (identical "
          "value)",
          param.name);
      return std::nullopt;
    }
    sc.set_mark(name_mark);
    throw std::invalid_argument(
        std::format("PAMPL: duplicate param '{}'", param.name));
  }

  return param;
}

// ── Diagnostics ──────────────────────────────────────────────────────────────

/// 1-based (line, column) of byte @p offset in @p source; columns count
/// bytes.
[[nodiscard]] std::pair<std::size_t, std::size_t> line_col(
    std::string_view source, std::size_t offset) noexcept
{
  offset = std::min(offset, source.size());
  const auto head = source.substr(0, offset);
  const auto line =
      static_cast<std::size_t>(std::ranges::count(head, '\n')) + 1;
  const auto nl = head.rfind('\n');
  const auto col = nl == std::string_view::npos ? offset + 1 : offset - nl;
  return {line, col};
}

/// A PamplParseError for @p message at byte @p offset of @p source.
[[nodiscard]] PamplParseError make_error(std::string_view origin,
                                         std::string_view source,
                                         std::size_t offset,
                                         std::string message)
{
  constexpr std::string_view kPrefix = "PAMPL: ";
  if (message.starts_with(kPrefix)) {
    message.erase(0, kPrefix.size());
  }
  message = printable_for_diagnostic(message);
  const auto [line, col] = line_col(source, offset);
  const auto formatted =
      std::format("PAMPL error at {}:{}:{}: {}", origin, line, col, message);
  return {formatted, std::move(message), line, col};
}

// ── PAMPL parse logic ────────────────────────────────────────────────────────

/// Bookkeeping of the statement count limit.
void count_statement(std::size_t& count, const ParseContext& ctx)
{
  if (++count > ctx.limits.effective_max_statements()) {
    throw std::invalid_argument(
        std::format("PAMPL: more than {} statements "
                    "(pampl_limits.max_statements)",
                    ctx.limits.effective_max_statements()));
  }
}

PamplParseResult do_parse(Scanner& sc,
                          const ParseContext& ctx,
                          Uid start_uid,
                          std::string_view origin)
{
  PamplParseResult result;
  Declarations decl;
  // Hot-lookup mirror of ``result.declared_vars`` so the constraint
  // emitter can find a matching ``slack_<NAME>`` declaration in O(1).
  // Kept local: the public surface stays the ordered vector on
  // PamplParseResult, which preserves declaration order for downstream
  // audit / dump consumers.
  std::unordered_set<std::string> declared_vars_set;
  std::unordered_set<std::string> constraint_names;
  std::size_t statements = 0;
  const bool validate = ctx.limits.effective_enable();

  // Next uid to assign; empty once the uid after the largest `Uid` is
  // needed (detected before any narrowing or increment, never UB).
  std::optional<Uid> next_uid {start_uid};

  while (true) {
    sc.skip_ws_comments();
    if (sc.at_end()) {
      break;
    }
    count_statement(statements, ctx);

    // ── Optional header: [inactive] constraint NAME ["desc"] : ──────────────
    //    Or: param NAME [= value | [month] = [...] | {SET} := ...] ;
    //    Or: set NAME within stage := uid ... ;
    //    Or: var NAME [, NAME]* ;
    bool active = true;
    std::string name;
    std::string description;
    std::optional<double> penalty;
    std::optional<std::vector<double>> rhs_sched;
    /// `rhs [[stage 1 blocks], [stage 2 blocks], ...]`: one row per stage.
    std::optional<std::vector<std::vector<double>>> rhs_matrix;
    /// `rhs "field"`: a FileSched reference (input table / AMPL name).
    std::optional<std::string> rhs_file;
    std::optional<std::string> scope;
    bool has_header = false;
    std::size_t name_pos = 0;

    // Save position so we can rewind if "inactive"/"constraint" are not found
    const std::size_t saved_pos = sc.pos();

    // Try to read a header keyword
    const std::string first_word = sc.read_ident();

    if (first_word == "param") {
      // Parameter declaration (an identical re-declaration of an earlier
      // param is swallowed with a warning and adds no entry).
      if (auto param = parse_param(sc, ctx, decl)) {
        decl.add(std::move(*param));
      }
      continue;
    }

    if (first_word == "set") {
      // Stage set: set NAME within stage := uid uid ... ;
      decl.add(parse_set(sc, ctx, decl));
      continue;
    }

    if (first_word == "var") {
      // AMPL-style free-variable declaration:
      //   var <ident> [, <ident>]* ;
      // The declared names are captured in ``result.declared_vars`` so a
      // downstream audit can enumerate them; by naming convention
      // ``var slack_<NAME>;`` also seeds ``UserConstraint::slack_name``
      // for the matching constraint at the end of this loop, giving the
      // auto-created soft-slack column a user-controlled LP-internal
      // label.  No LP variable is added by the declaration itself —
      // only soft constraints (``penalty > 0``) produce slack columns,
      // and they do so unconditionally via the
      // ``UserConstraintLP::add_to_lp`` slack-folding path.
      bool saw_ident = false;
      while (true) {
        sc.skip_ws_comments();
        if (sc.at_end() || sc.peek_char() == ';') {
          break;
        }
        const std::string ident = sc.read_ident();
        if (ident.empty()) {
          throw std::invalid_argument("PAMPL: expected identifier after 'var'");
        }
        check_declared_name(ctx, ident, "var");
        saw_ident = true;
        if (declared_vars_set.insert(ident).second) {
          count_statement(statements, ctx);
          result.declared_vars.push_back(ident);
        }
        sc.skip_ws_comments();
        if (sc.peek_char() == ',') {
          (void)sc.consume(',');
          continue;
        }
        break;
      }
      if (!saw_ident) {
        throw std::invalid_argument(
            "PAMPL: 'var' declaration requires at least one identifier");
      }
      sc.skip_ws_comments();
      if (!sc.consume(';')) {
        throw std::invalid_argument(
            "PAMPL: expected ';' to terminate 'var' declaration");
      }
      continue;
    }

    if (first_word == "inactive") {
      // Must be followed by "constraint"
      const std::string second_word = sc.read_ident();
      if (second_word != "constraint") {
        throw std::invalid_argument(
            std::format("PAMPL: expected 'constraint' after 'inactive', "
                        "got '{}'",
                        second_word));
      }
      active = false;
      has_header = true;
    } else if (first_word == "constraint") {
      has_header = true;
    } else {
      // Not a header – rewind and treat as bare expression.  saved_pos is
      // a position of `sc` itself; rebuilding the scanner from
      // `source.substr(saved_pos)` (as before) mixed the two coordinate
      // systems, so a later bare expression re-read earlier input — wrong
      // constraints or an endless loop (found by fuzz/fuzz_pampl).
      sc.rewind(saved_pos);
    }

    if (has_header) {
      // Read constraint name (mandatory after 'constraint')
      name = sc.read_ident();
      name_pos = sc.mark();
      if (name.empty()) {
        throw std::invalid_argument(
            "PAMPL: expected identifier (constraint name) after 'constraint'");
      }
      // Two constraints of one name: output files, slack bindings and
      // diagnostics keyed by name would silently mix them.
      if (!constraint_names.insert(name).second) {
        throw std::invalid_argument(
            std::format("PAMPL: duplicate constraint name '{}'", name));
      }

      // Optional description string
      sc.skip_ws_comments();
      if (!sc.at_end() && (sc.peek_char() == '"' || sc.peek_char() == '\'')) {
        description = sc.read_string();
      }

      // Optional header clauses between the name (or description) and the
      // mandatory colon.  Two clauses are recognised, in any order:
      //
      //   penalty <value-expr>
      //       Soft constraint with a per-unit slack cost (mirrors
      //       UserConstraint.penalty).  Absent ⇒ hard constraint.  The value
      //       is the same arithmetic-expression grammar used for param
      //       values, so it may be a literal, a param reference, or
      //       arithmetic over both (``penalty soft_floor_penalty``,
      //       ``penalty 1000/24/7``).
      //
      //   rhs [v0, v1, ..., vK]
      //       Per-block (scheduled) RHS override (mirrors UserConstraint.rhs
      //       in its TB-matrix form ``[[v0, ..., vK]]``); a single value
      //       ``rhs [v]`` is a scalar broadcast to every stage and block.  Each
      //       element is a param-value expression so derived/named constants
      //       work.  When present, the scalar RHS parsed from the inline ``<op>
      //       NUMBER`` tail of the expression is the per-block fallback for
      //       blocks the schedule does not cover.  Example:
      //         constraint ramp_cap rhs [40, 40, 60]: ... <= 0;
      //
      //   rhs [[s1b1, s1b2, ...], [s2b1, ...], ...]
      //       Multi-stage form: one inner list per stage, one value per
      //       block of that stage -- the JSON TB matrix verbatim.
      //
      //   rhs "field"
      //       Field reference (FileSched), as the JSON ``"rhs": "field"``.
      //
      //   scope block|stage|phase|global
      //       Row granularity (mirrors UserConstraint.scope).  `stage` emits
      //       ONE row per (scenario, stage); per-block references must then
      //       be wrapped in a `sum{b in stage}` time-aggregator.  Absent ⇒
      //       block (one row per block).  Example:
      //         constraint cap scope stage:
      //           sum{b in stage} dur[b] * flow_right('q').flow <= 100;
      //
      //   constraint NAME ["desc"] [penalty 500] [rhs [...]] [scope S] :
      while (true) {
        sc.skip_ws_comments();
        if (sc.at_end() || sc.peek_char() == ':') {
          break;
        }
        const std::string kw = sc.read_ident();
        if (kw == "penalty") {
          if (penalty.has_value()) {
            throw std::invalid_argument(std::format(
                "PAMPL: duplicate 'penalty' clause on constraint '{}'", name));
          }
          sc.skip_ws_comments();
          const auto penalty_pos = sc.pos();
          penalty = parse_checked_value(
              sc, decl, std::format("penalty of constraint '{}'", name));
          // A negative (or zero) penalty silently made the constraint
          // HARD (`is_soft = penalty > 0`); a negative cost on a slack
          // would be a reward for violating it.
          if (*penalty < 0.0) {
            sc.set_mark(penalty_pos);
            throw std::invalid_argument(std::format(
                "PAMPL: penalty of constraint '{}' is negative ({:g}); a "
                "soft-constraint penalty is a cost >= 0",
                name,
                *penalty));
          }
        } else if (kw == "rhs") {
          if (rhs_sched || rhs_matrix || rhs_file) {
            throw std::invalid_argument(std::format(
                "PAMPL: duplicate 'rhs' clause on constraint '{}'", name));
          }
          const auto what = std::format("'rhs' of constraint '{}'", name);
          const char first = sc.peek_char();
          if (first == '"' || first == '\'') {
            auto field = sc.read_string();
            if (field.empty()) {
              throw std::invalid_argument(std::format(
                  "PAMPL: 'rhs' clause on constraint '{}' names an empty "
                  "field",
                  name));
            }
            rhs_file = std::move(field);
          } else if (first == '[' &&
                     [&]
                     {
                       // `[[` opens the nested [stage][block] form.
                       const auto at = sc.pos();
                       (void)sc.consume('[');
                       const bool nested = sc.peek_char() == '[';
                       sc.rewind(at);
                       return nested;
                     }())
          {
            rhs_matrix = parse_value_matrix(sc, decl, ctx.max_expansion, what);
          } else {
            auto values = parse_value_list(sc, decl, ctx.max_expansion, what);
            if (values.empty()) {
              throw std::invalid_argument(std::format(
                  "PAMPL: 'rhs' clause on constraint '{}' has no values",
                  name));
            }
            rhs_sched = std::move(values);
          }
        } else if (kw == "scope") {
          if (scope.has_value()) {
            throw std::invalid_argument(std::format(
                "PAMPL: duplicate 'scope' clause on constraint '{}'", name));
          }
          sc.skip_ws_comments();
          auto value = sc.read_ident();
          if (!enum_from_name<ConstraintScope>(value).has_value()) {
            throw std::invalid_argument(std::format(
                "PAMPL: invalid scope '{}' on constraint '{}' (expected "
                "block, stage, phase or global)",
                value,
                name));
          }
          scope = std::move(value);
        } else {
          throw std::invalid_argument(std::format(
              "PAMPL: expected 'penalty', 'rhs', 'scope' or ':' after "
              "constraint name '{}', got '{}'",
              name,
              kw.empty() ? std::string {"a non-identifier"} : kw));
        }
      }

      // Mandatory colon
      if (!sc.consume(':')) {
        throw std::invalid_argument(std::format(
            "PAMPL: expected ':' after constraint name '{}'", name));
      }
    }

    // ── Expression up to ';' ─────────────────────────────────────────────────
    const std::size_t expr_pos = sc.pos();
    std::string expr = sc.read_until_semicolon();

    // Trim leading/trailing whitespace from expression
    const auto expr_start = expr.find_first_not_of(" \t\r\n");
    const auto expr_end = expr.find_last_not_of(" \t\r\n");
    if (expr_start == std::string::npos) {
      if (has_header) {
        // `constraint c: ;` declared a constraint and silently dropped it.
        sc.set_mark(name_pos);
        throw std::invalid_argument(std::format(
            "PAMPL: constraint '{}' has an empty expression", name));
      }
      // Empty statement (a bare ';') — skip silently
      continue;
    }
    expr = expr.substr(expr_start, expr_end - expr_start + 1);
    const std::size_t expr_offset = expr_pos + expr_start;

    if (!next_uid) {
      sc.set_mark(expr_offset);
      throw std::invalid_argument(
          "PAMPL: constraint uid overflow (start_uid plus the number of "
          "constraints exceeds the uid range)");
    }
    const Uid this_uid = *next_uid;
    next_uid = this_uid < std::numeric_limits<Uid>::max()
        ? std::optional<Uid> {this_uid + 1}
        : std::nullopt;

    // Auto-generate name if none was provided
    if (name.empty()) {
      name = as_label("uc", this_uid);
      if (!constraint_names.insert(name).second) {
        sc.set_mark(expr_offset);
        throw std::invalid_argument(std::format(
            "PAMPL: auto-generated constraint name '{}' collides with a "
            "named constraint",
            name));
      }
    }

    // Validate the expression now, so a syntax error or a limit
    // violation is reported at its file line:column (the LP build would
    // only report a column inside the expression).  Inactive constraints
    // are never built, so they are not validated.
    if (validate && active) {
      try {
        (void)ConstraintParser::parse(name, expr, ctx.limits);
      } catch (const ConstraintParseError& e) {
        std::string msg = e.message();
        if (!e.hint().empty()) {
          msg += std::format(" (hint: {})", e.hint());
        }
        throw make_error(origin,
                         sc.source(),
                         expr_offset + e.column(),
                         std::format("constraint '{}': {}", name, msg));
      } catch (const std::invalid_argument& e) {
        throw make_error(origin,
                         sc.source(),
                         expr_offset,
                         std::format("constraint '{}': {}", name, e.what()));
      }
    }

    UserConstraint uc;
    uc.uid = this_uid;
    uc.name = std::move(name);
    uc.expression = std::move(expr);
    if (!active) {
      uc.active = false;
    }
    uc.penalty = penalty;  // unset ⇒ hard; set ⇒ soft slack cost
    if (scope.has_value()) {
      uc.scope = std::move(*scope);
    }
    if (!description.empty()) {
      uc.description = std::move(description);
    }
    // A single value ``rhs [v]`` is a scalar RHS, broadcast to every
    // (stage, block) of the case.  Several values map onto
    // UserConstraint.rhs as a single-row TB matrix ``[[v0, ..., vK]]``
    // (one value per block of a single-stage case) — the exact shape the
    // JSON path produces — so the same OptTBRealFieldSched / per-block
    // override machinery in UserConstraintLP applies with no parallel
    // code path; on a multi-stage case it is a clear build error (use the
    // nested `rhs [[...], ...]` form there).
    if (rhs_sched.has_value()) {
      if (rhs_sched->size() == 1) {
        uc.rhs = rhs_sched->front();
      } else {
        uc.rhs = std::vector<std::vector<double>> {std::move(*rhs_sched)};
      }
    } else if (rhs_matrix.has_value()) {
      // Multi-stage form: the JSON TB matrix verbatim (row s = stage s,
      // entry b = block b of that stage).
      uc.rhs = std::move(*rhs_matrix);
    } else if (rhs_file.has_value()) {
      // FileSched reference, same as a JSON string `"rhs": "field"`.
      uc.rhs = FileSched {std::move(*rhs_file)};
    }

    // Slack-name binding by naming convention: when a top-level
    // ``var slack_<NAME>;`` declaration was seen, populate
    // ``uc.slack_name`` so the LP-internal slack column inherits the
    // user-chosen label (CPLEX debug / LP dump readability).  The
    // output schema is unchanged — slack values still land in the
    // aggregated ``UserConstraint/slack_sol.parquet`` keyed by uid.
    if (!declared_vars_set.empty()) {
      const std::string slack_candidate = std::string {"slack_"} + uc.name;
      if (declared_vars_set.contains(slack_candidate)) {
        uc.slack_name = slack_candidate;
      }
    }

    result.constraints.push_back(std::move(uc));
  }

  result.params = std::move(decl.params);
  result.sets = std::move(decl.sets);
  return result;
}

/// Entry point shared by parse() and parse_file(): source-level checks
/// (size, BOM, UTF-8), then the statement parser; every
/// std::invalid_argument becomes a PamplParseError at the scanner mark.
PamplParseResult parse_source(std::string_view source,
                              Uid start_uid,
                              const PamplLimits& limits,
                              std::string_view origin)
{
  const auto max_bytes = limits.effective_max_file_bytes();
  if (source.size() > max_bytes) {
    throw make_error(origin,
                     {},
                     0,
                     std::format("input of {} bytes exceeds the limit of {} "
                                 "bytes (pampl_limits.max_file_bytes)",
                                 source.size(),
                                 max_bytes));
  }
  // A UTF-8 byte-order mark is not part of the text (editors on Windows
  // write one); it used to start a bogus bare constraint.
  constexpr std::string_view kBom = "\xEF\xBB\xBF";
  std::size_t skip = 0;
  if (source.starts_with(kBom)) {
    skip = kBom.size();
  }
  if (limits.effective_require_utf8()) {
    if (const auto bad = find_invalid_utf8(source)) {
      throw make_error(origin,
                       source,
                       *bad,
                       "invalid UTF-8 byte sequence (save the file as UTF-8, "
                       "or set pampl_limits.require_utf8 = false)");
    }
  }

  Scanner sc(source, limits);
  sc.rewind(skip);
  const ParseContext ctx {
      .limits = limits,
  };
  try {
    return do_parse(sc, ctx, start_uid, origin);
  } catch (const PamplParseError&) {
    throw;
  } catch (const std::invalid_argument& e) {
    throw make_error(origin, source, sc.mark(), e.what());
  } catch (const std::length_error& e) {
    throw make_error(origin, source, sc.mark(), e.what());
  }
}

}  // namespace

// ── Public API ───────────────────────────────────────────────────────────────

PamplParseResult PamplParser::parse_file(std::string_view filepath,
                                         Uid start_uid,
                                         const PamplLimits& limits)
{
  const std::filesystem::path path {filepath};
  sandbox_require(path, SandboxAccess::read, "PAMPL constraint file");

  // Size check BEFORE reading: a multi-GB file must not be slurped into
  // memory just to be rejected.
  const auto max_bytes = limits.effective_max_file_bytes();
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (!ec && size > max_bytes) {
    throw PamplParseError(
        std::format("PAMPL error at {}:1:1: file of {} bytes exceeds the "
                    "limit of {} bytes (pampl_limits.max_file_bytes)",
                    filepath,
                    size,
                    max_bytes),
        std::format(
            "file of {} bytes exceeds the limit of {} bytes", size, max_bytes),
        1,
        1);
  }

  std::ifstream file {path, std::ios::binary};
  if (!file) {
    throw std::runtime_error(
        std::format("PAMPL: cannot open file '{}'", filepath));
  }
  // Bounded read (the size above may be unknown: a FIFO, /proc file):
  // one byte past the limit is enough to reject it.
  std::string text;
  const std::size_t cap = max_bytes == std::numeric_limits<std::size_t>::max()
      ? max_bytes
      : max_bytes + 1;
  std::array<char, std::size_t {1} << 16U> chunk {};
  while (file && text.size() < cap) {
    const auto want =
        static_cast<std::streamsize>(std::min(chunk.size(), cap - text.size()));
    file.read(chunk.data(), want);
    text.append(chunk.data(), static_cast<std::size_t>(file.gcount()));
  }
  record_input_file(manifest_role::pampl, std::string {filepath});
  return parse_source(text, start_uid, limits, filepath);
}

PamplParseResult PamplParser::parse(std::string_view source,
                                    Uid start_uid,
                                    const PamplLimits& limits,
                                    std::string_view origin)
{
  return parse_source(source, start_uid, limits, origin);
}

}  // namespace gtopt
