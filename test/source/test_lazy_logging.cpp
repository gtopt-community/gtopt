// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lazy_logging.cpp
 * @brief     The SPDLOG_* macros of gtopt/logging.hpp skip their arguments
 *            when the level is off; WarnKey latches without formatting
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <string>

#include <doctest/doctest.h>
#include <gtopt/logging.hpp>
#include <gtopt/warn_once.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

/// Restores the default logger level on scope exit (LogCapture sets trace).
class LazyLogLevelGuard
{
public:
  explicit LazyLogLevelGuard(spdlog::level::level_enum lvl)
      : m_saved_(spdlog::default_logger()->level())
  {
    spdlog::default_logger()->set_level(lvl);
  }
  ~LazyLogLevelGuard() { spdlog::default_logger()->set_level(m_saved_); }
  LazyLogLevelGuard(const LazyLogLevelGuard&) = delete;
  LazyLogLevelGuard& operator=(const LazyLogLevelGuard&) = delete;
  LazyLogLevelGuard(LazyLogLevelGuard&&) = delete;
  LazyLogLevelGuard& operator=(LazyLogLevelGuard&&) = delete;

private:
  spdlog::level::level_enum m_saved_;
};

}  // namespace

TEST_CASE(
    "lazy logging - argument not evaluated when the level is off")  // NOLINT
{
  const gtopt::test::LogCapture logs;
  const LazyLogLevelGuard level {spdlog::level::info};

  int calls = 0;
  const auto side_effect = [&calls]
  {
    ++calls;
    return std::string {"expensive"};
  };

  SPDLOG_DEBUG("lazy debug {}", side_effect());
  SPDLOG_TRACE("lazy trace {}", side_effect());
  GTOPT_LOG(spdlog::level::debug, "lazy runtime {}", side_effect());
  CHECK(calls == 0);
  CHECK_FALSE(logs.contains("lazy debug"));
  CHECK_FALSE(logs.contains("lazy runtime"));
  CHECK_FALSE(log_enabled(spdlog::level::debug));
  CHECK(log_enabled(spdlog::level::info));

  // Any level: an INFO line is dropped too below a WARN threshold.
  spdlog::default_logger()->set_level(spdlog::level::warn);
  SPDLOG_INFO("lazy info {}", side_effect());
  CHECK(calls == 0);
  spdlog::default_logger()->set_level(spdlog::level::info);

  // Enabled levels evaluate once and emit the same text as before.
  SPDLOG_INFO("lazy info {} {}", side_effect(), 7);
  CHECK(calls == 1);
  CHECK(logs.contains("lazy info expensive 7"));

  // spdlog's own function form evaluates the argument at any level:
  // the reason gtopt logs through the macros.
  spdlog::debug("eager {}", side_effect());
  CHECK(calls == 2);
  CHECK_FALSE(logs.contains("eager"));
}

TEST_CASE(
    "lazy logging - argument evaluated once when the level is on")  // NOLINT
{
  const gtopt::test::LogCapture logs;
  const LazyLogLevelGuard level {spdlog::level::trace};

  int calls = 0;
  const auto side_effect = [&calls] { return ++calls; };

  SPDLOG_DEBUG("lazy debug {}", side_effect());
  SPDLOG_TRACE("lazy trace {}", side_effect());
  GTOPT_LOG(spdlog::level::debug, "lazy runtime {}", side_effect());

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
  CHECK(calls == 3);
  CHECK(logs.contains("lazy debug 1"));
  CHECK(logs.contains("lazy trace 2"));
  CHECK(logs.contains("lazy runtime 3"));
  CHECK(log_enabled(spdlog::level::trace));
#else
  // GTOPT_LOG_ACTIVE_LEVEL above trace: the compiled-out macros skip
  // their arguments even with the runtime level on.
  CHECK(calls >= 1);
  CHECK(logs.contains("lazy runtime"));
  CHECK_FALSE(log_enabled(spdlog::level::trace));
#endif
}

TEST_CASE("lazy logging - macro is one expression")  // NOLINT
{
  const gtopt::test::LogCapture logs;
  const LazyLogLevelGuard level {spdlog::level::info};

  // A void expression (like spdlog's own `(void)0` when compiled out):
  // it can be returned from a void lambda.
  // NOLINTNEXTLINE(readability-avoid-return-with-void-value)
  const auto emit = [](int v) { return SPDLOG_INFO("branch {}", v); };
  emit(1);
  CHECK(logs.contains("branch 1"));

  const std::string msg = "pre-built message";
  SPDLOG_WARN(msg);
  CHECK(logs.contains("pre-built message"));
}

TEST_CASE("WarnKey - once per tag and integers, no string built")  // NOLINT
{
  CHECK(first_time_key(WarnKey {"test_lazy_logging:key", 1}));
  CHECK_FALSE(first_time_key(WarnKey {"test_lazy_logging:key", 1}));
  CHECK(first_time_key(WarnKey {"test_lazy_logging:key", 2}));
  CHECK(first_time_key(WarnKey {"test_lazy_logging:key", 1, 5}));
  CHECK(first_time_key(WarnKey {"test_lazy_logging:other", 1}));

  // Equal tag text from a different array compares equal (content, not
  // address).
  constexpr char same_tag[] = "test_lazy_logging:other";  // NOLINT
  CHECK_FALSE(first_time_key(WarnKey {same_tag, 1}));

  CHECK(WarnKey {"a", 1} == WarnKey {"a", 1});
  CHECK(WarnKey {"a", 1} < WarnKey {"a", 2});
  CHECK(WarnKey {"a", 9} < WarnKey {"b", 0});

  const gtopt::test::LogCapture logs;
  for (int i = 0; i < 3; ++i) {
    warn_once_per_key(
        WarnKey {"test_lazy_logging:warn", 42}, "warn key test {}", i);
  }
  CHECK(logs.contains("warn key test 0"));
  CHECK_FALSE(logs.contains("warn key test 1"));
}
