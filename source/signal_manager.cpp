/**
 * @file      signal_manager.cpp
 * @brief     Central process-signal manager and cooperative stop state
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See signal_manager.hpp for the design.  The dispatcher is the only
 * thread with the handled signals deliverable (through `sigtimedwait`);
 * everything it does runs in ordinary C++ context.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/platform/signals.hpp>
#include <gtopt/signal_manager.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <pthread.h>
#  include <unistd.h>
#else
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <io.h>
#  include <windows.h>
#endif

namespace gtopt
{

// ── ProcessControl ──────────────────────────────────────────────────────────

ProcessControl& ProcessControl::instance() noexcept
{
  // Leaked on purpose, like the dispatcher state: the dispatcher thread
  // (joined by `SignalManager::shutdown()`, which an embedder may skip)
  // must never see a destroyed mutex or reporter list during static
  // destruction.
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,bugprone-unhandled-exception-at-new)
  static auto* control = new ProcessControl;
  return *control;
}

StopLevel ProcessControl::request_stop(StopLevel level, std::string_view source)
{
  if (level == StopLevel::none) {
    return stop_level();
  }
  // seq_cst: Dekker pattern with `InterruptScope()` (store stop, load
  // armed here; store armed, load stop there).  At least one side must
  // see the other, or the running solve misses the interrupt.
  auto current = m_stop_level_.load(std::memory_order_seq_cst);
  while (current < level
         && !m_stop_level_.compare_exchange_weak(
             current, level, std::memory_order_seq_cst))
  {}
  {
    const std::scoped_lock lock(m_mutex_);
    if (m_stop_source_.empty()) {
      m_stop_source_ = source;
    }
  }
  if (std::atomic_ref<int>(solver_interrupt_word()[1])
          .load(std::memory_order_seq_cst)
      > 0)
  {
    set_solver_interrupt(/*on=*/true);
  }
  return std::max(current, level);
}

std::string ProcessControl::stop_source() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_stop_source_;
}

ProcessControl::ReporterHandle ProcessControl::add_status_reporter(Reporter fn)
{
  const std::scoped_lock lock(m_mutex_);
  const auto id = m_next_reporter_id_++;
  m_reporters_.emplace_back(id, std::move(fn));
  return ReporterHandle {id};
}

void ProcessControl::ReporterHandle::reset() noexcept
{
  if (m_id_ == 0) {
    return;
  }
  auto& pc = ProcessControl::instance();
  {
    const std::scoped_lock lock(pc.m_mutex_);
    std::erase_if(pc.m_reporters_,
                  [id = m_id_](const auto& entry)
                  { return entry.first == id; });
  }
  // Drain a `collect_status()` call in flight: it may still hold a copy
  // of this reporter (which typically captures `this` of its owner).
  {
    const std::scoped_lock wait_for_call(pc.m_call_mutex_);
  }
  m_id_ = 0;
}

std::vector<std::string> ProcessControl::collect_status() const
{
  // Held for the whole call: `ReporterHandle::reset()` waits on it, so a
  // reporter never runs after its handle was reset.  The registry lock
  // is NOT held while the reporters run (a reporter may register one).
  const std::scoped_lock call_lock(m_call_mutex_);
  std::vector<Reporter> reporters;
  {
    const std::scoped_lock lock(m_mutex_);
    reporters.reserve(m_reporters_.size());
    for (const auto& [id, fn] : m_reporters_) {
      reporters.push_back(fn);
    }
  }
  std::vector<std::string> lines;
  lines.reserve(reporters.size());
  for (const auto& fn : reporters) {
    try {
      lines.push_back(fn());
    } catch (const std::exception& ex) {
      lines.push_back(std::format("status reporter failed: {}", ex.what()));
    }
  }
  return lines;
}

void ProcessControl::begin_suspension(Clock::time_point start) noexcept
{
  const std::scoped_lock lock(m_suspension_mutex_);
  const auto seq = m_suspension_seq_.load(std::memory_order_relaxed);
  m_suspension_seq_.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  m_open_suspension_ns_.store(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          start.time_since_epoch())
          .count(),
      std::memory_order_relaxed);
  m_suspension_seq_.store(seq + 2, std::memory_order_release);
}

void ProcessControl::record_suspension(Clock::duration d) noexcept
{
  const bool counted = d > Clock::duration::zero();
  {
    const std::scoped_lock lock(m_suspension_mutex_);
    const auto seq = m_suspension_seq_.load(std::memory_order_relaxed);
    m_suspension_seq_.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (counted) {
      m_suspended_ns_.fetch_add(
          std::chrono::duration_cast<std::chrono::nanoseconds>(d).count(),
          std::memory_order_relaxed);
    }
    m_open_suspension_ns_.store(k_no_open_suspension,
                                std::memory_order_relaxed);
    m_suspension_seq_.store(seq + 2, std::memory_order_release);
  }
  if (counted) {
    m_suspend_epoch_.fetch_add(1, std::memory_order_acq_rel);
  }
}

bool ProcessControl::suspension_open() const noexcept
{
  return m_open_suspension_ns_.load(std::memory_order_acquire)
      != k_no_open_suspension;
}

ProcessControl::Clock::duration ProcessControl::active_since_epoch(
    Clock::time_point raw) const noexcept
{
  const auto raw_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          raw.time_since_epoch())
                          .count();
  std::int64_t open_ns = k_no_open_suspension;
  std::int64_t total_ns = 0;
  // Seqlock read: the dispatcher updates (total, open) together when it
  // closes a suspension; a torn pair would step the clock.
  for (;;) {
    const auto seq = m_suspension_seq_.load(std::memory_order_acquire);
    if ((seq & 1U) != 0) {
      std::this_thread::yield();
      continue;
    }
    open_ns = m_open_suspension_ns_.load(std::memory_order_relaxed);
    total_ns = m_suspended_ns_.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (m_suspension_seq_.load(std::memory_order_relaxed) == seq) {
      break;
    }
  }
  return std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds {
      std::min<std::int64_t>(raw_ns, open_ns) - total_ns});
}

void ProcessControl::reset_for_testing() noexcept
{
  m_stop_level_.store(StopLevel::none, std::memory_order_seq_cst);
  m_checkpoint_gen_.store(0, std::memory_order_release);
  m_checkpoint_pending_.store(false, std::memory_order_release);
  {
    const std::scoped_lock lock(m_suspension_mutex_);
    m_suspended_ns_.store(0, std::memory_order_release);
    m_open_suspension_ns_.store(k_no_open_suspension,
                                std::memory_order_release);
  }
  m_suspend_epoch_.store(0, std::memory_order_release);
  m_count_suspended_.store(false, std::memory_order_release);
  m_stop_hold_ms_.store(k_stop_hold_unset, std::memory_order_release);
  {
    const std::scoped_lock lock(m_mutex_);
    m_stop_source_.clear();
  }
  set_solver_interrupt(/*on=*/false);
}

ProcessControl::InterruptScope::InterruptScope() noexcept
{
  const auto& pc = ProcessControl::instance();
  // seq_cst: see `request_stop`.
  std::atomic_ref<int>(solver_interrupt_word()[1])
      .fetch_add(1, std::memory_order_seq_cst);
  if (pc.m_stop_level_.load(std::memory_order_seq_cst) != StopLevel::none) {
    set_solver_interrupt(/*on=*/true);
  }
}

ProcessControl::InterruptScope::~InterruptScope()
{
  if (std::atomic_ref<int>(solver_interrupt_word()[1])
          .fetch_sub(1, std::memory_order_seq_cst)
      == 1)
  {
    // Last scope closed: nothing armed is solving any more.  Leaving the
    // word raised would abort every later solve of the process (CPLEX
    // polls it unconditionally).
    set_solver_interrupt(/*on=*/false);
  }
}

