// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// gtopt-level daw audit reproducer: the real Planning contract under the
// master policy (std::string) and the fix/daw-overread policy (view).
// Build with the flags of an ASan gtopt build (see
// the internal daw_json_link audit) and link libgtopt.a.
// gtopt-level reproducer: real Planning contract; master vs branch policy.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include <gtopt/json/json_planning.hpp>
#include <gtopt/json_canonicalize.hpp>

namespace o = daw::json::options;
constexpr auto Master = o::parse_flags<o::PolicyCommentTypes::hash,
                                       o::CheckedParseMode::yes,
                                       o::ExcludeSpecialEscapes::yes,
                                       o::IEEE754Precise::yes,
                                       o::UseExactMappingsByDefault::yes>;
constexpr auto Branch = o::parse_flags<o::PolicyCommentTypes::hash,
                                       o::CheckedParseMode::yes,
                                       o::ExcludeSpecialEscapes::yes,
                                       o::IEEE754Precise::yes,
                                       o::UseExactMappingsByDefault::yes,
                                       o::ExecModeTypes::runtime>;

template<class F>
static void run(const char* tag, F&& f)
{
  try {
    auto p = f();
    std::printf("  %-14s OK %s\n", tag, daw::json::to_json(p.system).c_str());
    std::printf("  %-14s    options %s\n",
                tag,
                daw::json::to_json(p.options).substr(0, 400).c_str());
  } catch (daw::json::json_exception const& e) {
    std::printf("  %-14s ERR %s\n", tag, e.reason().data());
  } catch (std::exception const& e) {
    std::printf("  %-14s EXC %s\n", tag, e.what());
  }
  std::fflush(stdout);
}

int main(int argc, char** argv)
{
  const char* only = std::getenv("ONLY");
  for (int i = 1; i < argc; ++i) {
    std::ifstream f(argv[i], std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string doc = ss.str();
    std::printf("== %s\n", argv[i]);
    const std::string canonical =
        gtopt::canonicalize_json_keys(doc);  // as parse_planning_json
    if (!only
        || std::strchr(only,
                       'M'))  // master: std::string -> zero-terminated mode
      run("master",
          [&]
          { return daw::json::from_json<gtopt::Planning>(canonical, Master); });
    if (!only || std::strchr(only, 'B'))  // branch: json_document(canonical)
      run("branch",
          [&]
          {
            return daw::json::from_json<gtopt::Planning>(
                std::string_view {canonical}, Branch);
          });
    if (!only
        || std::strchr(
            only,
            'X')) {  // branch policy over a non-NUL-terminated exact buffer
      auto buf = std::make_unique<char[]>(canonical.size());
      std::memcpy(buf.get(), canonical.data(), canonical.size());
      run("branch-exact",
          [&]
          {
            return daw::json::from_json<gtopt::Planning>(
                std::string_view {buf.get(), canonical.size()}, Branch);
          });
    }
  }
}
