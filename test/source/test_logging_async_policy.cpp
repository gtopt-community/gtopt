// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_logging_async_policy.cpp
 * @brief     --log-async-policy: names and mapping, bounded synchronous
 *            flush with no-wait mode, ordering, logger swaps
 * (the never-block / never-crash cases are in
 *            test_logging_robust.cpp)
 * @date      2026-12-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The flood tests stall the ONE async worker inside a gated sink, fill
 * the process-wide queue (`log_async_queue_size` slots) and check what
 * each policy keeps.  The loggers under test are never the default
 * logger unless a test says so; the doctest listener in `main.cpp`
 * restores the test logger, the default policy and drops the retired
 * loggers before the next test.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/main_options.hpp>
#include <spdlog/async.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/basic_file_sink.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Records every message it receives; `sink_it_` waits until the gate
/// is open, which stalls the async worker (and so fills the queue).
class LogPolicyGateSink final : public spdlog::sinks::base_sink<std::mutex>
{
public:
  explicit LogPolicyGateSink(bool open)
      : m_open_(open)
  {
  }

  void open_gate()
  {
    {
      const std::scoped_lock lock(m_gate_mutex_);
      m_open_ = true;
    }
    m_gate_cv_.notify_all();
  }

  [[nodiscard]] std::vector<std::string> lines(
      spdlog::level::level_enum level) const
  {
    const std::scoped_lock lock(m_record_mutex_);
    std::vector<std::string> out;
    for (const auto& [lvl, text] : m_records_) {
      if (lvl == level) {
        out.push_back(text);
      }
    }
    return out;
  }

  [[nodiscard]] std::size_t count(spdlog::level::level_enum level) const
  {
    return lines(level).size();
  }

protected:
  void sink_it_(const spdlog::details::log_msg& msg) override
  {
    {
      std::unique_lock lock(m_gate_mutex_);
      m_gate_cv_.wait(lock, [this] { return m_open_; });
    }
    const std::scoped_lock lock(m_record_mutex_);
    m_records_.emplace_back(
        msg.level, std::string(msg.payload.data(), msg.payload.size()));
  }

  void flush_() override {}

private:
  std::mutex m_gate_mutex_;
  std::condition_variable m_gate_cv_;
  bool m_open_;
  mutable std::mutex m_record_mutex_;
  std::vector<std::pair<spdlog::level::level_enum, std::string>> m_records_;
};

/// A `GtoptAsyncLogger` over one gated sink, every level enabled.
[[nodiscard]] std::shared_ptr<GtoptAsyncLogger> log_policy_make_logger(
    const std::shared_ptr<LogPolicyGateSink>& sink, LogAsyncPolicy policy)
{
  auto logger = std::make_shared<GtoptAsyncLogger>(
      "log_policy_test", std::vector<spdlog::sink_ptr> {sink}, policy);
  logger->set_level(spdlog::level::trace);
  return logger;
}

/// Wait (bounded) until the async queue is full or @p done is set.
void log_policy_wait_queue_full(const std::atomic<bool>& done)
{
  const auto pool = spdlog::thread_pool();
  REQUIRE(pool);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds {60};
  while (!done.load() && pool->queue_size() < log_async_queue_size
         && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {2});
  }
}

/// Lines produced by one flood: `total` lines, a warning every `stride`.
struct LogPolicyFlood
{
  int total {100000};
  int stride {1000};

  [[nodiscard]] int warnings() const { return total / stride; }

  void run(spdlog::logger& logger, int producer = 0) const
  {
    for (int i = 0; i < total; ++i) {
      if (i % stride == stride - 1) {
        logger.warn("flood-warn p{} i{}", producer, i);
      } else {
        logger.info("flood-info p{} i{}", producer, i);
      }
    }
  }
};

[[nodiscard]] std::string log_policy_read_file(
    const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::size_t log_policy_count(std::string_view text,
                                           std::string_view needle)
{
  std::size_t n = 0;
  for (auto pos = text.find(needle); pos != std::string_view::npos;
       pos = text.find(needle, pos + needle.size()))
  {
    ++n;
  }
  return n;
}

/// Parse @p args with the gtopt CLI description.
[[nodiscard]] MainOptions log_policy_parse_cli(
    const std::vector<std::string>& args)
{
  const auto desc = make_options_description();
  po::variables_map vm;
  po::store(po::command_line_parser(args).options(desc), vm);
  po::notify(vm);
  return parse_main_options(vm, {});
}

}  // namespace

