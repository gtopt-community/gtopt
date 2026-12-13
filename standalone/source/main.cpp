#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/gtopt_cli.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/malloc_tuning.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_registry.hpp>

// ---- jemalloc runtime configuration ----
// When jemalloc is linked (GTOPT_HAVE_JEMALLOC, set by CMake), bake a good
// default into the binary via jemalloc's `malloc_conf` symbol.
// `background_thread:true` runs a dedicated purge thread so freed pages are
// returned to the OS OFF the allocating hot path.  Measured on the 2-year
// Maule/Laja SDDP parity case (CPLEX, one iteration): peak RSS 35.6 -> 25.5 GB
// (-28%) and wall 19:47 -> 16:43 (-15%).  Without it, jemalloc's stock default
// (background_thread:false, dirty_decay_ms:10000) purges inline and bloats RSS
// to glibc-like levels — i.e. merely *linking* jemalloc buys little; the
// background thread is what delivers the win.  Reducing narenas / percpu_arena
// / shorter decay added nothing (or hurt wall) in the sweep, so we ship only
// this one knob.
//
// The `MALLOC_CONF` environment variable still overrides this (higher priority
// than the symbol), so operators can tune further at runtime.  One such
// tuning has its own switch: `--malloc-thp` / `$GTOPT_MALLOC_THP=1` adds
// `thp:always,metadata_thp:always` (default off; see apply_malloc_thp).
// extern "C" gives the exact unmangled name jemalloc looks up in the dynamic
// symbol table; [[gnu::used, gnu::retain]] keeps it under --gc-sections.
#ifdef GTOPT_HAVE_JEMALLOC
extern "C"
{
extern const char* malloc_conf;
[[gnu::used, gnu::retain]] const char* malloc_conf = "background_thread:true";
// jemalloc's introspection call (unprefixed in the system library).
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
int mallctl(const char* name,
            void* oldp,
            std::size_t* oldlenp,
            void* newp,
            std::size_t newlen);
}
#endif

namespace
{

/// `--malloc-thp` / `$GTOPT_MALLOC_THP` (default off; see
/// gtopt/malloc_tuning.hpp).  jemalloc has already read its options when
/// `main` starts, so the switch puts `thp:always,metadata_thp:always` in
/// front of `$MALLOC_CONF` and executes the binary again, once.  Runs
/// first in `main`: nothing has been set up yet that the exec would lose.
void apply_malloc_thp([[maybe_unused]] const std::vector<std::string>& argv,
                      std::span<const std::string> args)
{
  // NOLINTBEGIN(concurrency-mt-unsafe): read before gtopt starts a thread
  const auto plan = gtopt::plan_malloc_thp(
      args,
      std::getenv(std::string {gtopt::malloc_thp_env}.c_str()),
      std::getenv(std::string {gtopt::malloc_thp_applied_env}.c_str()),
      std::getenv("MALLOC_CONF"));
  // NOLINTEND(concurrency-mt-unsafe)
  if (plan.action == gtopt::MallocThpAction::none) {
    return;
  }
#ifdef GTOPT_HAVE_JEMALLOC
  if (plan.action == gtopt::MallocThpAction::reexec) {
    const auto old_conf = std::getenv("MALLOC_CONF");  // NOLINT
    const std::optional<std::string> saved_conf = old_conf != nullptr
        ? std::optional<std::string> {old_conf}
        : std::nullopt;
    gtopt::platform::set_env("MALLOC_CONF", plan.malloc_conf);
    gtopt::platform::set_env(std::string {gtopt::malloc_thp_applied_env}, "1");
    gtopt::platform::reexec_self(argv);
    // Still here: no exec on this platform, or it failed.  Put the
    // environment back so child processes see what the user set.
    gtopt::platform::unset_env(std::string {gtopt::malloc_thp_applied_env});
    if (saved_conf) {
      gtopt::platform::set_env("MALLOC_CONF", *saved_conf);
    } else {
      gtopt::platform::unset_env("MALLOC_CONF");
    }
    std::cerr << "gtopt: --malloc-thp ignored: could not re-execute the "
                 "binary; set MALLOC_CONF="
              << gtopt::malloc_thp_conf << " in the environment instead\n";
    return;
  }
  // Applied: check what jemalloc actually took, and the system mode.
  const char* thp = nullptr;
  std::size_t len = sizeof(thp);
  if (mallctl("opt.thp", static_cast<void*>(&thp), &len, nullptr, 0) != 0
      || thp == nullptr || std::string_view {thp} != "always")
  {
    std::cerr << "gtopt: --malloc-thp has no effect: jemalloc reports thp="
              << (thp != nullptr ? thp : "(unsupported)")
              << " (a thp: entry in MALLOC_CONF wins over the switch)\n";
    return;
  }
  if (std::ifstream sysfs {"/sys/kernel/mm/transparent_hugepage/enabled"};
      sysfs)
  {
    const std::string text {std::istreambuf_iterator<char> {sysfs}, {}};
    if (gtopt::active_thp_mode(text).value_or("") == "never") {
      std::cerr << "gtopt: --malloc-thp has no effect: transparent huge "
                   "pages are disabled on this host "
                   "(/sys/kernel/mm/transparent_hugepage/enabled = never)\n";
    }
  }
#else
  std::cerr << "gtopt: --malloc-thp ignored: this binary is not linked "
               "with jemalloc\n";
#endif
}

}  // namespace