ProcessControl::InterruptibleSolve::InterruptibleSolve()
    : m_counted_(solver_interrupt_armed())
{
  if (!m_counted_) {
    return;
  }
  auto& pc = ProcessControl::instance();
  const std::scoped_lock lock(pc.m_inflight_mutex_);
  ++pc.m_inflight_solves_;
  if (pc.stop_requested()) {
    set_solver_interrupt(/*on=*/true);
  }
}

ProcessControl::InterruptibleSolve::~InterruptibleSolve()
{
  if (!m_counted_) {
    return;
  }
  auto& pc = ProcessControl::instance();
  {
    const std::scoped_lock lock(pc.m_inflight_mutex_);
    if (--pc.m_inflight_solves_ == 0 && pc.stop_level() == StopLevel::graceful)
    {
      // Every interrupted solve has returned: the follow-up LPs may run.
      set_solver_interrupt(/*on=*/false);
    }
  }
  pc.m_inflight_cv_.notify_all();
}

bool ProcessControl::settle_interrupt_for_followup()
{
  if (stop_level() != StopLevel::graceful) {
    return false;
  }
  std::unique_lock lock(m_inflight_mutex_);
  m_inflight_cv_.wait(lock, [this] { return m_inflight_solves_ == 0; });
  // A fast stop that arrived meanwhile keeps the word raised.
  if (stop_level() != StopLevel::graceful) {
    return false;
  }
  set_solver_interrupt(/*on=*/false);
  return true;
}

int ProcessControl::interruptible_solves_in_flight() const
{
  const std::scoped_lock lock(m_inflight_mutex_);
  return m_inflight_solves_;
}

// ── ActiveClock ─────────────────────────────────────────────────────────────

ActiveClock::time_point ActiveClock::now() noexcept
{
  const auto& pc = ProcessControl::instance();
  const auto raw = std::chrono::steady_clock::now();
  if (pc.time_limits_count_suspended()) {
    return time_point {raw.time_since_epoch()};
  }
  return time_point {pc.active_since_epoch(raw)};
}

double ActiveClock::seconds_since(time_point start) noexcept
{
  const double s = std::chrono::duration<double>(now() - start).count();
  return std::max(s, 0.0);
}

// ── Suspension estimator ────────────────────────────────────────────────────

namespace detail
{

void SuspensionEstimator::on_wake(Clock::time_point now,
                                  Clock::time_point last_tick,
                                  std::chrono::milliseconds poll) noexcept
{
  // Recent enough to belong to the stop whose SIGCONT is still queued.
  const auto freshness = 2 * poll + std::chrono::seconds {1};
  const bool fresh =
      m_gap_seen_at_.has_value() && now - *m_gap_seen_at_ <= freshness;
  if (const auto gap = now - last_tick - poll; gap > min_gap) {
    m_unaccounted_gap_ = fresh ? std::max(m_unaccounted_gap_, gap) : gap;
    m_gap_seen_at_ = now;
  } else if (m_gap_seen_at_.has_value() && !fresh) {
    m_unaccounted_gap_ = {};
    m_gap_seen_at_.reset();
  }
}

void SuspensionEstimator::on_suspend(Clock::time_point now) noexcept
{
  m_suspended_at_ = now;
}

std::optional<SuspensionEstimator::Clock::duration>
SuspensionEstimator::on_resume(Clock::time_point now,
                               Clock::time_point last_tick,
                               std::chrono::milliseconds poll) noexcept
{
  Clock::duration away {};
  bool known = false;
  if (m_suspended_at_) {
    away = now - *m_suspended_at_;
    known = true;
    m_suspended_at_.reset();
  } else {
    // Stopped from outside (SIGSTOP): the largest recent gap between the
    // dispatcher's wake-ups bounds the stop.
    away = std::max(m_unaccounted_gap_, now - last_tick - poll);
  }
  m_unaccounted_gap_ = {};
  m_gap_seen_at_.reset();
  if (!known && away <= min_gap) {
    return std::nullopt;
  }
  return std::max(away, Clock::duration::zero());
}

}  // namespace detail

// ── Test hook ───────────────────────────────────────────────────────────────

void ProcessControl::set_stop_hold_for_testing(
    std::optional<std::chrono::milliseconds> hold) noexcept
{
  m_stop_hold_ms_.store(hold ? hold->count() : k_stop_hold_unset,
                        std::memory_order_release);
}

std::optional<std::chrono::milliseconds> ProcessControl::stop_hold_for_testing()
    const noexcept
{
  const auto ms = m_stop_hold_ms_.load(std::memory_order_acquire);
  if (ms == k_stop_hold_unset) {
    return std::nullopt;
  }
  return std::chrono::milliseconds {ms};
}

void stop_hold_for_testing() noexcept
{
  auto hold = ProcessControl::instance().stop_hold_for_testing();
  if (!hold) {
    const char* env = std::getenv(  // NOLINT(concurrency-mt-unsafe)
        "GTOPT_TEST_STOP_HOLD_MS");
    if (env == nullptr) {
      return;
    }
    hold = std::chrono::milliseconds {std::strtol(env, nullptr, 10)};
  }
  if (*hold > std::chrono::milliseconds::zero()) {
    std::this_thread::sleep_for(*hold);
  }
}

// ── Solver interrupt word ───────────────────────────────────────────────────

namespace
{
// [0] interrupt (CPLEX-compatible int), [1] armed (open InterruptScopes).
// NOLINTBEGIN(*-avoid-non-const-global-variables,*-avoid-c-arrays)
alignas(std::atomic_ref<
        int>::required_alignment) constinit int g_solver_interrupt_words[2] = {
    0, 0};
// NOLINTEND(*-avoid-non-const-global-variables,*-avoid-c-arrays)

/// Plugin interrupt notifiers (internal #1115): lock-free slots, so a
/// raise never waits for a registration and the table can be read from
/// any thread (the dispatcher, a solver thread holding the in-flight lock).
[[nodiscard]] auto& solver_interrupt_notifiers() noexcept
{
  static std::array<std::atomic<SolverInterruptNotifier>,
                    max_solver_interrupt_notifiers>
      slots {};
  return slots;
}
}  // namespace

int* solver_interrupt_word() noexcept
{
  return &g_solver_interrupt_words[0];
}

void set_solver_interrupt(bool on) noexcept
{
  std::atomic_ref<int>(g_solver_interrupt_words[0])
      .store(on ? 1 : 0, std::memory_order_release);
  if (!on) {
    return;
  }
  // After the store: a notified plugin that re-checks the word sees it.
  for (const auto& slot : solver_interrupt_notifiers()) {
    if (auto* fn = slot.load(std::memory_order_acquire); fn != nullptr) {
      fn();
    }
  }
}

bool add_solver_interrupt_notifier(SolverInterruptNotifier fn) noexcept
{
  if (fn == nullptr) {
    return false;
  }
  auto& slots = solver_interrupt_notifiers();
  if (std::ranges::any_of(
          slots,
          [fn](const auto& slot)
          { return slot.load(std::memory_order_acquire) == fn; }))
  {
    return true;  // already registered (the same plugin loaded twice)
  }
  for (auto& slot : slots) {
    SolverInterruptNotifier expected = nullptr;
    if (slot.compare_exchange_strong(expected, fn, std::memory_order_acq_rel)) {
      return true;
    }
  }
  return false;
}

void remove_solver_interrupt_notifier(SolverInterruptNotifier fn) noexcept
{
  if (fn == nullptr) {
    return;
  }
  for (auto& slot : solver_interrupt_notifiers()) {
    SolverInterruptNotifier expected = fn;
    std::ignore = slot.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
  }
}

