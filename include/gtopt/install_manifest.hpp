/**
 * @file      install_manifest.hpp
 * @brief     Verify the installed gtopt binary and solver plugins against
 *            the install manifest (`<datadir>/gtopt/install-manifest.json`)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `cmake --install` writes the manifest (cmake_local/WriteInstallManifest
 * .cmake): an in-toto Statement v1 with a SLSA provenance v1 predicate whose
 * subjects are the SHA-256 of the installed binary and plugins, relative to
 * the install prefix; optionally signed with a release key (`.minisig`).
 * gtopt re-hashes every subject before the run when `--verify-binary`
 * (`$GTOPT_VERIFY_BINARY=1`) is given or the security checks are `full`.
 * Format and rules: docs/design/certification-spec.md, section 4.3.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt::install_manifest
{

inline constexpr std::string_view file_name = "install-manifest.json";
inline constexpr std::string_view format_name = "gtopt-install-manifest";
inline constexpr int format_version = 1;
inline constexpr std::string_view predicate_type =
    "https://slsa.dev/provenance/v1";
/// `$GTOPT_VERIFY_BINARY=1` is what `--verify-binary` sets.
inline constexpr std::string_view verify_env = "GTOPT_VERIFY_BINARY";
/// Trust directory of the release keys that sign install manifests.
inline constexpr std::string_view release_trust_env = "GTOPT_RELEASE_TRUST_DIR";
inline constexpr std::string_view default_release_trust_dir =
    "/etc/gtopt/release_keys.d";

struct Subject
{
  std::string name {};  ///< path relative to the install prefix
  std::string sha256 {};
};

struct Manifest
{
  std::vector<Subject> subjects {};
  std::string version {};
  std::string prefix_relpath {};  ///< manifest dir -> install prefix
  std::string binary {};  ///< subject name of the gtopt executable
  /// Build provenance: git commit of the `gtopt-source`
  /// dependency (empty when not recorded) and its dirty flag.
  std::string source_commit {};
  bool source_dirty {false};
};

/// Parse and check the structure of a manifest text.
[[nodiscard]] std::expected<Manifest, std::string> parse(std::string_view text);

struct Report
{
  std::filesystem::path manifest {};
  std::filesystem::path prefix {};
  std::string version {};
  std::size_t checked {0};
  std::vector<std::string> problems {};
  /// `unsigned`, `verified <key id>`, `untrusted <key id>` or
  /// `invalid: <why>`.
  std::string signature {"unsigned"};
  /// `commit <sha>[ (dirty)]`, or empty when the manifest records none.
  std::string source {};

  [[nodiscard]] bool ok() const noexcept { return problems.empty(); }
};

/// State of the optional `<manifest>.minisig` release signature.
struct SignatureCheck
{
  /// `unsigned`, `verified <key id>`, `untrusted <key id>` or
  /// `invalid: <why>`.
  std::string state {"unsigned"};
  /// Non-empty when the signature is present but broken or does not
  /// verify with a trusted key (always an error).
  std::string problem {};
};

/// Check the `.minisig` next to @p manifest_path over @p text with the
/// keys of @p trust_dir.
[[nodiscard]] SignatureCheck check_signature(
    const std::filesystem::path& manifest_path,
    std::string_view text,
    const std::filesystem::path& trust_dir);

/// A parsed manifest whose signature is not broken (no file re-hashed).
struct SignedManifest
{
  std::filesystem::path manifest_path {};
  std::filesystem::path prefix {};  ///< install prefix (lexically normal)
  Manifest manifest {};
  std::string signature {"unsigned"};  ///< as SignatureCheck::state
};

/// Read, parse and signature-check @p manifest_path (the trusted file
/// list of a sealed install, docs/security/sealed-install.md).  An
/// unreadable / malformed manifest or a broken signature is an error.
[[nodiscard]] std::expected<SignedManifest, std::string> load_signed(
    const std::filesystem::path& manifest_path,
    const std::filesystem::path& trust_dir);

/// `<exe_dir>/<install manifest relpath>` of the running executable, or
/// an empty path when the executable cannot be located.
[[nodiscard]] std::filesystem::path running_manifest_path();

/// Verify the install described by @p manifest_path: re-hash every
/// subject under the prefix, check that @p running_exe (when not empty)
/// is the manifest's binary, and verify a `.minisig` next to the
/// manifest with the keys of @p trust_dir.  A broken signature is a
/// problem; a signer missing from the trust dir is not (it is reported in
/// `signature`).
[[nodiscard]] Report verify(const std::filesystem::path& manifest_path,
                            const std::filesystem::path& running_exe,
                            const std::filesystem::path& trust_dir);

/// `$GTOPT_RELEASE_TRUST_DIR`, else the default.  In sealed mode the
/// variable is honoured only when it names a root-owned directory that
/// neither group nor others may write (the rule of the sealed Python
/// runtime, `gtopt_sealed._runtime.system_trust_dir`); otherwise it is
/// ignored with a warning, so whoever controls the environment cannot
/// point the signature check at their own key (#1214).
[[nodiscard]] std::filesystem::path release_trust_dir();

/// The decision of `release_trust_dir` for the variable's value
/// @p env_value ("" = unset) in sealed mode or not (unit tests).
[[nodiscard]] std::filesystem::path release_trust_dir_for(
    std::string_view env_value, bool sealed);

/// True when `$GTOPT_VERIFY_BINARY` asks for the check (`1`, `true`,
/// `on`, `yes`).
[[nodiscard]] bool verify_requested();

/// True when the binary check must run although nobody asked for it: a
/// sealed build (`sealed::active()`) that runs from an install (install
/// marker present).  Then a missing or mismatching manifest is an error.
/// Cheap: one hash of the executable (a sealed build has no plugins).
[[nodiscard]] bool sealed_default_verify();

/// Pre-run check of the running gtopt (`gtopt_main`).  Runs when
/// @p requested (`--verify-binary`) or @p full (security checks full):
///   - manifest found: every problem is an error;
///   - no manifest: an error when @p requested, a warning for an
///     installed gtopt (install marker present) and silence in a build
///     tree.
[[nodiscard]] std::expected<void, std::string> check_running_binary(
    bool requested, bool full);

}  // namespace gtopt::install_manifest
