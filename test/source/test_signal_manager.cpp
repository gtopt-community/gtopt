/**
 * @file      test_signal_manager.cpp
 * @brief     Unit tests for the signal manager and ProcessControl
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The pure parts (signal decisions, ProcessControl, ActiveClock) run in
 * the test process.  Everything that blocks signals or starts the
 * dispatcher runs in a fork()ed child, so the test process keeps its own
 * dispositions; the child reports through its exit status.  Those cases
 * are skipped under ThreadSanitizer (it kills a child that starts threads
 * after a multi-threaded fork).
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/exit_code.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/temp_registry.hpp>
#include <gtopt/work_pool_diagnostics.hpp>
#include <pthread.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

#ifdef __SANITIZE_THREAD__
constexpr bool k_tsan = true;
#elifdef __has_feature
#  if __has_feature(thread_sanitizer)
constexpr bool k_tsan = true;
#  else
constexpr bool k_tsan = false;
#  endif
#else
constexpr bool k_tsan = false;
#endif

/// Run @p body in a fork()ed child and return its exit status (or
/// 128 + signal when it was killed).  The child never returns to doctest.
template<typename F>
int run_in_child(F&& body)
{
  const pid_t pid = ::fork();
  if (pid == 0) {
    int code = 99;
    try {
      code = std::forward<F>(body)();
    } catch (...) {
      code = 98;
    }
    ::_exit(code);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {}
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return WEXITSTATUS(status);
}

/// The state letter of process @p pid from /proc (R, S, T, ...), or '?'.
/// Raw syscalls only: it runs in forked children.
char proc_state(pid_t pid)
{
  std::array<char, 64> path {};
  std::ignore =
      std::format_to_n(path.data(), path.size() - 1, "/proc/{}/stat", pid);
  const int fd =
      ::open(path.data(),  // NOLINT(cppcoreguidelines-pro-type-vararg)
             O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return '?';
  }
  std::array<char, 512> buf {};
  const auto n = ::read(fd, buf.data(), buf.size() - 1);
  std::ignore = ::close(fd);
  if (n <= 0) {
    return '?';
  }
  // `buf` is zero-filled and at most size-1 bytes were read: the text is
  // NUL-terminated (no length cast needed).
  const std::string_view text {buf.data()};
  const auto close_paren = text.rfind(')');
  if (close_paren == std::string_view::npos || close_paren + 2 >= text.size()) {
    return '?';
  }
  return text[close_paren + 2];
}

/// Poll @p pred for up to 5 s.
template<typename P>
bool wait_for(const P& pred)
{
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds {5};
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  return pred();
}

bool blocked_in_this_thread(int sig)
{
  sigset_t cur;
  std::ignore = ::sigemptyset(&cur);
  std::ignore = ::pthread_sigmask(SIG_BLOCK, nullptr, &cur);
  return ::sigismember(&cur, sig) == 1;
}

/// Async-signal-safe sleep for forked children: `nanosleep`, restarted
/// on EINTR (`usleep` takes less than one second only, per POSIX).
void sleep_in_child(std::chrono::nanoseconds d) noexcept
{
  const auto secs = std::chrono::floor<std::chrono::duration<std::time_t>>(d);
  const auto nsecs =
      std::chrono::duration_cast<std::chrono::duration<long, std::nano>>(
          d - secs);
  timespec req {
      .tv_sec = secs.count(),
      .tv_nsec = nsecs.count(),
  };
  timespec rem {};
  while (::nanosleep(&req, &rem) != 0 && errno == EINTR) {
    req = rem;
  }
}

/// Whether every bit of @p bits is set in @p flags (POSIX int flags).
[[nodiscard]] bool has_bits(int flags, int bits) noexcept
{
  return (flags & bits) == bits;  // NOLINT(bugprone-signed-bitwise): POSIX
}

/// The disposition of @p sig is the plain handler @p handler.
[[nodiscard]] bool disposition_is(int sig, void (*handler)(int)) noexcept
{
  struct sigaction sa {};
  if (::sigaction(sig, nullptr, &sa) != 0) {
    return false;
  }
  return !has_bits(sa.sa_flags, SA_SIGINFO) && sa.sa_handler == handler;
}

/// SIG_DFL / SIG_IGN (the glibc macros are C-style casts).
[[nodiscard]] auto sig_dfl() noexcept -> void (*)(int)
{
  return SIG_DFL;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast)
}
[[nodiscard]] auto sig_ign() noexcept -> void (*)(int)
{
  return SIG_IGN;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast)
}

/// A spdlog sink whose write never returns (a paused `| less`, a stuck
/// NFS log file).
class BlockedSink final : public spdlog::sinks::base_sink<std::mutex>
{
protected:
  void sink_it_(const spdlog::details::log_msg& /*msg*/) override
  {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::hours {1});
    }
  }
  void flush_() override {}
};

[[noreturn]] void child_exit(int code)
{
  ::_exit(code);
}

}  // namespace

TEST_CASE("exit codes form one table")  // NOLINT
{
  CHECK(exit_code::success == 0);
  CHECK(exit_code::non_optimal == 1);
  CHECK(exit_code::usage == 2);
  CHECK(exit_code::input_error == 2);
  CHECK(exit_code::internal_error == 3);
  CHECK(exit_code::stopped == 4);
  CHECK(exit_code::stopped_incomplete == 5);
  CHECK(exit_code::forced_exit == 6);
  CHECK(exit_code::output_failure == 7);
  // None collides with the shell's 128+N of a signal death.
  CHECK(exit_code::solver_failure < 128);
}

