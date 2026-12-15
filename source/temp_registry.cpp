/**
 * @file      temp_registry.cpp
 * @brief     Registry of live temporaries, removed on every exit path
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

#include <gtopt/temp_registry.hpp>

namespace gtopt::temp_registry
{

namespace
{

namespace fs = std::filesystem;

struct TempRegistryState
{
  std::mutex mutex;
  std::map<std::string, TempKind> paths;
};

[[nodiscard]] TempRegistryState& temp_registry_state() noexcept
{
  // Never destroyed: the atexit hook and a late terminate may run after
  // static destruction began.
  static auto* const state = new TempRegistryState {};  // NOLINT
  return *state;
}

[[nodiscard]] std::string temp_registry_key(const fs::path& path)
{
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return (ec ? path : abs).lexically_normal().string();
}

std::terminate_handler& temp_registry_previous_terminate() noexcept
{
  static std::terminate_handler previous = nullptr;
  return previous;
}

[[noreturn]] void temp_registry_on_terminate() noexcept
{
  std::ignore = cleanup_all(/*wait=*/false);
  if (const auto prev = temp_registry_previous_terminate(); prev != nullptr) {
    prev();
  }
  std::abort();
}

void temp_registry_on_exit() noexcept
{
  std::ignore = cleanup_all(/*wait=*/true);
}

}  // namespace

void install_exit_hooks() noexcept
{
  static std::once_flag once;
  try {
    std::call_once(once,
                   []
                   {
                     std::ignore = std::atexit(temp_registry_on_exit);
                     temp_registry_previous_terminate() =
                         std::set_terminate(temp_registry_on_terminate);
                   });
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // std::system_error from call_once: no hooks, the sweep still covers
  }
}

void track(const fs::path& path, TempKind kind) noexcept
{
  if (path.empty()) {
    return;
  }
  install_exit_hooks();
  try {
    auto key = temp_registry_key(path);
    auto& st = temp_registry_state();
    const std::scoped_lock lock {st.mutex};
    st.paths.insert_or_assign(std::move(key), kind);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // bad_alloc: the temporary is still removed by its owner or the sweep
  }
}

void untrack(const fs::path& path) noexcept
{
  if (path.empty()) {
    return;
  }
  try {
    const auto key = temp_registry_key(path);
    auto& st = temp_registry_state();
    const std::scoped_lock lock {st.mutex};
    st.paths.erase(key);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
}

std::size_t cleanup_all(bool wait) noexcept
{
  auto& st = temp_registry_state();
  std::unique_lock lock {st.mutex, std::defer_lock};
  if (wait) {
    lock.lock();
  } else {
    // a few tries: the holders never block while holding it
    for (int i = 0; i < 50 && !lock.try_lock(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }
    if (!lock.owns_lock()) {
      return 0;
    }
  }
  std::size_t removed = 0;
  for (const auto& [path, kind] : st.paths) {
    std::error_code ec;
    if (kind == TempKind::directory) {
      if (fs::remove_all(path, ec) > 0 && !ec) {
        ++removed;
      }
    } else if (fs::remove(path, ec) && !ec) {
      ++removed;
    }
  }
  st.paths.clear();
  return removed;
}

void cleanup_all_noexcept() noexcept
{
  std::ignore = cleanup_all(/*wait=*/false);
}

std::size_t tracked_count() noexcept
{
  auto& st = temp_registry_state();
  const std::scoped_lock lock {st.mutex};
  return st.paths.size();
}

bool is_tracked(const fs::path& path) noexcept
{
  try {
    const auto key = temp_registry_key(path);
    auto& st = temp_registry_state();
    const std::scoped_lock lock {st.mutex};
    return st.paths.contains(key);
  } catch (...) {
    return false;
  }
}

}  // namespace gtopt::temp_registry
