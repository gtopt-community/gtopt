/**
 * @file      constraint_parser.hpp
 * @brief     Parser for user constraint expressions (AMPL-inspired syntax)
 * @date      Wed Mar 12 03:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides a recursive-descent parser that converts AMPL-inspired
 * constraint expression strings into ConstraintExpr AST objects.
 *
 * ### Example usage
 *
 * ```cpp
 * // Single element references
 * auto expr = ConstraintParser::parse(
 *     "gen_limit",
 *     R"(generator("TORO").generation + generator("uid:23").generation <= 300,
 *        for(stage in {4,5,6}, block in 1..30))");
 *
 * // AMPL-style sum aggregation
 * auto sum_expr = ConstraintParser::parse(
 *     "total_gen",
 *     R"(sum(generator("G1","G2","G3").generation) <= 500)");
 *
 * // Sum over all elements of a type
 * auto all_expr = ConstraintParser::parse(
 *     "system_cap",
 *     R"(sum(generator(all).generation) <= 1000)");
 * ```
 */

#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/constraint_expr.hpp>
#include <gtopt/pampl_limits.hpp>
#include <gtopt/utf8.hpp>

namespace gtopt
{

/**
 * @brief Parser-time diagnostic error.
 *
 * Inherits from `std::invalid_argument` so existing `CHECK_THROWS_AS`
 * fixtures keep working.  In addition to the formatted message (which
 * includes a caret pointer and an optional hint), exposes the raw
 * column position and the one-line hint for programmatic inspection.
 */
class ConstraintParseError : public std::invalid_argument
{
public:
  ConstraintParseError(const std::string& formatted,
                       std::string message,
                       std::string hint,
                       std::size_t column) noexcept
      : std::invalid_argument(formatted)
      , m_message_(std::move(message))
      , m_hint_(std::move(hint))
      , m_column_(column)
  {
  }

  [[nodiscard]] const std::string& message() const noexcept
  {
    return m_message_;
  }
  [[nodiscard]] const std::string& hint() const noexcept { return m_hint_; }
  [[nodiscard]] std::size_t column() const noexcept { return m_column_; }

private:
  std::string m_message_;
  std::string m_hint_;
  std::size_t m_column_ {0};
};

/**
 * @brief Scan a floating-point literal starting at @p pos in @p src.
 *
 * Shared number tokenizer of the constraint lexer and the PAMPL scanner,
 * so every numeric literal in a `.pampl` file follows one grammar:
 *
 * ```
 *   number   := mantissa exponent?
 *   mantissa := digits ('.' digits?)?  |  '.' digits
 *   exponent := ('e' | 'E') ('+' | '-')? digits
 * ```
 *
 * A `.` followed by another `.` ends the mantissa, so the range `1..5`
 * scans as `1`, `..`, `5`.  A sign is NOT part of the literal (the
 * parsers treat it as a unary operator).
 *
 * @return One past the last character of the literal, or a diagnostic
 *         when the text at @p pos is not a well-formed number (no
 *         digits, a dangling exponent such as `1e` / `2e+`, or a second
 *         decimal point such as `1.2.3`).  Never truncates silently.
 */
[[nodiscard]] std::expected<std::size_t, std::string> scan_numeric_literal(
    std::string_view src, std::size_t pos);

/**
 * @brief Convert a complete numeric literal (as accepted by
 *        scan_numeric_literal()) to a double.
 *
 * Locale-independent (`std::from_chars`).  Fails when @p text is not
 * consumed in full or when the value over/underflows a double.
 */
[[nodiscard]] std::expected<double, std::string> parse_numeric_literal(
    std::string_view text);

/**
 * @brief @p text with every control byte (< 0x20, 0x7F) replaced by `?`
 *        and newlines / tabs by a space, so an untrusted string can be
 *        echoed in a diagnostic without terminal escape injection.  The
 *        byte length is unchanged (a caret column stays aligned).
 */
[[nodiscard]] std::string printable_for_diagnostic(std::string_view text);

namespace detail
{
/**
 * @brief Append the inclusive range `start..end` to @p out, in int32.
 *
 * The one range expansion of the constraint grammar (`in {a..b}`
 * if-condition sets and `{a..b}` index sets).  An empty range
 * (`end < start`) appends nothing.  The count is computed in unsigned
 * 32-bit arithmetic (exact for any int32 pair) and the loop stops on
 * `end` itself, so `0..2147483647` neither overflows nor goes through a
 * 64-bit intermediate.
 *
 * @return `false` (and @p out unchanged) when the range would make
 *         @p out hold more than @p max_values entries.
 */
template<typename T>
  requires std::same_as<T, std::int32_t>
[[nodiscard]] constexpr bool expand_range(std::vector<T>& out,
                                          T start,
                                          T end,
                                          std::size_t max_values)
{
  if (end < start) {
    return true;
  }
  const std::size_t count =
      static_cast<std::size_t>(static_cast<std::uint32_t>(end)
                               - static_cast<std::uint32_t>(start))
      + 1;
  if (count > max_values || out.size() > max_values - count) {
    return false;
  }
  out.reserve(out.size() + count);
  for (T v = start;; ++v) {
    out.push_back(v);
    if (v == end) {
      break;
    }
  }
  return true;
}
}  // namespace detail

/**
 * @brief Parser for AMPL-inspired user constraint expressions
 *
 * Provides static parse() methods that tokenize and parse a constraint
 * expression string into a ConstraintExpr AST.  Supports comments
 * (`#` or `//` to end-of-line), element references, sum aggregation,
 * and domain clauses.
 */
class ConstraintParser
{
public:
  /**
   * @brief Parse a constraint expression with an optional name
   * @param name Human-readable constraint name
   * @param expression Constraint expression string
   * @return Parsed ConstraintExpr AST
   * @throws std::invalid_argument on syntax errors
   */
  [[nodiscard]] static ConstraintExpr parse(std::string_view name,
                                            std::string_view expression);