TEST_CASE("exit code table: unique names, value order, mirrors")  // NOLINT
{
  for (std::size_t i = 0; i < exit_code_table.size(); ++i) {
    const auto& row = exit_code_table.at(i);
    CAPTURE(row.name);
    CHECK_FALSE(row.meaning.empty());
    CHECK(exit_code_info(row.name).has_value());
    for (std::size_t j = i + 1; j < exit_code_table.size(); ++j) {
      CHECK(row.name != exit_code_table.at(j).name);
      CHECK(exit_status(row.code) <= exit_status(exit_code_table.at(j).code));
    }
  }
  CHECK(exit_code_table.size() == 10);
  CHECK(exit_code_info("stopped").has_value());
  CHECK(exit_status(
            exit_code_info("stopped").value_or(exit_code_table.front()).code)
        == exit_code::stopped);
  CHECK_FALSE(exit_code_info("bogus").has_value());
}

TEST_CASE("decide_signal_action counts repeated stop signals")  // NOLINT
{
  constexpr auto g = SignalHandling::graceful;

  SUBCASE("SIGTERM: graceful, fast, then forced exit")
  {
    SignalCounters c;
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::graceful_stop);
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::fast_stop);
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::force_exit);
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::force_exit);
  }

  SUBCASE("SIGINT: graceful, then forced exit")
  {
    SignalCounters c;
    CHECK(decide_signal_action(SIGINT, c, g) == SignalAction::graceful_stop);
    CHECK(decide_signal_action(SIGINT, c, g) == SignalAction::force_exit);
  }

  SUBCASE("SIGINT after a SIGTERM exits at once")
  {
    SignalCounters c;
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::graceful_stop);
    CHECK(decide_signal_action(SIGINT, c, g) == SignalAction::force_exit);
  }

  SUBCASE("SIGHUP counts like SIGTERM")
  {
    SignalCounters c;
    CHECK(decide_signal_action(SIGHUP, c, g) == SignalAction::graceful_stop);
    CHECK(decide_signal_action(SIGTERM, c, g) == SignalAction::fast_stop);
  }

  SUBCASE("checkpoint, status, job control, ignored")
  {
    SignalCounters c;
    CHECK(decide_signal_action(SIGUSR1, c, g) == SignalAction::checkpoint);
    CHECK(decide_signal_action(SIGUSR2, c, g) == SignalAction::status);
    CHECK(decide_signal_action(SIGTSTP, c, g) == SignalAction::suspend);
    CHECK(decide_signal_action(SIGCONT, c, g) == SignalAction::resumed);
    CHECK(decide_signal_action(SIGALRM, c, g) == SignalAction::ignore);
    CHECK(decide_signal_action(SIGXFSZ, c, g) == SignalAction::ignore);
    CHECK(c.stop_signals == 0);
  }

  SUBCASE("os mode re-raises with the default action, keeps job control")
  {
    SignalCounters c;
    constexpr auto os = SignalHandling::os;
    CHECK(decide_signal_action(SIGTERM, c, os)
          == SignalAction::reraise_default);
    CHECK(decide_signal_action(SIGINT, c, os) == SignalAction::reraise_default);
    CHECK(decide_signal_action(SIGUSR1, c, os)
          == SignalAction::reraise_default);
    CHECK(decide_signal_action(SIGTSTP, c, os) == SignalAction::suspend);
    CHECK(decide_signal_action(SIGCONT, c, os) == SignalAction::resumed);
  }
}

TEST_CASE("signal_name")  // NOLINT
{
  CHECK(signal_name(SIGTERM) == "SIGTERM");
  CHECK(signal_name(SIGINT) == "SIGINT");
  CHECK(signal_name(SIGTSTP) == "SIGTSTP");
  CHECK(signal_name(SIGSEGV) == "SIGSEGV");
  CHECK(signal_name(64) == "signal 64");
}

TEST_CASE("SignalManager::mode_from_args_and_env")  // NOLINT
{
  using V = std::vector<std::string>;
  platform::unset_env("GTOPT_SIGNAL_HANDLING");
  CHECK(SignalManager::mode_from_args_and_env(V {"case.json"})
        == SignalHandling::graceful);
  CHECK(SignalManager::mode_from_args_and_env(
            V {"--signal-handling", "os", "case.json"})
        == SignalHandling::os);
  CHECK(SignalManager::mode_from_args_and_env(V {"--signal-handling=os"})
        == SignalHandling::os);
  CHECK(
      SignalManager::mode_from_args_and_env(V {"--signal-handling", "graceful"})
      == SignalHandling::graceful);

  platform::set_env("GTOPT_SIGNAL_HANDLING", "os");
  CHECK(SignalManager::mode_from_args_and_env(V {}) == SignalHandling::os);
  // The command line wins over the environment.
  CHECK(
      SignalManager::mode_from_args_and_env(V {"--signal-handling", "graceful"})
      == SignalHandling::graceful);
  platform::unset_env("GTOPT_SIGNAL_HANDLING");
}

