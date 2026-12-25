/**
 * @file      signal_manager.hpp
 * @brief     Central process-signal manager and cooperative stop state
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two layers:
 *
 * - `ProcessControl` — process-wide, signal-agnostic state that the
 *   planning methods poll: the stop level (none / graceful / fast), the
 *   checkpoint generation (SIGUSR1), the status reporters (SIGUSR2), the
 *   solver-interrupt arming of the monolithic solve and the suspended-time
 *   accounting (Ctrl-Z).  Usable by tests and library embedders without
 *   any signal involved.
 *
 * - `SignalManager` — the standalone binary's signal front end.  `main()`
 *   calls `SignalManager::early_init()` before ANY thread exists: it
 *   blocks the handled signals with `pthread_sigmask` (every thread
 *   created later inherits the mask) and starts one dispatcher
 *   `std::jthread` that takes them with `sigtimedwait` and acts in
 *   ordinary C++ context.  No asynchronous handler runs gtopt code; the
 *   only handlers installed are the crash reporters (one `write(2)` line,
 *   then the default action, so the core dump is kept).
 *
 * Signal table (mode `graceful`):
 *
 * | signal          | action                                      |
 * |-----------------|---------------------------------------------|
 * | SIGTERM, SIGHUP | 1st graceful stop, 2nd fast stop, 3rd exit 6 |
 * | SIGINT          | 1st graceful stop, 2nd exit 6               |
 * | SIGUSR1         | checkpoint at the next safe point           |
 * | SIGUSR2         | one status line in the log                  |
 * | SIGTSTP/SIGCONT | suspend (default stop) / log the resume     |
 * | SIGPIPE         | ignored (EPIPE is returned to the writer)   |
 * | SIGALRM         | logged and ignored                          |
 * | SIGXFSZ         | blocked; the write fails with EFBIG instead |
 * | crash signals   | stderr line, bounded log flush, default     |
 *
 * SIGXFSZ is sent to the thread that wrote past the limit, so it stays
 * pending on that thread and the dispatcher never sees it: the write
 * itself fails with EFBIG and the caller reports the error.
 *
 * The handled signals other than SIGTSTP / SIGCONT also get a tiny
 * forwarding handler: a third-party thread that unblocks them (an MPI
 * progress thread, a vendor helper) passes the signal on to the
 * dispatcher with `pthread_kill` instead of taking its default action.
 *
 * Exit codes: see gtopt/exit_code.hpp (`ExitCode`).
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/exit_code.hpp>
#include <gtopt/platform/signals.hpp>
#include <gtopt/signal_handling.hpp>
#if GTOPT_PLATFORM_POSIX
#  include <spawn.h>
#endif

namespace gtopt
{

/// How far a requested stop goes.
enum class StopLevel : std::uint8_t
{
  none = 0,
  graceful = 1,  ///< finish the safe point, save everything, stop
  fast = 2,  ///< save cuts + status, skip optional outputs
};

/**
 * @brief Process-wide cooperative-control state (stop, checkpoint,
 *        status, suspension).
 *
 * Thread-safe; every query is lock-free except the status reporters and
 * the in-flight solve count.  The instance is leaked on purpose (never
 * destroyed): the signal dispatcher, which may outlive `main()` in an
 * embedder that does not call `SignalManager::shutdown()`, uses it.
 */
class ProcessControl
{
public:
  using Reporter = std::function<std::string()>;
  using Clock = std::chrono::steady_clock;

  /// RAII registration of a status reporter (SIGUSR2).  After `reset()`
  /// (or the destructor) returns, the reporter is never running and never
  /// runs again, so a reporter may capture `this` of its owner.  A
  /// reporter must not reset its own handle (that would deadlock).
  class ReporterHandle
  {
  public:
    ReporterHandle() noexcept = default;
    explicit ReporterHandle(std::uint64_t id) noexcept
        : m_id_(id)
    {
    }
    ReporterHandle(const ReporterHandle&) = delete;
    ReporterHandle& operator=(const ReporterHandle&) = delete;
    ReporterHandle(ReporterHandle&& other) noexcept
        : m_id_(std::exchange(other.m_id_, 0))
    {
    }
    ReporterHandle& operator=(ReporterHandle&& other) noexcept
    {
      if (this != &other) {
        reset();
        m_id_ = std::exchange(other.m_id_, 0);
      }
      return *this;
    }
    ~ReporterHandle() { reset(); }
    void reset() noexcept;
    [[nodiscard]] bool active() const noexcept { return m_id_ != 0; }