bool solver_interrupt_requested() noexcept
{
  return std::atomic_ref<int>(g_solver_interrupt_words[0])
             .load(std::memory_order_acquire)
      != 0;
}

bool solver_interrupt_armed() noexcept
{
  return std::atomic_ref<int>(g_solver_interrupt_words[1])
             .load(std::memory_order_acquire)
      > 0;
}

// ── Signal decisions ────────────────────────────────────────────────────────

namespace
{
/// Count one more stop signal, saturating at `max_stop_signals`.
[[nodiscard]] int bump_stop_signals(SignalCounters& counters) noexcept
{
  if (counters.stop_signals < SignalCounters::max_stop_signals) {
    ++counters.stop_signals;
  }
  return counters.stop_signals;
}
}  // namespace

SignalAction decide_signal_action(int sig,
                                  SignalCounters& counters,
                                  SignalHandling mode) noexcept
{
  if (sig == SIGCONT) {
    return SignalAction::resumed;
  }
  if (sig == SIGTSTP) {
    return SignalAction::suspend;
  }
  if (mode == SignalHandling::os) {
    return SignalAction::reraise_default;
  }
  switch (sig) {
    case SIGTERM:
    case SIGHUP: {
      const int n = bump_stop_signals(counters);
      if (n == 1) {
        return SignalAction::graceful_stop;
      }
      return n == 2 ? SignalAction::fast_stop : SignalAction::force_exit;
    }
    case SIGINT: {
      const int n = bump_stop_signals(counters);
      return n == 1 ? SignalAction::graceful_stop : SignalAction::force_exit;
    }
    case SIGUSR1:
      return SignalAction::checkpoint;
    case SIGUSR2:
      return SignalAction::status;
    default:
      return SignalAction::ignore;
  }
}

std::string signal_name(int sig)
{
  switch (sig) {
    case SIGTERM:
      return "SIGTERM";
    case SIGINT:
      return "SIGINT";
    case SIGHUP:
      return "SIGHUP";
    case SIGUSR1:
      return "SIGUSR1";
    case SIGUSR2:
      return "SIGUSR2";
    case SIGTSTP:
      return "SIGTSTP";
    case SIGCONT:
      return "SIGCONT";
    case SIGALRM:
      return "SIGALRM";
    case SIGXFSZ:
      return "SIGXFSZ";
    case SIGPIPE:
      return "SIGPIPE";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGFPE:
      return "SIGFPE";
    case SIGILL:
      return "SIGILL";
    default:
      return std::format("signal {}", sig);
  }
}

// ── SignalManager ───────────────────────────────────────────────────────────

namespace
{

using SigmgrExitCleanup = void (*)() noexcept;

/// Called right before a forced exit / an `os` re-raise (temporaries).
[[nodiscard]] std::atomic<SigmgrExitCleanup>& sigmgr_exit_cleanup() noexcept
{
  static std::atomic<SigmgrExitCleanup> fn {nullptr};
  return fn;
}

void sigmgr_run_exit_cleanup() noexcept
{
  if (const auto fn = sigmgr_exit_cleanup().load(std::memory_order_acquire);
      fn != nullptr)
  {
    fn();
  }
}

/// Signals the dispatcher takes, unless ignored at startup.
constexpr std::array k_sigmgr_candidates {
    SIGTERM,
    SIGINT,
    SIGHUP,
    SIGUSR1,
    SIGUSR2,
    SIGTSTP,
    SIGCONT,
    SIGALRM,
    SIGXFSZ,
};

#if GTOPT_PLATFORM_POSIX
/// Crash signals: keep the default core dump, one line first.
constexpr std::array k_sigmgr_crash_signals {
    SIGSEGV,
    SIGBUS,
    SIGFPE,
    SIGILL,
    SIGABRT,
};
#endif

#if GTOPT_PLATFORM_POSIX
/// `posix_spawnattr_setflags` of `SpawnAttr` (a constant expression in
/// braces: range-checked at compile time, no cast).
constexpr short k_sigmgr_spawn_flags {
    POSIX_SPAWN_SETSIGMASK  // NOLINT(bugprone-signed-bitwise): POSIX int flags
        | POSIX_SPAWN_SETSIGDEF,
};
#endif

/// States of `g_sigmgr_state`.
enum class SigmgrState : std::uint8_t
{
  none = 0,
  initialising = 1,
  ready = 2,
};

// Written once by `block_handled_signals` and published by the release
// store of `g_sigmgr_state = ready`; read after an acquire load of it
// (async-signal-safely by `reset_in_child`, a lock-free atomic load).
// NOLINTBEGIN(*-avoid-non-const-global-variables)
#if GTOPT_PLATFORM_POSIX
sigset_t g_sigmgr_handled_set {};
#endif
std::array<int, k_sigmgr_candidates.size()> g_sigmgr_handled {};
std::size_t g_sigmgr_handled_count = 0;
#if GTOPT_PLATFORM_POSIX
bool g_sigmgr_pipe_ignored = false;
#endif
std::atomic<SigmgrState> g_sigmgr_state {SigmgrState::none};
#if GTOPT_PLATFORM_POSIX
// The running dispatcher's thread, the target of the forwarding handler.
std::atomic<pthread_t> g_sigmgr_dispatcher_tid {};
#endif
std::atomic<bool> g_sigmgr_dispatcher_running {false};
// NOLINTEND(*-avoid-non-const-global-variables)

static_assert(std::atomic<SigmgrState>::is_always_lock_free);
#if GTOPT_PLATFORM_POSIX
static_assert(std::atomic<pthread_t>::is_always_lock_free);
#endif
static_assert(std::atomic<bool>::is_always_lock_free);

#if GTOPT_PLATFORM_WINDOWS
/// Windows sources of the virtual signals (see platform/signals.hpp):
/// console control events counted here by the console handler, and three
/// named auto-reset events another process can set.
struct SigmgrWindowsSources
{
  std::atomic<int> pending_int {0};  ///< CTRL_C_EVENT
  std::atomic<int> pending_term {0};  ///< CTRL_BREAK / CLOSE / LOGOFF / ...
  HANDLE wake {nullptr};  ///< set by the console handler and `shutdown`
  HANDLE stop {nullptr};  ///< `Local\gtopt-stop-<pid>`        -> SIGTERM
  HANDLE checkpoint {nullptr};  ///< `Local\gtopt-checkpoint-<pid>` -> SIGUSR1
  HANDLE status {nullptr};  ///< `Local\gtopt-status-<pid>`      -> SIGUSR2
};

[[nodiscard]] SigmgrWindowsSources& sigmgr_win() noexcept
{
  static SigmgrWindowsSources sources;
  return sources;
}

/// Console control handler (runs on a thread the system creates).
BOOL WINAPI gtopt_console_ctrl_handler(DWORD type)
{
  if (!g_sigmgr_dispatcher_running.load(std::memory_order_acquire)) {
    return FALSE;  // no dispatcher: default handling (ExitProcess)
  }
  auto& src = sigmgr_win();
  if (type == CTRL_C_EVENT) {
    src.pending_int.fetch_add(1, std::memory_order_acq_rel);
  } else {
    src.pending_term.fetch_add(1, std::memory_order_acq_rel);
  }
  if (src.wake != nullptr) {
    ::SetEvent(src.wake);
  }
  return TRUE;
}
#endif

[[nodiscard]] bool sigmgr_ready() noexcept
{
  return g_sigmgr_state.load(std::memory_order_acquire) == SigmgrState::ready;
}

[[nodiscard]] std::span<const int> sigmgr_handled() noexcept
{
  return std::span {g_sigmgr_handled}.first(g_sigmgr_handled_count);
}

/// Thread-safe text of an errno value (`strerror` is not).
[[nodiscard]] std::string sigmgr_errstr(int err)
{
  return std::error_code {err, std::generic_category()}.message();
}

/// One warning of the signal set-up (ordinary context; never throws).
/// @p sig names the signal concerned (0: none), @p err is the errno value.
void sigmgr_setup_warning(std::string_view what, int sig, int err) noexcept
{
  try {
    SPDLOG_WARN(
        "signal manager: {}{}: {}",
        what,
        sig != 0 ? std::format(" ({})", signal_name(sig)) : std::string {},
        sigmgr_errstr(err));
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Best effort: the set-up goes on without the warning.
  }
}

#if GTOPT_PLATFORM_POSIX
/// Whether @p sa is a plain (non-SA_SIGINFO) disposition equal to
/// @p handler (SIG_DFL, SIG_IGN, ...).
[[nodiscard]] bool sigmgr_plain_handler_is(const struct sigaction& sa,
                                           void (*handler)(int)) noexcept
{
  const bool siginfo =
      (sa.sa_flags & SA_SIGINFO)  // NOLINT(bugprone-signed-bitwise): POSIX int
      != 0;
  return !siginfo && sa.sa_handler == handler;
}

/// The default and the ignore dispositions (the glibc macros expand to a
/// C-style cast; keep them in one place).
[[nodiscard]] auto sigmgr_sig_dfl() noexcept -> void (*)(int)
{
  return SIG_DFL;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast)
}
[[nodiscard]] auto sigmgr_sig_ign() noexcept -> void (*)(int)
{
  return SIG_IGN;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast)
}
#endif