int main(int argc, char** argv)
{
  // Iterator-pair construction: std::vector(std::from_range, ...) is not
  // available on every supported toolchain (e.g. GCC 14 libstdc++), while
  // the two-iterator form is portable and equivalent here.
  const std::vector<std::string> argv_all(argv, argv + argc);
  const std::vector<std::string> args(argv + 1, argv + argc);

  apply_malloc_thp(argv_all, args);

  // Signal manager FIRST, before any thread exists (the async logger's
  // worker, work pools, Arrow, solver threads): it blocks the handled
  // signals with pthread_sigmask so every thread created later inherits
  // the mask, and starts the one dispatcher thread that takes them with
  // sigtimedwait.  SIGTERM / SIGINT / SIGHUP then mean "save and stop"
  // instead of an immediate kill.  `--signal-handling os` (or
  // $GTOPT_SIGNAL_HANDLING=os) keeps the operating-system defaults and
  // starts nothing.  See gtopt/signal_manager.hpp and docs/usage.md.
  std::ignore = gtopt::SignalManager::early_init(args);

  // Install the async default-logger wrapper at the very first
  // opportunity — BEFORE any `spdlog::set_level` / `spdlog::set_pattern` /
  // env-level load.  Otherwise the short window between `main()` entry
  // and `gtopt_main()` installing the wrapper runs through the
  // synchronous default logger, which serialises every log call on the
  // sink mutex.  If a background monitor thread (CPU sampler, signal
  // handler) fires during that window it would contend with the main
  // thread's setup-time `spdlog::info(...)` calls.
  //
  // Idempotent: a second call from inside `gtopt_main` is a no-op.
  //
  // Note: this unconditionally installs async even when the user passes
  // `--no-async-logger` / `--trace-log`, because CLI parsing has not
  // happened yet.  `gtopt_main` will switch the default logger back to
  // sync once the options are parsed.
  // Sink failures (ENOSPC, EIO, EPIPE, a throwing sink) are counted and
  // noted on stderr (rate limited); they never throw nor end the run.
  gtopt::install_log_error_handler();
  gtopt::install_async_default_logger();

  // Crash / terminate flush: a flusher thread parked on a
  // semaphore, woken by the fatal-signal reporters of the signal manager
  // (async-signal-safe sem_post + bounded wait), plus a std::terminate
  // handler; both flush the default logger, bounded by
  // `log_crash_flush_timeout`, so a core dump keeps the last log lines.
  gtopt::install_log_crash_flush();

  // Everything else (argument parsing, info sub-commands, logging set-up,
  // exit-code mapping) lives in the library so it can be unit tested;
  // see gtopt/gtopt_cli.hpp.
  const int rc = gtopt::gtopt_cli_main(
      args, std::cout, std::cerr, gtopt::platform::stdout_is_terminal());
  if constexpr (gtopt::platform::is_windows) {
    // Stop the solver plugins' worker threads (HiGHS' task executor) and
    // the async logger's workers while they still run.  On Windows
    // ExitProcess terminates every other thread BEFORE the DLLs' static
    // destructors run, so libhighs' executor and spdlog.dll's registry
    // would then join dead workers and the process never exits.
    gtopt::SolverRegistry::instance().shutdown_plugins();
  }
  // Join the dispatcher before static destruction tears spdlog down, then
  // give SIGTERM / SIGINT back to the operating system: the teardown
  // (solver environments, pools, the async logger) can take minutes, and
  // a signal must not stay pending with nobody to take it.
  gtopt::SignalManager::shutdown();
  std::ignore = gtopt::SignalManager::restore_defaults();
  // SIGPIPE is still ignored, so a reader that closed stdout early
  // (`gtopt --help | head`) shows up as a failed stream (EPIPE) instead of
  // a kill: exit quietly with the output-failure code -- unless the run
  // already has a more specific one (stopped, input / internal error).
  std::cout.flush();
  if constexpr (gtopt::platform::is_windows) {
    // Stop the async logger's workers while they still run.  On Windows
    // ExitProcess terminates every other thread BEFORE the DLLs' static
    // destructors run, so spdlog.dll's registry would then join a dead
    // worker under the loader lock and the process never exits.
    gtopt::flush_default_logger_best_effort();
    spdlog::shutdown();
  }
  return gtopt::final_exit_status(rc, !std::cout.fail());
}
