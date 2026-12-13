// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fault_injection.hpp
 * @brief     Real-condition file-failure helpers for the write-path tests
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The write-failure tests inject the REAL kernel condition where an
 * unprivileged process can:
 *
 *  - disk full mid-file / at the footer / at close: RLIMIT_FSIZE with
 *    SIGXFSZ ignored -- the write crossing the limit is cut short and the
 *    next one fails with EFBIG, exactly the path an ENOSPC takes through
 *    write(2), Arrow and the atomic writer.  The limit is set in a FRESH
 *    gtoptTests process (`spawn_test_body`: posix_spawn of /proc/self/exe
 *    running one `(spawned)` test case), never in this multi-threaded one
 *    and never in a fork() of it;
 *  - EACCES: a directory chmod 0500 (skipped as root, who bypasses it);
 *  - EXDEV: two different file systems (`$TMPDIR` and /dev/shm).
 *
 * A real ENOSPC on a small tmpfs needs a user namespace (`unshare -rm`),
 * refused on hosts with `apparmor_restrict_unprivileged_userns`, so it is
 * not used by the unit tests; the seams of `atomic_file_detail` and
 * `fio_detail` cover the exact errno values instead.
 */

#pragma once

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace gtopt::test
{

/// The whole content of @p p (empty when missing).
[[nodiscard]] inline std::string fi_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char> {in}, {}};
}

/// Number of `*.tmp` files (staging / atomic temporaries) under @p dir.
[[nodiscard]] inline std::size_t fi_tmp_leftovers(
    const std::filesystem::path& dir)
{
  std::size_t n = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
    if (e.path().extension() == ".tmp") {
      ++n;
    }
  }
  return n;
}

/// True when permission bits do not stop this process (root, or a
/// capability): the EACCES tests then skip.
[[nodiscard]] inline bool fi_permissions_bypassed()
{
  return ::geteuid() == 0;
}

/// In a spawned child only: cap the size of every file this process
/// writes at @p bytes and ignore SIGXFSZ, so a write past the cap fails
/// with EFBIG instead of killing the process.
inline bool fi_limit_file_size(rlim_t bytes)
{
  if (std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR) {  // NOLINT
    return false;
  }
  rlimit lim {};
  if (::getrlimit(RLIMIT_FSIZE, &lim) != 0) {
    return false;
  }
  lim.rlim_cur = bytes;
  return ::setrlimit(RLIMIT_FSIZE, &lim) == 0;
}

/// Run the test case @p body_name in a fresh gtoptTests process with
/// `<env_var>=<value>` in its environment; stdout + stderr go to @p log.
/// Returns the wait status (or -1 when the spawn failed).
[[nodiscard]] inline int spawn_test_body(std::string_view body_name,
                                         std::string_view env_var,
                                         const std::string& value,
                                         const std::filesystem::path& log)
{
  std::vector<std::string> args {
      "/proc/self/exe",
      std::format("-tc={}", body_name),
  };
  std::vector<std::string> env_store {
      std::format("{}={}", env_var, value),
  };
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    if (!std::string_view {*e}.starts_with(env_var)) {
      env_store.emplace_back(*e);
    }
  }
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& a : args) {
    argv.push_back(a.data());
  }
  argv.push_back(nullptr);
  std::vector<char*> envp;
  envp.reserve(env_store.size() + 1);
  for (auto& e : env_store) {
    envp.push_back(e.data());
  }
  envp.push_back(nullptr);

  posix_spawn_file_actions_t actions {};
  if (::posix_spawn_file_actions_init(&actions) != 0) {
    return -1;
  }
  ::posix_spawn_file_actions_addopen(
      &actions, STDOUT_FILENO, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  ::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
  pid_t child = -1;
  const int rc = ::posix_spawn(
      &child, "/proc/self/exe", &actions, nullptr, argv.data(), envp.data());
  ::posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) {
    return -1;
  }
  int status = 0;
  if (::waitpid(child, &status, 0) != child) {
    return -1;
  }
  return status;
}

/// True when @p status is a clean exit 0.
[[nodiscard]] inline bool fi_exited_ok(int status)
{
  return status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace gtopt::test