#if GTOPT_PLATFORM_POSIX
/// Whether the forwarding handler is installed for @p sig (job-control
/// signals keep their default disposition).
[[nodiscard]] constexpr bool sigmgr_forwards(int sig) noexcept
{
  return sig != SIGTSTP && sig != SIGCONT;
}
#endif

#if GTOPT_PLATFORM_POSIX
/// `timespec` of @p d through typed chrono durations (no casts).
[[maybe_unused, nodiscard]] timespec sigmgr_timespec(
    std::chrono::nanoseconds d) noexcept
{
  const auto secs = std::chrono::floor<std::chrono::duration<std::time_t>>(d);
  const auto nsecs =
      std::chrono::duration_cast<std::chrono::duration<long, std::nano>>(
          d - secs);
  return timespec {
      .tv_sec = secs.count(),
      .tv_nsec = nsecs.count(),
  };
}
#endif

/// One line of the dispatcher for the log.  The dispatcher never calls
/// spdlog itself: a blocked sink (a paused `| less`, a stuck NFS log)
/// would stop it from taking the next signal, and "press Ctrl-C again to
/// exit" would no longer hold.  It queues the line here; the relay
/// thread logs it.
struct SigmgrLogLine
{
  spdlog::level::level_enum level {spdlog::level::info};
  std::string text;
};

class SigmgrLogRelay
{
public:
  void start()
  {
    m_thread_ =
        std::jthread {[this](const std::stop_token& stoken) { run(stoken); }};
  }

  /// Stop and join (drains what is queued).
  void stop() noexcept
  {
    if (m_thread_.joinable()) {
      m_thread_.request_stop();
      m_cv_.notify_all();
      m_thread_.join();
    }
  }

  /// Never blocks on a sink: only the queue mutex, held briefly.
  void post(spdlog::level::level_enum level, std::string text)
  {
    {
      const std::scoped_lock lock(m_mutex_);
      m_queue_.push_back(SigmgrLogLine {
          .level = level,
          .text = std::move(text),
      });
    }
    m_cv_.notify_one();
  }

private:
  void run(const std::stop_token& stoken)
  {
    platform::set_current_thread_name("gtopt-siglog");
    for (;;) {
      std::deque<SigmgrLogLine> batch;
      {
        std::unique_lock lock(m_mutex_);
        m_cv_.wait(lock, stoken, [this] { return !m_queue_.empty(); });
        batch.swap(m_queue_);
      }
      for (const auto& line : batch) {
        try {
          GTOPT_LOG(line.level, "{}", line.text);
        } catch (...) {  // NOLINT(bugprone-empty-catch)
          // Best effort: a logging failure must not end the relay.
        }
      }
      if (!batch.empty() && batch.back().level >= spdlog::level::warn) {
        flush_default_logger_best_effort();
      }
      if (stoken.stop_requested()) {
        const std::scoped_lock lock(m_mutex_);
        if (m_queue_.empty()) {
          return;
        }
      }
    }
  }

  std::mutex m_mutex_;
  std::condition_variable_any m_cv_;
  std::deque<SigmgrLogLine> m_queue_;
  std::jthread m_thread_;
};

/// SignalDispatcher state.  Leaked on purpose: the thread is joined by
/// `SignalManager::shutdown()` (standalone main) before static
/// destruction, and a process that exits without it must not join a
/// thread from a static destructor while spdlog is being torn down.
struct SignalDispatcherState
{
  std::mutex mutex;
  std::jthread thread;
  SigmgrLogRelay relay;
  SignalManager::Config config;
  std::atomic<SignalHandling> mode {SignalHandling::graceful};
  std::atomic<bool> active {false};
  std::chrono::steady_clock::time_point started {};
};

SignalDispatcherState& signal_dispatcher_state()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* state = new SignalDispatcherState;
  return *state;
}

void sigmgr_write_stderr(std::string_view text) noexcept
{
  // Best effort, async-signal-safe.
#if GTOPT_PLATFORM_POSIX
  [[maybe_unused]] const auto n =
      ::write(STDERR_FILENO, text.data(), text.size());
#else
  [[maybe_unused]] const auto n =
      ::_write(2, text.data(), static_cast<unsigned>(text.size()));
#endif
}

#if GTOPT_PLATFORM_POSIX

/// Async-signal-safe crash line, then the default action (core dump).
extern "C" void gtopt_crash_reporter(int sig)
{
  const char* name = "fatal signal";
  switch (sig) {
    case SIGSEGV:
      name = "SIGSEGV";
      break;
    case SIGBUS:
      name = "SIGBUS";
      break;
    case SIGFPE:
      name = "SIGFPE";
      break;
    case SIGILL:
      name = "SIGILL";
      break;
    case SIGABRT:
      name = "SIGABRT";
      break;
    default:
      break;
  }
  sigmgr_write_stderr("\ngtopt: fatal ");
  sigmgr_write_stderr(std::string_view {name, std::strlen(name)});
  sigmgr_write_stderr(
      ": default action follows (core dump when `ulimit -c` allows)\n");
  // Push the log's last lines to disk first: wakes the
  // crash flusher thread and waits for it at most
  // `log_crash_flush_timeout` (sem_post + nanosleep, async-signal-safe);
  // a flush stuck behind a lock the crash holds just times out.
  std::ignore = log_crash_flush_signal_safe();
  // SA_RESETHAND already restored SIG_DFL; SA_NODEFER lets this raise be
  // delivered at once.
  (void)::raise(sig);
}

/// Async-signal-safe forwarding handler of the handled signals.  It runs
/// only on a thread that unblocked them (every gtopt thread blocks them):
/// pass the signal on to the dispatcher, which takes it with
/// `sigtimedwait` as usual.  Without a dispatcher, restore the default
/// disposition; the signal, blocked while this handler runs, is
/// re-delivered with it on return (the behaviour without a manager).
extern "C" void gtopt_signal_forwarder(int sig)
{
  const int saved_errno = errno;
  if (g_sigmgr_dispatcher_running.load(std::memory_order_acquire)) {
    (void)::pthread_kill(
        g_sigmgr_dispatcher_tid.load(std::memory_order_acquire), sig);
  } else {
    struct sigaction dfl {};
    dfl.sa_handler = sigmgr_sig_dfl();
    (void)::sigemptyset(&dfl.sa_mask);
    (void)::sigaction(sig, &dfl, nullptr);
    (void)::pthread_kill(::pthread_self(), sig);
  }
  errno = saved_errno;
}

