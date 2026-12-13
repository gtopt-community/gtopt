/**
 * @file      output_write_status.cpp
 * @brief     Process-wide record of whole-file output writes that failed
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <atomic>
#include <cstddef>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/logging.hpp>
#include <gtopt/output_write_status.hpp>

namespace gtopt
{

namespace
{

struct OutputWriteFailures
{
  std::atomic<std::size_t> count {0};
  std::mutex mutex;
  std::vector<std::string> messages;
  std::vector<std::string> partial;  ///< kept staging files
};

[[nodiscard]] OutputWriteFailures& output_write_failure_store() noexcept
{
  static OutputWriteFailures store;
  return store;
}

}  // namespace

void record_output_write_failure(std::string_view what,
                                 std::string_view error) noexcept
{
  auto& store = output_write_failure_store();
  store.count.fetch_add(1, std::memory_order_relaxed);
  try {
    auto message = std::format("{}: {}", what, error);
    SPDLOG_ERROR("output write failed: {}", message);
    const std::scoped_lock lock {store.mutex};
    store.messages.push_back(std::move(message));
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // the count is recorded; the message is best effort
  }
}

std::size_t output_write_failure_count() noexcept
{
  return output_write_failure_store().count.load(std::memory_order_relaxed);
}

std::vector<std::string> output_write_failures()
{
  auto& store = output_write_failure_store();
  const std::scoped_lock lock {store.mutex};
  return store.messages;
}

void reset_output_write_failures() noexcept
{
  auto& store = output_write_failure_store();
  store.count.store(0, std::memory_order_relaxed);
  try {
    const std::scoped_lock lock {store.mutex};
    store.messages.clear();
    store.partial.clear();
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // a lock failure leaves the old messages; the count is reset
  }
}

void record_partial_output(std::string_view path) noexcept
{
  auto& store = output_write_failure_store();
  try {
    SPDLOG_WARN("output kept partial (not renamed): {}", path);
    const std::scoped_lock lock {store.mutex};
    store.partial.emplace_back(path);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // best effort: the file itself stays on disk
  }
}

std::vector<std::string> partial_outputs()
{
  auto& store = output_write_failure_store();
  const std::scoped_lock lock {store.mutex};
  return store.partial;
}

}  // namespace gtopt
