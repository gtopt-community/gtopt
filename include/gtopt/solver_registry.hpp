/**
 * @file      solver_registry.hpp
 * @brief     Dynamic solver plugin registry with dlopen support
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Manages discovery and loading of solver backend plugins at runtime.
 * Plugins are shared libraries (libgtopt_solver_*.so) that export a
 * standard set of C functions for creating SolverBackend instances.
 *
 * By default the registry uses **lazy loading**: plugin files are
 * discovered (filesystem scan) at construction, but dlopen is deferred
 * until a solver is actually requested.  Call load_all_plugins() to
 * force eager loading (e.g. for --solvers listing).
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/plugin_integrity.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_probe_markers.hpp>
#include <sys/types.h>

namespace gtopt
{

/// Load errors that concern @p solver_name: those naming `Solver '<name>'`
/// (library version / pin / shadowing refusals) or its plugin file
/// `libgtopt_solver_<name>` (build-id, build tag, dlopen, ABI).
[[nodiscard]] std::vector<std::string> solver_load_errors(
    std::string_view solver_name, const std::vector<std::string>& load_errors);

/// Error text for a solver that was requested by name but is not
/// available: names it, lists why its plugin was refused (from
/// @p load_errors, see solver_load_errors()) and the solvers available
/// instead.  An explicit request never falls back to another solver.
[[nodiscard]] std::string solver_unavailable_message(
    std::string_view solver_name,
    const std::vector<std::string>& available,
    const std::vector<std::string>& load_errors);

/// Error text when no solver is usable and none was requested by name.
/// When some plugin was REFUSED by an integrity check (a load error
/// carries `k_plugin_refused_marker`), says that plugins were found but
/// every one was refused, lists the load errors (each refusal names its
/// own override) and the generic overrides -- not the install hints,
/// which would send the user after a missing solver that is installed.
/// Otherwise (genuinely no plugin) returns the "No solver plugins found."
/// text with the install hints.
[[nodiscard]] std::string no_solver_message(
    const std::vector<std::string>& load_errors);

/// Environment variable: when true (`1/true/yes/on`), a `GTOPT_SOLVER`
/// whose plugin was REFUSED falls back to the automatic choice with a
/// warning (the old behaviour) instead of failing.
inline constexpr std::string_view k_solver_fallback_on_refused_env =
    "GTOPT_SOLVER_FALLBACK_ON_REFUSED";

/// True when `$GTOPT_SOLVER_FALLBACK_ON_REFUSED` is true (an unparsable
/// value logs a warning and counts as false).
[[nodiscard]] bool solver_fallback_on_refused_from_env();

/// Environment variable: upper bound, in seconds, on one solver-validation
/// probe child (`gtopt --solvers` and every plugin load); default 60 s
/// (`SolverRegistry::default_validation_timeout`).  A child that has not
/// answered by then is killed and its solver is reported as "validation
/// timed out".  Bounds ONLY this administrative probe,
/// never a solve.
inline constexpr std::string_view k_solver_probe_timeout_env =
    "GTOPT_SOLVER_PROBE_TIMEOUT";

/// Parse a `$GTOPT_SOLVER_PROBE_TIMEOUT` value: a positive, finite number
/// of seconds (fractions allowed), clamped to
/// `SolverRegistry::max_validation_timeout`.  `std::nullopt` for anything
/// else (empty, zero, negative, not a number).
[[nodiscard]] std::optional<std::chrono::milliseconds>
parse_solver_probe_timeout(std::string_view text) noexcept;

/// The validation-probe timeout: `$GTOPT_SOLVER_PROBE_TIMEOUT` when set
/// and valid, else `SolverRegistry::default_validation_timeout`.  An
/// invalid value logs one warning and keeps the default.
[[nodiscard]] std::chrono::milliseconds solver_probe_timeout_from_env();

/// Decide what an unavailable `GTOPT_SOLVER=<solver_name>` does: true
/// (fail, like an explicit `--solver`) when its plugin was refused by an
/// integrity check (a load error for it carries `k_plugin_refused_marker`)
/// or cannot run on this host (`k_solver_unavailable_marker`, e.g. cuOpt
/// with no NVIDIA GPU), or has no usable license
/// (`k_solver_license_marker`, e.g. gurobi with no gurobi.lic), and
/// @p fallback_on_refused is false; false (warn and fall back to the
/// automatic choice) when the solver simply has no plugin, its plugin
/// failed for another reason, or the override is set.
[[nodiscard]] bool env_solver_must_fail(
    std::string_view solver_name,
    const std::vector<std::string>& load_errors,
    bool fallback_on_refused);

/// Exit codes and classification of the solver-validation probe (the fork
/// child that creates a backend and solves a 1x1 LP).
namespace solver_probe
{
inline constexpr int ok = 0;
/// Crash-free failure (an exception, no backend): retried once.
inline constexpr int failed = 1;
/// The test LP was not proven optimal: retried once.
inline constexpr int not_optimal = 2;
/// License missing / invalid: definitive, no retry.
inline constexpr int license = 3;
/// The probe's parent vanished: definitive.
inline constexpr int orphan = 4;
/// The solver cannot run on this host (`SolverUnavailableError`, e.g.
/// cuOpt with no NVIDIA GPU): definitive, no retry.
inline constexpr int unavailable = 5;

/// Exit code for an exception thrown by the probe: `unavailable` for a
/// `SolverUnavailableError` (matched by type, not by message), `license`
/// when the message mentions a license, else `failed`.
[[nodiscard]] int classify_exception(const std::exception& e) noexcept;

/// Describe exit code @p code with the child's message @p what, e.g.
/// "unavailable on this host (exit code 5): cuOpt: no NVIDIA GPU ...".
[[nodiscard]] std::string describe_code(int code, std::string_view what);

/// Whether an attempt that ended with @p code (`std::nullopt`: killed by a
/// signal or timed out) is worth one more try.  `ok`, `license`,
/// `orphan` and `unavailable` are definitive.
[[nodiscard]] bool code_retryable(std::optional<int> code) noexcept;
}  // namespace solver_probe

/**
 * @brief Singleton registry for dynamically loaded solver plugins.
 *
 * Usage:
 *
 * @code{.cpp}
 *   auto& reg = SolverRegistry::instance();
 *   auto backend = reg.create("highs");  // loads plugin on demand
 * @endcode
 */
