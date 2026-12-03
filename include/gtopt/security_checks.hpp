/**
 * @file      security_checks.hpp
 * @brief     Security-check profile: run the costly integrity checks only
 *            in an installed gtopt (`security_checks = auto|full|light`)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt's integrity checks fall in two classes:
 *
 *  - **cheap** (O(1) per plugin, or done at build time) -- always on:
 *    plugin location / ownership, build-id manifest match, solver library
 *    build-id identity, version pins, RUNPATH shadowing, the defaults-file
 *    hash, signed run-policy and cut-file verification (both explicit);
 *  - **costly** (a full-file SHA-256 at every start, tens of MB):
 *    the content hash of every loaded solver plugin `.so` and the
 *    full-library hash of the solver libraries recorded under
 *    `GTOPT_SOLVER_LIB_FULL_HASH`.
 *
 * Modes:
 *  - `full`:  every check, the costly ones included (the behaviour before
 *             this option existed);
 *  - `light`: only the cheap checks;
 *  - `auto` (default): `full` when the running binary is an INSTALLED gtopt
 *             (the install marker `<prefix>/share/gtopt/gtopt-installed`,
 *             written only by `cmake --install`, lies at its fixed path
 *             relative to the executable), `light` otherwise (build tree).
 *
 * Precedence: `--security-checks` > `$GTOPT_SECURITY_CHECKS` >
 * `options.integrity_options.security_checks` > `auto`.
 *
 * An explicit integrity request still gets its hashes in `light` mode: a
 * plugin allow-list (`--plugin-allowlist`) hashes every plugin it checks,
 * a solver library without a build-id is identified by its SHA-256, and
 * the run manifest / signed run policy hash what they record.
 *
 * Other code asks `costly_security_checks_enabled()`.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/// Requested security-check profile.
enum class SecurityChecksMode : std::uint8_t
{
  automatic,  ///< `auto`: full when installed, light in a build tree
  full,  ///< every check, the costly full-file hashes included
  light,  ///< only the cheap checks
};

/// Where the requested mode came from.
enum class SecurityChecksSource : std::uint8_t
{
  command_line,  ///< `--security-checks`
  environment,  ///< `$GTOPT_SECURITY_CHECKS`
  option,  ///< `options.integrity_options.security_checks`
  default_value,  ///< none given: `auto`
};

/// Environment variable selecting the mode.
inline constexpr std::string_view k_security_checks_env =
    "GTOPT_SECURITY_CHECKS";

/// Name of the install marker in `<datadir>/gtopt/` (install step only).
inline constexpr std::string_view k_install_marker_name = "gtopt-installed";

/// "auto" / "full" / "light".
[[nodiscard]] std::string_view to_string(SecurityChecksMode mode) noexcept;
[[nodiscard]] std::string_view to_string(SecurityChecksSource source) noexcept;

/// Parse "auto" / "full" / "light" (case-insensitive); nullopt otherwise.
[[nodiscard]] std::optional<SecurityChecksMode> parse_security_checks_mode(
    std::string_view text);

/// Is this executable an installed gtopt?
struct InstallDetection
{
  bool installed {false};
  /// The marker path that was checked ("" when the exe dir is unknown).
  std::filesystem::path marker {};
};

/// Look for the install marker at `<exe_dir>/<marker_relpath>`.  Only
/// `cmake --install` creates it (a build tree never has it, so a copied
/// build directory is never taken for an install).
[[nodiscard]] InstallDetection detect_install(
    const std::filesystem::path& exe_dir,
    const std::filesystem::path& marker_relpath);

/// The running executable, with the compiled-in marker path (cached).
[[nodiscard]] const InstallDetection& running_install_detection();

/// Resolved profile.
struct SecurityChecksResolution
{
  SecurityChecksMode requested {SecurityChecksMode::automatic};
  SecurityChecksSource source {SecurityChecksSource::default_value};
  bool full {false};  ///< the costly checks run
  bool installed {false};  ///< install detection (meaningful for auto)
  std::filesystem::path marker {};

  /// "full" / "light".
  [[nodiscard]] std::string_view effective_name() const noexcept
  {
    return full ? "full" : "light";
  }
  /// One-line description, e.g. "security checks: light (auto: no
  /// install marker; --security-checks full to force)".  Never contains
  /// the marker path (it is printed by --version and lands in bug
  /// reports); log_security_checks_marker() logs it at debug level.
  [[nodiscard]] std::string describe() const;
};

/// Debug-level log of the install-marker path that was checked.
void log_security_checks_marker(const SecurityChecksResolution& resolution);

/// Pure precedence: CLI > env > option > auto.
[[nodiscard]] SecurityChecksResolution resolve_security_checks(
    std::optional<SecurityChecksMode> cli,
    std::optional<SecurityChecksMode> env,
    std::optional<SecurityChecksMode> option,
    const InstallDetection& install);

/// Process-wide `--security-checks` (nullopt clears it).
void set_security_checks_cli(std::optional<SecurityChecksMode> mode) noexcept;

/// Process-wide `options.integrity_options.security_checks` (nullopt
/// clears it).  gtopt_main sets it once the planning options are known.
void set_security_checks_option(
    std::optional<SecurityChecksMode> mode) noexcept;

/// `$GTOPT_SECURITY_CHECKS`; an invalid value is warned about and ignored.
[[nodiscard]] std::optional<SecurityChecksMode> security_checks_from_env();

/// The profile in effect now (CLI / env / option / install detection).
[[nodiscard]] SecurityChecksResolution effective_security_checks();

/// True when the costly checks (full-file SHA-256 of plugins and solver
/// libraries, and other per-start hashing of large files) must run.
[[nodiscard]] bool costly_security_checks_enabled();

}  // namespace gtopt
