// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// Strict JSON check over many files (daw audit run 2): prints one line per
// file the check rejects and the time spent in the check vs the daw parse.
// Build: see tools/daw_audit/README in the audit log (links libgtopt).
// Usage: strict_scan [--uc] FILE...   (files starting with '[' are
// treated as user-constraint arrays automatically)

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>

#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json_canonicalize.hpp>

int main(int argc, char** argv)
{
  using clock = std::chrono::steady_clock;
  int bad = 0;
  int n = 0;
  const bool time_parse = std::getenv("SCAN_TIME_PARSE") != nullptr;
  for (int i = 1; i < argc; ++i) {
    const std::string path = argv[i];
    std::ifstream in(path, std::ios::binary);
    const std::string text {std::istreambuf_iterator<char>(in), {}};
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      continue;
    }
    const bool uc = text[first] == '[';
    if (!uc && text[first] != '{' && text[first] != '#') {
      continue;
    }
    ++n;
    const auto canonical = uc ? text : gtopt::canonicalize_json_keys(text);
    const auto t0 = clock::now();
    const auto err =
        gtopt::validate_json_strict(canonical,
                                    uc ? gtopt::JsonStrictRoot::user_constraints
                                       : gtopt::JsonStrictRoot::planning);
    const auto t1 = clock::now();
    if (err) {
      ++bad;
      std::printf("REJECT %s: %s\n", path.c_str(), err->c_str());
    }
    if (time_parse && !uc) {
      const auto t2 = clock::now();
      try {
        (void)gtopt::parse_planning_json(text);
      } catch (const std::exception& ex) {
        std::printf("PARSE-ERR %s: %.200s\n", path.c_str(), ex.what());
      }
      const auto t3 = clock::now();
      std::printf("TIME %s bytes=%zu check=%.3fms parse(incl check)=%.3fms\n",
                  path.c_str(),
                  text.size(),
                  std::chrono::duration<double, std::milli>(t1 - t0).count(),
                  std::chrono::duration<double, std::milli>(t3 - t2).count());
    }
  }
  std::printf("scanned %d files, %d rejected\n", n, bad);
  return bad == 0 ? 0 : 1;
}