TEST_CASE("log async policy - names, parsing and overflow mapping")  // NOLINT
{
  SUBCASE("every policy round-trips through its name")
  {
    for (const auto policy : {LogAsyncPolicy::nonblocking,
                              LogAsyncPolicy::block,
                              LogAsyncPolicy::overrun_oldest,
                              LogAsyncPolicy::sync})
    {
      const auto name = log_async_policy_name(policy);
      CHECK(parse_log_async_policy(name) == policy);
      CHECK(log_async_policy_choices().contains(name));
    }
  }

  SUBCASE("unknown names are rejected")
  {
    CHECK_FALSE(parse_log_async_policy("").has_value());
    CHECK_FALSE(parse_log_async_policy("Block").has_value());
    CHECK_FALSE(parse_log_async_policy("discard_new").has_value());
    CHECK_FALSE(parse_log_async_policy("overrun").has_value());
  }

  SUBCASE("the default never blocks")
  {
    CHECK(default_log_async_policy == LogAsyncPolicy::nonblocking);
    CHECK(log_async_worker_threads == 1);
    CHECK(log_async_queue_size >= 8192);
  }

  SUBCASE("nonblocking: no level ever waits on the queue")
  {
    using spdlog::async_overflow_policy;
    using spdlog::level::level_enum;
    // warn+ is posted the same way, after a bounded wait for room
    // (GtoptAsyncLogger::post_priority_), else written to stderr.
    for (const auto lvl : {level_enum::trace,
                           level_enum::debug,
                           level_enum::info,
                           level_enum::warn,
                           level_enum::err,
                           level_enum::critical})
    {
      CHECK(log_async_overflow_for(LogAsyncPolicy::nonblocking, lvl)
            == async_overflow_policy::discard_new);
    }
  }

  SUBCASE("block, overrun_oldest and sync are level-independent")
  {
    using spdlog::async_overflow_policy;
    using spdlog::level::level_enum;
    for (const auto lvl : {level_enum::debug,
                           level_enum::info,
                           level_enum::warn,
                           level_enum::critical})
    {
      CHECK(log_async_overflow_for(LogAsyncPolicy::block, lvl)
            == async_overflow_policy::block);
      CHECK(log_async_overflow_for(LogAsyncPolicy::overrun_oldest, lvl)
            == async_overflow_policy::overrun_oldest);
      CHECK(log_async_overflow_for(LogAsyncPolicy::sync, lvl)
            == async_overflow_policy::block);
    }
  }
}

TEST_CASE("log async policy - option parsing and resolution")  // NOLINT
{
  SUBCASE("--log-async-policy reaches MainOptions")
  {
    const auto unset = log_policy_parse_cli({});
    CHECK_FALSE(unset.log_async_policy.has_value());
    const auto set =
        log_policy_parse_cli({"--log-async-policy", "overrun_oldest"});
    CHECK(set.log_async_policy.value_or("") == "overrun_oldest");
  }

  SUBCASE("unset resolves to the default")
  {
    const auto policy = resolve_log_async_policy(MainOptions {});
    REQUIRE(policy.has_value());
    CHECK(*policy == default_log_async_policy);
  }

  SUBCASE("an explicit policy is honoured")
  {
    MainOptions opts;
    opts.log_async_policy = "block";
    CHECK(resolve_log_async_policy(opts).value_or(LogAsyncPolicy::sync)
          == LogAsyncPolicy::block);
    opts.log_async_policy = "overrun_oldest";
    CHECK(resolve_log_async_policy(opts).value_or(LogAsyncPolicy::sync)
          == LogAsyncPolicy::overrun_oldest);
  }

  SUBCASE("an unknown policy is an error naming the choices")
  {
    MainOptions opts;
    opts.log_async_policy = "bogus";
    const auto policy = resolve_log_async_policy(opts);
    REQUIRE_FALSE(policy.has_value());
    CHECK(policy.error().contains("bogus"));
    CHECK(policy.error().contains("nonblocking"));
  }

  SUBCASE("--no-async-logger and --trace-log force sync")
  {
    MainOptions no_async;
    no_async.log_async_policy = "block";
    no_async.async_logger = false;
    CHECK(resolve_log_async_policy(no_async).value_or(LogAsyncPolicy::block)
          == LogAsyncPolicy::sync);

    MainOptions trace;
    trace.trace_log = std::string {};
    CHECK(resolve_log_async_policy(trace).value_or(LogAsyncPolicy::block)
          == LogAsyncPolicy::sync);

    const auto cli = log_policy_parse_cli(
        {"--no-async-logger", "--log-async-policy", "nonblocking"});
    CHECK(resolve_log_async_policy(cli).value_or(LogAsyncPolicy::block)
          == LogAsyncPolicy::sync);
  }
}