  private:
    std::uint64_t m_id_ {0};
  };

  /// RAII arming of the solver interrupt (monolithic solve): while a
  /// scope is alive, a stop request also raises the solver interrupt
  /// word, so the running LP/MIP returns with its incumbent.  A stop
  /// requested before the scope opens raises it at once.  When the last
  /// scope closes the word is cleared, so later solves of the process
  /// (another cascade level, a post-run check) are not aborted.
  class InterruptScope
  {
  public:
    InterruptScope() noexcept;
    ~InterruptScope();
    InterruptScope(const InterruptScope&) = delete;
    InterruptScope& operator=(const InterruptScope&) = delete;
    InterruptScope(InterruptScope&&) = delete;
    InterruptScope& operator=(InterruptScope&&) = delete;
  };

  /// RAII marker of one interruptible solve (the LP / MIP of
  /// `SystemLP::resolve`).  Opening one under a stop raises the interrupt
  /// word (when armed), so the solve returns at once; when the last one
  /// closes under a graceful stop the word is cleared, so the follow-up
  /// LPs (MIP polish, dual recovery) run.  See
  /// `settle_interrupt_for_followup`.  Outside an `InterruptScope`
  /// (SDDP, cascade) it does nothing: those solves are never interrupted.
  class InterruptibleSolve
  {
  public:
    InterruptibleSolve();
    ~InterruptibleSolve();
    InterruptibleSolve(const InterruptibleSolve&) = delete;
    InterruptibleSolve& operator=(const InterruptibleSolve&) = delete;
    InterruptibleSolve(InterruptibleSolve&&) = delete;
    InterruptibleSolve& operator=(InterruptibleSolve&&) = delete;

  private:
    bool m_counted_ {false};
  };

  [[nodiscard]] static ProcessControl& instance() noexcept;

  /// Escalate the stop level to at least @p level; @p source names the
  /// origin ("SIGTERM", "api", ...).  Returns the resulting level.
  /// `StopLevel::none` changes nothing (the source is not recorded).
  StopLevel request_stop(StopLevel level, std::string_view source);

  [[nodiscard]] StopLevel stop_level() const noexcept
  {
    return m_stop_level_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool stop_requested() const noexcept
  {
    return stop_level() != StopLevel::none;
  }
  [[nodiscard]] bool fast_stop_requested() const noexcept
  {
    return stop_level() == StopLevel::fast;
  }
  /// Origin of the first stop request ("" when none).
  [[nodiscard]] std::string stop_source() const;

  /// Before the follow-up LP of an interrupted solve (MIP polish, dual
  /// recovery): under a graceful stop, wait until every interruptible
  /// solve in flight has returned (they were interrupted, so they return
  /// promptly), then clear the interrupt word so the follow-up LP is not
  /// aborted.  Under a fast stop (or no stop) it does nothing: the word
  /// stays as it is.  Returns true when the word was cleared.
  bool settle_interrupt_for_followup();

  /// Number of `InterruptibleSolve` scopes alive (tests, diagnostics).
  [[nodiscard]] int interruptible_solves_in_flight() const;

  /// SIGUSR1: ask for a checkpoint at the next safe point.
  void request_checkpoint() noexcept
  {
    m_checkpoint_gen_.fetch_add(1, std::memory_order_acq_rel);
    m_checkpoint_pending_.store(true, std::memory_order_release);
  }
  /// Number of checkpoint requests so far.
  [[nodiscard]] std::uint64_t checkpoint_generation() const noexcept
  {
    return m_checkpoint_gen_.load(std::memory_order_acquire);
  }
  /// Consume a pending checkpoint request (true once per request burst):
  /// the safe point that sees true saves.
  [[nodiscard]] bool take_checkpoint() noexcept
  {
    return m_checkpoint_pending_.exchange(false, std::memory_order_acq_rel);
  }

  /// Register a status reporter (called from the dispatcher thread on
  /// SIGUSR2; must be thread-safe and cheap).
  [[nodiscard]] ReporterHandle add_status_reporter(Reporter fn);
  /// Run every registered reporter; one string per reporter.  Calls are
  /// serialised with each other and with `ReporterHandle::reset()`.
  [[nodiscard]] std::vector<std::string> collect_status() const;

  /// Publish the start of a suspension the process is about to take
  /// (SIGTSTP): until `record_suspension` closes it, `ActiveClock` stands
  /// still at @p start, so a thread that runs right after the resume, but
  /// before the dispatcher has recorded the stop, never sees the
  /// suspended time as elapsed.
  void begin_suspension(Clock::time_point start) noexcept;
  /// Record @p d of process suspension (Ctrl-Z / SIGSTOP) and close the
  /// open suspension, if any.
  void record_suspension(Clock::duration d) noexcept;
  /// Total suspended time since start (or the last test reset).
  [[nodiscard]] Clock::duration total_suspended() const noexcept
  {
    return std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds {
            m_suspended_ns_.load(std::memory_order_acquire)});
  }
  /// Whether a suspension is open (`begin_suspension` not yet closed).
  [[nodiscard]] bool suspension_open() const noexcept;
  /// @p raw (a steady time point) on the active time line: the time since
  /// the steady epoch minus the recorded suspensions, held at the start
  /// of an open suspension.
  [[nodiscard]] Clock::duration active_since_epoch(
      Clock::time_point raw) const noexcept;
  /// Incremented on every recorded suspension.
  [[nodiscard]] std::uint64_t suspend_epoch() const noexcept
  {
    return m_suspend_epoch_.load(std::memory_order_acquire);
  }