TEST_CASE("ProcessControl stop, checkpoint and reporters")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  SUBCASE("stop escalates and keeps the first source")
  {
    CHECK_FALSE(pc.stop_requested());
    CHECK(pc.request_stop(StopLevel::graceful, "SIGTERM")
          == StopLevel::graceful);
    CHECK(pc.stop_requested());
    CHECK_FALSE(pc.fast_stop_requested());
    CHECK(pc.request_stop(StopLevel::fast, "SIGINT") == StopLevel::fast);
    CHECK(pc.fast_stop_requested());
    // Never de-escalates.
    CHECK(pc.request_stop(StopLevel::graceful, "x") == StopLevel::fast);
    CHECK(pc.stop_source() == "SIGTERM");
  }

  SUBCASE("a checkpoint request is taken once")
  {
    CHECK_FALSE(pc.take_checkpoint());
    pc.request_checkpoint();
    pc.request_checkpoint();
    CHECK(pc.checkpoint_generation() == 2);
    CHECK(pc.take_checkpoint());
    CHECK_FALSE(pc.take_checkpoint());
  }

  SUBCASE("status reporters are scoped")
  {
    CHECK(pc.collect_status().empty());
    {
      const auto h1 = pc.add_status_reporter([] { return std::string {"a"}; });
      auto h2 = pc.add_status_reporter([] { return std::string {"b"}; });
      CHECK(pc.collect_status() == std::vector<std::string> {"a", "b"});
      h2.reset();
      CHECK(pc.collect_status() == std::vector<std::string> {"a"});
      const auto h3 = std::move(h2);  // NOLINT(bugprone-use-after-move)
      CHECK_FALSE(h3.active());
    }
    CHECK(pc.collect_status().empty());
  }

  SUBCASE("a throwing reporter does not escape")
  {
    const auto h = pc.add_status_reporter(
        [] -> std::string { throw std::runtime_error("boom"); });
    const auto lines = pc.collect_status();
    REQUIRE(lines.size() == 1);
    CHECK(lines.front().contains("boom"));
  }

  pc.reset_for_testing();
}

TEST_CASE("InterruptScope arms the solver interrupt word")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  SUBCASE("a stop without a scope does not interrupt solvers (SDDP)")
  {
    pc.request_stop(StopLevel::graceful, "test");
    CHECK_FALSE(solver_interrupt_armed());
    CHECK_FALSE(solver_interrupt_requested());
  }

  SUBCASE("a stop inside a scope interrupts")
  {
    {
      const ProcessControl::InterruptScope scope;
      CHECK(solver_interrupt_armed());
      CHECK_FALSE(solver_interrupt_requested());
      pc.request_stop(StopLevel::graceful, "test");
      CHECK(solver_interrupt_requested());
      CHECK(*solver_interrupt_word() != 0);
    }
    CHECK_FALSE(solver_interrupt_armed());
  }

  SUBCASE("a stop before the scope interrupts when it opens")
  {
    pc.request_stop(StopLevel::graceful, "test");
    const ProcessControl::InterruptScope scope;
    CHECK(solver_interrupt_requested());
  }

  pc.reset_for_testing();
  CHECK_FALSE(solver_interrupt_requested());
}

TEST_CASE("ActiveClock excludes suspended time by default")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  const auto t0 = ActiveClock::now();
  CHECK(pc.suspend_epoch() == 0);
  pc.record_suspension(std::chrono::hours {1});
  CHECK(pc.suspend_epoch() == 1);
  CHECK(pc.total_suspended() == std::chrono::hours {1});
  // The hour was recorded synthetically (no real time passed), so the
  // active time since t0 is steady time minus one hour: negative, and
  // clamped to 0 so a time limit never sees a negative duration.
  {
    const double active = ActiveClock::seconds_since(t0);
    CHECK(active >= 0.0);
    CHECK(active < 1.0);
  }
  // The raw active clock did move back by the hour.
  CHECK(std::chrono::duration<double>(t0 - ActiveClock::now()).count()
        > 3500.0);

  pc.set_time_limits_count_suspended(/*value=*/true);
  CHECK(pc.time_limits_count_suspended());
  // Counting suspended time: ActiveClock is plain steady time again.
  {
    const auto raw = std::chrono::steady_clock::now();
    const double diff =
        std::chrono::duration<double>(ActiveClock::now().time_since_epoch()
                                      - raw.time_since_epoch())
            .count();
    CHECK(diff >= 0.0);
    CHECK(diff < 1.0);
  }

  // Non-positive durations are not recorded.
  pc.record_suspension(std::chrono::seconds {0});
  CHECK(pc.suspend_epoch() == 1);
  pc.reset_for_testing();
}

TEST_CASE("StallTracker restarts after a suspension")  // NOLINT
{
  using namespace std::chrono_literals;
  StallTracker t;
  const auto t0 = std::chrono::steady_clock::now();
  CHECK_FALSE(t.resumed_since_last(0, t0));
  // First observation: completed moved from 0 to 10, which is progress.
  CHECK(t.observe(3, 10) == 0);
  // Same count with work pending: one interval without progress.
  CHECK(t.observe(3, 10) == 1);
  // Regular cadence, same epoch: no resume.
  CHECK_FALSE(t.resumed_since_last(0, t0 + 30s));
  // A recorded suspension (epoch changed).
  CHECK(t.resumed_since_last(1, t0 + 60s));
  t.restart(10);
  CHECK(t.intervals == 0);
  // The count starts over: the stop is not counted as a stall.
  CHECK(t.observe(3, 10) == 1);
  static_assert(StallTracker::max_gap == std::chrono::seconds {45});
  // A gap longer than max_gap (SIGSTOP from outside, not yet recorded).
  CHECK(t.resumed_since_last(1, t0 + 60s + StallTracker::max_gap + 1s));
}

TEST_CASE(
    "ReporterHandle::reset waits for a collect_status in flight")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  std::atomic<bool> entered {false};
  std::atomic<bool> finished {false};
  auto handle = pc.add_status_reporter(
      [&entered, &finished]
      {
        entered = true;
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        finished = true;
        return std::string {"slow"};
      });
  std::vector<std::string> lines;
  std::jthread caller {[&pc, &lines] { lines = pc.collect_status(); }};
  REQUIRE(wait_for([&entered] { return entered.load(); }));
  // The reporter is running on `caller`: reset() must not return before it
  // finished (its owner may be destroyed right after).
  handle.reset();
  CHECK(finished.load());
  CHECK_FALSE(handle.active());
  caller.join();
  CHECK(lines == std::vector<std::string> {"slow"});
  // Unregistered: never called again.
  CHECK(pc.collect_status().empty());
  pc.reset_for_testing();
}