TEST_CASE("log async policy - factory and default-logger swaps")  // NOLINT
{
  const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/true);

  SUBCASE("sync builds a plain synchronous logger")
  {
    const auto logger =
        make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::debug);
    CHECK(logger->name() == log_sync_logger_name);
    CHECK(logger->level() == spdlog::level::debug);
    CHECK(dynamic_cast<GtoptAsyncLogger*>(logger.get()) == nullptr);
    CHECK(logger_async_policy(logger.get()) == LogAsyncPolicy::sync);
  }

  SUBCASE("async policies build a GtoptAsyncLogger with that policy")
  {
    for (const auto policy : {LogAsyncPolicy::nonblocking,
                              LogAsyncPolicy::block,
                              LogAsyncPolicy::overrun_oldest})
    {
      const auto logger =
          make_gtopt_logger({sink}, policy, spdlog::level::info);
      CHECK(logger->name() == log_async_logger_name);
      const auto* front = dynamic_cast<GtoptAsyncLogger*>(logger.get());
      REQUIRE(front != nullptr);
      CHECK(front->policy() == policy);
      CHECK(logger_async_policy(logger.get()) == policy);
      // warn and above share one inner logger, below warn the other
      CHECK(front->route(spdlog::level::info)
            == front->route(spdlog::level::debug));
      CHECK(front->route(spdlog::level::warn)
            == front->route(spdlog::level::critical));
      CHECK(front->route(spdlog::level::info)
            != front->route(spdlog::level::warn));
    }
  }

  SUBCASE("a foreign spdlog async_logger counts as overrun_oldest")
  {
    REQUIRE(ensure_log_thread_pool());
    const auto foreign = std::make_shared<spdlog::async_logger>(
        "foreign", sink, spdlog::thread_pool());
    CHECK(logger_async_policy(foreign.get()) == LogAsyncPolicy::overrun_oldest);
    CHECK_FALSE(logger_async_policy(nullptr).has_value());
  }

  SUBCASE("clone keeps the policy, level and flush level")
  {
    const auto logger = std::make_shared<GtoptAsyncLogger>(
        "orig", std::vector<spdlog::sink_ptr> {sink}, LogAsyncPolicy::block);
    logger->set_level(spdlog::level::warn);
    logger->flush_on(spdlog::level::err);
    const auto copy = logger->clone("copy");
    CHECK(copy->name() == "copy");
    CHECK(copy->level() == spdlog::level::warn);
    CHECK(copy->flush_level() == spdlog::level::err);
    CHECK(logger_async_policy(copy.get()) == LogAsyncPolicy::block);
  }

  SUBCASE("apply_log_async_policy switches async <-> sync, idempotent")
  {
    apply_log_async_policy(LogAsyncPolicy::nonblocking);
    CHECK(log_async_policy() == LogAsyncPolicy::nonblocking);
    const auto* first = spdlog::default_logger_raw();
    CHECK(logger_async_policy(first) == LogAsyncPolicy::nonblocking);
    apply_log_async_policy(LogAsyncPolicy::nonblocking);
    CHECK(spdlog::default_logger_raw() == first);  // no rebuild

    apply_log_async_policy(LogAsyncPolicy::block);
    CHECK(logger_async_policy(spdlog::default_logger_raw())
          == LogAsyncPolicy::block);

    apply_log_async_policy(LogAsyncPolicy::sync);
    CHECK(log_async_policy() == LogAsyncPolicy::sync);
    CHECK(logger_async_policy(spdlog::default_logger_raw())
          == LogAsyncPolicy::sync);
    CHECK(spdlog::default_logger_raw()->name() == log_sync_logger_name);
  }

  SUBCASE("install_default_logger keeps the replaced logger alive")
  {
    auto old_logger =
        make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::info);
    const std::weak_ptr<spdlog::logger> watch = old_logger;
    install_default_logger(old_logger);
    old_logger.reset();
    install_default_logger(
        make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::info));
    // A thread holding the old raw pointer may still be logging.
    CHECK_FALSE(watch.expired());
    release_retired_loggers();
    CHECK(watch.expired());
  }

  SUBCASE("the retired ring is bounded")
  {
    auto first =
        make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::info);
    const std::weak_ptr<spdlog::logger> watch = first;
    install_default_logger(first);
    first.reset();
    for (int i = 0; i < 40; ++i) {
      install_default_logger(
          make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::info));
    }
    CHECK(watch.expired());
  }
}

