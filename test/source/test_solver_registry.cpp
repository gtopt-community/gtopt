/**
 * @file      test_solver_registry.hpp
 * @brief     Unit tests for SolverRegistry and classify_error_exit_code
 * @date      2026-03-27
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_registry.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#  include <sys/prctl.h>
#endif

#include "config_test_helpers.hpp"
#include "log_capture.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// ─── post-fork logger contract (regression guard) ───────────────────────────
//
// `validate_solver_subprocess` forks a child to test-create each plugin's
// backend.  A failing backend ctor logs via `spdlog::error` (log_and_throw)
// before throwing.  The post-fork logger reset MUST leave a valid default
// logger: a previous version called `spdlog::drop_all()` AFTER
// `set_default_logger()`, which nulled the default → the next `spdlog::*()`
// dereferenced null (should_log() on a null logger, si_addr 0x40) and the
// child SIGSEGV'd on every run that validated an unavailable plugin, dumping
// a ~1 GB core each time while the parent test silently passed.
TEST_CASE(
    "SolverRegistry::reset_default_logger_after_fork keeps a valid "
    "default logger")  // NOLINT
{
  using namespace gtopt;

  auto saved = spdlog::default_logger();  // restore afterwards for other tests

  SolverRegistry::reset_default_logger_after_fork();

  // The default logger must be non-null (this is the post-condition that the
  // mis-ordered drop_all() used to violate)...
  CHECK(spdlog::default_logger_raw() != nullptr);

  // ...and logging through it must not crash — this is the exact call
  // (spdlog::error → should_log) that faulted in the fork child.
  spdlog::error("{}", std::string {"reset_default_logger_after_fork guard"});
  CHECK(spdlog::default_logger_raw() != nullptr);  // still valid after logging

  // Idempotent: a second call is also safe and keeps a valid default.
  SolverRegistry::reset_default_logger_after_fork();
  CHECK(spdlog::default_logger_raw() != nullptr);

  spdlog::set_default_logger(std::move(saved));
}

// ─── validation-probe orphan hardening ───────────────────────────────────────
//
// 23 validation children were once found hung for 20 h in futex_wait,
// orphaned (PPID 1) after the parent `gtopt --solvers` was killed.  The
// probe now (a) bounds the parent's wait and kills the child on timeout and
// (b) arms PR_SET_PDEATHSIG in the child.  These tests pin both helpers.

TEST_CASE(
    "SolverRegistry::wait_child_with_timeout reaps a fast child")  // NOLINT
{
  const pid_t pid = ::fork();
  REQUIRE(pid != -1);
  if (pid == 0) {
    ::_exit(7);
  }
  const auto status = SolverRegistry::wait_child_with_timeout(
      pid, std::chrono::milliseconds {1500});
  REQUIRE(status.has_value());
  // An lvalue: Darwin's W* macros take the address of their argument.
  const int st = status.value_or(0);
  CHECK(WIFEXITED(st));
  CHECK(WEXITSTATUS(st) == 7);
}

TEST_CASE(
    "SolverRegistry::wait_child_with_timeout kills a hung child")  // NOLINT
{
  const pid_t pid = ::fork();
  REQUIRE(pid != -1);
  if (pid == 0) {
    while (true) {
      ::pause();
    }
  }
  const auto t0 = std::chrono::steady_clock::now();
  const auto status = SolverRegistry::wait_child_with_timeout(
      pid, std::chrono::milliseconds {150});
  const auto elapsed = std::chrono::steady_clock::now() - t0;
  CHECK_FALSE(status.has_value());
  CHECK(elapsed >= std::chrono::milliseconds {150});
  CHECK(elapsed < std::chrono::seconds {2});
  // Killed AND reaped: no zombie left behind.
  errno = 0;
  CHECK(::kill(pid, 0) == -1);
  CHECK(errno == ESRCH);
}

// ─── Fork child vs. a console mutex held at fork() ────────
//
// `gtopt --solvers` hung for 5 days: the validation child blocked forever
// in `ansicolor_sink<console_mutex>::log`.  spdlog's console mutex is
// process-wide; a parent thread (an async-log worker writing to the
// console) held it when the main thread forked, so the child's copy stays
// locked with no thread to release it.  These tests recreate that state
// for real: a thread is parked INSIDE a `stderr_color_sink_mt` log call —
// `ansicolor_sink::log` runs the formatter under the console mutex — and
// the test forks while it is parked.

namespace
{

/// Formatter that parks the thread formatting the message "hold" until
/// released.  On a `stderr_color_sink_mt` that thread holds spdlog's
/// console mutex while parked (the formatter runs under it).
class ParkingFormatter final : public spdlog::formatter
{
public:
  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered {false};
    bool released {false};
  };

  explicit ParkingFormatter(std::shared_ptr<Gate> gate)
      : m_gate_(std::move(gate))
  {
  }

  void format(const spdlog::details::log_msg& msg,
              spdlog::memory_buf_t& dest) override
  {
    const std::string_view text {msg.payload.data(), msg.payload.size()};
    if (text == "hold") {
      std::unique_lock lock(m_gate_->mutex);
      m_gate_->entered = true;
      m_gate_->cv.notify_all();
      m_gate_->cv.wait(lock, [this] { return m_gate_->released; });
      return;  // prints nothing
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    dest.append(text.data(), text.data() + text.size());
    dest.push_back('\n');
  }

  [[nodiscard]] std::unique_ptr<spdlog::formatter> clone() const override
  {
    return std::make_unique<ParkingFormatter>(m_gate_);
  }

private:
  std::shared_ptr<Gate> m_gate_;
};

/// While alive, another thread holds spdlog's console mutex (parked in a
/// `stderr_color_sink_mt` log call): the parent's state at the fork of
/// that hang.  The mutex is reached through a real sink, so it is
/// the one every console sink of this process locks.
class ConsoleMutexHeld
{
public:
  ConsoleMutexHeld()
  {
    auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    sink->set_formatter(std::make_unique<ParkingFormatter>(m_gate_));
    m_logger_ =
        std::make_shared<spdlog::logger>("issue1219_holder", std::move(sink));
    m_thread_ = std::thread {[logger = m_logger_] { logger->error("hold"); }};
    std::unique_lock lock(m_gate_->mutex);
    m_gate_->cv.wait(lock, [this] { return m_gate_->entered; });
  }

  ~ConsoleMutexHeld()
  {
    {
      const std::scoped_lock lock(m_gate_->mutex);
      m_gate_->released = true;
    }
    m_gate_->cv.notify_all();
    m_thread_.join();
  }

  ConsoleMutexHeld(const ConsoleMutexHeld&) = delete;
  ConsoleMutexHeld(ConsoleMutexHeld&&) = delete;
  ConsoleMutexHeld& operator=(const ConsoleMutexHeld&) = delete;
  ConsoleMutexHeld& operator=(ConsoleMutexHeld&&) = delete;

private:
  std::shared_ptr<ParkingFormatter::Gate> m_gate_ {
      std::make_shared<ParkingFormatter::Gate>(),
  };
  std::shared_ptr<spdlog::logger> m_logger_;
  std::thread m_thread_;
};

/// A synchronous logger on a fresh `stderr_color_sink_mt`, like the
/// `--solvers` / `--version` logger of `gtopt_cli.cpp`.
[[nodiscard]] std::shared_ptr<spdlog::logger> make_console_logger(
    const std::string& name)
{
  return std::make_shared<spdlog::logger>(
      name, std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
}

/// In a fork child: send fd 2 to /dev/null (the child logs to it).
void silence_child_stderr() noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int fd = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    (void)::dup2(fd, 2);
    (void)::close(fd);
  }
}

/// Generous bound on a child that must finish (it needs milliseconds).
constexpr std::chrono::milliseconds child_must_finish {10'000};

/// Bound on a child expected to hang: the watchdog must kill it.
constexpr std::chrono::milliseconds child_expected_hung {300};

}  // namespace

TEST_CASE(
    "a fork child logging through the parent's console "
    "sink deadlocks, and the probe watchdog kills it")  // NOLINT
{
  // The hazard itself, unmitigated: no isolate_logging_after_fork().
  const auto logger = make_console_logger("issue1219_unmitigated");
  std::optional<int> status;
  {
    const ConsoleMutexHeld held;
    const pid_t pid = ::fork();
    REQUIRE(pid != -1);
    if (pid == 0) {
      silence_child_stderr();
      logger->error("blocks on the inherited console mutex");
      ::_exit(0);
    }
    status = SolverRegistry::wait_child_with_timeout(pid, child_expected_hung);
  }
  // Timed out (killed and reaped) — never a hang of the parent.
  CHECK_FALSE(status.has_value());
}

TEST_CASE(
    "isolate_logging_after_fork makes every reachable "
    "logger of the child safe while the console mutex is held")  // NOLINT
{
  const auto saved = spdlog::default_logger();

  // Every way the child can reach a logger the parent left on a console
  // sink: a retired default (`install_default_logger` keeps it alive),
  // the current default, and a registered named logger — each used
  // through a pointer taken BEFORE the fork.
  const auto retired = make_console_logger("issue1219_retired");
  install_default_logger(retired);
  const auto current = make_console_logger("issue1219_default");
  install_default_logger(current);
  const auto named = make_console_logger("issue1219_named");
  spdlog::register_logger(named);

  std::optional<int> status;
  {
    const ConsoleMutexHeld held;
    const pid_t pid = ::fork();
    REQUIRE(pid != -1);
    if (pid == 0) {
      silence_child_stderr();
      SolverRegistry::isolate_logging_after_fork();
      spdlog::error("through the new default");
      current->error("through the default at fork time");
      retired->error("through a retired default");
      named->error("through a registered logger");
      ::_exit(spdlog::default_logger_raw() != nullptr ? 0 : 1);
    }
    status = SolverRegistry::wait_child_with_timeout(pid, child_must_finish);
  }

  spdlog::drop("issue1219_named");
  install_default_logger(saved);

  REQUIRE(status.has_value());  // finished: did not block on the mutex
  const int st = status.value_or(-1);  // lvalue for Darwin's W* macros
  CHECK(WIFEXITED(st));
  CHECK(WEXITSTATUS(st) == 0);
}

TEST_CASE(
    "redirect_loggers_after_fork points every reachable logger at one "
    "sink")  // NOLINT
{
  // Runs in a fork child: in this process it would redirect the test
  // binary's own loggers for good.
  const auto saved = spdlog::default_logger();
  const auto retired = make_console_logger("issue1219_r_retired");
  install_default_logger(retired);
  const auto current = make_console_logger("issue1219_r_default");
  install_default_logger(current);
  const auto named = make_console_logger("issue1219_r_named");
  spdlog::register_logger(named);

  const pid_t pid = ::fork();
  REQUIRE(pid != -1);
  if (pid == 0) {
    silence_child_stderr();
    const auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_st>();
    redirect_loggers_after_fork(sink);
    redirect_loggers_after_fork(sink);  // idempotent
    redirect_loggers_after_fork(nullptr);  // no-op
    const auto only = [&sink](const std::shared_ptr<spdlog::logger>& l)
    { return l->sinks().size() == 1 && l->sinks().front() == sink; };
    const bool ok = only(retired) && only(current) && only(named);
    ::_exit(ok ? 0 : 1);
  }
  const auto status =
      SolverRegistry::wait_child_with_timeout(pid, child_must_finish);

  spdlog::drop("issue1219_r_named");
  install_default_logger(saved);

  REQUIRE(status.has_value());
  const int st = status.value_or(-1);  // lvalue for Darwin's W* macros
  CHECK(WIFEXITED(st));
  CHECK(WEXITSTATUS(st) == 0);
}

TEST_CASE(
    "isolate_logging_after_fork makes an async front logger of the "
    "parent write directly in the child")  // NOLINT
{
  // The default logger of a normal run is a `GtoptAsyncLogger`: its inner
  // loggers post to the thread-pool queue and keep their own copy of the
  // sinks.  A fork child has the queue but no worker, so a line logged
  // through a pointer taken before the fork was never written (and the
  // post blocks for good when a parent thread held the queue mutex at
  // fork() time, or under `block` once the queue is full).  After the
  // isolation such a logger must write on the calling thread, to fd 2.
  for (const auto policy :
       {
           LogAsyncPolicy::nonblocking,
           LogAsyncPolicy::block,
           LogAsyncPolicy::overrun_oldest,
       })
  {
    CAPTURE(log_async_policy_name(policy));
    const auto saved = spdlog::default_logger();
    const auto async_front = make_gtopt_logger(
        {
            std::make_shared<spdlog::sinks::stderr_color_sink_mt>(),
        },
        policy,
        spdlog::level::info);
    REQUIRE(dynamic_cast<GtoptAsyncLogger*>(async_front.get()) != nullptr);
    install_default_logger(async_front);

    std::array<int, 2> fds {
        -1,
        -1,
    };
    REQUIRE(::pipe(fds.data()) == 0);

    std::optional<int> status;
    {
      const ConsoleMutexHeld held;
      const pid_t pid = ::fork();
      REQUIRE(pid != -1);
      if (pid == 0) {
        (void)::close(fds[0]);
        (void)::dup2(fds[1], 2);  // the child's log goes to the pipe
        (void)::close(fds[1]);
        SolverRegistry::isolate_logging_after_fork();
        // info: below the level that takes the raw stderr fallback.
        async_front->info("async front info after fork");
        async_front->error("async front error after fork");
        async_front->flush();  // must not post to the dead queue
        const auto* front =
            dynamic_cast<const GtoptAsyncLogger*>(async_front.get());
        ::_exit(front != nullptr && front->writes_directly() ? 0 : 1);
      }
      (void)::close(fds[1]);
      status = SolverRegistry::wait_child_with_timeout(pid, child_must_finish);
    }

    // The child is gone (exited or killed), so the pipe has its EOF.
    std::string text;
    std::array<char, 512> buf {};
    while (true) {
      const auto n = ::read(fds[0], buf.data(), buf.size());
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        break;
      }
      text.append(buf.data(), static_cast<std::size_t>(n));
    }
    (void)::close(fds[0]);

    install_default_logger(saved);

    // The parent's logger is untouched: still on the queue.
    const auto* parent_front =
        dynamic_cast<const GtoptAsyncLogger*>(async_front.get());
    REQUIRE(parent_front != nullptr);
    CHECK_FALSE(parent_front->writes_directly());

    REQUIRE(status.has_value());  // finished: blocked on nothing
    const int st = status.value_or(-1);  // lvalue for Darwin's W* macros
    CHECK(WIFEXITED(st));
    CHECK(WEXITSTATUS(st) == 0);
    CHECK(text.contains("async front info after fork"));
    CHECK(text.contains("async front error after fork"));
  }
}

TEST_CASE("parse_solver_probe_timeout accepts positive seconds")  // NOLINT
{
  using std::chrono::milliseconds;
  CHECK(parse_solver_probe_timeout("30") == milliseconds {30'000});
  CHECK(parse_solver_probe_timeout("0.5") == milliseconds {500});
  CHECK(parse_solver_probe_timeout(" 2 ") == milliseconds {2'000});
  CHECK(parse_solver_probe_timeout("1e9")
        == SolverRegistry::max_validation_timeout);  // clamped
  for (const std::string_view bad :
       {"", " ", "0", "-1", "abc", "5s", "nan", "inf"})
  {
    CAPTURE(bad);
    CHECK_FALSE(parse_solver_probe_timeout(bad).has_value());
  }
}

TEST_CASE(
    "solver_probe_timeout_from_env reads GTOPT_SOLVER_PROBE_TIMEOUT")  // NOLINT
{
  const test::config::ScopedEnv env {
      std::string {k_solver_probe_timeout_env}.c_str(),
      std::nullopt,
  };
  CHECK(solver_probe_timeout_from_env()
        == SolverRegistry::default_validation_timeout);
  env.set("7");
  CHECK(solver_probe_timeout_from_env() == std::chrono::seconds {7});
  env.set("never");  // invalid: warns once, keeps the default
  CHECK(solver_probe_timeout_from_env()
        == SolverRegistry::default_validation_timeout);
}

TEST_CASE(
    "SolverRegistry::arm_child_parent_death_signal checks the parent "
    "pid")  // NOLINT
{
  const pid_t parent = ::getpid();
  for (const bool match : {true, false}) {
    const pid_t pid = ::fork();
    REQUIRE(pid != -1);
    if (pid == 0) {
      const bool ok = SolverRegistry::arm_child_parent_death_signal(
          match ? parent : parent + 1000000);
      ::_exit(ok ? 0 : 1);
    }
    const auto status = SolverRegistry::wait_child_with_timeout(
        pid, std::chrono::milliseconds {1500});
    REQUIRE(status.has_value());
    const int st = status.value_or(0);  // lvalue for Darwin's W* macros
    CHECK(WIFEXITED(st));
    CHECK(WEXITSTATUS(st) == (match ? 0 : 1));
  }
}

// PR_SET_PDEATHSIG / PR_SET_CHILD_SUBREAPER are Linux-only.
#ifdef __linux__
TEST_CASE(
    "SolverRegistry::arm_child_parent_death_signal kills the child "
    "when its parent dies")  // NOLINT
{
  // Become a child subreaper so the orphaned grandchild is reparented to
  // this test process (not init) and can be reaped/inspected here.
  int was_subreaper = 0;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  REQUIRE(::prctl(PR_GET_CHILD_SUBREAPER, &was_subreaper, 0, 0, 0) == 0);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  REQUIRE(::prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0);

  std::array<int, 2> pid_pipe {-1, -1};  // grandchild pid -> test
  std::array<int, 2> armed_pipe {-1, -1};  // grandchild armed -> middle
  REQUIRE(::pipe(pid_pipe.data()) == 0);
  REQUIRE(::pipe(armed_pipe.data()) == 0);

  const pid_t middle = ::fork();
  REQUIRE(middle != -1);
  if (middle == 0) {
    const pid_t me = ::getpid();
    const pid_t grandchild = ::fork();
    if (grandchild == 0) {
      if (!SolverRegistry::arm_child_parent_death_signal(me)) {
        ::_exit(4);
      }
      const pid_t self = ::getpid();
      // ``(void)`` does not silence warn_unused_result under
      // _FORTIFY_SOURCE (g++ Release builds): bind the results instead.
      [[maybe_unused]] const auto n_pid =
          ::write(pid_pipe[1], &self, sizeof(self));
      const char c = 1;
      [[maybe_unused]] const auto n_armed = ::write(armed_pipe[1], &c, 1);
      while (true) {
        ::pause();
      }
    }
    char c = 0;
    [[maybe_unused]] const auto n_read = ::read(armed_pipe[0], &c, 1);
    ::_exit(grandchild > 0 ? 0 : 1);  // parent dies -> PDEATHSIG fires
  }
  ::close(pid_pipe[1]);
  ::close(armed_pipe[0]);
  ::close(armed_pipe[1]);

  const auto mid_status = SolverRegistry::wait_child_with_timeout(
      middle, std::chrono::milliseconds {1500});
  CHECK(mid_status.has_value());

  pid_t grandchild = -1;
  const auto n = ::read(pid_pipe[0], &grandchild, sizeof(grandchild));
  ::close(pid_pipe[0]);
  REQUIRE(n == static_cast<ssize_t>(sizeof(grandchild)));

  const auto gc_status = SolverRegistry::wait_child_with_timeout(
      grandchild, std::chrono::milliseconds {1500});
  REQUIRE(gc_status.has_value());  // died on its own, not via the timeout
  const int gc_st = gc_status.value_or(0);  // lvalue for Darwin's W* macros
  CHECK(WIFSIGNALED(gc_st));
  CHECK(WTERMSIG(gc_st) == SIGKILL);

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  (void)::prctl(PR_SET_CHILD_SUBREAPER, was_subreaper, 0, 0, 0);
}

// ─── SolverRegistry singleton ───────────────────────────────────────────────
#endif  // __linux__

TEST_CASE("SolverRegistry instance returns same object")  // NOLINT
{
  using namespace gtopt;

  auto& reg1 = SolverRegistry::instance();
  auto& reg2 = SolverRegistry::instance();
  CHECK(&reg1 == &reg2);
}

TEST_CASE("SolverRegistry has at least one solver")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto solvers = reg.available_solvers();
  CHECK_FALSE(solvers.empty());
}

TEST_CASE("SolverRegistry has_solver for known solvers")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  // At least one of these should be available in the test environment
  const bool has_any = reg.has_solver("clp") || reg.has_solver("cbc")
      || reg.has_solver("highs") || reg.has_solver("cplex");
  CHECK(has_any);
}

TEST_CASE("SolverRegistry has_solver returns false for unknown")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  CHECK_FALSE(reg.has_solver("nonexistent_solver_xyz"));
}

TEST_CASE("SolverRegistry default_solver returns a valid name")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto name = reg.default_solver();
  CHECK_FALSE(name.empty());
  CHECK(reg.has_solver(name));
}

TEST_CASE(  // NOLINT
    "SolverRegistry default_solver treats an empty GTOPT_SOLVER as unset")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  std::string unset_choice;
  {
    const test::config::ScopedEnv solver {"GTOPT_SOLVER", std::nullopt};
    unset_choice = std::string {reg.default_solver()};
  }
  REQUIRE_FALSE(unset_choice.empty());

  const test::config::ScopedEnv solver {"GTOPT_SOLVER", std::string {}};
  const gtopt::test::LogCapture capture;
  CHECK(reg.default_solver() == unset_choice);
  // An empty name must not reach the "not available, falling back" path
  // (which first loads and probes every plugin).
  CHECK_FALSE(capture.contains("GTOPT_SOLVER=''"));
  CHECK_FALSE(capture.contains("not available"));
}

TEST_CASE("SolverRegistry create produces a backend")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto name = reg.default_solver();
  auto backend = reg.create(name);
  CHECK(backend != nullptr);
}

TEST_CASE("SolverRegistry create throws for unknown solver")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  CHECK_THROWS_AS((void)reg.create("nonexistent_solver_xyz"),
                  std::runtime_error);
}

TEST_CASE("SolverRegistry searched_directories is not empty")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  CHECK_FALSE(reg.searched_directories().empty());
}

TEST_CASE("SolverRegistry load_errors returns a vector")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  // May or may not have errors — just verify it's callable
  (void)reg.load_errors();
}

TEST_CASE(  // NOLINT
    "SolverRegistry discover_plugins with nonexistent dir is safe")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto dirs_before = reg.searched_directories().size();
  reg.discover_plugins("/tmp/nonexistent_plugin_dir_xyz_12345");
  CHECK(reg.searched_directories().size() == dirs_before + 1);
}

TEST_CASE(  // NOLINT
    "SolverRegistry load_plugin with nonexistent file returns false")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  CHECK_FALSE(reg.load_plugin("/tmp/nonexistent_plugin.so"));
  CHECK_FALSE(reg.load_errors().empty());
}

TEST_CASE("SolverRegistry supports_mip per backend")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();

  // Pure-LP backends report false; B&B-capable backends report true.
  if (reg.has_solver("clp")) {
    CHECK_FALSE(reg.supports_mip("clp"));
  }
  if (reg.has_solver("cbc")) {
    CHECK(reg.supports_mip("cbc"));
  }
  if (reg.has_solver("cplex")) {
    CHECK(reg.supports_mip("cplex"));
  }
  if (reg.has_solver("highs")) {
    CHECK(reg.supports_mip("highs"));
  }
  if (reg.has_solver("mindopt")) {
    // supports_mip() maps a license-failed create() to `false`, which is
    // indistinguishable from "LP-only".  Probe creation separately so a
    // transient MindOpt license failure skips instead of failing (see
    // solver_test_helpers.hpp).
    const bool created = solver_test::run_or_skip_license(
        [&] { std::ignore = reg.create("mindopt"); });
    if (created) {
      CHECK(reg.supports_mip("mindopt"));
    } else {
      MESSAGE("mindopt license unavailable — skipping supports_mip probe");
    }
  }

  CHECK_FALSE(reg.supports_mip("nonexistent_solver_xyz"));
}

TEST_CASE("SolverRegistry has_mip_solver returns true when MIP available")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();

  // The test environment ships at least one MIP-capable backend.
  CHECK(reg.has_mip_solver());
}

// ─── SolverRegistry additional coverage ────────────────────────────────────

TEST_CASE(  // NOLINT
    "SolverRegistry create all available solvers")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto solvers = reg.available_solvers();
  for (const auto& name : solvers) {
    CAPTURE(name);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          auto backend = reg.create(name);
          REQUIRE(backend != nullptr);
          // Exercise basic backend accessors
          CHECK_FALSE(backend->solver_name().empty());
          CHECK(backend->infinity() >= 1e20);
        });
    if (!ran) {
      MESSAGE("solver '" << name << "' license unavailable — skipping");
    }
  }
}

TEST_CASE(  // NOLINT
    "SolverRegistry load_plugin with non-so file returns false")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  // Create a temporary text file (not a shared library)
  const auto tmp_path = gtopt::test::unique_test_path("fake_plugin.so");
  {
    std::ofstream ofs(tmp_path);
    ofs << "not a shared library";
  }
  const auto errors_before = reg.load_errors().size();
  CHECK_FALSE(reg.load_plugin(tmp_path));
  CHECK(reg.load_errors().size() > errors_before);
  std::filesystem::remove(tmp_path);
}

TEST_CASE(  // NOLINT
    "SolverRegistry discover_plugins with empty dir adds to searched")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto tmp_dir = gtopt::test::unique_test_path("gtopt_empty_plugin_dir");
  std::filesystem::create_directories(tmp_dir);
  const auto dirs_before = reg.searched_directories().size();
  reg.discover_plugins(tmp_dir);
  CHECK(reg.searched_directories().size() == dirs_before + 1);
  std::filesystem::remove(tmp_dir);
}

TEST_CASE(  // NOLINT
    "SolverRegistry create throws with descriptive message")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  bool caught = false;
  try {
    (void)reg.create("totally_fake_solver_42");
  } catch (const std::runtime_error& ex) {
    caught = true;
    const std::string msg = ex.what();
    // Message should mention the requested solver name
    CHECK(msg.find("totally_fake_solver_42") != std::string::npos);
    // Message should mention available solvers
    CHECK(msg.find("Available") != std::string::npos);
  }
  CHECK(caught);
}

TEST_CASE(  // NOLINT
    "SolverRegistry default_solver is in available_solvers list")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto def = std::string(reg.default_solver());
  const auto solvers = reg.available_solvers();
  const bool found = std::ranges::find(solvers, def) != solvers.end();
  CHECK(found);
}

TEST_CASE(  // NOLINT
    "SolverRegistry available_solvers returns consistent results")
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  const auto solvers1 = reg.available_solvers();
  const auto solvers2 = reg.available_solvers();
  CHECK(solvers1 == solvers2);
}

// ─── classify_error_exit_code ───────────────────────────────────────────────

TEST_CASE("classify_error_exit_code input errors return 2")  // NOLINT
{
  using namespace gtopt;

  CHECK(classify_error_exit_code("File not found") == 2);
  CHECK(classify_error_exit_code("does not exist") == 2);
  CHECK(classify_error_exit_code("Cannot open file") == 2);
  CHECK(classify_error_exit_code("Failed to parse") == 2);
  CHECK(classify_error_exit_code("Invalid parameter") == 2);
  CHECK(classify_error_exit_code("JSON error") == 2);
}

TEST_CASE("classify_error_exit_code internal errors return 3")  // NOLINT
{
  using namespace gtopt;

  CHECK(classify_error_exit_code("Solver crashed") == 3);
  CHECK(classify_error_exit_code("Segmentation fault") == 3);
  CHECK(classify_error_exit_code("Unknown error") == 3);
  CHECK(classify_error_exit_code("") == 3);
}

// `SolverRegistry::create` used to hold its internal recursive mutex
// across the entire `plugin.create_fn()` call, which serialized the
// `PlanningLP` parallel LP build — every (scene, phase) cell funneled
// through one lock while its backend was constructed.  The refactor
// (source/solver_registry.cpp:443-501) releases the lock after the
// plugin lookup and only then calls `plugin.create_fn`.  This test
// pins the regression: N threads call `create()` simultaneously and
// every thread must get a non-null backend without deadlocking.  We
// don't measure parallelism here (CI boxes have variable core counts
// and plugin startup cost) — we test correctness of the lock release
// under concurrent load, which a regression would break via a
// deadlock if the wrong scope were re-acquired or a data race
// otherwise.
TEST_CASE(
    "SolverRegistry::create is thread-safe under parallel load")  // NOLINT
{
  using namespace gtopt;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();

  // The point is to exercise the parallel `create()` path; the identity
  // of the backend doesn't matter.  Prefer a license-free solver: a
  // licensed backend (MindOpt, Gurobi, ...) can refuse `create()` with a
  // license error under parallel load (nightly 2026-11-25: MindOpt
  // `MDOstartenv rc=-10` for 53 of 64 creates while the rest of ctest
  // ran at -j16), which says nothing about the registry's locking.
  const auto solvers = reg.available_solvers();
  REQUIRE_FALSE(solvers.empty());
  const auto pick = [&] -> std::string
  {
    for (const auto* name : {"clp", "highs", "cbc", "scip"}) {
      if (std::ranges::contains(solvers, std::string {name})) {
        return name;
      }
    }
    return solvers.front();
  };
  const auto solver_name = pick();
  CAPTURE(solver_name);

  constexpr int num_threads = 16;
  constexpr int creates_per_thread = 4;

  std::barrier start_gate(num_threads);
  std::vector<std::thread> workers;
  std::atomic<int> success_count {0};
  std::atomic<int> null_count {0};
  std::atomic<int> exception_count {0};
  std::atomic<int> license_count {0};

  workers.reserve(num_threads);
  for (int i = 0; i < num_threads; ++i) {
    workers.emplace_back(
        [&]
        {
          // All threads start their first `create()` call together so
          // they race through the mutex at the same time.  A pre-fix
          // regression would still complete (it would just serialize
          // on the lock), so this is a correctness — not a timing —
          // test.
          start_gate.arrive_and_wait();
          for (int j = 0; j < creates_per_thread; ++j) {
            try {
              auto backend = reg.create(solver_name);
              if (backend) {
                success_count.fetch_add(1, std::memory_order_relaxed);
              } else {
                null_count.fetch_add(1, std::memory_order_relaxed);
              }
            } catch (const std::exception& e) {
              // Only a licensed fallback backend (no open-source solver
              // loaded) can hit this; a vendor license refusal is
              // environmental, any other exception is a registry bug.
              if (gtopt::solver_test::is_license_failure(e)) {
                license_count.fetch_add(1, std::memory_order_relaxed);
              } else {
                exception_count.fetch_add(1, std::memory_order_relaxed);
              }
            } catch (...) {
              exception_count.fetch_add(1, std::memory_order_relaxed);
            }
          }
        });
  }
  for (auto& w : workers) {
    w.join();
  }

  if (license_count.load() > 0) {
    MESSAGE("'" << solver_name << "' license unavailable for "
                << license_count.load() << " create() call(s) — skipped");
  }

  // Every create() call must succeed (or be a license skip) — no other
  // exceptions, no null backends, no deadlocks (join would hang).
  CHECK(success_count.load() + license_count.load()
        == num_threads * creates_per_thread);
  CHECK(null_count.load() == 0);
  CHECK(exception_count.load() == 0);
}

TEST_CASE(  // NOLINT
    "insecure_plugin_location refuses world-writable plugins")
{
  using namespace gtopt;
  namespace fs = std::filesystem;

  const auto root = fs::temp_directory_path()
      / std::format("gtopt_plugin_perm_{}", ::getpid());
  fs::remove_all(root);
  fs::create_directories(root / "dir");
  fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace);
  fs::permissions(
      root / "dir", fs::perms::owner_all, fs::perm_options::replace);
  const auto so = root / "dir" / "libgtopt_solver_fake.so";
  {
    std::ofstream ofs(so);
    ofs << "x";
  }
  fs::permissions(so,
                  fs::perms::owner_read | fs::perms::owner_write,
                  fs::perm_options::replace);

  CHECK(insecure_plugin_location(so).empty());
  CHECK(insecure_plugin_location(root / "dir" / "missing.so").empty());

  fs::permissions(so, fs::perms::others_write, fs::perm_options::add);
  CHECK(insecure_plugin_location(so).find("file") != std::string::npos);

  auto& reg = SolverRegistry::instance();
  const auto errors_before = reg.load_errors().size();
  CHECK_FALSE(reg.load_plugin(so));
  REQUIRE(reg.load_errors().size() > errors_before);
  CHECK(reg.load_errors().back().find("world-writable") != std::string::npos);

  fs::permissions(so, fs::perms::others_write, fs::perm_options::remove);
  fs::permissions(root / "dir", fs::perms::others_all, fs::perm_options::add);
  CHECK(insecure_plugin_location(so).find("directory") != std::string::npos);

  fs::remove_all(root);
}

// ─── probe after the solver already ran in this process ─────────────────────
//
// Regression (a many-core workstation, gtoptTests SIGSEGV in the probe child):
// HiGHS 1.16 keeps one task scheduler per OS thread.  A solve on this
// thread built one (with worker threads); a later validation probe forked
// from this thread inherited it without its workers, and the probe's own
// run() (threads = 0, a different size) reset it: `resetThreadScheduler`
// joined threads that do not exist in the child -> SIGSEGV in
// `pthread_clockjoin_ex`, the solver was dropped.
namespace
{

/// Solve min x s.t. x >= 1.5, 0 <= x <= 10, x integer (optimum 2) with
/// @p threads solver threads and presolve off, on the calling thread;
/// true when optimal.  A MIP without presolve always builds the calling
/// thread's HiGHS scheduler (a presolved-away LP may return before it).
[[nodiscard]] bool solve_tiny_mip(SolverBackend& backend, int threads)
{
  backend.apply_options(SolverOptions {
      .threads = threads,
      .presolve = false,
  });
  const std::array<int, 2> matbeg {
      0,
      1,
  };
  const std::array<int, 1> matind {
      0,
  };
  const std::array<double, 1> matval {
      1.0,
  };
  const std::array<double, 1> collb {
      0.0,
  };
  const std::array<double, 1> colub {
      10.0,
  };
  const std::array<double, 1> objv {
      1.0,
  };
  const std::array<double, 1> rowlb {
      1.5,
  };
  const std::array<double, 1> rowub {
      backend.infinity(),
  };
  backend.load_problem(1,
                       1,
                       matbeg.data(),
                       matind.data(),
                       matval.data(),
                       collb.data(),
                       colub.data(),
                       objv.data(),
                       rowlb.data(),
                       rowub.data());
  backend.set_integer(0);
  backend.initial_solve();
  return backend.is_proven_optimal();
}

}  // namespace

TEST_CASE(  // NOLINT
    "SolverRegistry probe of HiGHS passes after a HiGHS solve on this thread")
{
  auto& reg = SolverRegistry::instance();
  std::unique_ptr<SolverBackend> backend;
  try {
    backend = reg.create("highs");
  } catch (const std::exception&) {
    MESSAGE("HiGHS plugin not available, skipping");
    return;
  }
  REQUIRE(backend != nullptr);
  // A scheduler of a size the probe's fresh backend (threads = 0) does
  // not ask for, with enough workers that their stacks (8 MiB each)
  // exceed glibc's 40 MiB stack cache: in the fork child glibc reclaims
  // the workers' stacks into that cache, so the first join trims it and
  // unmaps the next worker's descriptor -- the SIGSEGV of the cores.
  constexpr int scheduler_threads = 12;
  REQUIRE(solve_tiny_mip(*backend, scheduler_threads));

  const auto verdict = reg.validate_solver("highs");
  CHECK_MESSAGE(verdict.has_value(), verdict.error_or(""));

  // The parent's scheduler is untouched: solving again still works.
  CHECK(solve_tiny_mip(*backend, scheduler_threads));
}

TEST_CASE(  // NOLINT
    "SolverRegistry load_all_plugins after a solve never re-probes and "
    "keeps the solver")
{
  auto& reg = SolverRegistry::instance();
  std::unique_ptr<SolverBackend> backend;
  try {
    backend = reg.create("highs");
  } catch (const std::exception&) {
    MESSAGE("HiGHS plugin not available, skipping");
    return;
  }
  REQUIRE(backend != nullptr);
  REQUIRE(solve_tiny_mip(*backend, 3));

  // `create` validated HiGHS (on demand, when this case runs alone); the
  // later `load_all_plugins` loads the other plugins and must not probe
  // HiGHS again (the probe child inherited the scheduler above and
  // crashed).
  const auto probes_before = reg.validation_probe_count("highs");
  CHECK(probes_before >= 1);
  reg.load_all_plugins();
  reg.load_all_plugins();
  CHECK(reg.validation_probe_count("highs") == probes_before);
  CHECK(reg.has_solver("highs"));

  auto again = reg.create("highs");
  REQUIRE(again != nullptr);
  CHECK(solve_tiny_mip(*again, 3));
}

TEST_CASE("SolverRegistry validate_solver of an unloaded solver")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  const auto verdict = reg.validate_solver("nonexistent_solver_xyz");
  REQUIRE_FALSE(verdict.has_value());
  CHECK(verdict.error().find("not loaded") != std::string::npos);
}

TEST_CASE(  // NOLINT
    "SolverRegistry load_plugins_unprobed defers the probe to first use")
{
  // `gtopt --version` opens the OSI plugin without the
  // validation probe; the first `create` of one of its solvers probes it
  // (once), so a backend is never handed out unvalidated.  Meaningful
  // only while the OSI plugin is still pending (this case run alone).
  auto& reg = SolverRegistry::instance();
  if (reg.has_solver("clp")) {
    MESSAGE("OSI plugin already loaded in this process, skipping");
    return;
  }
  constexpr std::array<std::string_view, 1> osi {"osi"};
  reg.load_plugins_unprobed(osi);
  if (!reg.has_solver("clp")) {
    MESSAGE("OSI plugin not available, skipping");
    return;
  }
  CHECK(reg.validation_probe_count("clp") == 0);
  const auto backend = reg.create("clp");
  CHECK(backend != nullptr);
  CHECK(reg.validation_probe_count("clp") == 1);
  // Probed once: a later use or `load_all_plugins` never probes again.
  CHECK(reg.create("clp") != nullptr);
  reg.load_all_plugins();
  CHECK(reg.validation_probe_count("clp") == 1);
}