#  if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool k_sigmgr_sanitizer_build = true;
#  elifdef __has_feature
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool k_sigmgr_sanitizer_build = true;
#    else
constexpr bool k_sigmgr_sanitizer_build = false;
#    endif
#  else
constexpr bool k_sigmgr_sanitizer_build = false;
#  endif

void sigmgr_install_crash_reporters() noexcept
{
  if constexpr (k_sigmgr_sanitizer_build) {
    return;  // the sanitizer runtime owns these handlers
  }
  for (const int sig : k_sigmgr_crash_signals) {
    struct sigaction old {};
    if (::sigaction(sig, nullptr, &old) != 0) {
      continue;
    }
    // Keep somebody else's handler (a debugger, a test framework).
    if (!sigmgr_plain_handler_is(old, sigmgr_sig_dfl())) {
      continue;
    }
    struct sigaction sa {};
    sa.sa_handler = &gtopt_crash_reporter;
    std::ignore = ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    if (::sigaction(sig, &sa, nullptr) != 0) {
      sigmgr_setup_warning("cannot install the crash reporter", sig, errno);
    }
  }
}

/// Install the forwarding handler for the handled signals (see
/// `gtopt_signal_forwarder`).
void sigmgr_install_forwarders() noexcept
{
  for (const int sig : sigmgr_handled()) {
    if (!sigmgr_forwards(sig)) {
      continue;
    }
    struct sigaction sa {};
    sa.sa_handler = &gtopt_signal_forwarder;
    sa.sa_mask = g_sigmgr_handled_set;
    sa.sa_flags = SA_RESTART;
    if (::sigaction(sig, &sa, nullptr) != 0) {
      sigmgr_setup_warning("cannot install the forwarding handler", sig, errno);
    }
  }
}

extern "C" void gtopt_signal_reset_in_child()
{
  SignalManager::reset_in_child();
}

/// Unblock @p sig in the calling thread and send it to this thread with
/// its default disposition; re-block afterwards.
void sigmgr_raise_default(int sig) noexcept
{
  sigset_t one;
  std::ignore = ::sigemptyset(&one);
  std::ignore = ::sigaddset(&one, sig);
  struct sigaction dfl {};
  dfl.sa_handler = sigmgr_sig_dfl();
  std::ignore = ::sigemptyset(&dfl.sa_mask);
  struct sigaction old {};
  std::ignore = ::sigaction(sig, &dfl, &old);
  std::ignore = ::pthread_sigmask(SIG_UNBLOCK, &one, nullptr);
  std::ignore = ::pthread_kill(::pthread_self(), sig);
  std::ignore = ::pthread_sigmask(SIG_BLOCK, &one, nullptr);
  std::ignore = ::sigaction(sig, &old, nullptr);
}

[[nodiscard]] bool sigmgr_sigcont_pending() noexcept
{
  sigset_t pending;
  std::ignore = ::sigemptyset(&pending);
  if (::sigpending(&pending) != 0) {
    return false;
  }
  return ::sigismember(&pending, SIGCONT) == 1;
}

#else  // GTOPT_PLATFORM_WINDOWS

/// Windows Error Reporting owns crashes (no core file to annotate).
void sigmgr_install_crash_reporters() noexcept {}

/// The `os` pass-through: a native signal (SIGINT, SIGTERM) gets its C
/// runtime default action; a virtual one has no default action.
void sigmgr_raise_default(int sig) noexcept
{
  if (platform::is_native_signal(sig)) {
    std::ignore = std::signal(sig, SIG_DFL);  // NOLINT(*-cstyle-cast)
    std::ignore = std::raise(sig);
  }
}

/// Job control does not exist on Windows.
[[nodiscard]] bool sigmgr_sigcont_pending() noexcept
{
  return false;
}

#endif

[[nodiscard]] bool sigmgr_handles(int sig) noexcept
{
  return std::ranges::contains(sigmgr_handled(), sig);
}

#if GTOPT_PLATFORM_POSIX
/// The signal `shutdown()` sends to wake the dispatcher (0: none).
[[nodiscard]] int sigmgr_wake_signal() noexcept
{
  if (sigmgr_handles(SIGUSR2)) {
    return SIGUSR2;
  }
  const auto handled = sigmgr_handled();
  const auto it = std::ranges::find_if(handled, &sigmgr_forwards);
  return it != handled.end() ? *it : 0;
}
#endif

[[nodiscard]] std::string sigmgr_seconds(std::chrono::steady_clock::duration d)
{
  return std::format("{:.1f}", std::chrono::duration<double>(d).count());
}