TEST_CASE("log async policy - block keeps every line")  // NOLINT
{
  const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/false);
  const auto logger = log_policy_make_logger(sink, LogAsyncPolicy::block);
  const auto dropped_before = log_dropped_messages();
  const LogPolicyFlood flood;

  std::atomic<bool> done {false};
  std::thread producer {[&]
                        {
                          flood.run(*logger);
                          done.store(true);
                        }};
  log_policy_wait_queue_full(done);
  sink->open_gate();
  producer.join();
  REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {60}));

  CHECK(static_cast<int>(sink->count(spdlog::level::warn)) == flood.warnings());
  CHECK(static_cast<int>(sink->count(spdlog::level::info))
        == flood.total - flood.warnings());
  CHECK(log_dropped_messages() == dropped_before);
}

TEST_CASE("log async policy - overrun_oldest can evict warnings")  // NOLINT
{
  // The legacy policy, still selectable: documents why it is not the
  // default.  The worker stays stalled for the whole flood.
  const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/false);
  const auto logger =
      log_policy_make_logger(sink, LogAsyncPolicy::overrun_oldest);
  const auto dropped_before = log_dropped_messages();
  const LogPolicyFlood flood;

  flood.run(*logger);  // never blocks
  sink->open_gate();
  REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {60}));

  const auto dropped = log_dropped_messages() - dropped_before;
  CHECK(dropped > 0);
  CHECK(static_cast<int>(sink->count(spdlog::level::warn)) < flood.warnings());
  CHECK(report_log_health().dropped >= dropped);
}

TEST_CASE("log async policy - flush_logger_and_wait is bounded")  // NOLINT
{
  SUBCASE("a stalled worker: times out, then no-wait mode")
  {
    const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/false);
    const auto logger =
        log_policy_make_logger(sink, LogAsyncPolicy::nonblocking);
    const auto timeouts_before = log_health().flush_timeouts;
    logger->info("stalled-line");
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(
        flush_logger_and_wait(*logger, std::chrono::milliseconds {200}));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds {10});
    CHECK(log_flush_no_wait_mode());
    CHECK(log_health().flush_timeouts == timeouts_before + 1);

    // No-wait mode: a long timeout returns at once, not counted again.
    const auto t1 = std::chrono::steady_clock::now();
    CHECK_FALSE(flush_logger_and_wait(*logger, std::chrono::seconds {30}));
    CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::seconds {2});
    CHECK(log_health().flush_timeouts == timeouts_before + 1);

    // The sink recovers: a later flush notices and waits again.
    sink->open_gate();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {60};
    bool flushed = false;
    while (!flushed && std::chrono::steady_clock::now() < deadline) {
      flushed = flush_logger_and_wait(*logger, std::chrono::seconds {5});
      if (!flushed) {
        std::this_thread::sleep_for(std::chrono::milliseconds {10});
      }
    }
    CHECK(flushed);
    CHECK_FALSE(log_flush_no_wait_mode());
    CHECK(sink->count(spdlog::level::info) == 1);
  }

  SUBCASE("a full queue: never posts into it, times out")
  {
    const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/false);
    const auto logger =
        log_policy_make_logger(sink, LogAsyncPolicy::overrun_oldest);
    for (std::size_t i = 0; i < log_async_queue_size + 16; ++i) {
      logger->info("fill");
    }
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(
        flush_logger_and_wait(*logger, std::chrono::milliseconds {200}));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds {10});
    sink->open_gate();
    // Leave no-wait mode for the next subcase (the listener does it
    // between test cases).
    reset_log_flush_no_wait_mode();
    CHECK(flush_logger_and_wait(*logger, std::chrono::seconds {60}));
  }

  SUBCASE("a synchronous logger flushes in place")
  {
    const auto logger =
        make_gtopt_logger({std::make_shared<LogPolicyGateSink>(/*open=*/true)},
                          LogAsyncPolicy::sync,
                          spdlog::level::info);
    CHECK(flush_logger_and_wait(*logger, std::chrono::milliseconds {1}));
  }
}

