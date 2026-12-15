/**
 * @file      dynlib.hpp
 * @brief     Portable dynamic-library loading (dlopen / LoadLibraryExW)
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX: `dlopen` / `dlsym` / `dlclose` / `dlerror`, unchanged.
 *
 * Windows: `LoadLibraryExW` with an explicit search order and never the
 * current directory or `PATH`:
 *  - absolute path: `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR` (the plugin's own
 *    directory, for the solver DLLs shipped next to it) plus
 *    `LOAD_LIBRARY_SEARCH_DEFAULT_DIRS` (application dir, System32 and the
 *    directories added with `AddDllDirectory`);
 *  - bare name (e.g. `nvml.dll`): `LOAD_LIBRARY_SEARCH_DEFAULT_DIRS` only.
 * `dynlib_flags` are POSIX `RTLD_*` bits and are ignored on Windows
 * (symbols of a DLL are always local and bound at load time).
 */

#pragma once

#include <filesystem>
#include <string>
#include <type_traits>

#include <gtopt/platform/platform.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <dlfcn.h>
#endif

namespace gtopt::platform
{

/// Opaque handle of a loaded library (`void*` from dlopen, an HMODULE on
/// Windows); nullptr when the load failed.
using DynLibHandle = void*;

#if GTOPT_PLATFORM_POSIX
/// `RTLD_NOW | RTLD_LOCAL`: the flags every gtopt plugin load uses.
inline constexpr int dynlib_now_local = RTLD_NOW | RTLD_LOCAL;
#else
inline constexpr int dynlib_now_local = 0;
#endif

/// Load the library at @p path (or a bare library name).  nullptr on
/// failure; dynlib_last_error() then describes it.
[[nodiscard]] DynLibHandle dynlib_open(const std::filesystem::path& path,
                                       int flags = dynlib_now_local) noexcept;

/// Load by a narrow library name such as "libnvidia-ml.so.1".
[[nodiscard]] DynLibHandle dynlib_open(const char* name,
                                       int flags = dynlib_now_local) noexcept;

/// Address of @p symbol in @p handle, nullptr when absent.
[[nodiscard]] void* dynlib_symbol(DynLibHandle handle,
                                  const char* symbol) noexcept;

/// Address of the function @p symbol in @p handle as the function
/// pointer type @p Fn, nullptr when absent.  The one object-to-function
/// pointer conversion of the platform layer lives here: dlsym /
/// GetProcAddress hand back an untyped address, POSIX guarantees the
/// conversion, and C++ only spells it as reinterpret_cast.
template<typename Fn>
  requires std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn dynlib_function(DynLibHandle handle,
                                 const char* symbol) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<Fn>(dynlib_symbol(handle, symbol));
}

/// Unload @p handle (no-op on nullptr).  Returns true on success.
bool dynlib_close(DynLibHandle handle) noexcept;

/// Text of the last dynlib error of this thread ("" when none).  On POSIX
/// this consumes `dlerror()`, as a direct call did.
[[nodiscard]] std::string dynlib_last_error();

/// Restrict the process DLL search order (Windows:
/// `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`, so
/// neither the current directory nor `PATH` is searched) and add
/// @p plugin_dir with `AddDllDirectory` when it is not empty.  No-op on
/// POSIX, where the search order is the ELF RUNPATH.  Returns false when
/// the call failed.
bool restrict_dll_search_path(
    const std::filesystem::path& plugin_dir = {}) noexcept;

}  // namespace gtopt::platform