class SolverRegistry
{
public:
  /** @brief Get the global singleton registry.
   *
   * On first call, discovers plugin files from standard paths (but does
   * not dlopen them yet — loading is deferred until needed).
   */
  static SolverRegistry& instance();

  /** @brief Create a solver backend by name.
   *
   * Loads the matching plugin if it has not been loaded yet.
   *
   * @param solver_name  Solver identifier: "clp", "cbc", "cplex", "highs"
   * @return Owning pointer to the created backend
   * @throws std::runtime_error if the solver is not available
   */
  [[nodiscard]] std::unique_ptr<SolverBackend> create(
      std::string_view solver_name);

  /** @brief Discover plugin files in a directory (no dlopen).
   *
   * Scans @p dir for files matching `libgtopt_solver_*.so` and records
   * them for later loading.  Already-recorded paths are skipped.
   */
  void discover_plugins(const std::filesystem::path& dir);

  /** @brief Load a single plugin shared library.
   *
   * Sealed (`sealed::active()`): only after verification against the
   * signed install manifest (include/gtopt/sealed_loader.hpp).
   *
   * @param path  Full path to the .so file
   * @return true if the plugin was loaded successfully
   */
  bool load_plugin(const std::filesystem::path& path);

  /** @brief Register a solver backend linked into the executable.
   *
   * Used for the built-in backends of a sealed build (registered by the
   * constructor from `builtin_solver_plugins()`); no file is loaded.
   * Returns false (and records the reason in load_errors()) when the
   * entry is invalid (`builtin_plugin_problem`), or when a plugin of the
   * same name is already registered.
   */
  bool register_builtin_plugin(const BuiltinSolverPlugin& plugin);

  /** @brief Remove a built-in backend registered by
   * register_builtin_plugin() (never a dlopen'ed plugin).  Returns true
   * when one was removed.  Used by the unit tests. */
  bool unregister_builtin_plugin(std::string_view plugin_name);

  /** @brief Force all discovered plugins to be loaded.
   *
   * Call this before available_solvers() or has_solver() when you need
   * to enumerate every solver (e.g. for --solvers).
   */
  void load_all_plugins();

  /** @brief Load ONLY the pending plugins named in @p plugin_names
   * (file `libgtopt_solver_<name>`), without the validation probe.
   *
   * For `gtopt --version`, which must stay cheap and side-effect free:
   * dlopen and the identity checks (build info, library detail) run, but
   * no backend is created, no solver environment opened and no licence
   * touched; plugins not named (the commercial ones) are not even
   * opened.  A solver loaded here is probed before its first use
   * (`create`, `load_all_plugins`), exactly as one loaded on demand.
   */
  void load_plugins_unprobed(std::span<const std::string_view> plugin_names);