  /// Whether gtopt's own time-limit budgets count suspended time
  /// (option `time_limits_count_suspended`, default false).
  void set_time_limits_count_suspended(bool value) noexcept
  {
    m_count_suspended_.store(value, std::memory_order_release);
  }
  [[nodiscard]] bool time_limits_count_suspended() const noexcept
  {
    return m_count_suspended_.load(std::memory_order_acquire);
  }

  /// Hold of the graceful save for tests (see the free
  /// `stop_hold_for_testing()`): overrides `$GTOPT_TEST_STOP_HOLD_MS`
  /// without touching the environment; nullopt = use the variable.
  void set_stop_hold_for_testing(
      std::optional<std::chrono::milliseconds> hold) noexcept;
  [[nodiscard]] std::optional<std::chrono::milliseconds> stop_hold_for_testing()
      const noexcept;

  /// Clear every state (tests only).
  void reset_for_testing() noexcept;

private:
  ProcessControl() = default;

  /// No open suspension (`m_open_suspension_ns_`).
  static constexpr std::int64_t k_no_open_suspension =
      std::numeric_limits<std::int64_t>::max();

  std::atomic<StopLevel> m_stop_level_ {StopLevel::none};
  std::atomic<std::uint64_t> m_checkpoint_gen_ {0};
  std::atomic<bool> m_checkpoint_pending_ {false};
  std::atomic<std::int64_t> m_suspended_ns_ {0};
  std::atomic<std::int64_t> m_open_suspension_ns_ {k_no_open_suspension};
  /// Seqlock over (`m_suspended_ns_`, `m_open_suspension_ns_`).
  std::atomic<std::uint64_t> m_suspension_seq_ {0};
  std::atomic<std::uint64_t> m_suspend_epoch_ {0};
  std::atomic<bool> m_count_suspended_ {false};
  static constexpr std::int64_t k_stop_hold_unset = -1;
  std::atomic<std::int64_t> m_stop_hold_ms_ {k_stop_hold_unset};

  mutable std::mutex m_mutex_;
  std::string m_stop_source_;
  std::uint64_t m_next_reporter_id_ {1};
  std::vector<std::pair<std::uint64_t, Reporter>> m_reporters_;
  /// Held while the reporters run: `ReporterHandle::reset()` takes it to
  /// wait for a call in flight.
  mutable std::mutex m_call_mutex_;
  /// Writers of the suspension seqlock.
  std::mutex m_suspension_mutex_;

  mutable std::mutex m_inflight_mutex_;
  std::condition_variable m_inflight_cv_;
  int m_inflight_solves_ {0};

