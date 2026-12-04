/**
 * @file      security_checks.cpp
 * @brief     Security-check profile resolution (auto | full | light)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <format>
#include <string>
#include <system_error>

#include <gtopt/defaults_file_hash.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/security_checks.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

namespace fs = std::filesystem;

std::string_view to_string(SecurityChecksMode mode) noexcept
{
  switch (mode) {
    case SecurityChecksMode::automatic:
      return "auto";
    case SecurityChecksMode::full:
      return "full";
    case SecurityChecksMode::light:
      return "light";
  }
  return "auto";
}

std::string_view to_string(SecurityChecksSource source) noexcept
{
  switch (source) {
    case SecurityChecksSource::command_line:
      return "--security-checks";
    case SecurityChecksSource::environment:
      return "$GTOPT_SECURITY_CHECKS";
    case SecurityChecksSource::option:
      return "integrity_options.security_checks";
    case SecurityChecksSource::default_value:
      return "default";
  }
  return "default";
}

std::optional<SecurityChecksMode> parse_security_checks_mode(
    std::string_view text)
{
  std::string s(text);
  std::ranges::transform(s,
                         s.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  if (s == "auto") {
    return SecurityChecksMode::automatic;
  }
  if (s == "full") {
    return SecurityChecksMode::full;
  }
  if (s == "light") {
    return SecurityChecksMode::light;
  }
  return std::nullopt;
}

InstallDetection detect_install(const fs::path& exe_dir,
                                const fs::path& marker_relpath)
{
  if (exe_dir.empty() || marker_relpath.empty()) {
    return {};
  }
  const auto marker = (exe_dir / marker_relpath).lexically_normal();
  std::error_code ec;
  return {
      .installed = fs::is_regular_file(marker, ec) && !ec,
      .marker = marker,
  };
}

const InstallDetection& running_install_detection()
{
  static const InstallDetection detection = detect_install(
      executable_directory(), fs::path {k_install_marker_relpath});
  return detection;
}

std::string SecurityChecksResolution::describe() const
{
  // Never the absolute marker path: this line goes to `--version`,
  // `--solvers` and the log, which end up in bug reports.  The path is in
  // the debug-level log only (log_security_checks_marker()).
  std::string why;
  if (requested == SecurityChecksMode::automatic) {
    // Assign the literal, not a std::string temporary: g++-14 -O2 reports
    // a false -Warray-bounds on moving a 23-char temporary into `why`.
    why = installed ? "auto: installed gtopt" : "auto: no install marker";
    if (source != SecurityChecksSource::default_value) {
      why += std::format(", from {}", to_string(source));
    }
  } else {
    why = std::format("from {}", to_string(source));
  }
  if (full) {
    return std::format("security checks: full ({})", why);
  }
  return std::format(
      "security checks: light ({}; --security-checks full to force)", why);
}

void log_security_checks_marker(const SecurityChecksResolution& resolution)
{
  spdlog::debug("security checks: install marker {} ({})",
                resolution.marker.empty() ? std::string {"<unknown>"}
                                          : resolution.marker.string(),
                resolution.installed ? "present" : "absent");
}

SecurityChecksResolution resolve_security_checks(
    std::optional<SecurityChecksMode> cli,
    std::optional<SecurityChecksMode> env,
    std::optional<SecurityChecksMode> option,
    const InstallDetection& install)
{
  SecurityChecksResolution r {
      .installed = install.installed,
      .marker = install.marker,
  };
  if (cli) {
    r.requested = *cli;
    r.source = SecurityChecksSource::command_line;
  } else if (env) {
    r.requested = *env;
    r.source = SecurityChecksSource::environment;
  } else if (option) {
    r.requested = *option;
    r.source = SecurityChecksSource::option;
  }
  switch (r.requested) {
    case SecurityChecksMode::full:
      r.full = true;
      break;
    case SecurityChecksMode::light:
      r.full = false;
      break;
    case SecurityChecksMode::automatic:
      r.full = install.installed;
      break;
  }
  return r;
}

namespace
{
/// 0 = unset, otherwise `SecurityChecksMode` + 1.
std::atomic<int>& cli_override() noexcept
{
  static std::atomic<int> value {0};
  return value;
}
std::atomic<int>& option_value() noexcept
{
  static std::atomic<int> value {0};
  return value;
}
[[nodiscard]] constexpr int encode(
    std::optional<SecurityChecksMode> mode) noexcept
{
  return mode ? static_cast<int>(*mode) + 1 : 0;
}
[[nodiscard]] constexpr std::optional<SecurityChecksMode> decode(int v) noexcept
{
  if (v == 0) {
    return std::nullopt;
  }
  return static_cast<SecurityChecksMode>(v - 1);
}
}  // namespace

void set_security_checks_cli(std::optional<SecurityChecksMode> mode) noexcept
{
  cli_override().store(encode(mode));
}

void set_security_checks_option(std::optional<SecurityChecksMode> mode) noexcept
{
  option_value().store(encode(mode));
}

std::optional<SecurityChecksMode> security_checks_from_env()
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const char* v = std::getenv(std::string {k_security_checks_env}.c_str());
  if (v == nullptr || *v == '\0') {
    return std::nullopt;
  }
  if (const auto mode = parse_security_checks_mode(v)) {
    return mode;
  }
  SPDLOG_WARN("{}='{}' is not 'auto', 'full' or 'light'; ignored",
              k_security_checks_env,
              v);
  return std::nullopt;
}

SecurityChecksResolution effective_security_checks()
{
  return resolve_security_checks(decode(cli_override().load()),
                                 security_checks_from_env(),
                                 decode(option_value().load()),
                                 running_install_detection());
}

bool costly_security_checks_enabled()
{
  return effective_security_checks().full;
}

}  // namespace gtopt