class SignalDispatcher
{
public:
  explicit SignalDispatcher(SignalDispatcherState& state)
      : m_state_(state)
  {
  }

#if GTOPT_PLATFORM_WINDOWS
  void run(const std::stop_token& stoken)
  {
    platform::set_current_thread_name("gtopt-signals");
    auto& src = sigmgr_win();
    const auto poll = m_state_.config.poll;
    const auto poll_ms = static_cast<DWORD>(std::max<std::int64_t>(
        1,
        std::chrono::duration_cast<std::chrono::milliseconds>(poll).count()));
    std::array<HANDLE, 4> handles {};
    DWORD count = 0;
    for (HANDLE h : {src.wake, src.stop, src.checkpoint, src.status}) {
      if (h != nullptr) {
        handles.at(count++) = h;
      }
    }
    auto last_tick = m_state_.started;  // see the POSIX run()
    while (!stoken.stop_requested()) {
      // The wait itself resets the auto-reset event it returns for, so
      // that one is taken by index; the others are polled below.
      const DWORD woke =
          ::WaitForMultipleObjects(count, handles.data(), FALSE, poll_ms);
      HANDLE fired = nullptr;
      if (woke >= WAIT_OBJECT_0 && woke < WAIT_OBJECT_0 + count) {
        fired = handles.at(woke - WAIT_OBJECT_0);
      }
      const auto now = std::chrono::steady_clock::now();
      m_estimator_.on_wake(now, last_tick, poll);
      check_interrupt_stall(now);
      if (stoken.stop_requested()) {
        break;
      }
      std::vector<int> sigs;
      for (int n = src.pending_int.exchange(0); n > 0; --n) {
        sigs.push_back(SIGINT);
      }
      for (int n = src.pending_term.exchange(0); n > 0; --n) {
        sigs.push_back(SIGTERM);
      }
      // Auto-reset events: a zero-timeout wait consumes one that is set.
      const auto take = [fired](HANDLE h)
      {
        return h != nullptr
            && (h == fired || ::WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
      };
      if (take(src.stop)) {
        sigs.push_back(SIGTERM);
      }
      if (take(src.checkpoint)) {
        sigs.push_back(SIGUSR1);
      }
      if (take(src.status)) {
        sigs.push_back(SIGUSR2);
      }
      for (const int sig : sigs) {
        try {
          handle(sig, now, last_tick, poll);
        } catch (...) {  // NOLINT(bugprone-empty-catch)
          // Never let a logging failure kill the dispatcher.
        }
      }
      last_tick = std::chrono::steady_clock::now();
    }
  }
#else
  void run(const std::stop_token& stoken)
  {
    platform::set_current_thread_name("gtopt-signals");
    // Start from the time `start()` ran, not from this thread's first
    // instruction: under load a new thread can wait seconds for a CPU,
    // and a SIGSTOP / SIGCONT in that window must still show up as a gap
    // (with `now()` here the stop was invisible and the SIGCONT booked
    // nothing).  A late start without a stop is aged out by the
    // estimator's freshness window.
    auto last_tick = m_state_.started;
    const auto poll = m_state_.config.poll;
#  ifdef __APPLE__
    // Darwin has no sigtimedwait / sigwaitinfo.
    const auto timed_wait = [poll]
    { return detail::sigtimedwait_polling(g_sigmgr_handled_set, poll); };
#  else
    const timespec timeout = sigmgr_timespec(poll);
    const auto timed_wait = [&timeout]
    {
      siginfo_t info {};
      return ::sigtimedwait(&g_sigmgr_handled_set, &info, &timeout);
    };
#  endif
    while (!stoken.stop_requested()) {
      const int sig = timed_wait();
      const auto now = std::chrono::steady_clock::now();
      // A wake-up far later than `poll` means the process was stopped
      // (SIGSTOP from outside); the estimator keeps the recent gap for
      // the SIGCONT that may only arrive at a later wake-up.
      m_estimator_.on_wake(now, last_tick, poll);
      check_interrupt_stall(now);
      if (sig < 0) {
        last_tick = now;
        continue;
      }
      if (stoken.stop_requested()) {
        break;
      }
      try {
        handle(sig, now, last_tick, poll);
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // Never let a logging failure kill the dispatcher.
      }
      last_tick = std::chrono::steady_clock::now();
    }
  }
#endif

private:
  void post(spdlog::level::level_enum level, std::string text)
  {
    m_state_.relay.post(level, std::move(text));
  }

  void handle(int sig,
              std::chrono::steady_clock::time_point now,
              std::chrono::steady_clock::time_point last_tick,
              std::chrono::milliseconds poll)
  {
    auto& pc = ProcessControl::instance();
    const auto mode = m_state_.mode.load(std::memory_order_acquire);
    const auto name = signal_name(sig);
    switch (decide_signal_action(sig, m_counters_, mode)) {
      case SignalAction::graceful_stop:
        pc.request_stop(StopLevel::graceful, name);
        if (sig == SIGINT) {
          post(spdlog::level::warn,
               "SIGINT (Ctrl-C) received: saving cuts and outputs, then "
               "stopping (press Ctrl-C again to exit immediately)");
        } else {
          post(spdlog::level::warn,
               std::format("{} received: saving cuts and outputs, then "
                           "stopping (send again to stop faster, a third "
                           "time to exit immediately)",
                           name));
        }
        break;
      case SignalAction::fast_stop:
        pc.request_stop(StopLevel::fast, name);
        post(spdlog::level::warn,
             std::format(
                 "{} received again: fast stop — skipping optional outputs "
                 "(simulation pass, solution files); cuts and status are "
                 "still saved (send once more to exit immediately)",
                 name));
        break;
      case SignalAction::force_exit:
        force_exit(name);
        break;
      case SignalAction::checkpoint:
        pc.request_checkpoint();
        post(spdlog::level::info,
             "SIGUSR1 received: checkpoint requested — SDDP / cascade save "
             "cuts and status at the next safe point (the monolithic method "
             "has none and ignores it); the run continues");
        break;
      case SignalAction::status:
        log_status(now);
        break;
      case SignalAction::suspend:
        suspend(now);
        break;
      case SignalAction::resumed:
        resumed(now, last_tick, poll);
        break;
      case SignalAction::reraise_default:
        // Terminal for most signals: stderr only, like `force_exit`.
        sigmgr_write_stderr(std::format(
            "\ngtopt: {} received (signal_handling = os): default action\n",
            name));
        // the default action may terminate: no temporary left behind,
        // and the log's tail on disk (bounded)
        sigmgr_run_exit_cleanup();
        std::ignore = log_crash_flush_signal_safe();
        sigmgr_raise_default(sig);
        break;
      case SignalAction::ignore:
        post(spdlog::level::warn,
             std::format("{} received and ignored (gtopt does not use it)",
                         name));
        break;
    }
  }

  /// The user's last resort before `kill -9`: no lock another thread can
  /// hold (no spdlog, no flush), one `write(2)` line and `_exit`.
  void force_exit(const std::string& name) const
  {
    sigmgr_write_stderr(std::format(
        "\ngtopt: {} received again: exiting immediately (exit code {}); "
        "outputs of the current run are incomplete\n",
        name,
        exit_code::forced_exit));
    // Temporaries / staging files: in this dispatcher
    // thread, never in an async signal handler; the cleanup only
    // try-locks its registry, so it cannot hang here.
    sigmgr_run_exit_cleanup();
    // The log's tail, through the crash flusher thread
    // with a bounded wait: this thread still never blocks on a lock
    // another thread can hold.
    std::ignore = log_crash_flush_signal_safe();
    if (m_state_.config.exit_fn != nullptr) {
      m_state_.config.exit_fn(exit_code::forced_exit);
      return;
    }
    ::_exit(exit_code::forced_exit);
  }

  /// internal #1115: a stop raised the solver interrupt word but the
  /// interruptible solve has not returned.  Most backends return within a
  /// pivot or a node; some phases never check (HiGHS 1.16: the LP
  /// relaxations inside a MIP run on an inner HiGHS object without the
  /// interrupt callback), so say once why the stop is not taking effect
  /// and how to force it.
  void check_interrupt_stall(std::chrono::steady_clock::time_point now)
  {
    const auto& pc = ProcessControl::instance();
    const bool stalled = pc.stop_requested() && solver_interrupt_requested()
        && pc.interruptible_solves_in_flight() > 0;
    const auto waited = m_stall_watch_.on_tick(now, stalled);
    if (!waited) {
      return;
    }
    post(spdlog::level::warn,
         std::format(
             "stop requested {} s ago, but the running solve has not "
             "returned: its solver does not check the interrupt in its "
             "current phase (HiGHS: the LP relaxations inside a MIP); it "
             "stops once that phase ends.  Send the stop signal again to "
             "escalate (a third SIGTERM or a second Ctrl-C exits "
             "immediately, exit code {}, with no solution written)",
             sigmgr_seconds(*waited),
             exit_code::forced_exit));
  }

  void log_status(std::chrono::steady_clock::time_point now)
  {
    const auto& pc = ProcessControl::instance();
    const auto lines = pc.collect_status();
    const auto level = pc.stop_level();
    const auto stop = level == StopLevel::none
        ? std::string {}
        : std::format(", stop requested ({})",
                      level == StopLevel::fast ? "fast" : "graceful");
    post(spdlog::level::info,
         std::format("SIGUSR2: gtopt running for {} s (suspended {} s){}",
                     sigmgr_seconds(now - m_state_.started),
                     sigmgr_seconds(pc.total_suspended()),
                     stop));
    for (const auto& line : lines) {
      post(spdlog::level::info, std::format("SIGUSR2: {}", line));
    }
  }

  void suspend(std::chrono::steady_clock::time_point now)
  {
    auto& pc = ProcessControl::instance();
    post(spdlog::level::info,
         "SIGTSTP received: suspending (resume with `fg` or SIGCONT; time "
         "limits do not count the suspension unless "
         "time_limits_count_suspended = true)");
    // Publish the start BEFORE stopping: the workers resume at the same
    // instant as this thread, and must not see the suspension as elapsed
    // time before the SIGCONT is recorded.
    pc.begin_suspension(now);
    m_estimator_.on_suspend(now);
    // The default action of SIGTSTP stops the WHOLE process; the shell
    // then sees the job stopped by SIGTSTP, exactly as without a manager.
    sigmgr_raise_default(SIGTSTP);
    if (sigmgr_sigcont_pending()) {
      return;
    }
    if (!sigmgr_handles(SIGCONT)) {
      // SIGCONT was ignored at startup: it is never pending here, so this
      // test cannot tell a real stop from a discarded one.  Do not stop a
      // second time; close the interval (it cannot be measured).
      m_estimator_.cancel_suspend();
      pc.record_suspension(std::chrono::steady_clock::duration::zero());
      return;
    }
    // Not stopped: the kernel discards SIGTSTP for an orphaned process
    // group (setsid, a daemon, a wrapper's own session).  The request was
    // explicit, so stop with SIGSTOP, which cannot be discarded; SIGCONT
    // resumes the process and the dispatcher accounts the suspension.
    // Queued like every dispatcher line (never a direct spdlog call):
    // the relay may only log it after the resume, but it lands in the log.
    post(spdlog::level::info,
         "SIGTSTP: the process group has no job control (orphaned); "
         "stopping with SIGSTOP (resume with SIGCONT)");
    // Thread-directed, like raise(): this thread takes the stop on its
    // way out of the syscall, so the process is stopped before the call
    // returns.  Either way the open suspension stays set, and the SIGCONT
    // that resumes the process closes the interval.
#if GTOPT_PLATFORM_POSIX
    std::ignore = ::raise(SIGSTOP);
#endif
  }

  void resumed(std::chrono::steady_clock::time_point now,
               std::chrono::steady_clock::time_point last_tick,
               std::chrono::milliseconds poll)
  {
    const auto away = m_estimator_.on_resume(now, last_tick, poll);
    if (!away) {
      post(spdlog::level::debug, "SIGCONT received");
      return;
    }
    ProcessControl::instance().record_suspension(*away);
    post(spdlog::level::info,
         std::format("SIGCONT: resumed after {} s suspended",
                     sigmgr_seconds(*away)));
  }

  SignalDispatcherState& m_state_;  // NOLINT(*-avoid-const-or-ref-data-members)
  SignalCounters m_counters_ {};
  detail::SuspensionEstimator m_estimator_ {};
  detail::InterruptStallWatch m_stall_watch_ {};
};

}  // namespace