  friend class ReporterHandle;
};

/// Clock for the wall-clock budgets gtopt measures itself: steady time
/// minus the recorded suspensions (unless `time_limits_count_suspended`).
/// A distinct clock type: its time points do not mix with
/// `steady_clock` ones (they differ by the suspended total).  Not steady:
/// it stands still during a suspension and a recorded external SIGSTOP
/// moves it back.
struct ActiveClock
{
  using rep = std::chrono::steady_clock::rep;
  using period = std::chrono::steady_clock::period;
  using duration = std::chrono::steady_clock::duration;
  using time_point = std::chrono::time_point<ActiveClock>;
  static constexpr bool is_steady = false;

  [[nodiscard]] static time_point now() noexcept;
  /// Seconds elapsed since @p start on this clock (never negative).
  [[nodiscard]] static double seconds_since(time_point start) noexcept;
};

namespace detail
{

/// Suspension accounting of the signal dispatcher, as a pure state
/// machine over injected time points (unit tested without signals).
///
/// The dispatcher wakes every `poll`; a wake-up much later than that
/// means the process was stopped from outside (SIGSTOP).  The gap is
/// kept only while it is recent: the SIGCONT of a real stop is pending as
/// soon as the process resumes, so it arrives within a wake-up or two,
/// and an old gap (CPU starvation, an NFS stall) must not be booked as a
/// suspension at a later, unrelated SIGCONT.
class SuspensionEstimator
{
public:
  using Clock = std::chrono::steady_clock;

  /// Every wake-up of the dispatcher (signal or timeout).
  void on_wake(Clock::time_point now,
               Clock::time_point last_tick,
               std::chrono::milliseconds poll) noexcept;
  /// SIGTSTP: the process stops itself now.
  void on_suspend(Clock::time_point now) noexcept;
  /// The suspension started by `on_suspend` did not happen (the stop was
  /// discarded); forget it.
  void cancel_suspend() noexcept { m_suspended_at_.reset(); }
  /// SIGCONT: the suspended time to record, or nullopt when there is
  /// nothing to record (a SIGCONT without a stop).
  [[nodiscard]] std::optional<Clock::duration> on_resume(
      Clock::time_point now,
      Clock::time_point last_tick,
      std::chrono::milliseconds poll) noexcept;

  [[nodiscard]] bool suspend_open() const noexcept
  {
    return m_suspended_at_.has_value();
  }
  [[nodiscard]] Clock::duration unaccounted_gap() const noexcept
  {
    return m_unaccounted_gap_;
  }

  /// Gaps shorter than this are scheduling noise.
  static constexpr std::chrono::seconds min_gap {1};

private:
  std::optional<Clock::time_point> m_suspended_at_ {};
  Clock::duration m_unaccounted_gap_ {};
  std::optional<Clock::time_point> m_gap_seen_at_ {};
};

/// `sigtimedwait` for hosts that lack it (macOS): wait up to @p timeout
/// for one signal of @p set, polling `sigpending` (every 10 ms) and taking
/// the signal with `sigwait` once it is pending.  The signals of @p set
/// must be blocked in every thread, as the dispatcher has them.  Returns
/// the signal, or -1 with errno EAGAIN on timeout.  Built everywhere so
/// Linux tests it; Linux's dispatcher keeps sigtimedwait.  POSIX only.
#if GTOPT_PLATFORM_POSIX
[[nodiscard]] int sigtimedwait_polling(
    const sigset_t& set, std::chrono::nanoseconds timeout) noexcept;
#endif

}  // namespace detail

// ── Solver interrupt word ───────────────────────────────────────────────────

/// The process-wide solve-interrupt words handed to every solver plugin
/// (`gtopt_solver_set_interrupt_flag`): `[0]` 0 = run, non-zero = return
/// as soon as possible with the incumbent (CPLEX polls it through
/// `CPXsetterminate`); `[1]` > 0 while an `InterruptScope` is open
/// (backends whose interrupt check has a cost install it only then).
/// Accessed through `std::atomic_ref<int>`.
[[nodiscard]] int* solver_interrupt_word() noexcept;
/// Raise (@p on) or clear the interrupt word.  Raising it also calls every
/// registered interrupt notifier (`add_solver_interrupt_notifier`), in the
/// calling thread.
void set_solver_interrupt(bool on) noexcept;
[[nodiscard]] bool solver_interrupt_requested() noexcept;
[[nodiscard]] bool solver_interrupt_armed() noexcept;