  /** @brief Forget a discovered, not yet loaded plugin path.  Returns
   * true when @p path was pending.  Used by the unit tests. */
  bool forget_pending_plugin(const std::filesystem::path& path);

  /** @brief Run the validation probe of the loaded solver @p solver_name
   * again (a fork child on POSIX, in-process in TSan / Windows builds),
   * without changing the registry.
   *
   * Diagnostics and tests: the probe must pass even after the solver has
   * already run in this process (its thread-local state inherited by the
   * fork child).  Returns the reason when the probe fails or the solver
   * is not loaded.
   */
  [[nodiscard]] std::expected<void, std::string> validate_solver(
      std::string_view solver_name);

  /** @brief How many registration probes (`load_all_plugins`,
   * on-demand loads) ran for @p solver_name in this process (a probe
   * retried after a transient failure counts once).  `validate_solver()` does
   * not count.  Used by the tests: a solver is validated once, never
   * again by a later `load_all_plugins()`.
   */
  [[nodiscard]] std::size_t validation_probe_count(
      std::string_view solver_name) const;

  /** @brief List all available solver names across loaded plugins. */
  [[nodiscard]] std::vector<std::string> available_solvers() const;

  /** @brief Check whether a solver name is available.
   *
   * Only checks already-loaded plugins.  If you need an exhaustive
   * check, call load_all_plugins() first.
   */
  [[nodiscard]] bool has_solver(std::string_view name) const;

  /** @brief Check whether the named solver can solve MIP problems.
   *
   * Loads the plugin on demand if necessary, then queries the backend's
   * supports_mip() method.  Returns false if the solver is not available
   * or does not support integer variables (e.g. CLP).
   */
  [[nodiscard]] bool supports_mip(std::string_view name);

  /** @brief Check whether the named solver enforces SOS2 natively.
   *
   * Queries `SolverBackend::supports_sos2()` (CPLEX, Gurobi, SCIP) on a
   * probe backend.  An empty name resolves to `default_solver()`.  The
   * answer is cached per name, so the LP build can ask once per line
   * without instantiating a backend each time.  Returns false if the
   * solver is not available.
   */
  [[nodiscard]] bool supports_sos2(std::string_view name);

  /** @brief True if at least one loaded backend can solve MIP problems.
   *
   * Calls load_all_plugins() to ensure every available solver has been
   * inspected.  Use this to gate test cases that require a MIP-capable
   * solver — when it returns false, the test should skip.
   */
  [[nodiscard]] bool has_mip_solver();

  /** @brief Return the best available solver name by priority.
   *
   * Loads plugins on demand until a suitable solver is found.
   * `$GTOPT_SOLVER` names the solver to use; when it is unavailable the
   * registry falls back to the priority order, except when its plugin was
   * refused by an integrity check (see env_solver_must_fail()).
   * Priority order: cplex, highs, mindopt, cbc, clp.
   * @throws std::runtime_error if no solver plugins are loaded, or
   *         `$GTOPT_SOLVER`'s plugin was refused.
   */
  [[nodiscard]] std::string_view default_solver();

  /** @brief Return the solver's `+infinity` value WITHOUT instantiating a
   *  `SolverBackend`.
   *
   * Loads the plugin if not already loaded, then queries its
   * `gtopt_solver_infinity` entry point (introduced in this revision).
   * Plugins built before that entry existed return `std::nullopt` —
   * the caller must fall back to creating a backend instance and
   * reading `infinity()` directly.  CPLEX returns 1e+20; HiGHS / OSI /
   * MindOpt / Gurobi return 1e+30.
   *
   * Used by `PlanningLP::auto_scale_*` to skip "no bound" sentinel
   * values (e.g. `Reservoir.fmax = 1e30`) without paying the cost of
   * an extra backend allocation per planning construction.
   *
   * @param solver_name Solver to query (e.g. "cplex", "highs"). Empty
   *                    string defaults to `default_solver()`.
   * @return            Solver's `+infinity` value, or `std::nullopt`
   *                    if the plugin doesn't export the entry point
   *                    or no plugin provides this solver.
   */
  [[nodiscard]] std::optional<double> plugin_infinity(
      std::string_view solver_name = {});