std::span<const int> SignalManager::handled_signals() noexcept
{
  if (!sigmgr_ready()) {
    return {};
  }
  return sigmgr_handled();
}

SignalHandling SignalManager::mode_from_args_and_env(
    std::span<const std::string> args) noexcept
{
  constexpr std::string_view flag = "--signal-handling";
  // The option parser's own table: a value it rejects starts the manager
  // (graceful) and the parser reports the error.
  const auto parse = [](std::string_view v) noexcept
  {
    return enum_from_name<SignalHandling>(v).value_or(SignalHandling::graceful);
  };
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view a = args[i];
    if (a == flag && i + 1 < args.size()) {
      return parse(args[i + 1]);
    }
    if (a.starts_with(flag) && a.size() > flag.size() && a[flag.size()] == '=')
    {
      return parse(a.substr(flag.size() + 1));
    }
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread exists
  if (const char* env = std::getenv("GTOPT_SIGNAL_HANDLING"); env != nullptr) {
    return parse(env);
  }
  return SignalHandling::graceful;
}

#if GTOPT_PLATFORM_WINDOWS

namespace
{
/// `Local\gtopt-<what>-<pid>`: an auto-reset event another process of
/// the same session can set (`SetEvent`) to deliver a virtual signal.
[[nodiscard]] HANDLE sigmgr_named_event(std::string_view what) noexcept
{
  try {
    const auto name =
        std::format("Local\\gtopt-{}-{}", what, platform::current_pid());
    const std::wstring wide(name.begin(), name.end());  // ASCII only
    return ::CreateEventW(nullptr, FALSE, FALSE, wide.c_str());
  } catch (...) {
    return nullptr;
  }
}
}  // namespace

void SignalManager::block_handled_signals() noexcept
{
  auto expected = SigmgrState::none;
  if (!g_sigmgr_state.compare_exchange_strong(
          expected, SigmgrState::initialising, std::memory_order_acq_rel))
  {
    while (g_sigmgr_state.load(std::memory_order_acquire) != SigmgrState::ready)
    {
      g_sigmgr_state.wait(SigmgrState::initialising, std::memory_order_acquire);
    }
    return;
  }
  auto& src = sigmgr_win();
  src.wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
  src.stop = sigmgr_named_event("stop");
  src.checkpoint = sigmgr_named_event("checkpoint");
  src.status = sigmgr_named_event("status");
  g_sigmgr_handled_count = 0;
  g_sigmgr_handled.at(g_sigmgr_handled_count++) = SIGTERM;
  g_sigmgr_handled.at(g_sigmgr_handled_count++) = SIGINT;
  if (src.checkpoint != nullptr) {
    g_sigmgr_handled.at(g_sigmgr_handled_count++) = SIGUSR1;
  }
  if (src.status != nullptr) {
    g_sigmgr_handled.at(g_sigmgr_handled_count++) = SIGUSR2;
  }
  if (::SetConsoleCtrlHandler(&gtopt_console_ctrl_handler, TRUE) == 0) {
    sigmgr_setup_warning(
        "SetConsoleCtrlHandler failed", 0, static_cast<int>(::GetLastError()));
  }
  g_sigmgr_state.store(SigmgrState::ready, std::memory_order_release);
  g_sigmgr_state.notify_all();
}

void SignalManager::reset_in_child() noexcept {}

bool SignalManager::restore_defaults() noexcept
{
  if (!sigmgr_ready() || active()) {
    return false;
  }
  return ::SetConsoleCtrlHandler(&gtopt_console_ctrl_handler, FALSE) != 0;
}

#else

void SignalManager::block_handled_signals() noexcept
{
  auto expected = SigmgrState::none;
  if (!g_sigmgr_state.compare_exchange_strong(
          expected, SigmgrState::initialising, std::memory_order_acq_rel))
  {
    // Already decided (or being decided by another thread): wait for the
    // published set, then block the same set in this thread.
    while (g_sigmgr_state.load(std::memory_order_acquire) != SigmgrState::ready)
    {
      g_sigmgr_state.wait(SigmgrState::initialising, std::memory_order_acquire);
    }
    std::ignore = ::pthread_sigmask(SIG_BLOCK, &g_sigmgr_handled_set, nullptr);
    return;
  }
  std::ignore = ::sigemptyset(&g_sigmgr_handled_set);
  g_sigmgr_handled_count = 0;
  for (const int sig : k_sigmgr_candidates) {
    struct sigaction old {};
    if (::sigaction(sig, nullptr, &old) != 0) {
      continue;
    }
    // A signal the parent left ignored (SIGHUP under nohup, SIGINT of a
    // background job of a non-interactive shell) stays ignored: on Linux
    // a blocked signal is queued even when ignored, so sigwait would
    // otherwise receive it.
    if (sigmgr_plain_handler_is(old, sigmgr_sig_ign())) {
      continue;
    }
    std::ignore = ::sigaddset(&g_sigmgr_handled_set, sig);
    g_sigmgr_handled.at(g_sigmgr_handled_count++) = sig;
  }
  if (const int rc =
          ::pthread_sigmask(SIG_BLOCK, &g_sigmgr_handled_set, nullptr);
      rc != 0)
  {
    sigmgr_setup_warning("pthread_sigmask failed", 0, rc);
  }

  struct sigaction ign {};
  ign.sa_handler = sigmgr_sig_ign();
  std::ignore = ::sigemptyset(&ign.sa_mask);
  struct sigaction old_pipe {};
  if (::sigaction(SIGPIPE, &ign, &old_pipe) == 0) {
    g_sigmgr_pipe_ignored = true;
  } else {
    sigmgr_setup_warning("cannot ignore SIGPIPE", 0, errno);
  }
  if (const int rc =
          ::pthread_atfork(nullptr, nullptr, &gtopt_signal_reset_in_child);
      rc != 0)
  {
    sigmgr_setup_warning(
        "pthread_atfork failed (fork children keep the blocked mask)", 0, rc);
  }
  // Publish the set (and the dispositions above) before anybody reads it.
  g_sigmgr_state.store(SigmgrState::ready, std::memory_order_release);
  g_sigmgr_state.notify_all();
  sigmgr_install_forwarders();
}