  /**
   * @brief Parse a constraint expression under explicit input limits
   *        (size, depth, value magnitude; see PamplLimits).
   * @throws ConstraintParseError on syntax errors and limit violations
   */
  [[nodiscard]] static ConstraintExpr parse(std::string_view name,
                                            std::string_view expression,
                                            const PamplLimits& limits);

  /**
   * @brief Parse a constraint expression (unnamed)
   * @param expression Constraint expression string
   * @return Parsed ConstraintExpr AST
   * @throws std::invalid_argument on syntax errors
   */
  [[nodiscard]] static ConstraintExpr parse(std::string_view expression);

  /// True when @p name has a meaning inside an expression (a keyword
  /// such as `sum` / `for` / `if`, an element type such as `generator`,
  /// or a singleton class such as `stage`), so it cannot name a param.
  /// Fold an accepted attribute spelling of @p type onto its registered
  /// LP-variable attribute (`bus` `angle` → `theta`; a `_prev` suffix is
  /// kept).  Unknown spellings are returned unchanged.  Table:
  /// `ampl_attribute_aliases.hpp`.
  [[nodiscard]] static std::string canonical_attribute(std::string_view type,
                                                       std::string attribute);

  /// Is @p name an element class the parser accepts in
  /// `class("id").attr` / `sum(class(...).attr)`?
  [[nodiscard]] static bool is_element_class(std::string_view name) noexcept;

  [[nodiscard]] static bool is_reserved_name(std::string_view name) noexcept;

  /// Default maximum nesting depth of an expression (parentheses, unary
  /// signs, `abs(`/`min(`/`max(`/`if`/`sum` bodies).  Deeper input is
  /// rejected with a parse error instead of exhausting the stack
  /// (configurable: PamplLimits::max_nesting_depth).
  static constexpr auto max_nesting_depth =
      PamplLimits::default_max_nesting_depth;

  /// Default maximum number of indices an index set (`{a..b, ...}` or
  /// `a..b`) may expand to (PamplLimits::max_expansion_size).
  static constexpr auto max_index_set_size =
      PamplLimits::default_max_expansion_size;

private:
  // ── Token types and lexer ─────────────────────────────────────────────

  enum class TokenType : std::uint8_t
  {
    END,
    NUMBER,
    STRING,
    IDENT,
    LPAREN,
    RPAREN,
    LBRACE,
    RBRACE,
    LBRACKET,  ///< `[` — opens a per-block coefficient profile (F9)
    RBRACKET,  ///< `]` — closes a per-block coefficient profile (F9)
    DOT,
    STAR,
    SLASH,
    PLUS,
    MINUS,
    LEQ,
    GEQ,
    EQ,  ///< `=` or `==`
    LT,  ///< `<`
    GT,  ///< `>`
    NE,  ///< `!=` or `<>`
    COMMA,
    COLON,  ///< `:` — separates sum id-list from predicate filters
    DOTDOT,
  };