TEST_CASE("stop hold for testing without the environment")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  CHECK_FALSE(pc.stop_hold_for_testing().has_value());
  pc.set_stop_hold_for_testing(std::chrono::milliseconds {30});
  CHECK(pc.stop_hold_for_testing() == std::chrono::milliseconds {30});
  const auto t0 = std::chrono::steady_clock::now();
  stop_hold_for_testing();
  CHECK(std::chrono::steady_clock::now() - t0
        >= std::chrono::milliseconds {30});
  pc.reset_for_testing();
  CHECK_FALSE(pc.stop_hold_for_testing().has_value());
}

TEST_CASE("request_stop(none) records nothing")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  CHECK(pc.request_stop(StopLevel::none, "x") == StopLevel::none);
  CHECK_FALSE(pc.stop_requested());
  CHECK(pc.stop_source().empty());
  pc.reset_for_testing();
}

TEST_CASE("stop-signal counter saturates")  // NOLINT
{
  SignalCounters c;
  for (int i = 0; i < 1000; ++i) {
    std::ignore = decide_signal_action(SIGTERM, c, SignalHandling::graceful);
  }
  CHECK(c.stop_signals == SignalCounters::max_stop_signals);
  CHECK(decide_signal_action(SIGTERM, c, SignalHandling::graceful)
        == SignalAction::force_exit);
  CHECK(decide_signal_action(SIGINT, c, SignalHandling::graceful)
        == SignalAction::force_exit);
}

TEST_CASE("mode pre-scan uses the option parser's names")  // NOLINT
{
  using V = std::vector<std::string>;
  gtopt::platform::unset_env("GTOPT_SIGNAL_HANDLING");
  // Case-insensitive like the parser: `OS` is `os`, not graceful.
  CHECK(SignalManager::mode_from_args_and_env(V {"--signal-handling", "OS"})
        == SignalHandling::os);
  // Unknown: start graceful, the parser reports the error.
  CHECK(SignalManager::mode_from_args_and_env(V {"--signal-handling=bogus"})
        == SignalHandling::graceful);
}

TEST_CASE("final_exit_status: output failure only overrides success")  // NOLINT
{
  CHECK(final_exit_status(exit_code::success, /*output_ok=*/true)
        == exit_code::success);
  CHECK(final_exit_status(exit_code::success, /*output_ok=*/false)
        == exit_code::output_failure);
  for (const int rc : {exit_code::non_optimal,
                       exit_code::input_error,
                       exit_code::internal_error,
                       exit_code::stopped,
                       exit_code::stopped_incomplete,
                       exit_code::forced_exit})
  {
    CAPTURE(rc);
    CHECK(final_exit_status(rc, /*output_ok=*/false) == rc);
    CHECK(final_exit_status(rc, /*output_ok=*/true) == rc);
  }
  static_assert(final_exit_status(exit_code::success, /*output_ok=*/false)
                == exit_code::output_failure);
}

TEST_CASE("solver interrupt word is cleared after the solve")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  SUBCASE("the last InterruptScope closing clears it")
  {
    {
      const ProcessControl::InterruptScope outer;
      {
        const ProcessControl::InterruptScope inner;
        pc.request_stop(StopLevel::graceful, "test");
        CHECK(solver_interrupt_requested());
      }
      // One scope still open: still raised.
      CHECK(solver_interrupt_requested());
    }
    CHECK_FALSE(solver_interrupt_requested());
    CHECK_FALSE(solver_interrupt_armed());
    // A later solve of the process is not aborted, the stop stays.
    CHECK(pc.stop_requested());
  }

  SUBCASE("graceful: cleared when the interrupted solve returns")
  {
    const ProcessControl::InterruptScope scope;
    pc.request_stop(StopLevel::graceful, "test");
    {
      const ProcessControl::InterruptibleSolve solve;
      CHECK(pc.interruptible_solves_in_flight() == 1);
      CHECK(solver_interrupt_requested());
    }
    CHECK(pc.interruptible_solves_in_flight() == 0);
    CHECK_FALSE(solver_interrupt_requested());
    // A new solve under the same stop is interrupted again.
    {
      const ProcessControl::InterruptibleSolve next;
      CHECK(solver_interrupt_requested());
    }
    CHECK_FALSE(solver_interrupt_requested());
  }

  SUBCASE("fast: the word stays raised for the follow-up LPs")
  {
    const ProcessControl::InterruptScope scope;
    pc.request_stop(StopLevel::fast, "test");
    {
      const ProcessControl::InterruptibleSolve solve;
    }
    CHECK(solver_interrupt_requested());
    CHECK_FALSE(pc.settle_interrupt_for_followup());
    CHECK(solver_interrupt_requested());
  }

  SUBCASE("settle waits for the sibling solves in flight")
  {
    const ProcessControl::InterruptScope scope;
    pc.request_stop(StopLevel::graceful, "test");
    std::atomic<bool> started {false};
    std::atomic<bool> sibling_done {false};
    std::jthread sibling {
        [&started, &sibling_done]
        {
          const ProcessControl::InterruptibleSolve solve;
          started = true;
          std::this_thread::sleep_for(std::chrono::milliseconds {150});
          sibling_done = true;
        }};
    REQUIRE(wait_for([&started] { return started.load(); }));
    CHECK(solver_interrupt_requested());
    CHECK(pc.settle_interrupt_for_followup());
    CHECK(sibling_done.load());
    CHECK(pc.interruptible_solves_in_flight() == 0);
    CHECK_FALSE(solver_interrupt_requested());
  }

  SUBCASE("outside a scope a solve is neither counted nor interrupted")
  {
    pc.request_stop(StopLevel::graceful, "test");
    const ProcessControl::InterruptibleSolve solve;
    CHECK(pc.interruptible_solves_in_flight() == 0);
    CHECK_FALSE(solver_interrupt_requested());
  }

  SUBCASE("a stop from another thread reaches an open scope")
  {
    const ProcessControl::InterruptScope scope;
    std::jthread api {[&pc] { pc.request_stop(StopLevel::graceful, "api"); }};
    api.join();
    CHECK(solver_interrupt_requested());
    CHECK(pc.stop_source() == "api");
  }

  pc.reset_for_testing();
  CHECK_FALSE(solver_interrupt_requested());
}

