/**
 * @file      cuopt_version.hpp
 * @brief     cuOpt release identity, pre-releases included, for the fix gates
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The plugin gates several workarounds on the cuOpt release that carries
 * the fix: 26.12 for the PSLP infeasibility (#1082) and the lone-barrier
 * vertex, 26.10 for the WSL2 barrier guard (#1093).  `cuOptGetVersion`
 * returns only major.minor.patch, so a nightly such as `26.12.0a93` reads
 * 26.12.0 and passed for the final release, although a pre-release may
 * predate the fix (and 26.12.0a93 is the wheel whose crossover returned
 * OPTIMAL with an interior point).
 *
 * The pip wheels carry the full string in a `VERSION` file next to the
 * library directory (`site-packages/libcuopt_mathopt/VERSION` beside
 * `lib64/libcuopt_mathopt.so`): the plugin locates the loaded library
 * (dladdr), reads that file and, when its numeric part matches the runtime
 * triple, takes its pre-release flag.  A pre-release of X.Y.0 then gates
 * as the release line before X.Y (cuopt_gate_version()); without a
 * readable, matching file (conda or source installs) the runtime triple is
 * all there is and it gates as a final release.
 *
 * Header-only and free of cuOpt headers, so it is unit-tested on any host.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>

namespace gtopt
{

/// A cuOpt release: the numeric triple plus whether it is a pre-release.
struct CuOptVersion
{
  int major {0};
  int minor {0};
  int patch {0};
  bool prerelease {false};

  [[nodiscard]] constexpr bool same_numbers(int ma,
                                            int mi,
                                            int pa) const noexcept
  {
    return major == ma && minor == mi && patch == pa;
  }
};

namespace detail
{

/// Parses a non-negative decimal at the front of @p text; advances it.
[[nodiscard]] constexpr std::optional<int> cuopt_take_number(
    std::string_view& text) noexcept
{
  std::size_t k = 0;
  int value = 0;
  while (k < text.size() && text[k] >= '0' && text[k] <= '9') {
    if (value > 1'000'000) {
      return std::nullopt;
    }
    value = (value * 10) + (text[k] - '0');
    ++k;
  }
  if (k == 0) {
    return std::nullopt;
  }
  text.remove_prefix(k);
  return value;
}

}  // namespace detail

/**
 * Parses a cuOpt version string: `26.10.1`, `26.12.00`, `26.12.0a93`,
 * `26.12.00a93.post261114050428`, `26.12` (patch 0).  Leading zeros are
 * decimal (`26.08.00` is 26.8.0).  Surrounding whitespace is ignored.
 * After the numbers, an empty suffix, a `.postN` or a `+local` suffix is a
 * final release; anything else (`aN`, `bN`, `rcN`, `.devN`, ...) a
 * pre-release.  nullopt without a `major.minor` prefix.
 */
[[nodiscard]] constexpr std::optional<CuOptVersion> parse_cuopt_version(
    std::string_view text) noexcept
{
  constexpr std::string_view ws = " \t\r\n";
  const auto first = text.find_first_not_of(ws);
  if (first == std::string_view::npos) {
    return std::nullopt;
  }
  text = text.substr(first, text.find_last_not_of(ws) - first + 1);

  CuOptVersion v;
  const auto major = detail::cuopt_take_number(text);
  if (!major || text.empty() || text.front() != '.') {
    return std::nullopt;
  }
  text.remove_prefix(1);
  const auto minor = detail::cuopt_take_number(text);
  if (!minor) {
    return std::nullopt;
  }
  v.major = *major;
  v.minor = *minor;
  if (!text.empty() && text.front() == '.' && text.size() > 1 && text[1] >= '0'
      && text[1] <= '9')
  {
    text.remove_prefix(1);
    v.patch = detail::cuopt_take_number(text).value_or(0);
  }
  v.prerelease =
      !(text.empty() || text.starts_with(".post") || text.starts_with('+'));
  return v;
}

/// The (major, minor) the fix gates compare: the release itself, except a
/// pre-release of X.Y.0, which gates as the line before X.Y (it may predate
/// a fix that ships in X.Y.0).  A pre-release of X.Y.Z with Z > 0 already
/// follows X.Y.0, so it keeps X.Y.
[[nodiscard]] constexpr CuOptVersion cuopt_gate_version(
    const CuOptVersion& v) noexcept
{
  if (!v.prerelease || v.patch != 0) {
    return v;
  }
  if (v.minor > 0) {
    return {.major = v.major, .minor = v.minor - 1, .patch = 99};
  }
  return {.major = v.major - 1, .minor = 99, .patch = 99};
}

/// The loaded cuOpt: the runtime triple from `cuOptGetVersion`, with the
/// pre-release flag of @p file_version (the wheel's VERSION file) when its
/// numbers match the triple; otherwise a final release (the file belongs to
/// another install, or there is none).
[[nodiscard]] constexpr CuOptVersion cuopt_runtime_version(
    int major,
    int minor,
    int patch,
    const std::optional<CuOptVersion>& file_version) noexcept
{
  CuOptVersion v {.major = major, .minor = minor, .patch = patch};
  if (file_version && file_version->same_numbers(major, minor, patch)) {
    v.prerelease = file_version->prerelease;
  }
  return v;
}

/// The VERSION file of the wheel that ships @p library
/// (`<pkg>/lib64/libcuopt_mathopt.so` -> `<pkg>/VERSION`).
[[nodiscard]] inline std::filesystem::path cuopt_version_file_for_library(
    const std::filesystem::path& library)
{
  return library.parent_path().parent_path() / "VERSION";
}

}  // namespace gtopt
