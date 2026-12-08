/**
 * @file      process_util.cpp
 * @brief     Safe helpers for locating and spawning external tools
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/platform/file_security.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/process_util.hpp>
#include <spdlog/spdlog.h>

#if GTOPT_PLATFORM_POSIX
#  include <unistd.h>  // access, environ
#endif

namespace gtopt
{

namespace
{

/// True when @p candidate is a regular file the user may execute.
[[nodiscard]] bool is_executable_file(const std::filesystem::path& candidate)
{
  std::error_code ec;
#if GTOPT_PLATFORM_POSIX
  return std::filesystem::is_regular_file(candidate, ec)
      && ::access(candidate.c_str(), X_OK) == 0;
#else
  // Windows has no execute bit: a regular `.exe` file is executable.
  return std::filesystem::is_regular_file(candidate, ec)
      && candidate.extension() == ".exe";
#endif
}

}  // namespace

std::filesystem::path executable_directory()
{
  const auto exe = platform::executable_path();
  if (exe.empty()) {
    return {};
  }
  return exe.parent_path();
}

bool is_world_writable_directory(const std::filesystem::path& dir) noexcept
{
  std::error_code ec;
  const auto st = std::filesystem::status(dir, ec);
  if (ec || !std::filesystem::is_directory(st)) {
    return false;
  }
  return platform::others_can_write(dir);
}

std::string find_trusted_executable(std::string_view name)
{
  if (name.empty() || name.contains('/')
      || (platform::is_windows && (name.contains('\\') || name.contains(':'))))
  {
    return {};
  }
  // Windows: `zstd` names `zstd.exe`.
  std::string file_name {name};
  if (platform::is_windows && !name.ends_with(".exe")) {
    file_name += ".exe";
  }

  // 1. Next to the running executable: tools that ship with gtopt.
  if (const auto exe_dir = executable_directory(); !exe_dir.empty()) {
    if (const auto candidate = exe_dir / file_name;
        is_executable_file(candidate))
    {
      return candidate.string();
    }
  }

  // 2. Absolute, non-world-writable PATH entries.
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return {};
  }
  std::string_view rest {path_env};
  while (true) {
    const auto colon = rest.find(platform::path_list_separator);
    const auto dir = rest.substr(0, colon);
    if (!dir.empty() && std::filesystem::path {dir}.is_absolute()) {
      const std::filesystem::path dir_path {dir};
      if (!is_world_writable_directory(dir_path)) {
        if (const auto candidate = dir_path / file_name;
            is_executable_file(candidate))
        {
          return candidate.string();
        }
      }
    }
    if (colon == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(colon + 1);
  }
  return {};
}

char* const* spawn_environment() noexcept
{
  // `environ` is the POSIX process environment; posix_spawn wants exactly
  // this pointer.  Centralised here so the call sites stay lint-clean.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
  return environ;
}

bool create_exclusive_file(const std::filesystem::path& path) noexcept
{
  // One open(2): O_EXCL fails on any existing entry (a dangling symlink
  // included, O_NOFOLLOW for good measure) and the file is born 0600, so
  // there is no window in which it exists with the umask's mode (another
  // user could open it then and keep the fd) and no chmod by path.
  constexpr unsigned owner_rw = 0600;
  const int fd = platform::open_fd(path,
                                   platform::o_wronly | platform::o_creat
                                       | platform::o_excl | platform::o_nofollow
                                       | platform::o_cloexec,
                                   owner_rw);
  if (fd < 0) {
    return false;
  }
  // The umask can only clear bits; make the mode exact anyway (on the fd,
  // never by path).  Windows: no mode bits (the DACL is inherited).
  const bool ok = platform::fchmod_fd(fd, owner_rw) == 0;
  return platform::close_fd(fd) == 0 && ok;
}

std::vector<std::pair<std::string, std::string>> gtopt_environment(
    char* const* envp)
{
  constexpr std::string_view prefix = "GTOPT_";
  // Substrings of a variable name whose value is never logged nor written
  // to the manifest ("PASS" also covers PASSWD / PASSWORD / PASSPHRASE).
  constexpr std::array<std::string_view, 7> secret_words {
      "TOKEN",
      "KEY",
      "SECRET",
      "PASS",
      "CREDENTIAL",
      "AUTH",
      "PRIVATE",
  };
  std::vector<std::pair<std::string, std::string>> out;
  for (auto* const* p = envp; p != nullptr && *p != nullptr; ++p) {
    const std::string_view entry {*p};
    const auto eq = entry.find('=');
    if (eq == std::string_view::npos || !entry.starts_with(prefix)) {
      continue;
    }
    std::string name {entry.substr(0, eq)};
    std::string value {entry.substr(eq + 1)};
    if (std::ranges::any_of(secret_words,
                            [&name](std::string_view w)
                            { return name.contains(w); }))
    {
      value = "***";
    }
    out.emplace_back(std::move(name), std::move(value));
  }
  std::ranges::sort(out);
  return out;
}

void log_gtopt_environment()
{
  for (const auto& [name, value] : gtopt_environment(spawn_environment())) {
    if (name.starts_with("GTOPT_TEST_")) {
      spdlog::warn("environment: {}={} ({})",
                   name,
                   value,
                   test_hooks_enabled()
                       ? "test hook; not for production runs"
                       : "ignored: test hooks are compiled out of this build");
    } else {
      spdlog::info("environment: {}={}", name, value);
    }
  }
}

}  // namespace gtopt
