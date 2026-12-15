/**
 * @file      json_parse_policy.hpp
 * @brief     Shared daw::json parse policies for gtopt
 * @date      2026-04-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Centralises the daw::json parse-flag combinations used across
 * production code and the unit-test suite.  All policies are strict
 * (`UseExactMappingsByDefault::yes`) — unknown JSON fields are
 * rejected with a descriptive diagnostic instead of being silently
 * ignored.  This catches typos and schema drift (e.g. renamed fields)
 * early, both for users and for the test fixtures that exercise the
 * parser.
 *
 * @code
 * // Production / tests:
 * auto planning = daw::json::from_json<Planning>(
 *     json_string, gtopt::StrictParsePolicy);
 * @endcode
 */

#pragma once

#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>

namespace gtopt
{

/// Strict parser with hash-comment support and full checking.
/// Rejects unknown JSON members.  Use for all JSON input — user-facing
/// planning files and internally constructed overlays (e.g. --set) alike.
///
/// ``IEEE754Precise::yes`` is mandatory, not optional: daw-json-link's
/// default (fast) real parser silently mis-parses number literals with
/// more significant digits than fit in a ``uint64_t`` (> ~19) by orders
/// of magnitude when the document is fed as a ``std::string`` — which is
/// exactly how ``parse_planning_json`` feeds the canonicalised buffer.
/// The strtod fallback that handles over-long significands is compiled
/// out unless this flag is set.  See
/// https://github.com/beached/daw_json_link/issues/474 (daw 3.31.0).
///
/// ``ExecModeTypes::runtime`` is a safety setting, and it must be paired
/// with a ``std::string_view`` document (never a ``std::string``, which
/// daw treats as zero-terminated): see `json_document`.  A string member
/// whose value daw cached while searching for another member (every
/// out-of-order or absent member) is re-parsed from its "known bounds".
/// If that value is not a string (``{"name": 8760}``), the compile-time
/// scanner looks for a closing quote with the bounds check switched off
/// and reads past the value and the buffer.  The runtime scanner stops at
/// the value's end unless the input is zero-terminated.  Valid documents
/// parse identically.  Found by fuzz/fuzz_planning_json under ASan; see
/// https://github.com/beached/daw_json_link/issues/508 (daw 3.31.0 .. 3.38.1).
///
/// ``MustVerifyEndOfDataIsValid::yes``: without it daw stops after the
/// top-level value and silently ignores whatever follows, so a file holding
/// two concatenated objects (``{...} {...}``, e.g. a botched merge) or
/// trailing garbage was accepted with the second half dropped.  Trailing
/// whitespace and ``#`` comments stay accepted.  See
/// the internal daw_json_link audit (2026-11-29, finding D-10).
constexpr auto StrictParsePolicy = daw::json::options::parse_flags<
    daw::json::options::PolicyCommentTypes::hash,
    daw::json::options::CheckedParseMode::yes,
    daw::json::options::ExcludeSpecialEscapes::yes,
    daw::json::options::IEEE754Precise::yes,
    daw::json::options::UseExactMappingsByDefault::yes,
    daw::json::options::ExecModeTypes::runtime,
    daw::json::options::MustVerifyEndOfDataIsValid::yes>;

/// daw's default rules (unknown members ignored) with the same bounded
/// scanner and number / end-of-data rules as `StrictParsePolicy`, for
/// inputs that are not strict (user-constraint JSON arrays).
/// ``IEEE754Precise::yes`` matters here too: with daw's fast real parser a
/// quoted number cached out of order (``{"rhs": "8760", "uid": 1}``) came
/// back as ``1.2e-07`` instead of an error or ``8760`` (audit D-08).
constexpr auto BoundedParsePolicy = daw::json::options::parse_flags<
    daw::json::options::CheckedParseMode::yes,
    daw::json::options::IEEE754Precise::yes,
    daw::json::options::ExecModeTypes::runtime,
    daw::json::options::MustVerifyEndOfDataIsValid::yes>;

/// Policy of `JsonValue`: daw's defaults plus ``IEEE754Precise::yes``.
/// daw's default real parser is not correctly rounded: through a plain
/// ``daw::json::json_value``, 0.86 % of the numbers in cases/ (0.17 % of
/// a CEN case) came back off by an ulp or more, e.g.
/// ``0.23076923076923078`` -> ``0.2307692307692307``.
/// Only the number rule changes; every other default stays, so the
/// walkers accept exactly what they accepted before.
/// ``-DGTOPT_JSON_VALUE_PRECISE=OFF`` restores the old default policy for
/// one release cycle.
#if defined(GTOPT_JSON_VALUE_PRECISE) && !GTOPT_JSON_VALUE_PRECISE
constexpr auto JsonValuePolicy = daw::json::options::parse_flags<>;
#else
constexpr auto JsonValuePolicy =
    daw::json::options::parse_flags<daw::json::options::IEEE754Precise::yes>;
#endif

/// The lazy JSON value of every gtopt document walker (policies,
/// manifests, certificates, cut audits): use it, never a bare
/// ``daw::json::json_value``, whose reals are not exact.
using JsonValue = daw::json::basic_json_value<decltype(JsonValuePolicy)::value>;

/// The view daw must parse (see `StrictParsePolicy`): a ``std::string``
/// argument would select daw's zero-terminated input mode, whose scans
/// ignore the end of the buffer.
///
/// Appends a ``'\n'`` to @p text when it does not end with one (trailing
/// whitespace, so the document is unchanged).  daw skips a ``#`` comment
/// that follows ``[`` (and other "unchecked" trims) with an unbounded
/// search for the newline: a comment that runs to the end of the input
/// (``[#x`` in a truncated file) read past the buffer in every exec mode
/// (internal audit, finding D-13).  The sentinel newline
/// keeps that search inside the document.  The string's own NUL still
/// follows the view, which bounds daw's one-byte number look-ahead
/// (audit D-02): never pass a view that does not come from a
/// ``std::string``.
[[nodiscard]] inline std::string_view json_document(std::string& text)
{
  if (text.empty() || text.back() != '\n') {
    text.push_back('\n');
  }
  return std::string_view {text};
}

/// Per-member number options that allow ``Infinity`` / ``-Infinity``
/// (and ``NaN``) to round-trip through JSON as quoted strings.
///
/// daw-json-link's ``AllowNanInf`` mode requires ``LiteralAsStringOpt``
/// to be ``Maybe`` (or ``Always``), so the value is read as a quoted
/// literal like ``"Infinity"`` / ``"-Infinity"`` / ``"NaN"`` — see the
/// cookbook for details:
///   https://github.com/beached/daw_json_link/blob/release/docs/cookbook/member_options.md
///
/// **Usage** (per-field opt-in — daw-json-link does not provide a
/// global "allow inf" flag on the parse policy; the option is on the
/// member's number-options template parameter):
///
/// @code
/// json_number_null<"x", OptReal, gtopt::NumberOptsWithInf>
/// @endcode
///
/// **When this is needed**: only when a user-edited or third-party
/// JSON might carry a literal ``"Infinity"`` token.  plp2gtopt's own
/// writer prefers to *omit* unbounded fields entirely (see
/// ``gtopt_writer._sanitize_inf``), which gtopt's struct defaults treat
/// as ``+inf`` after the flatten-time clamp — so the round-trip is
/// already complete for our own outputs without this option being
/// applied.  The constant is here so adding inf-tolerance to a specific
/// field is one local edit, not a multi-file refactor.
[[maybe_unused]] constexpr auto NumberOptsWithInf =
    daw::json::number_opts_t::options(
        daw::json::options::LiteralAsStringOpt::Maybe,
        daw::json::options::JsonNumberErrors::AllowNanInf);

}  // namespace gtopt