  /** @brief Return the solver's resource descriptor WITHOUT instantiating a
   *  `SolverBackend`.
   *
   * Loads the plugin if needed, then queries its optional
   * `gtopt_solver_resource_descriptor` entry point.  Plugins that do not
   * export the symbol (all CPU solvers today) return `std::nullopt` and the
   * caller must treat the solver as CPU-class — today's behaviour, zero
   * regression.  The work-pool admission layer uses this to classify solve
   * tasks (CPU fan-out vs per-GPU-device token bucket) before dispatch.
   *
   * @param solver_name Solver to query. Empty defaults to `default_solver()`.
   */
  [[nodiscard]] std::optional<SolverResourceDescriptor> resource_descriptor(
      std::string_view solver_name = {});

  /** @brief True when the solver's declared resource class is `gpu`.
   *
   * Convenience over `resource_descriptor()`; false when the plugin exports
   * no descriptor (CPU solvers) or the solver is unavailable.
   */
  [[nodiscard]] bool is_gpu_backed(std::string_view solver_name = {});

  /** @brief Override the plugin check mode for this process (CLI
   * `--plugin-check`).  `std::nullopt` clears the override, falling back to
   * `GTOPT_PLUGIN_CHECK`, then to the compiled-in default
   * `k_default_plugin_check_mode` (CMake `GTOPT_PLUGIN_CHECK_DEFAULT`).
   * Applies to plugins loaded after the call.
   */
  static void set_plugin_check_mode(
      std::optional<PluginCheckMode> mode) noexcept;

  /** @brief Effective policy: CLI override, else `GTOPT_PLUGIN_CHECK`,
   * else the compiled-in default. */
  [[nodiscard]] static PluginIntegrityPolicy plugin_check_policy();

  /** @brief Effective mode and where it came from (CLI, environment or
   * compiled-in default).  Under `--plugin-trust strict` the mode is
   * always `error` (source `plugin_trust_strict`), whatever
   * `--plugin-check` / `GTOPT_PLUGIN_CHECK` say. */
  [[nodiscard]] static std::pair<PluginCheckMode, PluginCheckSource>
  effective_plugin_check();

  /** @brief Integrity / identity report of every loaded plugin.
   *
   * One entry per loaded plugin: its path, ELF build-id and manifest
   * check, build tag vs the host's, and per solver the compiled vs runtime
   * solver-library version, the loaded library path and its build-id.
   * Only solvers still available (after validation) are listed.  Does not
   * load anything — call load_all_plugins() first for a full listing.
   */
  [[nodiscard]] std::vector<PluginReport> plugin_reports() const;

  /** @brief Release solver-global worker threads before process exit.
   *
   * Calls the optional `gtopt_plugin_shutdown` export of every loaded
   * plugin (HiGHS: `Highs::resetGlobalScheduler(true)`), on the calling
   * thread.  The executables call it before returning from main on
   * Windows, where a solver library joining its already-terminated
   * workers in a DLL detach destructor hangs the process at exit.  A later
   * solve simply rebuilds what was released.  Safe to call repeatedly.
   */
  void shutdown_plugins() noexcept;

  /** @brief Return the directories that were searched for plugins. */
  [[nodiscard]] const std::vector<std::string>& searched_directories() const;

  /** @brief Return diagnostic messages for plugins that failed to load. */
  [[nodiscard]] const std::vector<std::string>& load_errors() const;

  /** @brief The hard error of `--plugin-trust strict`, or "".
   *
   * Under strict trust every plugin load / check / probe failure seen so
   * far is fatal (`strict_trust_error`); `create()` and `default_solver()`
   * throw it instead of falling back, and `--solvers` /
   * `--check-solvers` exit with code 2.  Always "" in standard mode.
   */
  [[nodiscard]] std::string strict_trust_failure() const;

  /** @brief Re-establish a safe synchronous default logger after `fork()`.
   *
   * `fork()` copies the address space but not threads, so an inherited async
   * default logger has a queue with no worker thread: logging into it
   * deadlocks (block policy) or is silently dropped.  This installs a fresh
   * synchronous stderr logger as the default and detaches the inherited
   * registry handles — **in that order**.  `spdlog::drop_all()` resets the
   * default logger to null (see spdlog `registry::drop_all`), so the fresh
   * logger MUST be installed *after* it; the reverse order leaves a null
   * default and the next `spdlog::*()` call dereferences it (SIGSEGV).
   * `noexcept` and idempotent — safe to call across the fork barrier.
   * Public so the post-fork logging contract can be unit-tested.
   *
   * The fresh sink writes straight to fd 2 with a `null_mutex`: it does
   * NOT use spdlog's process-wide static console mutex (shared by every
   * `stdout/stderr[_color]_sink_mt`) nor the `stderr` `FILE*` lock.  Either
   * lock may have been held by another parent thread at `fork()` time and
   * would then stay locked forever in the single-threaded child.
   *
   * @post `spdlog::default_logger_raw() != nullptr`.
   */
  static void reset_default_logger_after_fork() noexcept;