TEST_CASE("ActiveClock is a distinct clock type")  // NOLINT
{
  static_assert(std::chrono::is_clock_v<ActiveClock>);
  static_assert(!std::is_convertible_v<ActiveClock::time_point,
                                       std::chrono::steady_clock::time_point>);
  static_assert(!std::is_convertible_v<std::chrono::steady_clock::time_point,
                                       ActiveClock::time_point>);
  CHECK_FALSE(ActiveClock::is_steady);
}

TEST_CASE("ActiveClock stands still during an open suspension")  // NOLINT
{
  using namespace std::chrono_literals;
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  using SC = std::chrono::steady_clock;

  const auto t = SC::now();
  CHECK_FALSE(pc.suspension_open());
  pc.begin_suspension(t);
  CHECK(pc.suspension_open());
  // Right after the resume, before the SIGCONT is recorded: the two hours
  // away are not elapsed time.
  CHECK(pc.active_since_epoch(t + 2h) == t.time_since_epoch());
  {
    const auto a = ActiveClock::now();
    std::this_thread::sleep_for(5ms);
    CHECK(ActiveClock::now() == a);
  }
  // Recording closes it; the clock continues from the same point.
  pc.record_suspension(2h);
  CHECK_FALSE(pc.suspension_open());
  CHECK(pc.active_since_epoch(t + 2h) == t.time_since_epoch());
  CHECK(pc.active_since_epoch(t + 2h + 1s) == t.time_since_epoch() + 1s);
  CHECK(pc.suspend_epoch() == 1);

  // A suspension closed with nothing to record (stop discarded).
  pc.begin_suspension(t + 3h);
  pc.record_suspension(SC::duration::zero());
  CHECK_FALSE(pc.suspension_open());
  CHECK(pc.suspend_epoch() == 1);
  pc.reset_for_testing();
}

TEST_CASE("SuspensionEstimator accounts stops and ages out gaps")  // NOLINT
{
  using namespace std::chrono_literals;
  using detail::SuspensionEstimator;
  using SC = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds poll {250};
  const SC::time_point t0 {std::chrono::hours {100}};

  SUBCASE("known path: SIGTSTP then SIGCONT")
  {
    SuspensionEstimator e;
    e.on_suspend(t0);
    CHECK(e.suspend_open());
    const auto away = e.on_resume(t0 + 30s, t0, poll);
    REQUIRE(away.has_value());
    CHECK(away.value_or(0s) == 30s);
    CHECK_FALSE(e.suspend_open());
  }

  SUBCASE("SIGCONT without a stop records nothing")
  {
    SuspensionEstimator e;
    e.on_wake(t0 + poll, t0, poll);
    CHECK_FALSE(e.on_resume(t0 + poll, t0, poll).has_value());
  }

  SUBCASE("external SIGSTOP: the gap of the late wake-up")
  {
    SuspensionEstimator e;
    // Stopped 20 s; the wake-up after the resume is a timeout.
    const auto wake = t0 + poll + 20s;
    e.on_wake(wake, t0, poll);
    CHECK(e.unaccounted_gap() == 20s);
    // The queued SIGCONT arrives one poll later.
    const auto cont = wake + poll;
    e.on_wake(cont, wake, poll);
    const auto away = e.on_resume(cont, wake, poll);
    REQUIRE(away.has_value());
    CHECK(away.value_or(0s) == 20s);
    // Double SIGCONT: nothing more.
    CHECK_FALSE(e.on_resume(cont + poll, cont, poll).has_value());
  }

  SUBCASE("an old gap (CPU starvation) is not booked at a later SIGCONT")
  {
    SuspensionEstimator e;
    const auto stall = t0 + poll + 5s;
    e.on_wake(stall, t0, poll);
    CHECK(e.unaccounted_gap() == 5s);
    // Regular wake-ups for a while: the gap ages out.
    auto last = stall;
    for (int i = 0; i < 40; ++i) {
      const auto next = last + poll;
      e.on_wake(next, last, poll);
      last = next;
    }
    CHECK(e.unaccounted_gap() == SC::duration::zero());
    const auto cont = last + poll;
    e.on_wake(cont, last, poll);
    CHECK_FALSE(e.on_resume(cont, last, poll).has_value());
  }

  SUBCASE("two recent gaps keep the larger")
  {
    SuspensionEstimator e;
    const auto w1 = t0 + poll + 8s;
    e.on_wake(w1, t0, poll);
    // A second gap while the first is still recent (within 2 polls + 1 s
    // of it): both may belong to the stop whose SIGCONT is queued.
    const auto w2 = w1 + poll + 1100ms;
    e.on_wake(w2, w1, poll);
    CHECK(e.unaccounted_gap() == 8s);
    // A gap after the first aged out replaces it.
    const auto w3 = w2 + poll + 3s;
    e.on_wake(w3, w2, poll);
    CHECK(e.unaccounted_gap() == 3s);
  }

  SUBCASE("a discarded SIGTSTP is forgotten")
  {
    SuspensionEstimator e;
    e.on_suspend(t0);
    e.cancel_suspend();
    CHECK_FALSE(e.suspend_open());
    CHECK_FALSE(e.on_resume(t0 + poll, t0, poll).has_value());
  }
}

