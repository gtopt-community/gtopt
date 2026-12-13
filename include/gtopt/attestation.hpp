/**
 * @file      attestation.hpp
 * @brief     Shared pieces of the gtopt attestation files: in-toto Statement
 *            constants, GNU `SHA256SUMS` text, RFC 8785 (JCS) canonical JSON
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The case credential (`gtopt_case.cred.json`) and the output certificate
 * (`gtopt_output.cert.json`) are in-toto Statements v1 signed with a
 * detached minisign (Ed25519) signature, each written next to a GNU
 * coreutils `SHA256SUMS` file, so a third party can check them with stock
 * tools (`minisign -Vm`, `sha256sum -c`).  The normative definition is
 * docs/design/certification-spec.md.
 */

#pragma once

#include <array>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/json_canonical.hpp>

namespace gtopt::attestation
{

/// in-toto Statement v1 `_type`.
inline constexpr std::string_view statement_type =
    "https://in-toto.io/Statement/v1";

/// `predicateType` of the case credential.
inline constexpr std::string_view credential_predicate_type =
    "https://github.com/gtopt-community/gtopt/blob/master/docs/design/"
    "certification-spec.md#case-credential-v1";

/// `predicateType` of the output certificate.
inline constexpr std::string_view run_predicate_type =
    "https://github.com/gtopt-community/gtopt/blob/master/docs/design/"
    "certification-spec.md#run-certificate-v1";

/// GNU coreutils checksum list written next to each attestation.
inline constexpr std::string_view sums_file_name = "SHA256SUMS";

/// `sha256sum` text of @p path_sha (`<sha256>  <path>\n` lines, sorted by
/// path bytes).  The `inputs_digest` / `outputs_digest` of the
/// attestations is the SHA-256 of exactly this text.
[[nodiscard]] std::string sha256sums_text(
    std::vector<std::pair<std::string, std::string>> path_sha);

/// Whether @p path can appear in a `SHA256SUMS` line unescaped (relative,
/// `/`-separated, no backslash, no newline, no `..` component).
[[nodiscard]] bool sums_safe_path(std::string_view path) noexcept;

/// ECMAScript `Number.prototype.toString` of @p v (RFC 8785 sec. 3.2.2.3).
/// Non-finite values are not JSON and yield an empty string
/// (`jcs::es_number`, json_canonical.hpp).
[[nodiscard]] inline std::string es_number(double v)
{
  return jcs::es_number(v);
}

/// RFC 8785 JSON Canonicalization Scheme of the JSON text @p json:
/// object members sorted by UTF-16 code units, no insignificant
/// whitespace, ECMAScript numbers, minimal string escapes.
[[nodiscard]] std::expected<std::string, std::string> jcs_canonicalize(
    std::string_view json);

/// RFC 8785 form of the JSON object @p json without the members whose
/// dotted path (`a.b.c`, from the root object) is in @p excluded.
[[nodiscard]] std::expected<std::string, std::string> jcs_canonicalize_without(
    std::string_view json, std::span<const std::string_view> excluded);

/// Run-environment members of the planning options: where files go, how
/// they are compressed, how many threads solve, and the integrity setup.
/// They are left out of the credential's model-options pin
/// (`case.model_options_sha256`, certification-spec.md section 2.3), so
/// `run_gtopt` / `--set` can change them without breaking the pin.
inline constexpr std::array<std::string_view, 7> model_options_excluded {
    "input_directory",
    "output_directory",
    "log_directory",
    "output_compression",
    "lp_compression",
    "integrity_options",
    "solver_options.threads",
};

/// JCS form of the planning options @p options_json without
/// `model_options_excluded` (the input of `case.model_options_sha256`).
[[nodiscard]] inline std::expected<std::string, std::string> jcs_model_options(
    std::string_view options_json)
{
  return jcs_canonicalize_without(options_json, model_options_excluded);
}

/// Write @p text to @p path atomically: `gtopt::write_file_atomic()`
/// (atomic_file.hpp) with an existing parent directory required.
[[nodiscard]] std::expected<void, std::string> write_file_atomic(
    const std::filesystem::path& path, std::string_view text);

}  // namespace gtopt::attestation
