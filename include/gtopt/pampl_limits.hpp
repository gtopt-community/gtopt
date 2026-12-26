/**
 * @file      pampl_limits.hpp
 * @brief     Size, depth and value limits of the PAMPL and user-constraint
 *            expression parsers (untrusted-input hardening)
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * PAMPL files and user-constraint expressions can come from third
 * parties (converters, shared cases, the GUI, the web service), so the
 * parsers treat them as untrusted input.  This struct bounds every
 * resource an input can make them consume and switches on the semantic
 * checks that reject an input that would parse into a wrong LP.
 *
 * JSON: `{"options": {"sanity_options": {"pampl_limits":
 *        {"max_file_bytes": 134217728}}}}`.
 *
 * Every field is optional; the `effective_*()` accessors supply the
 * defaults.  `enable = false` lifts the size limits and the semantic
 * checks (the pre-hardening behaviour), but never the guards whose
 * absence is a crash or a poisoned LP: the nesting-depth cap (stack),
 * expansion cap (`a..b` ranges turn a few bytes into many entries: it
 * stays at hard_max_expansion_size), non-finite numbers (NaN / Inf),
 * trailing input after a constraint,
 * a `;` inside a comment or string ending a statement, and duplicate
 * names inside one file.
 *
 * The Python checker `gtopt_check_pampl` enforces the same defaults
 * (`gtopt_check_pampl/_limits.py`); a sync test compares both.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtopt/basic_types.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

struct PamplLimits
{
  /// Master switch of the limits below.  Unset = enabled.
  OptBool enable {};

  /// Largest `.pampl` file (or in-memory source) accepted [bytes].
  OptInt max_file_bytes {};

  /// Most statements (constraints + params + sets + var names) per file.
  OptInt max_statements {};

  /// Most tokens of one constraint expression.
  OptInt max_expression_tokens {};

  /// Deepest nesting of an expression (parentheses, unary signs,
  /// abs/min/max/if/sum bodies, param value expressions).  Clamped to
  /// [1, hard_max_nesting_depth] — the stack must stay bounded even
  /// when `enable = false`.
  OptInt max_nesting_depth {};

  /// Longest identifier (param, set, var, constraint, attribute name).
  OptInt max_identifier_length {};

  /// Longest quoted string (element names, descriptions).
  OptInt max_string_length {};

  /// Most entries an index set, an if-condition set, a stage set, a
  /// coefficient profile or a per-block `rhs [...]` list may expand to.
  /// Clamped to hard_max_expansion_size, also when `enable = false`:
  /// a range `0..2147483647` is a few bytes of input.
  OptInt max_expansion_size {};

  /// Largest absolute value of a numeric literal, a folded coefficient,
  /// an RHS / bound or a param value.  NaN and Inf are always rejected.
  OptReal max_abs_value {};

  /// Reject names that are PAMPL / expression keywords, element types or
  /// singleton classes (`param sum = 1;`, `set generator ...`).
  OptBool reject_reserved_names {};

  /// Reject a constraint without any variable or param term (`0 >= 1`,
  /// `5 <= 3`, always true or always false), and a range constraint
  /// whose lower bound exceeds its upper bound.
  OptBool reject_trivial_constraints {};

  /// Reject input that is not valid UTF-8 (strings, comments, names).
  OptBool require_utf8 {};

  static constexpr DefaultRef<Int> default_max_file_bytes {
      "sanity.pampl-limits",
      "max-file-bytes",
  };
  static constexpr DefaultRef<Int> default_max_statements {
      "sanity.pampl-limits",
      "max-statements",
  };
  static constexpr DefaultRef<Int> default_max_expression_tokens {
      "sanity.pampl-limits",
      "max-expression-tokens",
  };
  static constexpr DefaultRef<Int> default_max_nesting_depth {
      "sanity.pampl-limits",
      "max-nesting-depth",
  };
  static constexpr Int hard_max_nesting_depth = 1024;
  static constexpr DefaultRef<Int> default_max_identifier_length {
      "sanity.pampl-limits",
      "max-identifier-length",
  };
  static constexpr DefaultRef<Int> default_max_string_length {
      "sanity.pampl-limits",
      "max-string-length",
  };
  static constexpr DefaultRef<Int> default_max_expansion_size {
      "sanity.pampl-limits",
      "max-expansion-size",
  };
  static constexpr Int hard_max_expansion_size = 10'000'000;
  static constexpr DefaultRef<Real> default_max_abs_value {
      "sanity.pampl-limits",
      "max-abs-value",
  };

  constexpr void merge(const PamplLimits& other) noexcept
  {
    merge_opt(enable, other.enable);
    merge_opt(max_file_bytes, other.max_file_bytes);
    merge_opt(max_statements, other.max_statements);
    merge_opt(max_expression_tokens, other.max_expression_tokens);
    merge_opt(max_nesting_depth, other.max_nesting_depth);
    merge_opt(max_identifier_length, other.max_identifier_length);
    merge_opt(max_string_length, other.max_string_length);
    merge_opt(max_expansion_size, other.max_expansion_size);
    merge_opt(max_abs_value, other.max_abs_value);
    merge_opt(reject_reserved_names, other.reject_reserved_names);
    merge_opt(reject_trivial_constraints, other.reject_trivial_constraints);
    merge_opt(require_utf8, other.require_utf8);
  }

  [[nodiscard]] constexpr bool effective_enable() const noexcept
  {
    return enable.value_or(DefaultRef<bool> {"sanity.pampl-limits", "enable"});
  }

  [[nodiscard]] constexpr std::size_t effective_max_file_bytes() const noexcept
  {
    return size_limit(max_file_bytes, default_max_file_bytes);
  }
  [[nodiscard]] constexpr std::size_t effective_max_statements() const noexcept
  {
    return size_limit(max_statements, default_max_statements);
  }
  [[nodiscard]] constexpr std::size_t effective_max_expression_tokens()
      const noexcept
  {
    return size_limit(max_expression_tokens, default_max_expression_tokens);
  }
  /// Never unlimited: `enable = false` keeps the default cap.
  [[nodiscard]] constexpr int effective_max_nesting_depth() const noexcept
  {
    const Int v = effective_enable()
        ? max_nesting_depth.value_or(default_max_nesting_depth)
        : default_max_nesting_depth.value();
    return v < 1 ? 1
                 : (v > hard_max_nesting_depth ? hard_max_nesting_depth : v);
  }
  [[nodiscard]] constexpr std::size_t effective_max_identifier_length()
      const noexcept
  {
    return size_limit(max_identifier_length, default_max_identifier_length);
  }
  [[nodiscard]] constexpr std::size_t effective_max_string_length()
      const noexcept
  {
    return size_limit(max_string_length, default_max_string_length);
  }
  /// Never unlimited: `enable = false` raises it to the hard cap only.
  [[nodiscard]] constexpr std::size_t effective_max_expansion_size()
      const noexcept
  {
    constexpr auto hard = static_cast<std::size_t>(hard_max_expansion_size);
    const std::size_t v =
        size_limit(max_expansion_size, default_max_expansion_size);
    return v < hard ? v : hard;
  }
  /// `+Inf` when disabled: only NaN / Inf are rejected then.
  [[nodiscard]] constexpr Real effective_max_abs_value() const noexcept
  {
    if (!effective_enable()) {
      return std::numeric_limits<Real>::infinity();
    }
    const Real v = max_abs_value.value_or(default_max_abs_value);
    return v > 0.0 ? v : default_max_abs_value.value();
  }
  [[nodiscard]] constexpr bool effective_reject_reserved_names() const noexcept
  {
    return effective_enable()
        && reject_reserved_names.value_or(
            DefaultRef<bool> {"sanity.pampl-limits", "reject-reserved-names"});
  }
  [[nodiscard]] constexpr bool effective_reject_trivial_constraints()
      const noexcept
  {
    return effective_enable()
        && reject_trivial_constraints.value_or(DefaultRef<bool> {
            "sanity.pampl-limits", "reject-trivial-constraints"});
  }
  [[nodiscard]] constexpr bool effective_require_utf8() const noexcept
  {
    return effective_enable()
        && require_utf8.value_or(
            DefaultRef<bool> {"sanity.pampl-limits", "require-utf8"});
  }

private:
  /// A size limit: the value (or default) when enabled, unlimited
  /// otherwise.  A non-positive value means the default.
  [[nodiscard]] constexpr std::size_t size_limit(const OptInt& value,
                                                 Int fallback) const noexcept
  {
    if (!effective_enable()) {
      return std::numeric_limits<std::size_t>::max();
    }
    const Int v = value.value_or(fallback);
    return static_cast<std::size_t>(v > 0 ? v : fallback);
  }
};

}  // namespace gtopt
