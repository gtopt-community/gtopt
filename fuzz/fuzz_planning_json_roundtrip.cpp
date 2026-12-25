// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_planning_json_roundtrip.cpp
 * @brief     libFuzzer target: planning JSON parse -> write -> parse -> write
 *            (the writer behind --json-file / the pre-solve snapshot)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `fuzz_planning_json` only parses, so a bug of the JSON *writer* (an
 * over-read on a parsed string, #977) or a value the writer and
 * the parser do not agree on is invisible to it.  This target writes
 * every accepted planning with `planning_to_json_string` (the
 * `daw::json::to_json(Planning)` of `write_json_output`), parses the text
 * again and writes it again:
 *
 *  - the writer's own output must parse (`parse_planning_json`);
 *  - writing the re-parsed planning must give the same bytes (a value
 *    that does not survive write -> parse, e.g. a real that loses digits
 *    or a string the writer rewrites, shows up as a difference).
 *
 * Either failure is a `__builtin_trap()`.
 *
 * Input: `<planning JSON>[\0<set line>\n<set line>...]`.  The bytes after
 * the first NUL (never valid in the JSON part) are `--set key=value`
 * overrides applied with `apply_set_options` before the round trip, so
 * the `--set` path (overlay parse + merge) feeds the writer too.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/gtopt_json_io.hpp>

#include "fuzz_common.hpp"

namespace
{

/// At most this many `--set` overrides per input (each one re-parses).
constexpr std::size_t max_set_options = 8;

/// Rewrite rounds allowed to reach the fixed point (default mode): more
/// than the nesting depth of the optional option blocks.
constexpr std::size_t max_rewrites = 8;

[[nodiscard]] std::vector<std::string> split_set_options(std::string_view text)
{
  std::vector<std::string> out;
  while (!text.empty() && out.size() < max_set_options) {
    const auto eol = text.find('\n');
    const auto line = text.substr(0, eol);
    if (!line.empty()) {
      out.emplace_back(line);
    }
    if (eol == std::string_view::npos) {
      break;
    }
    text.remove_prefix(eol + 1);
  }
  return out;
}

/// Print where the two writes first differ (triage of a finding).
void report_difference(std::string_view first, std::string_view second)
{
  const auto at = static_cast<std::size_t>(
      std::ranges::mismatch(first, second).in1 - first.begin());
  const auto from = at < 80 ? std::size_t {0} : at - 80;
  const auto excerpt = [from](std::string_view text)
  { return text.substr(std::min(from, text.size()), 160); };
  const auto a = excerpt(first);
  const auto b = excerpt(second);
  std::println(stderr,
               "round trip differs at byte {}\n  first:  {}\n  second: {}",
               at,
               a,
               b);
  // GTOPT_FUZZ_ROUNDTRIP_DUMP=<prefix>: also write both texts whole to
  // <prefix>.first.json / <prefix>.second.json.
  if (const char* prefix = std::getenv("GTOPT_FUZZ_ROUNDTRIP_DUMP");
      prefix != nullptr && *prefix != '\0')
  {
    std::ofstream(std::string {prefix} + ".first.json") << first;
    std::ofstream(std::string {prefix} + ".second.json") << second;
  }
}

/// GTOPT_FUZZ_ROUNDTRIP_STRICT=1: the FIRST write must already be a fixed
/// point (write(parse(write(p))) == write(p)).  Off by default: on master
/// re-reading a written planning materialises per-pass solver options and
/// MIP-start blocks with their default values, one nesting level per
/// round (`"monolithic_options":{}` reads back with a full
/// `solver_options`, then `"relax":{}` with its own), so every input
/// would trap.
[[nodiscard]] bool strict_mode() noexcept
{
  static const bool strict = []
  {
    const char* v = std::getenv("GTOPT_FUZZ_ROUNDTRIP_STRICT");
    return v != nullptr && *v != '\0' && *v != '0';
  }();
  return strict;
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto input = gtopt::fuzz::as_text(data, size);
  const auto nul = input.find('\0');
  const auto json = input.substr(0, nul);

  gtopt::Planning planning;
  try {
    planning = gtopt::parse_planning_json(json);
    if (nul != std::string_view::npos) {
      const auto sets = split_set_options(input.substr(nul + 1));
      if (!gtopt::apply_set_options(planning, sets)) {
        return 0;  // a rejected override is the expected outcome
      }
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // Rejecting bad input with an exception is the expected outcome.
    return 0;
  }

  // From here on the planning was accepted: the writer must handle it and
  // its output must read back to the same planning.
  std::string first;
  try {
    first = gtopt::planning_to_json_string(planning);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // The writer may refuse a value (e.g. invalid UTF-8 it cannot encode)
    // with an exception: that is a rejection, not a finding.
    return 0;
  }

  // Write -> parse -> write.  The writer's output must parse.
  const auto rewrite = [](const std::string& text) -> std::string
  {
    try {
      return gtopt::planning_to_json_string(gtopt::parse_planning_json(text));
    } catch (const std::exception&) {
      // The writer emitted a document the parser refuses.
      __builtin_trap();
    }
  };
  const auto second = rewrite(first);
  if (strict_mode()) {
    if (second != first) {
      report_difference(first, second);
      __builtin_trap();
    }
    return 0;
  }
  // Default: write -> parse -> write converges to a fixed point within
  // `max_rewrites` rounds.  Each re-read may still materialise one more
  // nesting level of defaults the previous write omitted (see
  // `strict_mode`), so the first rounds may differ; a text that keeps
  // changing (a value that drifts on every round) or a write the parser
  // refuses is a finding.
  std::string previous = second;
  for (std::size_t round = 0; round < max_rewrites; ++round) {
    auto next = rewrite(previous);
    if (next == previous) {
      return 0;
    }
    previous = std::move(next);
  }
  report_difference(second, previous);
  __builtin_trap();
}
