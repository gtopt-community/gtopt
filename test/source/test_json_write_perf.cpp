// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_write_perf.cpp
 * @brief     Cost of the UTF-8 guard of the JSON writer on large planning
 * documents (follow-up), `perf` suite
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * For each planning JSON: parse it once, then time (median of 5) and
 * measure the peak RSS growth of
 *   - `daw::json::to_json(planning)`: the plain daw writer (master);
 *   - `find_invalid_utf8_fields(planning)`: the read-only UTF-8 walk;
 *   - `planning_to_json_string(planning)`: the guarded writer
 *     (`to_json_text`: walk + daw), which must be byte-identical to the
 *     plain writer on valid text.
 * Files: `$GTOPT_JSON_WRITE_BENCH` (':'-separated), else the largest
 * JSON under cases/ plus, when `$GTOPT_CASES_DIR` is set, the CEN
 * `gtopt_case_2y` and the largest daily PCP case.  Run on an optimised
 * build only:
 *   gtoptTests -ts=perf -tc="*JSON writer*" -s
 * The file compiles on master too (no json_write.hpp there): only the
 * plain writer is measured then.
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#if __has_include(<gtopt/json/json_write.hpp>)
#  include <gtopt/json/json_write.hpp>
#  define GTOPT_JWP_HAS_GUARD 1
#endif

#include "test_paths.hpp"

using namespace gtopt;

namespace
{

/// kB value of a `/proc/self/status` line ("VmHWM:", "VmRSS:").
[[nodiscard]] long jwp_status_kb(std::string_view key)
{
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with(key)) {
      return std::strtol(line.c_str() + key.size(), nullptr, 10);
    }
  }
  return -1;
}

/// Reset the peak RSS (VmHWM) to the current RSS (Linux >= 4.0).
void jwp_reset_peak()
{
  std::ofstream out("/proc/self/clear_refs");
  out << "5";
}

struct JwpSample
{
  double seconds {0.0};
  long peak_kb {0};  ///< peak RSS above the RSS at the start
};

/// Median of 5 runs of @p fn: wall time and peak RSS growth.
[[nodiscard]] JwpSample jwp_measure(const std::function<void()>& fn)
{
  constexpr int reps = 5;
  std::vector<double> secs;
  std::vector<long> peaks;
  for (int r = 0; r < reps; ++r) {
    jwp_reset_peak();
    const long rss0 = jwp_status_kb("VmRSS:");
    const auto t0 = std::chrono::steady_clock::now();
    fn();
    const auto t1 = std::chrono::steady_clock::now();
    secs.push_back(std::chrono::duration<double>(t1 - t0).count());
    peaks.push_back(jwp_status_kb("VmHWM:") - rss0);
  }
  std::ranges::sort(secs);
  std::ranges::sort(peaks);
  return {.seconds = secs[reps / 2], .peak_kb = peaks[reps / 2]};
}

[[nodiscard]] std::optional<std::filesystem::path> jwp_largest_json(
    const std::filesystem::path& dir, std::string_view must_contain = {})
{
  std::optional<std::filesystem::path> best;
  std::uintmax_t best_size = 0;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    return best;
  }
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
    if (!e.is_regular_file(ec) || e.path().extension() != ".json"
        || !e.path().string().contains(must_contain))
    {
      continue;
    }
    const auto size = e.file_size(ec);
    if (!ec && size > best_size) {
      best_size = size;
      best = e.path();
    }
  }
  return best;
}

[[nodiscard]] std::vector<std::filesystem::path> jwp_files()
{
  std::vector<std::filesystem::path> files;
  if (const char* env = std::getenv("GTOPT_JSON_WRITE_BENCH");
      env != nullptr && *env != '\0')
  {
    std::string_view rest {env};
    while (!rest.empty()) {
      const auto colon = rest.find(':');
      files.emplace_back(rest.substr(0, colon));
      rest = colon == std::string_view::npos ? std::string_view {}
                                             : rest.substr(colon + 1);
    }
    return files;
  }
  if (auto p = jwp_largest_json(std::filesystem::path {GTOPT_TEST_CASES_DIR})) {
    files.push_back(*p);
  }
  if (const char* cases = std::getenv("GTOPT_CASES_DIR");
      cases != nullptr && *cases != '\0')
  {
    const std::filesystem::path root {cases};
    const auto cen2y =
        root / "chile/medium_long_term/gtopt_case_2y" / "gtopt_case_2y.json";
    if (std::filesystem::exists(cen2y)) {
      files.push_back(cen2y);
    }
    if (auto p = jwp_largest_json(root / "chile/daily_scheduling", "pcp_")) {
      files.push_back(*p);
    }
  }
  return files;
}

}  // namespace

TEST_CASE("JSON writer: cost of the UTF-8 guard on large planning files"
          * doctest::test_suite("perf"))  // NOLINT
{
  const auto files = jwp_files();
  if (files.empty()) {
    MESSAGE("no planning JSON found, nothing measured");
    return;
  }
  std::cout << std::format(
      "{:<40} {:>10} {:>12} {:>10} {:>12} {:>10} {:>10}"
      " {:>12}\n",
      "file",
      "size [MB]",
      "plain [ms]",
      "plain [MB]",
      "guard [ms]",
      "guard [MB]",
      "walk [ms]",
      "overhead [%]");
  for (const auto& file : files) {
    CAPTURE(file.string());
    auto parsed = parse_planning_files({file.string()});
    REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
    const auto& planning = *parsed;

    std::string plain;
    const auto t_plain =
        jwp_measure([&] { plain = daw::json::to_json(planning); });
    double walk_ms = 0.0;
    JwpSample t_guard = t_plain;
#ifdef GTOPT_JWP_HAS_GUARD
    std::string guarded;
    t_guard = jwp_measure([&] { guarded = planning_to_json_string(planning); });
    // valid text: the guard writes exactly what daw writes
    CHECK(guarded == plain);
    std::size_t nbad = 0;
    walk_ms = 1e3
        * jwp_measure([&] { nbad = find_invalid_utf8_fields(planning).size(); })
              .seconds;
    CHECK(nbad == 0);
#endif
    const double overhead = t_plain.seconds > 0.0
        ? 100.0 * (t_guard.seconds - t_plain.seconds) / t_plain.seconds
        : 0.0;
    std::cout << std::format(
        "{:<40} {:>10.2f} {:>12.1f} {:>10.1f} {:>12.1f} {:>10.1f} {:>10.1f}"
        " {:>12.1f}\n",
        file.filename().string(),
        static_cast<double>(plain.size()) / 1e6,
        1e3 * t_plain.seconds,
        static_cast<double>(t_plain.peak_kb) / 1024.0,
        1e3 * t_guard.seconds,
        static_cast<double>(t_guard.peak_kb) / 1024.0,
        walk_ms,
        overhead);
    CHECK_FALSE(plain.empty());
  }
}
