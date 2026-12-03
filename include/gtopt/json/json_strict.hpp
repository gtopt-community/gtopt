/**
 * @file      json_strict.hpp
 * @brief     Strict, schema-driven validation of JSON input before daw
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link accepts several kinds of invalid input with a wrong value
 * (internal audit): integers that overflow wrap
 * (`"uid": 4294967297` -> 1), members that appear out of contract order
 * skip the JSON type check (`1.5` -> 85 in an integer, `[1,2]` -> the
 * text "[1,2]" in a string, `"tx"` -> true in a bool), invalid tokens
 * parse (`-`, `1.`, `\u12G4`, lone surrogates, `\u0000`, `\x`), duplicate
 * keys are last-wins, and an unknown `directive.kind` becomes `regrange`.
 *
 * `check_json_strict` walks the document once against a shape tree built
 * at compile time from the same `json_data_contract`s daw uses, and
 * rejects all of the above with the file, the JSON path, the offending
 * value and its line / column.  Input that is valid JSON of the right
 * types is untouched, so it parses exactly as before.
 *
 * `--json-lenient` (or `GTOPT_JSON_LENIENT=1`) skips the check and
 * restores the previous behaviour, except the number range check
 * (`validate_json_numbers`): a literal outside the double range would
 * become +-inf in daw 3.31 (audit D-07).
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/// Environment variable behind `--json-lenient` (`1`, `true`, `yes`, `on`).
inline constexpr std::string_view k_json_lenient_env = "GTOPT_JSON_LENIENT";

/// What the document holds.
enum class JsonStrictRoot : unsigned char
{
  planning,  ///< a Planning (planning files, `--set` overlays); `#` comments
  user_constraints,  ///< an array of UserConstraint (user_constraint_file)
};

/// True when strict validation is disabled (`--json-lenient`).
[[nodiscard]] bool json_lenient() noexcept;

/// Validate @p text; the error message (JSON path, value, line:column) or
/// nullopt when the document is acceptable.  Unknown member names are not
/// reported here (the daw parse reports them).  @p redact drops the path
/// and the value from the message (line / column only), for files read
/// under a path sandbox.
[[nodiscard]] std::optional<std::string> validate_json_strict(
    std::string_view text, JsonStrictRoot root, bool redact = false);

/// The number range check alone (audit D-07): the first number
/// token outside the range of a double, i.e. one that overflows
/// (`1e309`) or underflows to zero (`1e-400`, `-2e-324`), as
/// "at line L, column C: <message>"; nullopt when every number is in
/// range.  Subnormals (`1e-320`) are in range and parse exactly.
///
/// daw 3.31 maps both overflow and underflow to +-inf under
/// `IEEE754Precise::yes`, so a tiny coefficient would become an infinite
/// cost or bound.  gtopt rejects such literals instead of rounding them
/// to 0: the value written is not representable, and an explicit error
/// is better than a silent change.  `validate_json_strict` performs the
/// same check; this lexical pass is what `--json-lenient` keeps.  Cost:
/// one linear scan; `std::from_chars` runs only on tokens with an
/// exponent or more than 300 characters.
[[nodiscard]] std::optional<std::string> validate_json_numbers(
    std::string_view text, bool redact = false);

/// `validate_json_strict` (plus a hint about `--json-lenient`), or, under
/// `json_lenient()`, `validate_json_numbers` only: out-of-range numbers
/// are rejected in both modes.
[[nodiscard]] std::optional<std::string> validate_json_input(
    std::string_view text, JsonStrictRoot root, bool redact = false);

/// Throw `std::invalid_argument` with "<source>: invalid JSON input
/// <message>" when `validate_json_input` finds a problem (redacted while
/// a path sandbox is active).
void check_json_strict(std::string_view text,
                       JsonStrictRoot root,
                       std::string_view source);

}  // namespace gtopt