  /** @brief Make every logger of a fork child safe, then reset the
   * default.
   *
   * The FIRST call of the validation child, before any code that may
   * log.  `reset_default_logger_after_fork` only swaps the DEFAULT
   * logger; a logger reached any other way — by name from spdlog's
   * registry, through a pointer taken before the fork, or a retired
   * default kept alive by `install_default_logger` — would still own
   * the parent's sinks, and a `stderr_color_sink_mt` among them locks
   * spdlog's process-wide console mutex, which a parent thread (e.g. an
   * async-log worker writing to the console) may have held at `fork()`
   * time: the child then blocks forever in `ansicolor_sink::log`.  This
   * points the sinks of every such logger at one fresh fd-2 sink with a
   * `null_mutex` (`redirect_loggers_after_fork`), then resets the
   * default logger onto that same sink.
   *
   * Child-only: in the parent it would redirect every logger for good.
   * `noexcept`; spdlog's registry mutex is still taken (`apply_all`,
   * `drop_all`), so a child can only block on that lock, and the
   * parent's watchdog (`wait_child_with_timeout`) bounds that case.
   *
   * @post `spdlog::default_logger_raw() != nullptr`.
   */
  static void isolate_logging_after_fork() noexcept;

  /// Upper bound on how long the parent waits for one solver-validation
  /// child (`validate_solver_subprocess`).  GPU backends (cuOpt) may take
  /// several seconds to initialise, hence the generous default.  This is
  /// an administrative startup probe ONLY — it never bounds a real solve.
  /// Overridden by `$GTOPT_SOLVER_PROBE_TIMEOUT` (seconds).
  static constexpr std::chrono::milliseconds default_validation_timeout {
      std::chrono::seconds {60},
  };

  /// Largest `$GTOPT_SOLVER_PROBE_TIMEOUT` honoured: a longer value is
  /// clamped to it, so the probe stays bounded whatever the setting.
  static constexpr std::chrono::milliseconds max_validation_timeout {
      std::chrono::hours {24},
  };

#if !defined(_WIN32)  // fork-based probe: POSIX only
  /** @brief Child-side hardening right after `fork()` in the validation
   * probe: arm `PR_SET_PDEATHSIG(SIGKILL)` so the child dies with its
   * parent, then compare `getppid()` with @p parent_pid (captured BEFORE
   * the fork) to close the race where the parent died before the prctl.
   *
   * @return `true` when the child may proceed, `false` when it has already
   *         been reparented (caller should `_exit`).
   */
  [[nodiscard]] static bool arm_child_parent_death_signal(
      pid_t parent_pid) noexcept;

  /** @brief Wait for child @p pid for at most @p timeout (polls
   * `waitpid(WNOHANG)`).  On timeout the child is sent SIGKILL and reaped.
   *
   * @return the `waitpid` status when the child finished in time,
   *         `std::nullopt` on timeout (child killed and reaped).  If
   *         `waitpid` fails (e.g. ECHILD) the status is reported as 0.
   */
  [[nodiscard]] static std::optional<int> wait_child_with_timeout(
      pid_t pid, std::chrono::milliseconds timeout) noexcept;
#endif

  ~SolverRegistry();

  SolverRegistry(const SolverRegistry&) = delete;
  SolverRegistry& operator=(const SolverRegistry&) = delete;
  SolverRegistry(SolverRegistry&&) = delete;
  SolverRegistry& operator=(SolverRegistry&&) = delete;

private:
  SolverRegistry();
  void discover_default_paths();
  void validate_loaded_solvers();

  /// Check solver availability without locking (caller must hold m_mutex_).
  [[nodiscard]] bool has_solver_unlocked(std::string_view name) const;

  /// Try to load the plugin that provides @p solver_name.
  /// Returns true if the solver is available after loading.
  /// When @p filename_only is true, only try the best-match filename
  /// (libgtopt_solver_{name}.so) without exhaustively loading all plugins.
  bool ensure_solver_loaded(std::string_view solver_name,
                            bool filename_only = false);
  bool ensure_solver_loaded_impl(std::string_view solver_name,
                                 bool filename_only);