  struct Token
  {
    TokenType type {TokenType::END};
    std::string value {};
    std::size_t start_pos {0};  // byte offset into the source buffer
  };

  class Lexer
  {
  public:
    explicit Lexer(std::string_view input,
                   std::size_t max_identifier_length =
                       std::numeric_limits<std::size_t>::max(),
                   std::size_t max_string_length =
                       std::numeric_limits<std::size_t>::max()) noexcept;
    [[nodiscard]] Token next();
    [[nodiscard]] Token peek();
    [[nodiscard]] std::string_view source() const noexcept { return m_input_; }
    [[nodiscard]] std::size_t position() const noexcept { return m_pos_; }

  private:
    void skip_whitespace_and_comments() noexcept;
    [[nodiscard]] Token scan_number();
    [[nodiscard]] Token scan_string();
    [[nodiscard]] Token scan_ident();

    std::string_view m_input_;
    std::size_t m_pos_ {0};
    std::size_t m_max_identifier_length_;
    std::size_t m_max_string_length_;
  };

  // ── Recursive-descent parser ──────────────────────────────────────────

  class Parser
  {
  public:
    Parser(Lexer lexer,
           std::string_view raw_source,
           const PamplLimits& limits = {});
    [[nodiscard]] ConstraintExpr parse_constraint();

  private:
    void advance();
    void expect(TokenType type);
    void expect(TokenType type, std::string_view hint);
    [[nodiscard]] bool match(TokenType type);
    [[nodiscard]] static bool is_element_type(const std::string& name);
    [[nodiscard]] static std::string canonical_element_type(std::string name);
    [[nodiscard]] static bool is_singleton_class(const std::string& name);

    [[noreturn]] void error_at(std::size_t column,
                               const std::string& message,
                               std::string_view hint = {}) const;
    [[noreturn]] void error_at_current(const std::string& message,
                                       std::string_view hint = {}) const;

    [[nodiscard]] static std::string_view token_type_name(
        TokenType type) noexcept;