/// Notifier called each time the interrupt word is raised (internal #1115):
/// a solver plugin's `gtopt_solver_interrupt_notify` export, which stops
/// its in-flight solves from outside (backends with no polling hook inside
/// the solve).  It runs in the thread that raised the word (the signal
/// dispatcher, or a solver thread opening an `InterruptibleSolve` under a
/// stop), possibly with gtopt's in-flight lock held: it must return
/// promptly, never throw and never call back into gtopt.
using SolverInterruptNotifier = void (*)();

/// Maximum number of registered notifiers (one per solver plugin).
inline constexpr std::size_t max_solver_interrupt_notifiers = 16;

/// Register @p fn (lock-free; registering it again is a no-op).  Returns
/// false when @p fn is null or the table is full.
bool add_solver_interrupt_notifier(SolverInterruptNotifier fn) noexcept;
/// Unregister @p fn (tests; plugins stay loaded for the process).
void remove_solver_interrupt_notifier(SolverInterruptNotifier fn) noexcept;

namespace detail
{

/// Watch of a stop the running solve does not honour (internal #1115):
/// the signal dispatcher feeds it on every wake-up whether a stop has
/// raised the interrupt word while an interruptible solve is still in
/// flight.  Pure state machine over injected time points.
class InterruptStallWatch
{
public:
  using Clock = std::chrono::steady_clock;

  /// After this long without the solve returning, warn once.
  static constexpr std::chrono::seconds threshold {60};

  /// Returns how long the solve has ignored the interrupt, once per stall
  /// (the first wake-up at or past `threshold`); nullopt otherwise.  A
  /// wake-up with @p stalled false ends the stall.
  [[nodiscard]] std::optional<Clock::duration> on_tick(Clock::time_point now,
                                                       bool stalled) noexcept
  {
    if (!stalled) {
      m_since_.reset();
      m_warned_ = false;
      return std::nullopt;
    }
    if (!m_since_) {
      m_since_ = now;
    }
    const auto elapsed = now - *m_since_;
    if (m_warned_ || elapsed < threshold) {
      return std::nullopt;
    }
    m_warned_ = true;
    return elapsed;
  }

private:
  std::optional<Clock::time_point> m_since_ {};
  bool m_warned_ {false};
};

}  // namespace detail

/// Test hook: when `ProcessControl::set_stop_hold_for_testing` or
/// `GTOPT_TEST_STOP_HOLD_MS` is set (tests only), sleep that many
/// milliseconds at the start of the graceful save,
/// so a test can deliver a second stop signal while the save is still
/// running.  Does nothing otherwise.
void stop_hold_for_testing() noexcept;

// ── SignalManager ───────────────────────────────────────────────────────────

/// What the dispatcher does with one received signal (pure decision,
/// unit tested without real signals).
enum class SignalAction : std::uint8_t
{
  ignore,  ///< log and ignore (SIGALRM, SIGXFSZ, ...)
  graceful_stop,
  fast_stop,
  force_exit,
  checkpoint,
  status,
  suspend,
  resumed,
  reraise_default,  ///< `os` pass-through: re-raise with SIG_DFL
};

/// Counters the decision depends on.
struct SignalCounters
{
  /// SIGTERM / SIGHUP / SIGINT received so far, saturated at
  /// `max_stop_signals` (a signal storm cannot overflow it).
  std::uint8_t stop_signals {0};
  static constexpr std::uint8_t max_stop_signals {3};
};

/// Decide the action for @p sig under @p mode, updating @p counters.
[[nodiscard]] SignalAction decide_signal_action(int sig,
                                                SignalCounters& counters,
                                                SignalHandling mode) noexcept;

/// Short name of a signal ("SIGTERM"); "signal N" for unknown ones.
[[nodiscard]] std::string signal_name(int sig);

