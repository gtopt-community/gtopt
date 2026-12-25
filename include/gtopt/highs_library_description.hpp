/**
 * @file      highs_library_description.hpp
 * @brief     One-line description of the HiGHS build a plugin loaded
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Header-only so the HiGHS plugin (which formats it) and the unit tests
 * share one implementation.  The description names the gtopt HiGHS fork
 * (gtopt-community/HiGHS-dse) the same way tools/release/smoke_test.sh
 * recognises it: the githash is the pinned fork commit (or the exact fork
 * tag), and a library that has the fork's DSE carry-over options but
 * another githash is reported as an unpinned fork build (internal #1120).
 */

#pragma once

#include <format>
#include <string>
#include <string_view>

namespace gtopt
{

/// Repository of the gtopt HiGHS fork.
inline constexpr std::string_view k_highs_fork_repo =
    "gtopt-community/HiGHS-dse";

/// What the HiGHS plugin knows about the libhighs it loaded.
struct HighsLibraryFacts
{
  std::string_view version {};  ///< "1.16.1" (runtime highsVersion*)
  std::string_view githash {};  ///< highsGithash(), "" if none
  /// Fork tag / commit gtopt pins (tools/highs_pin.sh, baked in at build
  /// time); "" when the plugin was built without the pin.
  std::string_view pinned_fork_tag {};
  std::string_view pinned_fork_commit {};
  bool dse_options {false};  ///< the fork's DSE carry-over options exist
  bool hipo {false};  ///< `solver = hipo` is accepted (HiPO built in)
};

/// Is @p githash the pinned fork build?  The exact fork tag (a tag clone
/// whose `git describe` reports it), or a hex prefix of at least 7
/// characters of the pinned fork commit.
[[nodiscard]] inline bool highs_githash_is_pinned_fork(
    std::string_view githash,
    std::string_view fork_tag,
    std::string_view fork_commit) noexcept
{
  if (githash.empty()) {
    return false;
  }
  if (!fork_tag.empty() && githash == fork_tag) {
    return true;
  }
  return githash.size() >= 7 && !fork_commit.empty()
      && fork_commit.starts_with(githash);
}

/// "HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.5, githash
/// 47258c7ee, HiPO)"; an upstream build reads "HiGHS 1.16.1 (githash
/// ae2dc9ee9, no HiPO)", a fork build at another commit
/// "HiGHS 1.16.1 (gtopt-community/HiGHS-dse, not the pinned
/// gtopt-1.16.1-dse.5, githash 0123abcd9, HiPO)".
[[nodiscard]] inline std::string describe_highs_library(
    const HighsLibraryFacts& facts)
{
  std::string parts;
  const auto add = [&parts](std::string_view part)
  {
    if (!parts.empty()) {
      parts += ", ";
    }
    parts += part;
  };
  if (highs_githash_is_pinned_fork(
          facts.githash, facts.pinned_fork_tag, facts.pinned_fork_commit))
  {
    add(std::format("{} {}", k_highs_fork_repo, facts.pinned_fork_tag));
  } else if (facts.dse_options) {
    add(k_highs_fork_repo);
    if (!facts.pinned_fork_tag.empty()) {
      add(std::format("not the pinned {}", facts.pinned_fork_tag));
    }
  }
  if (!facts.githash.empty()) {
    add(std::format("githash {}", facts.githash));
  }
  add(facts.hipo ? "HiPO" : "no HiPO");
  return std::format("HiGHS {} ({})", facts.version, parts);
}

}  // namespace gtopt
