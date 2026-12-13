// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_platform_fopen_mode.cpp
 * @brief     platform::fopen_append_cloexec on every platform
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/platform/platform.hpp>

#include "tmp_dir_helpers.hpp"

#if GTOPT_PLATFORM_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <io.h>
#  include <windows.h>
#else
#  include <fcntl.h>
#endif

using namespace gtopt;

namespace
{

[[nodiscard]] std::string fopen_mode_read(const std::filesystem::path& p)
{
  std::ifstream in {p, std::ios::binary};
  return {std::istreambuf_iterator<char> {in},
          std::istreambuf_iterator<char> {}};
}

}  // namespace

TEST_CASE(
    "platform::fopen_append_cloexec opens, appends, no inherit")  // NOLINT
{
  // The solver log files are opened with this mode.  glibc's "ae" made
  // fopen fail with EINVAL on Windows, so every solve with a log file
  // ("LinearInterface - log file handling", "log_mode detailed") failed.
  const auto dir = gtopt::test::unique_test_dir("fopen_mode");
  const auto path = dir / "solver.log";
  for (const char* text : {"first ", "second"}) {
    std::FILE* f =
        std::fopen(path.string().c_str(), platform::fopen_append_cloexec);
    REQUIRE(f != nullptr);
#if GTOPT_PLATFORM_WINDOWS
    DWORD flags = 0;
    REQUIRE(::GetHandleInformation(
                reinterpret_cast<HANDLE>(  // NOLINT(performance-no-int-to-ptr)
                    ::_get_osfhandle(::_fileno(f))),
                &flags)
            != 0);
    CHECK((flags & HANDLE_FLAG_INHERIT) == 0U);
#else
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int fd_flags = ::fcntl(::fileno(f), F_GETFD);
    CHECK((static_cast<unsigned>(fd_flags) & static_cast<unsigned>(FD_CLOEXEC))
          != 0U);
#endif
    CHECK(std::fputs(text, f) >= 0);
    CHECK(std::fclose(f) == 0);  // NOLINT(cppcoreguidelines-owning-memory)
  }
  CHECK(fopen_mode_read(path) == "first second");
  std::filesystem::remove_all(dir);
}
