// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_executable_exports.cpp
 * @brief     The executable's own std:: copies never become the global
 *            definition a dlopen'd library binds to
 *
 * gtoptTests links libspdlog.so (SPDLOG_USE_STD_FORMAT) and Arrow, which
 * define the same weak std::format instantiations it uses.  Without the
 * export whitelist (cmake_local/ExecutableExports.cmake) the linker put
 * the executable's copies in .dynsym, and every later dlopen'd library --
 * libcuopt, built by another GCC -- bound its own weak std::format
 * symbols to them.  The global lookup (`dlsym(RTLD_DEFAULT, ...)`, which
 * walks the same scope a plugin's relocations do) must therefore never
 * land inside the executable.
 */

#include <doctest/doctest.h>

#ifdef __linux__
#  include <array>
#  include <format>
#  include <string>
#  include <string_view>

#  include <dlfcn.h>

namespace
{

// An object of the executable itself: dladdr() on it gives the
// executable's load base.
const int exe_anchor = 1086;

// Mangled names (libstdc++, g++ / clang++ on Linux) of the std::format
// entry points the executable instantiates through std::format below and
// libspdlog.so / libcuopt define as weak symbols too.
constexpr std::array<std::string_view, 2> format_symbols {
    // std::vformat[abi:cxx11](std::string_view, std::format_args)
    "_ZSt7vformatB5cxx11St17basic_string_viewIcSt11char_traitsIcEESt17basic_"
    "format_argsISt20basic_format_contextINSt8__format10_Sink_iterIcEEcEE",
    // std::__format::__do_vformat_to<_Sink_iter<char>, char, ...>
    "_ZNSt8__format15__do_vformat_toINS_10_Sink_iterIcEEcSt20basic_format_"
    "contextIS2_cEEET_S5_St17basic_string_viewIT0_St11char_traitsIS7_EERKSt17"
    "basic_format_argsIT1_EPKSt6locale",
};

}  // namespace

TEST_CASE(  // NOLINT
    "executable exports: std::format resolves outside the executable")
{
  // Use the instantiations, so the executable holds its own copies.
  const auto text = std::format("{}-{}", "gtopt", exe_anchor);
  REQUIRE(text == "gtopt-1086");

  Dl_info self {};
  REQUIRE(::dladdr(&exe_anchor, &self) != 0);
  REQUIRE(self.dli_fbase != nullptr);

  for (const auto name : format_symbols) {
    const std::string sym {name};
    CAPTURE(sym);
    void* const addr = ::dlsym(RTLD_DEFAULT, sym.c_str());
    if (addr == nullptr) {
      continue;  // nobody exports it: nothing can bind to the exe's copy
    }
    Dl_info where {};
    REQUIRE(::dladdr(addr, &where) != 0);
    CAPTURE(std::string {where.dli_fname != nullptr ? where.dli_fname : ""});
    CHECK(where.dli_fbase != self.dli_fbase);
  }
}

#endif  // __linux__