    [[nodiscard]] std::vector<ConstraintTerm> parse_add_expr();
    [[nodiscard]] std::vector<ConstraintTerm> parse_mul_expr();
    [[nodiscard]] std::vector<ConstraintTerm> parse_unary();
    [[nodiscard]] std::vector<ConstraintTerm> parse_primary();
    /// Parse a per-block coefficient profile `[v0, v1, ...]` (F9).
    /// Called when the current token is `[`.  Returns a single
    /// "pure-profile" `ConstraintTerm` (no element/sum/param/wrapper) whose
    /// `coeff_profile` holds the bracketed values; the multiplicative fold
    /// in `multiply_terms` then attaches it to a single variable term.
    [[nodiscard]] std::vector<ConstraintTerm> parse_coeff_profile();
    [[nodiscard]] std::vector<ConstraintTerm> parse_interp_expr();
    [[nodiscard]] ElementRef parse_element_ref(std::string type_name);
    [[nodiscard]] ConstraintTerm parse_sum_expr();
    /// Parse `sum{ idx in window } [dur[idx] *] inner_expr` (piece-4 step 2):
    /// the TIME-aggregation operator, DISTINCT from element `sum(...)`.
    /// Called when the current token is `sum` AND the next is `{`.  Returns
    /// a single `ConstraintTerm` whose `time_agg` holds the inner expression,
    /// window, and per-block weight.
    /// `mean{ idx in window } inner_expr` is the same with the mean over
    /// the hours of the window.
    [[nodiscard]] std::vector<ConstraintTerm> parse_time_agg_expr();
    /// Parse the window of a time aggregate: `stage`, `day`, `week`,
    /// `month` or `rolling(<hours>)`.
    void parse_time_window(TimeAggRef& agg);
    /// Reject a `rolling` / `week` / `month` window that is not a term of
    /// the row, and `week` / `month` together with another window.
    void check_window_places(const std::vector<ConstraintTerm>& terms,
                             bool nested) const;
    /// Parse `abs(linear_expr)` (F5).  Called when the current token is
    /// the `abs` identifier.  Rejects nested `abs(abs(...))`.
    [[nodiscard]] std::vector<ConstraintTerm> parse_abs_expr();
    /// Parse `state(element_ref)` (Phase 1e).  Called when the current
    /// token is the `state` identifier.  The argument must be a single
    /// element reference (no sums, no nesting).  Sets `state_wrapped`
    /// on the resulting `ElementRef`.
    [[nodiscard]] std::vector<ConstraintTerm> parse_state_expr();
    /// Parse `prev(element_ref)` — a lagged (previous-block) reference.
    /// Called when the current token is the `prev` identifier.  The
    /// argument must be a single element reference (no sums, no nesting).
    /// Sets `prev_wrapped` on the resulting `ElementRef`.
    [[nodiscard]] std::vector<ConstraintTerm> parse_prev_expr();
    /// Parse `max(arg1, arg2, ...)` or `min(arg1, arg2, ...)` (F7).
    /// Called when the current token is `max` or `min`.
    [[nodiscard]] std::vector<ConstraintTerm> parse_minmax_expr(
        MinMaxKind kind);
    /// Parse `if <cond> then (<expr>) [ else (<expr>) ]` (F8).
    /// Called when the current token is `if`.
    [[nodiscard]] std::vector<ConstraintTerm> parse_if_expr();
    /// Parse the condition inside an `if` expression (conjunction of
    /// atoms on loop coordinates).
    [[nodiscard]] std::vector<IfCondAtom> parse_if_cond();
    /// Parse a single `<coord> op <value>` or `<coord> in { … }` atom.
    [[nodiscard]] IfCondAtom parse_if_cond_atom();
    /// Parse an integer literal from a NUMBER token into a `uid_t`
    /// (the signed 32-bit backing type of all strong uids).
    [[nodiscard]] uid_t parse_if_cond_integer(const std::string& s);
    /// Reject a non-finite value, or one above the magnitude limit, with
    /// a parse error at @p column (@p what names the value).
    void check_value(double value,
                     std::size_t column,
                     std::string_view what) const;
    /// check_value() over every number of a parsed expression (term
    /// coefficients, profiles, nested bodies, RHS and range bounds).
    void check_values(const ConstraintExpr& expr) const;
    void check_term_values(const std::vector<ConstraintTerm>& terms,
                           std::size_t fallback_column) const;
    /// Parse a conjunction of predicates inside `sum(...: pred and pred)`.
    /// Fills `sum_ref.filters` and advances past the predicate list.
    void parse_sum_predicates(SumElementRef& sum_ref);
    /// Parse one predicate `attr op value` inside a sum filter.
    [[nodiscard]] SumPredicate parse_one_predicate();
    [[nodiscard]] ConstraintDomain parse_for_clause();
    [[nodiscard]] IndexRange parse_index_set();

    /// `chronological`, `typical_period` or `load_blocks` at the current
    /// token, consumed;
    /// empty when the token is anything else.
    [[nodiscard]] std::optional<StageKind> parse_stage_kind();
    /// Parse the current NUMBER token as an `int` index, rejecting
    /// values outside the `int` range with a parse error.
    [[nodiscard]] int parse_index_value();
    /// Append `[start, end]` to @p range, enforcing max_index_set_size.
    void append_index_range(IndexRange& range,
                            int start,
                            int end,
                            std::size_t column);

    /// RAII nesting-depth counter: throws a parse error once the
    /// depth exceeds max_nesting_depth.
    class DepthGuard
    {
    public:
      explicit DepthGuard(Parser& parser);
      ~DepthGuard() noexcept { --m_parser_.m_depth_; }
      DepthGuard(const DepthGuard&) = delete;
      DepthGuard(DepthGuard&&) = delete;
      auto operator=(const DepthGuard&) -> DepthGuard& = delete;
      auto operator=(DepthGuard&&) -> DepthGuard& = delete;

    private:
      Parser& m_parser_;
    };

    Lexer m_lexer_;
    Token m_current_;
    std::string_view m_raw_source_;  // original expression for diagnostics
    int m_depth_ {0};  // current recursion depth (see DepthGuard)
    int m_max_depth_ {max_nesting_depth};
    std::size_t m_max_expansion_ {
        static_cast<std::size_t>(max_index_set_size.value()),
    };
    std::size_t m_max_tokens_ {std::numeric_limits<std::size_t>::max()};
    std::size_t m_token_count_ {0};
    double m_max_abs_value_ {std::numeric_limits<double>::infinity()};
    bool m_reject_trivial_ {false};
  };

  /// @brief Strip comments from expression before parsing
  [[nodiscard]] static std::string strip_comments(std::string_view input);
};

}  // namespace gtopt
