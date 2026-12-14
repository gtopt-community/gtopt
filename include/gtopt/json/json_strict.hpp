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
 * restores the previous behaviour, except two range checks:
 * `validate_json_numbers` (a literal outside the double range would
 * become +-inf in daw 3.31, audit D-07) and `validate_json_integers` (an
 * integer member must hold an in-range integer literal: daw 3.31 .. 3.38.1
 * wraps `4294967297` to 1 in an `int`, `18446744073709551617` to 1 in a
 * `uint64_t`, and reads `1e2` as 632 from cached bounds, audit D-03 /
 * D-04 and D-16).
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// Environment variable behind `--json-lenient` (`1`, `true`, `yes`, `on`).
inline constexpr std::string_view k_json_lenient_env = "GTOPT_JSON_LENIENT";

/// What the document holds.
enum class JsonStrictRoot : unsigned char
{
  planning,  ///< a Planning (planning files, `--set` overlays); `#` comments
  user_constraints,  ///< an array of UserConstraint (user_constraint_file)
  syntax,  ///< any JSON document: RFC 8259 syntax and number range only,
           ///< for gtopt's own small files (the daw parse checks the shape)
  cascade_progress,  ///< `cascade_progress.json` (the resume checkpoint):
                     ///< member types and integer ranges of its contract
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

/// The integer range check alone, for `--json-lenient`: every integer
/// member of @p root's contract (`Uid`, `Int`, `Size`, `Index`, enum
/// underlying types, `IntBool` literals) must hold a plain integer
/// literal in the range of its C++ type (a string there is refused too:
/// daw reads a cached `"4294967297"` as 1); the message is as
/// `validate_json_strict`'s.  Nothing else is checked: other members of
/// the wrong JSON type, duplicate names, escapes and malformed tokens are
/// left to daw, and a document the walk cannot follow is accepted
/// (nullopt).  `JsonStrictRoot::syntax` has no contract: always nullopt.
///
/// daw_json_link 3.31 .. 3.38.1 does not range-check integers by default
/// (`json_number`: `2147483648` -> INT_MIN, `4294967303` -> 7,
/// `-2147483649` -> INT_MAX) and `json_checked_number` misses
/// `[2^31, 2^32)` for signed types and everything past 2^64 (accumulator
/// wrap: `18446744073709551617` -> 1); a member parsed from cached
/// bounds reads `1e2` as 632 and `1.5` as 85 (audit D-04; D-16 for the
/// lenient path).
[[nodiscard]] std::optional<std::string> validate_json_integers(
    std::string_view text, JsonStrictRoot root, bool redact = false);

/// The UTF-8 check alone: the first byte of @p text that does not start a
/// well-formed UTF-8 sequence (stray continuation byte, truncated or
/// overlong sequence, encoded surrogate, code point above U+10FFFF), as
/// "at line L, column C (byte offset N): invalid UTF-8 byte 0xNN ...";
/// nullopt when the whole document is valid UTF-8.  `\u` escapes are
/// not affected (`\u00f1`, and a lone `\ud800`, are ASCII text).
///
/// daw_json_link 3.31 (and the `v3` head of 2026-12-01) copies raw bytes
/// of a string into the parsed `std::string` without checking them, and
/// its writer decodes them with an unchecked UTF-8 iterator: a string
/// that ends in a truncated sequence (`"..\xE2"`) makes `to_json` read
/// up to three bytes past the end of the buffer (heap-buffer-overflow
/// under ASan) and then keep going until it meets an invalid lead byte.
/// Every name and file reference of a planning file reaches that writer
/// (`--json-file`, the pre-solve snapshot), so invalid UTF-8 is refused
/// at load time.  Called by `validate_json_strict`,
/// `validate_json_syntax` and `validate_json_input` (also under
/// `--json-lenient`).
[[nodiscard]] std::optional<std::string> validate_json_utf8(
    std::string_view text, bool redact = false);

/// RFC 8259 syntax and the double range of a document gtopt reads
/// through daw's `json_value` (no contract): cut manifests, case
/// credentials, run policies, install manifests, attestations, the output
/// certificate.  `json_value` takes malformed tokens: a bare `-` reads
/// as `-0` and so as 0 in an integer member, `1.` as 1, `\x` as `x`
/// (audit D-09 / D-16).  As `validate_json_strict(text,
/// JsonStrictRoot::syntax)` except that duplicate member names are left
/// to the reader (each reports them with its own message); redacted
/// while a path sandbox is active; not affected by `--json-lenient`
/// (these are not planning input).
[[nodiscard]] std::optional<std::string> validate_json_syntax(
    std::string_view text);

/// `validate_json_utf8` (both modes), then `validate_json_strict` (plus a
/// hint about `--json-lenient`), or, under `json_lenient()`,
/// `validate_json_numbers` and `validate_json_integers`: invalid UTF-8,
/// out-of-range numbers and integers are rejected in both modes.
[[nodiscard]] std::optional<std::string> validate_json_input(
    std::string_view text, JsonStrictRoot root, bool redact = false);

/// A member name the contract of its object does not know.
struct UnknownJsonMember
{
  std::string path;  ///< dotted path from the root, e.g. `options.foo`
  std::vector<std::string> suggestions;  ///< nearest known paths, best first
};

/// The first member name of @p text unknown to the contract of @p root
/// (with the nearest known names of that object), or nullopt.  Used to
/// tell an unknown `--set` key from an invalid value.
[[nodiscard]] std::optional<UnknownJsonMember> find_unknown_json_member(
    std::string_view text, JsonStrictRoot root);

/// Throw `std::invalid_argument` with "<source>: invalid JSON input
/// <message>" when `validate_json_input` finds a problem (redacted while
/// a path sandbox is active).
void check_json_strict(std::string_view text,
                       JsonStrictRoot root,
                       std::string_view source);

}  // namespace gtopt