void SignalManager::reset_in_child() noexcept
{
  // Async-signal-safe (fork child): lock-free atomic load, sigaction,
  // sigprocmask; no throwing accessor.
  if (!sigmgr_ready()) {
    return;
  }
  struct sigaction dfl {};
  dfl.sa_handler = sigmgr_sig_dfl();
  (void)::sigemptyset(&dfl.sa_mask);
  for (const int sig : sigmgr_handled()) {
    (void)::sigaction(sig, &dfl, nullptr);
  }
  if (g_sigmgr_pipe_ignored) {
    (void)::sigaction(SIGPIPE, &dfl, nullptr);
  }
  (void)::sigprocmask(SIG_UNBLOCK, &g_sigmgr_handled_set, nullptr);
}

bool SignalManager::restore_defaults() noexcept
{
  if (!sigmgr_ready() || active()) {
    return false;
  }
  for (const int sig : sigmgr_handled()) {
    const bool keep_default = sig == SIGTERM || sig == SIGINT || sig == SIGHUP
        || sig == SIGTSTP || sig == SIGCONT;
    struct sigaction sa {};
    sa.sa_handler = keep_default ? sigmgr_sig_dfl() : sigmgr_sig_ign();
    std::ignore = ::sigemptyset(&sa.sa_mask);
    std::ignore = ::sigaction(sig, &sa, nullptr);
  }
  return ::pthread_sigmask(SIG_UNBLOCK, &g_sigmgr_handled_set, nullptr) == 0;
}

#endif  // GTOPT_PLATFORM_*

void SignalManager::start(const Config& config)
{
  auto& st = signal_dispatcher_state();
  const std::scoped_lock lock(st.mutex);
  if (st.active.load()) {
    return;
  }
  block_handled_signals();
  st.config = config;
  st.mode.store(config.mode, std::memory_order_release);
  st.started = std::chrono::steady_clock::now();
  if (config.crash_reporters) {
    sigmgr_install_crash_reporters();
  }
  st.relay.start();
  st.thread = std::jthread {[&st](const std::stop_token& stoken)
                            {
                              SignalDispatcher dispatcher {st};
                              dispatcher.run(stoken);
                            }};
  // Published before `start` returns, so a forwarded signal never finds
  // the dispatcher missing.
#if GTOPT_PLATFORM_POSIX
  g_sigmgr_dispatcher_tid.store(st.thread.native_handle(),
                                std::memory_order_release);
#endif
  g_sigmgr_dispatcher_running.store(true, std::memory_order_release);
  st.active.store(true, std::memory_order_release);
}

void SignalManager::shutdown() noexcept
{
  auto& st = signal_dispatcher_state();
  const std::scoped_lock lock(st.mutex);
  if (!st.active.load()) {
    return;
  }
  // Forwarded signals fall back to their default action from here on.
  g_sigmgr_dispatcher_running.store(false, std::memory_order_release);
  st.thread.request_stop();
  // Wake the dispatcher now instead of after up to one `poll`: a
  // thread-directed handled signal ends its `sigtimedwait`, and the loop
  // sees the stop request before acting on it (SIGUSR2 preferred: at
  // worst a coinciding status request is dropped; never SIGCONT, which
  // would discard a pending stop signal).
#if GTOPT_PLATFORM_POSIX
  if (const auto wake = sigmgr_wake_signal(); wake != 0) {
    std::ignore = ::pthread_kill(st.thread.native_handle(), wake);
  }
#else
  if (sigmgr_win().wake != nullptr) {
    ::SetEvent(sigmgr_win().wake);
  }
#endif
  if (st.thread.joinable()) {
    st.thread.join();
  }
  st.relay.stop();
  st.active.store(false, std::memory_order_release);
}

void SignalManager::set_exit_cleanup(void (*fn)() noexcept) noexcept
{
  sigmgr_exit_cleanup().store(fn, std::memory_order_release);
}

bool SignalManager::active() noexcept
{
  return signal_dispatcher_state().active.load(std::memory_order_acquire);
}

void SignalManager::set_mode(SignalHandling mode) noexcept
{
  signal_dispatcher_state().mode.store(mode, std::memory_order_release);
}

SignalHandling SignalManager::mode() noexcept
{
  return signal_dispatcher_state().mode.load(std::memory_order_acquire);
}

SignalHandling SignalManager::early_init(std::span<const std::string> args)
{
  const auto mode = mode_from_args_and_env(args);
  if (mode == SignalHandling::os) {
    signal_dispatcher_state().mode.store(mode, std::memory_order_release);
    return mode;
  }
  start(Config {.mode = mode});
  return mode;
}

#if GTOPT_PLATFORM_POSIX
SignalManager::SpawnAttr::SpawnAttr() noexcept
{
  if (!sigmgr_ready()) {
    return;  // no manager: the child inherits exactly what it always did
  }
  if (::posix_spawnattr_init(&m_attr_) != 0) {
    return;
  }
  sigset_t empty;
  std::ignore = ::sigemptyset(&empty);
  sigset_t defaults = g_sigmgr_handled_set;
  if (g_sigmgr_pipe_ignored) {
    std::ignore = ::sigaddset(&defaults, SIGPIPE);
  }
  const bool ok = ::posix_spawnattr_setsigmask(&m_attr_, &empty) == 0
      && ::posix_spawnattr_setsigdefault(&m_attr_, &defaults) == 0
      && ::posix_spawnattr_setflags(&m_attr_, k_sigmgr_spawn_flags) == 0;
  if (!ok) {
    std::ignore = ::posix_spawnattr_destroy(&m_attr_);
    return;
  }
  m_ok_ = true;
}

SignalManager::SpawnAttr::~SpawnAttr() noexcept
{
  if (m_ok_) {
    std::ignore = ::posix_spawnattr_destroy(&m_attr_);
  }
}
#endif

#if GTOPT_PLATFORM_POSIX
namespace detail
{

int sigtimedwait_polling(const sigset_t& set,
                         std::chrono::nanoseconds timeout) noexcept
{
  using clock = std::chrono::steady_clock;
  constexpr auto step = std::chrono::milliseconds {10};
  constexpr int max_signal = 64;  // Linux real-time signals end at 64
  const auto deadline = clock::now() + timeout;
  for (;;) {
    sigset_t pending {};
    if (::sigpending(&pending) == 0) {
      for (int sig = 1; sig <= max_signal; ++sig) {
        if (::sigismember(&set, sig) != 1 || ::sigismember(&pending, sig) != 1)
        {
          continue;
        }
        // Pending and blocked: sigwait returns at once.
        sigset_t one {};
        std::ignore = ::sigemptyset(&one);
        std::ignore = ::sigaddset(&one, sig);
        int got = 0;
        if (::sigwait(&one, &got) == 0) {
          return got;
        }
      }
    }
    const auto now = clock::now();
    if (now >= deadline) {
      errno = EAGAIN;
      return -1;
    }
    std::this_thread::sleep_for(
        std::min<clock::duration>(step, deadline - now));
  }
}

}  // namespace detail
#endif  // GTOPT_PLATFORM_POSIX

}  // namespace gtopt