class SignalManager
{
public:
  /// Behaviour knobs of `start` (tests override `exit_fn`).
  struct Config
  {
    SignalHandling mode {SignalHandling::graceful};
    /// Install the crash-signal reporters (standalone binary only).
    bool crash_reporters {true};
    /// Called for a forced exit instead of `::_exit` (tests).
    void (*exit_fn)(int code) {nullptr};
    /// `sigtimedwait` timeout: heartbeat + stop latency of the thread.
    std::chrono::milliseconds poll {250};
  };

  /// Pre-scan @p args (argv without argv[0]) and $GTOPT_SIGNAL_HANDLING
  /// for the mode; `os` there disables the manager entirely.
  [[nodiscard]] static SignalHandling mode_from_args_and_env(
      std::span<const std::string> args) noexcept;

  /// Standalone `main()` entry: decide the mode, block the handled
  /// signals in the calling thread (call BEFORE any thread exists) and
  /// start the dispatcher.  No-op under mode `os`.  Returns the mode.
  static SignalHandling early_init(std::span<const std::string> args);

  /// Block the handled signals in the calling thread, ignore SIGPIPE and
  /// register the fork-child reset.  Signals the parent left ignored
  /// (SIGHUP under nohup, SIGINT of a background job) stay ignored.
  static void block_handled_signals() noexcept;

  /// Start the dispatcher thread (idempotent).  The handled signals must
  /// already be blocked in every thread that exists.
  static void start(const Config& config);

  /// Stop and join the dispatcher (tests; the process exit does it too).
  static void shutdown() noexcept;

  /// After `shutdown()`, in the main thread: give the handled signals
  /// back to the operating system for the teardown (static destruction
  /// can take minutes on a big run).  SIGTERM / SIGINT / SIGHUP /
  /// SIGTSTP / SIGCONT get their default action, SIGUSR1 / SIGUSR2 /
  /// SIGALRM / SIGXFSZ are ignored (their pending instances are
  /// discarded: a late status poll must not kill a finished run), and
  /// the calling thread unblocks them.  SIGPIPE stays ignored (the final
  /// stdout flush reports EPIPE as a failed stream).  Returns false (and
  /// does nothing) while the dispatcher is still running or when the
  /// manager never blocked anything.
  static bool restore_defaults() noexcept;

  /// Function the dispatcher thread calls right before a forced exit
  /// (third SIGTERM / second Ctrl-C) and before re-raising a signal with
  /// its default action (`os` mode): gtopt_main points it at
  /// `temp_registry::cleanup_all_noexcept`, so no temporary is left.  It
  /// runs in the dispatcher thread, not in a signal handler; it must not
  /// block on a lock another thread may hold.  nullptr = none.
  static void set_exit_cleanup(void (*fn)() noexcept) noexcept;

  [[nodiscard]] static bool active() noexcept;

  /// Switch the policy of a running dispatcher (JSON `signal_handling`;
  /// `os` = re-raise every signal with its default action).
  static void set_mode(SignalHandling mode) noexcept;
  [[nodiscard]] static SignalHandling mode() noexcept;

  /// The signals the dispatcher takes (as blocked by
  /// `block_handled_signals`).
  [[nodiscard]] static std::span<const int> handled_signals() noexcept;

  /// Async-signal-safe: unblock every handled signal and restore its
  /// default disposition (SIGPIPE included).  For fork() children that
  /// run code or exec; also registered with `pthread_atfork`.
  static void reset_in_child() noexcept;

#if GTOPT_PLATFORM_POSIX
  /// `posix_spawnattr_t` with an empty mask and default dispositions for
  /// the handled signals, so a spawned tool never inherits the blocked
  /// mask or the ignored SIGPIPE.  (Windows: `CreateProcessW` children
  /// start with default console-control handling; nothing to reset.)
  class SpawnAttr
  {
  public:
    SpawnAttr() noexcept;
    ~SpawnAttr() noexcept;
    SpawnAttr(const SpawnAttr&) = delete;
    SpawnAttr& operator=(const SpawnAttr&) = delete;
    SpawnAttr(SpawnAttr&&) = delete;
    SpawnAttr& operator=(SpawnAttr&&) = delete;
    [[nodiscard]] const posix_spawnattr_t* get() const noexcept
    {
      return m_ok_ ? &m_attr_ : nullptr;
    }

  private:
    posix_spawnattr_t m_attr_ {};
    bool m_ok_ {false};
  };
#endif
};

}  // namespace gtopt
