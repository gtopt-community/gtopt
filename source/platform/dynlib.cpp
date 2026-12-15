/**
 * @file      dynlib.cpp
 * @brief     Portable dynamic-library loading (see dynlib.hpp)
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <format>
#include <string>

#include <gtopt/platform/dynlib.hpp>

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

#if GTOPT_PLATFORM_POSIX

DynLibHandle dynlib_open(const std::filesystem::path& path, int flags) noexcept
{
  return ::dlopen(path.c_str(), flags);
}

DynLibHandle dynlib_open(const char* name, int flags) noexcept
{
  return ::dlopen(name, flags);
}

void* dynlib_symbol(DynLibHandle handle, const char* symbol) noexcept
{
  return ::dlsym(handle, symbol);
}

bool dynlib_close(DynLibHandle handle) noexcept
{
  return handle == nullptr || ::dlclose(handle) == 0;
}

std::string dynlib_last_error()
{
  const char* err = ::dlerror();
  return err != nullptr ? std::string {err} : std::string {};
}

bool restrict_dll_search_path(
    [[maybe_unused]] const std::filesystem::path& plugin_dir) noexcept
{
  return true;
}

#else  // GTOPT_PLATFORM_WINDOWS

namespace
{

/// Last Win32 error of this thread as text (FormatMessageA).
[[nodiscard]] std::string win32_error_text(DWORD code)
{
  if (code == 0) {
    return {};
  }
  LPSTR buffer = nullptr;
  // FORMAT_MESSAGE_ALLOCATE_BUFFER passes an LPSTR* through the LPSTR
  // parameter (Win32 API contract): the cast must stay.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  auto* buffer_arg = reinterpret_cast<LPSTR>(&buffer);
  const DWORD len = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER
                                         | FORMAT_MESSAGE_FROM_SYSTEM
                                         | FORMAT_MESSAGE_IGNORE_INSERTS,
                                     nullptr,
                                     code,
                                     0,
                                     buffer_arg,
                                     0,
                                     nullptr);
  std::string text = len > 0 && buffer != nullptr
      ? std::string {buffer, len}
      : std::format("Win32 error {}", code);
  if (buffer != nullptr) {
    ::LocalFree(buffer);
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

thread_local DWORD t_last_error = 0;  // NOLINT

}  // namespace

DynLibHandle dynlib_open(const std::filesystem::path& path,
                         [[maybe_unused]] int flags) noexcept
{
  const DWORD search = path.is_absolute()
      ? (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)
      : LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
  HMODULE h = ::LoadLibraryExW(path.c_str(), nullptr, search);
  t_last_error = h == nullptr ? ::GetLastError() : 0;
  return h;  // HMODULE is an object pointer: converts to void* implicitly
}

DynLibHandle dynlib_open(const char* name, int flags) noexcept
{
  try {
    return dynlib_open(std::filesystem::path {name}, flags);
  } catch (...) {
    return nullptr;
  }
}

void* dynlib_symbol(DynLibHandle handle, const char* symbol) noexcept
{
  // void* -> HMODULE: the opaque handle type is void* (Win32 API).
  auto* proc = ::GetProcAddress(static_cast<HMODULE>(handle), symbol);
  t_last_error = proc == nullptr ? ::GetLastError() : 0;
  // FARPROC (a function pointer) -> void*: conditionally supported, and
  // always valid on Windows; dynlib_function<Fn> converts it back.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<void*>(proc);
}

bool dynlib_close(DynLibHandle handle) noexcept
{
  // void* -> HMODULE: the opaque handle type is void* (Win32 API).
  return handle == nullptr || ::FreeLibrary(static_cast<HMODULE>(handle)) != 0;
}

std::string dynlib_last_error()
{
  const DWORD code = t_last_error;
  t_last_error = 0;
  return win32_error_text(code);
}

bool restrict_dll_search_path(const std::filesystem::path& plugin_dir) noexcept
{
  if (::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) == 0) {
    return false;
  }
  if (!plugin_dir.empty()) {
    return ::AddDllDirectory(plugin_dir.c_str()) != nullptr;
  }
  return true;
}

#endif

}  // namespace gtopt::platform
