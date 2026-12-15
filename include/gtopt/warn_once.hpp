/**
 * @file      warn_once.hpp
 * @brief     Thread-safe "log this warning only once" helper.
 * @date      2026-11-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * LP assembly runs on WorkPool threads, so a function-local
 * `static bool warned` flag is a data race.  Use a function-local
 * `static WarnOnceFlag` instead (constant-initialised, so its
 * construction is race-free too):
 *
 *     static WarnOnceFlag warned;
 *     warn_once(warned, "mode '{}' is not supported", name);
 *
 * Per-element warnings key the latch.  Prefer a `WarnKey` (a string
 * literal tag plus up to two integers, e.g. the element uid): it costs no
 * formatting or allocation on the hot path where the condition repeats on
 * every (scene, phase) cell or block.  A `std::string` key is for keys
 * that hold runtime names; build it inside the warning branch only.
 */

#pragma once

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/logging.hpp>

namespace gtopt
{

/// One-shot latch: `fire()` returns true for exactly one caller, across
/// all threads, over the lifetime of the flag.
class WarnOnceFlag
{
public:
  constexpr WarnOnceFlag() noexcept = default;

  WarnOnceFlag(const WarnOnceFlag&) = delete;
  WarnOnceFlag& operator=(const WarnOnceFlag&) = delete;
  WarnOnceFlag(WarnOnceFlag&&) = delete;
  WarnOnceFlag& operator=(WarnOnceFlag&&) = delete;
  ~WarnOnceFlag() = default;

  /// Latch the flag; true only for the call that latched it.
  [[nodiscard]] bool fire() noexcept
  {
    return !m_fired_.exchange(true, std::memory_order_relaxed);
  }

  /// True once any caller has latched the flag.
  [[nodiscard]] bool fired() const noexcept
  {
    return m_fired_.load(std::memory_order_relaxed);
  }

private:
  std::atomic<bool> m_fired_ {false};
};

/// Emit `SPDLOG_WARN(fmt, args...)` only on the first call that latches
/// @p flag; every later call (from any thread) is a no-op.
template<typename... Args>
void warn_once(WarnOnceFlag& flag,
               spdlog::format_string_t<Args...> fmt,
               Args&&... args)
{
  if (flag.fire()) {
    SPDLOG_WARN(fmt, std::forward<Args>(args)...);
  }
}

/// Cheap once-per-key identity: a string-literal tag (static storage,
/// enforced by the array-reference constructor) and up to two integers.
/// Compares by tag CONTENT, so equal literals in different TUs agree.
class WarnKey
{
public:
  template<std::size_t N>
  constexpr explicit WarnKey(const char (&tag)[N],  // NOLINT(*-avoid-c-arrays)
                             std::int64_t a = 0,
                             std::int64_t b = 0) noexcept
      : m_tag_ {tag, N - 1}
      , m_a_ {a}
      , m_b_ {b}
  {
  }

  [[nodiscard]] constexpr auto operator<=>(const WarnKey&) const noexcept =
      default;
  [[nodiscard]] constexpr bool operator==(const WarnKey&) const noexcept =
      default;

private:
  std::string_view m_tag_;
  std::int64_t m_a_ {0};
  std::int64_t m_b_ {0};
};

/// Process-wide one-shot latch keyed by a `WarnKey`: true only for the
/// first call (from any thread) that presents @p key.  No string is built.
[[nodiscard]] inline bool first_time_key(const WarnKey& key)
{
  static std::mutex mutex;
  static std::set<WarnKey> seen;
  const std::scoped_lock lock {mutex};
  return seen.insert(key).second;
}

/// Process-wide one-shot latch keyed by string: true only for the first
/// call (from any thread) that presents @p key.  A single registry shared
/// by every caller (non-template inline function → one static instance).
[[nodiscard]] inline bool first_time_key(std::string key)
{
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  const std::scoped_lock lock {mutex};
  return seen.insert(std::move(key)).second;
}

/// Keyed variant: emit `SPDLOG_WARN(fmt, args...)` only the first time
/// @p key is seen in this process.  Used for "once per element"
/// warnings, where a function-local `WarnOnceFlag` would be once per
/// call site (silencing every element after the first) and a member
/// flag would repeat in every (scene, phase) cell.  Prefer the `WarnKey`
/// overload below; a string key (runtime names, e.g.
/// `std::format("Line:{}:secant", name)`) is formatted on every call, so
/// call it only inside the branch that warns.
template<typename... Args>
void warn_once_per_key(std::string key,
                       spdlog::format_string_t<Args...> fmt,
                       Args&&... args)
{
  if (first_time_key(std::move(key))) {
    SPDLOG_WARN(fmt, std::forward<Args>(args)...);
  }
}

/// `warn_once_per_key` with a `WarnKey`: e.g.
/// `warn_once_per_key(WarnKey {"Generator:negative_pmin", uid}, ...)`.
template<typename... Args>
void warn_once_per_key(const WarnKey& key,
                       spdlog::format_string_t<Args...> fmt,
                       Args&&... args)
{
  if (first_time_key(key)) {
    SPDLOG_WARN(fmt, std::forward<Args>(args)...);
  }
}

}  // namespace gtopt
