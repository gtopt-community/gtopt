/**
 * @file      file_ops.cpp
 * @brief     Portable atomic replace of a file (see file_ops.hpp)
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include <gtopt/platform/file_ops.hpp>

#if GTOPT_PLATFORM_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace gtopt::platform
{

std::error_code replace_file(const std::filesystem::path& from,
                             const std::filesystem::path& to) noexcept
{
#if GTOPT_PLATFORM_POSIX
  if (std::rename(from.c_str(), to.c_str()) != 0) {
    return {errno, std::generic_category()};
  }
  return {};
#else
  if (::MoveFileExW(from.c_str(),
                    to.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
      == 0)
  {
    return {static_cast<int>(::GetLastError()), std::system_category()};
  }
  return {};
#endif
}

}  // namespace gtopt::platform
