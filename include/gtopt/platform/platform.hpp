/**
 * @file      platform.hpp
 * @brief     Operating-system detection for the gtopt platform layer
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The headers under `gtopt/platform/` are the one place where gtopt calls
 * operating-system APIs that differ between POSIX (Linux) and Windows:
 * dynamic libraries, process identity, terminals, environment, thread
 * names and file replacement.  Each function keeps the POSIX
 * implementation that gtopt used before the layer existed, unchanged,
 * and adds a Windows implementation (or a documented stub) behind
 * `GTOPT_PLATFORM_WINDOWS`.  See docs/design/windows-port.md.
 */

#pragma once

#if defined(_WIN32)
#  define GTOPT_PLATFORM_WINDOWS 1
#  define GTOPT_PLATFORM_POSIX 0
#else
#  define GTOPT_PLATFORM_WINDOWS 0
#  define GTOPT_PLATFORM_POSIX 1
#endif

#include <string_view>

namespace gtopt::platform
{

/// True on a Windows build (MinGW-w64, clang-cl or MSVC).
inline constexpr bool is_windows = GTOPT_PLATFORM_WINDOWS != 0;

/// True on a macOS build (Mach-O).
#if defined(__APPLE__)
inline constexpr bool is_apple = true;
#else
inline constexpr bool is_apple = false;
#endif

/// File-name suffix of a shared library on this platform (CMake's
/// `CMAKE_SHARED_LIBRARY_SUFFIX`): `.dll`, `.dylib` (macOS), `.so`.
inline constexpr std::string_view shared_library_suffix = is_windows
    ? std::string_view {".dll"}
    : (is_apple ? std::string_view {".dylib"} : std::string_view {".so"});

/// File-name suffix of a gtopt plugin.  Plugins are CMake MODULE
/// libraries (`CMAKE_SHARED_MODULE_SUFFIX`): `.so` on Linux and also on
/// macOS (a Mach-O bundle, not a `.dylib`), `.dll` on Windows.
inline constexpr std::string_view plugin_suffix =
    is_windows ? std::string_view {".dll"} : std::string_view {".so"};

/// Separator of PATH-like environment lists (`PATH`, `GTOPT_PLUGIN_DIR`).
inline constexpr char path_list_separator = is_windows ? ';' : ':';

/// `std::fopen` mode: append, not inherited by child processes.  The
/// close-on-exec letter is glibc's `e` (O_CLOEXEC); the Windows CRT
/// rejects an unknown mode letter (fopen fails with EINVAL) and spells
/// it `N` (_O_NOINHERIT).
inline constexpr const char* fopen_append_cloexec = is_windows ? "aN" : "ae";

}  // namespace gtopt::platform