TEST_CASE("log async policy - lines stay in order")  // NOLINT
{
  // One worker thread: two consecutive lines of one producer are never
  // swapped (they could be with two workers).
  const auto sink = std::make_shared<LogPolicyGateSink>(/*open=*/true);
  const auto logger = log_policy_make_logger(sink, LogAsyncPolicy::block);
  constexpr int n = 20000;
  for (int i = 0; i < n; ++i) {
    if (i % 7 == 0) {
      logger->warn("ordered {}", i);
    } else {
      logger->info("ordered {}", i);
    }
  }
  REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {60}));
  auto infos = sink->lines(spdlog::level::info);
  auto warns = sink->lines(spdlog::level::warn);
  CHECK(static_cast<int>(infos.size() + warns.size()) == n);
  int expected_info = 1;
  for (const auto& line : infos) {
    if (expected_info % 7 == 0) {
      ++expected_info;
    }
    CHECK(line == std::format("ordered {}", expected_info));
    ++expected_info;
  }
  int expected_warn = 0;
  for (const auto& line : warns) {
    CHECK(line == std::format("ordered {}", expected_warn));
    expected_warn += 7;
  }
}

TEST_CASE("log async policy - log file complete after flush")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_async_policy_file");
  const auto path = dir / "gtopt_1.log";
  constexpr int n = 5000;

  SUBCASE("flush_logger_and_wait: no polling needed")
  {
    for (const auto policy : {LogAsyncPolicy::nonblocking,
                              LogAsyncPolicy::block,
                              LogAsyncPolicy::overrun_oldest})
    {
      const auto logger = make_gtopt_logger(
          {std::make_shared<spdlog::sinks::basic_file_sink_mt>(
              path.string(), /*truncate=*/true)},
          policy,
          spdlog::level::info);
      for (int i = 0; i < n; ++i) {
        logger->info("file-line {}", i);
      }
      logger->error("file-last-line");
      REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {30}));
      const auto text = log_policy_read_file(path);
      CHECK(log_policy_count(text, "file-line ") == n);
      CHECK(text.contains("file-last-line"));
    }
  }

  SUBCASE("flush_default_logger_best_effort waits for the worker")
  {
    // The call every exit path makes (normal, error, exception, abort).
    install_default_logger(
        make_gtopt_logger({std::make_shared<spdlog::sinks::basic_file_sink_mt>(
                              path.string(), /*truncate=*/true)},
                          LogAsyncPolicy::nonblocking,
                          spdlog::level::info));
    configure_log_flush(0.0);  // no periodic flusher, no flush_on(warn)
    for (int i = 0; i < n; ++i) {
      SPDLOG_INFO("default-line {}", i);
    }
    SPDLOG_CRITICAL("default-last-line");
    flush_default_logger_best_effort();
    const auto text = log_policy_read_file(path);
    CHECK(log_policy_count(text, "default-line ") == n);
    CHECK(text.contains("default-last-line"));
  }

  SUBCASE("switch_to_sync_default_logger loses nothing queued")
  {
    install_default_logger(
        make_gtopt_logger({std::make_shared<spdlog::sinks::basic_file_sink_mt>(
                              path.string(), /*truncate=*/true)},
                          LogAsyncPolicy::nonblocking,
                          spdlog::level::info));
    configure_log_flush(0.0);
    for (int i = 0; i < n; ++i) {
      SPDLOG_INFO("before-switch {}", i);
    }
    switch_to_sync_default_logger();
    CHECK(logger_async_policy(spdlog::default_logger_raw())
          == LogAsyncPolicy::sync);
    SPDLOG_INFO("after-switch");
    spdlog::default_logger_raw()->flush();
    const auto text = log_policy_read_file(path);
    CHECK(log_policy_count(text, "before-switch ") == n);
    CHECK(text.contains("after-switch"));
    // order: everything queued before the switch precedes the new line
    CHECK(text.rfind("before-switch") < text.find("after-switch"));
  }

  SUBCASE("flush_on(warn) through the front logger reaches the file")
  {
    const auto logger =
        make_gtopt_logger({std::make_shared<spdlog::sinks::basic_file_sink_mt>(
                              path.string(), /*truncate=*/true)},
                          LogAsyncPolicy::nonblocking,
                          spdlog::level::info);
    logger->flush_on(spdlog::level::warn);
    logger->info("flush-on-info");
    logger->warn("flush-on-warn");
    // No explicit flush: poll for the backend's flush of the warning.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {10};
    std::string text;
    while (std::chrono::steady_clock::now() < deadline) {
      text = log_policy_read_file(path);
      if (text.contains("flush-on-warn")) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {10});
    }
    CHECK(text.contains("flush-on-info"));
    CHECK(text.contains("flush-on-warn"));
  }

  // Close the file sinks before the directory goes (Windows).
  spdlog::set_default_logger(std::make_shared<spdlog::logger>("log_policy_x"));
  release_retired_loggers();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