  /// Under strict trust, move the load errors recorded from index
  /// @p first_new on into the strict failures (caller holds m_mutex_).
  void note_strict_failures(std::size_t first_new);

  /// Throw `strict_trust_failure()` when it is not empty (caller holds
  /// m_mutex_).
  void throw_if_strict_failed_unlocked() const;

  struct PluginHandle
  {
    void* dl_handle {};
    solver_backend_factory_fn create_fn {};
    /// Optional plugin entry: returns the solver's infinity constant
    /// without instantiating a `SolverBackend`.  Resolved via dlsym
    /// at plugin load time (`load_plugin`).  Older plugins built
    /// before this entry point existed report `nullptr`; callers
    /// fall back to instance-level query (create-and-drop a backend
    /// just to read `infinity()`).
    solver_plugin_infinity_fn infinity_fn {};
    /// Optional plugin entry: fills the solver's resource descriptor
    /// (CPU vs GPU class + estimated per-solve VRAM) without instantiating
    /// a backend.  nullptr for plugins that don't export it — treated as
    /// CPU-class by `resource_descriptor()` / `is_gpu_backed()`.
    solver_plugin_resource_desc_fn resource_desc_fn {};
    /// Optional plugin entry `gtopt_plugin_shutdown` (see
    /// `solver_plugin_shutdown_fn`); nullptr when not exported.
    solver_plugin_shutdown_fn shutdown_fn {};
    std::string plugin_name;
    std::vector<std::string> solver_names;
    /// Identity checks done at load time (`--solvers`, run log).
    PluginReport report;
    /// The solvers of this plugin went through the validation probe once
    /// (`drop_unvalidated_solver`).  A later `load_all_plugins()` must not
    /// probe them again: the verdict cannot change, and a fork child
    /// probed after the solver already ran in this process inherits its
    /// thread-local state without the threads behind it (the HiGHS
    /// scheduler SIGSEGV of `validate_loaded_solvers`).
    bool validated {false};
    /// Loaded by `load_plugins_unprobed` (`gtopt --version`) and not
    /// probed yet: `ensure_solver_loaded` probes it before its first use.
    /// Only such plugins are probed there: a built-in backend
    /// (`register_builtin_plugin`) is never probed on first use (its
    /// factory may call back into this registry, whose mutex the probing
    /// thread holds across the fork: the probe child would deadlock).
    bool probe_deferred {false};
  };

  /// Pre-dlopen check of @p path against its build-id manifest.  Returns
  /// false (and records the error) when the plugin must be refused.
  bool verify_plugin_file(const std::filesystem::path& path,
                          const PluginIntegrityPolicy& policy,
                          PluginReport& report);

  /// Post-dlopen checks: build tag and solver-library versions.  Removes
  /// solvers whose library version check refuses them from @p names.
  void verify_loaded_plugin(void* handle,
                            const std::filesystem::path& path,
                            const PluginIntegrityPolicy& policy,
                            std::vector<std::string>& names,
                            PluginReport& report);

  /// Probe @p solver_name of @p plugin in a fork child (retried once on a
  /// possibly transient failure).  The error is the reason it failed.
  [[nodiscard]] static std::expected<void, std::string>
  validate_solver_subprocess(
      const PluginHandle& plugin,
      const std::string& solver_name,
      std::chrono::milliseconds timeout = default_validation_timeout);

  /// `erase_if` predicate: probe @p name, record why it failed in
  /// `m_load_errors_` and return `true` to drop it.
  [[nodiscard]] bool drop_unvalidated_solver(const PluginHandle& plugin,
                                             const std::string& name);

  std::vector<PluginHandle> m_plugins_;
  std::vector<std::filesystem::path> m_pending_paths_;
  std::vector<std::string> m_searched_dirs_;
  std::vector<std::string> m_load_errors_;
  /// Load errors seen under `--plugin-trust strict` (each one fatal).
  std::vector<std::string> m_strict_failures_;
  mutable std::recursive_mutex m_mutex_;
  /// `supports_sos2` answers per solver name (guarded by `m_mutex_`).
  std::vector<std::pair<std::string, bool>> m_sos2_cache_;
  /// Registration validations per solver name (guarded by `m_mutex_`).
  std::vector<std::pair<std::string, std::size_t>> m_probe_counts_;
  bool m_all_loaded_ {false};
};

}  // namespace gtopt