TEST_CASE("SignalManager in a forked child")  // NOLINT
{
  if (k_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }

  SUBCASE("threads created after blocking inherit the mask")
  {
    const int rc = run_in_child(
        []
        {
          SignalManager::block_handled_signals();
          std::atomic<bool> ok {false};
          std::thread th {[&ok]
                          {
                            ok = blocked_in_this_thread(SIGTERM)
                                && blocked_in_this_thread(SIGINT)
                                && blocked_in_this_thread(SIGUSR1)
                                && blocked_in_this_thread(SIGTSTP);
                          }};
          th.join();
          struct sigaction pipe {};
          std::ignore = ::sigaction(SIGPIPE, nullptr, &pipe);
          const bool pipe_ignored = pipe.sa_handler == sig_ign();
          return ok && pipe_ignored ? 0 : 1;
        });
    CHECK(rc == 0);
  }

  SUBCASE("a signal ignored at startup stays ignored (nohup)")
  {
    const int rc = run_in_child(
        []
        {
          std::ignore = ::signal(SIGHUP, sig_ign());
          SignalManager::block_handled_signals();
          const auto handled = SignalManager::handled_signals();
          const bool has_hup =
              std::ranges::find(handled, SIGHUP) != handled.end();
          const bool has_term =
              std::ranges::find(handled, SIGTERM) != handled.end();
          return !has_hup && has_term && !blocked_in_this_thread(SIGHUP) ? 0
                                                                         : 1;
        });
    CHECK(rc == 0);
  }

  SUBCASE("a fork child gets the defaults back")
  {
    const int rc = run_in_child(
        []
        {
          SignalManager::block_handled_signals();
          // The pthread_atfork child handler resets the grandchild.
          return run_in_child(
              []
              {
                struct sigaction pipe {};
                std::ignore = ::sigaction(SIGPIPE, nullptr, &pipe);
                const bool pipe_default = pipe.sa_handler == sig_dfl();
                return !blocked_in_this_thread(SIGTERM)
                        && !blocked_in_this_thread(SIGINT) && pipe_default
                    ? 0
                    : 1;
              });
        });
    CHECK(rc == 0);
  }

  SUBCASE("spawn attributes reset the mask once the manager blocked")
  {
    const SignalManager::SpawnAttr before;
    CHECK(before.get() == nullptr);  // no manager in the test process
    const int rc = run_in_child(
        []
        {
          SignalManager::block_handled_signals();
          const SignalManager::SpawnAttr attr;
          if (attr.get() == nullptr) {
            return 1;
          }
          short flags = 0;
          std::ignore = ::posix_spawnattr_getflags(attr.get(), &flags);
          return has_bits(flags, POSIX_SPAWN_SETSIGMASK)
                  && has_bits(flags, POSIX_SPAWN_SETSIGDEF)
              ? 0
              : 2;
        });
    CHECK(rc == 0);
  }

  SUBCASE("SIGTERM x3: graceful, fast, forced exit")
  {
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .mode = SignalHandling::graceful,
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          auto& pc = ProcessControl::instance();
          std::ignore = ::kill(::getpid(), SIGTERM);
          if (!wait_for([&]
                        { return pc.stop_level() == StopLevel::graceful; })) {
            return 10;
          }
          if (pc.stop_source() != "SIGTERM") {
            return 11;
          }
          std::ignore = ::kill(::getpid(), SIGTERM);
          if (!wait_for([&] { return pc.fast_stop_requested(); })) {
            return 12;
          }
          std::ignore = ::kill(::getpid(), SIGTERM);
          // The dispatcher calls exit_fn(6) from its thread.
          std::this_thread::sleep_for(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == exit_code::forced_exit);
  }

  SUBCASE("forced exit runs the exit cleanup first ")
  {
    // A tracked temporary (a staging file of the write-out) must not
    // survive the forced exit: `_exit` runs no atexit handler, so the
    // dispatcher calls the registered cleanup right before it.
    const auto dir = gtopt::test::unique_test_dir("sigmgr_exit_cleanup");
    const auto tmp = dir / ".part.parquet.tmp";
    const auto dir_tmp = dir / "gtopt_cascade_1_abcdef";
    const int rc = run_in_child(
        [&]
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::set_exit_cleanup(&temp_registry::cleanup_all_noexcept);
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          std::ofstream(tmp) << "partial";
          if (!std::filesystem::exists(tmp)) {
            return 20;
          }
          std::filesystem::create_directories(dir_tmp / "sub");
          temp_registry::track(tmp);
          temp_registry::track(dir_tmp, temp_registry::TempKind::directory);
          std::ignore = ::kill(::getpid(), SIGINT);
          if (!wait_for(
                  [] { return ProcessControl::instance().stop_requested(); }))
          {
            return 10;
          }
          std::ignore = ::kill(::getpid(), SIGINT);
          std::this_thread::sleep_for(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == exit_code::forced_exit);
    CHECK_FALSE(std::filesystem::exists(tmp));
    CHECK_FALSE(std::filesystem::exists(dir_tmp));
    std::filesystem::remove_all(dir);
  }

  SUBCASE("SIGINT x2: graceful, then forced exit")
  {
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          std::ignore = ::kill(::getpid(), SIGINT);
          if (!wait_for(
                  [] { return ProcessControl::instance().stop_requested(); }))
          {
            return 10;
          }
          std::ignore = ::kill(::getpid(), SIGINT);
          std::this_thread::sleep_for(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == exit_code::forced_exit);
  }

  SUBCASE("SIGUSR1 checkpoint, SIGUSR2 status and SIGALRM are harmless")
  {
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          auto& pc = ProcessControl::instance();
          std::atomic<int> calls {0};
          const auto h = pc.add_status_reporter(
              [&calls]
              {
                ++calls;
                return std::string {"status"};
              });
          std::ignore = ::kill(::getpid(), SIGUSR1);
          if (!wait_for([&] { return pc.checkpoint_generation() == 1; })) {
            return 10;
          }
          std::ignore = ::kill(::getpid(), SIGUSR2);
          if (!wait_for([&] { return calls.load() == 1; })) {
            return 11;
          }
          std::ignore = ::kill(::getpid(), SIGALRM);
          std::ignore = ::kill(::getpid(), SIGXFSZ);
          std::this_thread::sleep_for(std::chrono::milliseconds {200});
          SignalManager::shutdown();
          return pc.stop_requested() ? 12 : 0;
        });
    CHECK(rc == 0);
  }

  SUBCASE("os mode: SIGTERM keeps its default action")
  {
    const int rc = run_in_child(
        []
        {
          SignalManager::start(SignalManager::Config {
              .mode = SignalHandling::os,
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          std::ignore = ::kill(::getpid(), SIGTERM);
          std::this_thread::sleep_for(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == 128 + SIGTERM);
  }

  SUBCASE("SIGSTOP + SIGCONT records the suspension")
  {
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          // A helper process stops us for ~1.5 s, then continues us.
          const pid_t me = ::getpid();
          const pid_t helper = ::fork();
          if (helper == 0) {
            std::ignore = ::kill(me, SIGSTOP);
            sleep_in_child(std::chrono::milliseconds {1500});
            std::ignore = ::kill(me, SIGCONT);
            ::_exit(0);
          }
          int st = 0;
          std::ignore = ::waitpid(helper, &st, 0);
          auto& pc = ProcessControl::instance();
          if (!wait_for([&] { return pc.suspend_epoch() == 1; })) {
            return 10;
          }
          const double s =
              std::chrono::duration<double>(pc.total_suspended()).count();
          SignalManager::shutdown();
          return s > 1.0 && s < 10.0 ? 0 : 11;
        });
    CHECK(rc == 0);
  }

  SUBCASE("SIGSTOP right after start() is still accounted")
  {
    // Regression (flaky under load): the dispatcher took its first tick
    // when its thread first ran, so a stop that landed before the new
    // thread got a CPU left no gap and the SIGCONT booked nothing.  The
    // helper is forked BEFORE start() and stops us the moment start()
    // returns, which is the window that used to be missed.
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          std::array<int, 2> go {-1, -1};
          if (::pipe(go.data()) != 0) {
            return 30;
          }
          const pid_t me = ::getpid();
          const pid_t helper = ::fork();
          if (helper == 0) {
            std::ignore = ::close(go[1]);
            char byte = 0;
            if (::read(go[0], &byte, 1) != 1) {
              ::_exit(2);
            }
            std::ignore = ::kill(me, SIGSTOP);
            sleep_in_child(std::chrono::milliseconds {1500});
            std::ignore = ::kill(me, SIGCONT);
            ::_exit(0);
          }
          std::ignore = ::close(go[0]);
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          const char byte = 1;
          std::ignore = ::write(go[1], &byte, 1);
          std::ignore = ::close(go[1]);
          int st = 0;
          std::ignore = ::waitpid(helper, &st, 0);
          if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            return 31;
          }
          auto& pc = ProcessControl::instance();
          if (!wait_for([&] { return pc.suspend_epoch() == 1; })) {
            return 32;
          }
          const double s =
              std::chrono::duration<double>(pc.total_suspended()).count();
          SignalManager::shutdown();
          return s > 1.0 && s < 10.0 ? 0 : 33;
        });
    CHECK(rc == 0);
  }

  SUBCASE("SIGTSTP stops an orphaned process group (SIGSTOP fallback)")
  {
    const int rc = run_in_child(
        []
        {
          // A session of its own: no process outside it can resume the
          // group, so the kernel discards SIGTSTP for it.
          if (::setsid() < 0) {
            return 20;
          }
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          const pid_t me = ::getpid();
          const pid_t helper = ::fork();
          if (helper == 0) {
            std::ignore = ::kill(me, SIGTSTP);
            char state = '?';
            for (int i = 0; i < 100 && state != 'T'; ++i) {
              sleep_in_child(std::chrono::milliseconds {20});
              state = proc_state(me);
            }
            sleep_in_child(std::chrono::milliseconds {1200});
            std::ignore = ::kill(me, SIGCONT);
            ::_exit(state == 'T' ? 0 : 1);
          }
          int st = 0;
          std::ignore = ::waitpid(helper, &st, 0);
          if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            return 21;  // never stopped
          }
          auto& pc = ProcessControl::instance();
          if (!wait_for([&] { return pc.suspend_epoch() == 1; })) {
            return 22;
          }
          const double s =
              std::chrono::duration<double>(pc.total_suspended()).count();
          SignalManager::shutdown();
          return s > 1.0 && s < 10.0 ? 0 : 23;
        });
    CHECK(rc == 0);
  }

  SUBCASE("a thread that unblocks SIGTERM forwards it to the dispatcher")
  {
    const int rc = run_in_child(
        []
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          std::atomic<bool> ready {false};
          std::atomic<bool> done {false};
          std::thread rogue {
              [&ready, &done]
              {
                // A third-party thread with its own mask.
                sigset_t term;
                std::ignore = ::sigemptyset(&term);
                std::ignore = ::sigaddset(&term, SIGTERM);
                std::ignore = ::pthread_sigmask(SIG_UNBLOCK, &term, nullptr);
                ready = true;
                while (!done) {
                  std::this_thread::sleep_for(std::chrono::milliseconds {5});
                }
              }};
          if (!wait_for([&ready] { return ready.load(); })) {
            return 10;
          }
          // Directed at the unblocking thread: without the forwarding
          // handler the default action would kill the process.
          // NOLINTNEXTLINE(bugprone-bad-signal-to-kill-thread): forwarded
          std::ignore = ::pthread_kill(rogue.native_handle(), SIGTERM);
          const bool graceful = wait_for(
              []
              {
                return ProcessControl::instance().stop_level()
                    == StopLevel::graceful;
              });
          done = true;
          rogue.join();
          SignalManager::shutdown();
          return graceful ? 0 : 11;
        });
    CHECK(rc == 0);
  }

  SUBCASE("restore_defaults after shutdown gives SIGTERM back")
  {
    const int rc = run_in_child(
        []
        {
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          if (SignalManager::restore_defaults()) {
            return 10;  // must refuse while the dispatcher runs
          }
          SignalManager::shutdown();
          if (!SignalManager::restore_defaults()) {
            return 11;
          }
          if (blocked_in_this_thread(SIGTERM)
              || blocked_in_this_thread(SIGUSR2)) {
            return 12;
          }
          if (!disposition_is(SIGTERM, sig_dfl())
              || !disposition_is(SIGINT, sig_dfl())
              || !disposition_is(SIGUSR1, sig_ign())
              || !disposition_is(SIGUSR2, sig_ign())
              || !disposition_is(SIGPIPE, sig_ign()))
          {
            return 13;
          }
          // A late status poll is harmless ...
          std::ignore = ::kill(::getpid(), SIGUSR2);
          sleep_in_child(std::chrono::milliseconds {50});
          // ... a SIGTERM during the teardown takes its default action.
          std::ignore = ::kill(::getpid(), SIGTERM);
          sleep_in_child(std::chrono::seconds {5});
          return 14;
        });
    CHECK(rc == 128 + SIGTERM);
  }

  SUBCASE("set_mode(os) on a running dispatcher: SIGINT default action")
  {
    const int rc = run_in_child(
        []
        {
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          SignalManager::set_mode(SignalHandling::os);
          std::ignore = ::kill(::getpid(), SIGINT);
          sleep_in_child(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == 128 + SIGINT);
  }

  SUBCASE("forced exit does not wait for a blocked log sink")
  {
    const int rc = run_in_child(
        []
        {
          spdlog::set_default_logger(std::make_shared<spdlog::logger>(
              "blocked", std::make_shared<BlockedSink>()));
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .crash_reporters = false,
              .exit_fn = &child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          // The first SIGINT's warning blocks the log relay forever.
          std::ignore = ::kill(::getpid(), SIGINT);
          if (!wait_for(
                  [] { return ProcessControl::instance().stop_requested(); }))
          {
            return 10;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds {100});
          // The dispatcher is still free to take the second one.
          std::ignore = ::kill(::getpid(), SIGINT);
          sleep_in_child(std::chrono::seconds {5});
          return 13;
        });
    CHECK(rc == exit_code::forced_exit);
  }
}

TEST_CASE("sigtimedwait_polling takes a pending blocked signal")  // NOLINT
{
  // The macOS dispatcher's wait (Darwin has no sigtimedwait), on a
  // thread-directed SIGUSR2 blocked in this thread only.
  sigset_t one {};
  std::ignore = ::sigemptyset(&one);
  std::ignore = ::sigaddset(&one, SIGUSR2);
  sigset_t old {};
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &one, &old) == 0);

  SUBCASE("a pending signal is returned at once")
  {
    REQUIRE(::pthread_kill(::pthread_self(), SIGUSR2) == 0);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(detail::sigtimedwait_polling(one, std::chrono::seconds {5})
          == SIGUSR2);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds {2});
    sigset_t pending {};
    REQUIRE(::sigpending(&pending) == 0);
    CHECK(::sigismember(&pending, SIGUSR2) == 0);  // consumed
  }

  SUBCASE("nothing pending: -1 / EAGAIN after the timeout")
  {
    const auto t0 = std::chrono::steady_clock::now();
    errno = 0;
    CHECK(detail::sigtimedwait_polling(one, std::chrono::milliseconds {30})
          == -1);
    CHECK(errno == EAGAIN);
    CHECK(std::chrono::steady_clock::now() - t0
          >= std::chrono::milliseconds {30});
  }

  SUBCASE("a signal outside the set is left pending")
  {
    sigset_t two = one;
    std::ignore = ::sigaddset(&two, SIGURG);
    REQUIRE(::pthread_sigmask(SIG_BLOCK, &two, nullptr) == 0);
    REQUIRE(::pthread_kill(::pthread_self(), SIGURG) == 0);
    CHECK(detail::sigtimedwait_polling(one, std::chrono::milliseconds {20})
          == -1);
    sigset_t pending {};
    REQUIRE(::sigpending(&pending) == 0);
    CHECK(::sigismember(&pending, SIGURG) == 1);
    sigset_t urg {};
    std::ignore = ::sigemptyset(&urg);
    std::ignore = ::sigaddset(&urg, SIGURG);
    int got = 0;
    CHECK(::sigwait(&urg, &got) == 0);  // drain it before unblocking
    CHECK(got == SIGURG);
  }

  REQUIRE(::pthread_sigmask(SIG_SETMASK, &old, nullptr) == 0);
}
