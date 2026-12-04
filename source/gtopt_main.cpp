/**
 * @file      gtopt_main.cpp
 * @brief     Thin orchestrator for the gtopt optimizer
 * @date      Thu Feb 19 00:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implementation of the gtopt_main() function, which ties together JSON
 * parsing, option application, LP construction, solving, and output writing.
 *
 * Key options handled here:
 *  - `planning_files`: list of JSON case file stems to load and merge.
 *  - `lp_only`: build all scene/phase LP matrices but skip solving;
 *    validating input without running the solver.
 *  - `json_file`: write the merged Planning to a JSON file before solving.
 *  - `lp_file`: write the flat LP model to a `.lp` file before solving.
 *  - `print_stats`: log pre- and post-solve system statistics.
 *  - `lp_presolve`: enable/disable LP presolve in the solver.
 *  - `lp_debug`: when true, save LP debug files (one per scene/phase for
 *    the monolithic solver; one per iteration/scene/phase for SDDP) to the
 *    `log_directory`.  If `output_compression` is set (e.g. `"gzip"`), the
 *    files are compressed automatically and the originals removed.
 *
 * The heavy DAW JSON and Arrow/Parquet compilation is delegated to
 * gtopt_json_io.cpp and gtopt_lp_runner.cpp respectively, enabling
 * parallel compilation of these three translation units.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <string>
#include <utility>

#include <gtopt/attestation.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/future_cost_aliases.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_lp_runner.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/log_redact.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/output_cert.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/resolve_planning_args.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/work_pool.hpp>
#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <spdlog/stopwatch.h>

// jemalloc's runtime-config entry point, declared weak so this TU links with
// or without jemalloc: it binds to jemalloc's mallctl in binaries that link
// jemalloc (the standalone gtopt) and to nullptr otherwise (e.g. the test
// binary under glibc), where enable_jemalloc_background_thread() skips the
// call.  Avoids a hard dependency on the jemalloc -dev header.
extern "C" [[gnu::weak]] int mallctl(const char* name,
                                     void* oldp,
                                     std::size_t* oldlenp,
                                     void* newp,
                                     std::size_t newlen);

namespace gtopt
{

namespace
{

/// Enable jemalloc's background purge thread once per process.
///
/// By default (background_thread:false) jemalloc purges freed pages inline on
/// the allocating thread, inflating peak RSS.  A dedicated background thread
/// returns pages to the OS off the hot path — measured -28% peak RSS
/// (35.6 -> 25.5 GB) and -15% wall on the SDDP parity case. `background_thread`
/// is one of jemalloc's few runtime-writable options, so we flip it from plain
/// C++ via mallctl.  No-op when jemalloc isn't linked (the weak `mallctl` is
/// nullptr, e.g. glibc builds / the test binary).  Complements the compile-time
/// `malloc_conf` symbol baked into the standalone main.cpp, which additionally
/// covers allocations made before main() runs.
bool enable_jemalloc_background_thread() noexcept
{
  bool on = true;
  if (&::mallctl != nullptr
      && ::mallctl("background_thread", nullptr, nullptr, &on, sizeof(on)) == 0)
  {
    spdlog::info("jemalloc: background_thread purge enabled");
    return true;
  }
  return false;
}

/// Resolve the directory used for log/trace files — see
/// `resolve_log_directory` (public, declared in gtopt_main.hpp).
[[nodiscard]] std::filesystem::path resolve_log_dir(const MainOptions& opts)
{
  return resolve_log_directory(opts);
}

/// Pick the run number `N` shared by every log file produced this run.
///
/// Scans @p log_dir for the smallest `N >= 1` such that neither
/// `gtopt_N.log` nor `trace_N.log` already exists, so a single run
/// pairs `gtopt_3.log` with `trace_3.log` (matching N — the user
/// shouldn't have to cross-reference two different counters).
///
/// The result is cached in a function-local static so the second
/// caller (typically `setup_trace_log` after `setup_file_logging`)
/// reuses the same N even if the first caller has already created
/// `gtopt_N.log` on disk.  Within one process @p log_dir is constant,
/// so the cache is safe.
///
/// When every slot is taken, falls back to a timestamp-derived number.
/// Failures creating the directory only emit a warning.
[[nodiscard]] int pick_run_number(const std::filesystem::path& log_dir)
{
  static int cached = 0;
  if (cached != 0) {
    return cached;
  }
  try {
    sandbox_create_directories_or_throw(log_dir);
  } catch (const std::exception& fe) {
    spdlog::warn(
        "could not create log directory '{}': {}", log_dir.string(), fe.what());
  }
  constexpr int max_files = 10000;
  for (int n = 1; n <= max_files; ++n) {
    const auto gtopt_path = log_dir / std::format("gtopt_{}.log", n);
    const auto trace_path = log_dir / std::format("trace_{}.log", n);
    if (!std::filesystem::exists(gtopt_path)
        && !std::filesystem::exists(trace_path))
    {
      cached = n;
      return cached;
    }
  }
  // All slots used — fall back to timestamp-derived run number.
  const auto now = std::chrono::system_clock::now();
  const auto ts = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch())
          .count());
  cached = static_cast<int>(ts & 0x7fffffffULL);
  return cached;
}

/// Build the path `<log_dir>/<stem>_<N>.log` for the current run.
[[nodiscard]] std::string numbered_log_path(
    const std::filesystem::path& log_dir, std::string_view stem)
{
  return (log_dir / std::format("{}_{}.log", stem, pick_run_number(log_dir)))
      .string();
}

/// Name of the async default logger we register; reused as the idempotent
/// guard so a second call to ``ensure_default_logger_async`` is a no-op.
constexpr std::string_view kAsyncLoggerName = "gtopt_async";

/// Initialise spdlog's async thread pool exactly once per process.
///
/// All sinks attached to async loggers afterwards dispatch their writes
/// through a background thread pool + bounded message queue, so the
/// application's hot threads never block on disk I/O nor on the sink
/// mutex.  Queue size = 65536 messages, 2 worker threads.
///
/// **Overflow policy** is set to ``overrun_oldest`` in
/// ``ensure_default_logger_async`` (NOT ``block``): under the
/// burst-y log pattern of cascade level transitions (every parallel
/// scene-build emits LP-element log lines simultaneously) a
/// ``block`` policy would freeze producer threads — including the
/// main thread — when the queue fills, deadlocking the solve.
/// Observed on the large hydrothermal case L1→L2 with the original 8192/1/block
/// config: main thread parked in ``hrtimer_nanosleep`` indefinitely
/// while 71 worker threads waited on the queue futex.  Losing a
/// few oldest log lines under sustained backpressure is strictly
/// preferable to halting the solve.
///
/// The pool must be initialised before any async logger is created;
/// guarded with a function-local flag so subsequent calls are no-ops.
void ensure_async_thread_pool()
{
  static const bool initialised = []
  {
    constexpr std::size_t queue_size = 65536;
    constexpr std::size_t worker_threads = 2;
    spdlog::init_thread_pool(queue_size, worker_threads);
    return true;
  }();
  (void)initialised;
}

/// Replace spdlog's default logger with an `async_logger` wrapping the
/// current sinks.  All subsequent ``spdlog::info(...)`` /
/// ``spdlog::warn(...)`` / etc. calls — including the stdout console
/// stream — dispatch via the background thread pool.  Idempotent: a
/// second call is a no-op (detected by the registered name).
///
/// Must be called early in ``gtopt_main`` so every later sink-attaching
/// helper (``setup_file_logging``, ``setup_trace_log``) just pushes onto
/// the already-async default logger.
void ensure_default_logger_async()
{
  const auto current = spdlog::default_logger();
  if (current && current->name() == kAsyncLoggerName) {
    return;  // already async
  }
  ensure_async_thread_pool();
  const auto previous_level = current ? current->level() : spdlog::level::info;
  std::vector<spdlog::sink_ptr> sinks;
  if (current) {
    const auto& current_sinks = current->sinks();
    sinks.assign(current_sinks.begin(), current_sinks.end());
  }
  // ``overrun_oldest``: when the bounded queue is full, the new
  // message overwrites the oldest one rather than blocking the
  // producer thread.  This trades occasional log-line loss under
  // sustained backpressure for guaranteed solver forward
  // progress — see the ``ensure_async_thread_pool`` docstring for
  // the large hydrothermal case deadlock that motivated the switch from
  // ``block``.  The 65536-slot queue + 2 workers means the
  // overrun window only opens during truly sustained bursts
  // (level transitions × 16 scenes × many LP-element log lines);
  // normal iteration logging fits comfortably.
  const auto async = std::make_shared<spdlog::async_logger>(
      std::string {kAsyncLoggerName},
      sinks.begin(),
      sinks.end(),
      spdlog::thread_pool(),
      spdlog::async_overflow_policy::overrun_oldest);
  async->set_level(previous_level);
  spdlog::set_default_logger(async);
  log_flush_retarget(async);
}

/// Set up trace-level file sink for detailed SPDLOG_TRACE output.
///
/// **Opt-in only**: requires the user to pass `--trace-log` / `-T`
/// (with or without a path).  When `trace_log` is unset this function
/// is a no-op — the global spdlog level stays at INFO and no trace
/// file is created.  This avoids the ~MB-scale auto-trace file +
/// global level=trace overhead that previously fired on every run.
///
/// Path resolution:
///   - `-T PATH`  → write to PATH verbatim
///   - `-T`       → write to auto-numbered `<log_dir>/trace_<N>.log`
///                 (same `N` as the matching `gtopt_<N>.log`)
///
/// Assumes the default logger has already been upgraded to async via
/// ``ensure_default_logger_async`` (called at the top of
/// ``gtopt_main``).  Just appends the new trace sink to the existing
/// default logger and raises its level to ``trace``.
void setup_trace_log(const MainOptions& opts)
{
  if (!opts.trace_log.has_value()) {
    return;  // ← gated; keep global level at INFO
  }
  // Empty string means "user passed -T without an argument" → auto-name.
  const std::string trace_path = opts.trace_log.value().empty()
      ? numbered_log_path(resolve_log_dir(opts), "trace")
      : opts.trace_log.value();

  try {
    const auto parent = std::filesystem::path(trace_path).parent_path();
    if (!parent.empty()) {
      sandbox_create_directories_or_throw(parent);
    }
    // NOTE: do NOT call `ensure_default_logger_async()` here.  The
    // gtopt_main entry point already installs the async wrapper; if
    // the caller subsequently asked for sync mode (via
    // `--no-async-logger` or `-T`), `gtopt_main` invoked
    // `switch_to_sync_default_logger()` immediately afterwards.
    // Re-asserting async here would silently undo that switch — and
    // under `-T` it would re-enable the very `overrun_oldest` policy
    // that drops trace lines under load.  Just attach the sink to
    // whichever default logger is currently registered.
    sandbox_require_write(trace_path, "trace log");
    auto trace_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        trace_path, /*truncate=*/true);
    trace_sink->set_level(spdlog::level::trace);
    // Explicit pattern: drop the `[file.cpp:NNN]` source-location field
    // that spdlog's default pattern (`%+`) renders for SPDLOG_INFO /
    // SPDLOG_WARN macros.  End-users don't care about source location;
    // a uniform `[date time] [level] message` is easier to scan and
    // matches the stdout sink's terse pattern (`[%H:%M:%S.%e] %v`).
    // TRACE-level lines emitted via `spdlog::trace(...)` (function form)
    // never carried source-location anyway, so this is a no-op for them.
    trace_sink->set_formatter(
        make_log_formatter("[%Y-%m-%d %H:%M:%S.%e] [%l] %v"));
    const auto logger = spdlog::default_logger();
    logger->sinks().push_back(std::move(trace_sink));
    logger->set_level(spdlog::level::trace);
    spdlog::info("trace log file: {}", trace_path);
  } catch (const spdlog::spdlog_ex& ex) {
    spdlog::warn("could not open trace log file: {}", ex.what());
  } catch (const SandboxViolation& ex) {
    spdlog::error("{}", ex.what());
  }
}

/// Deterministic re-run mode (`integrity_options.deterministic`): one
/// solver thread for every solver option set, the exact flat-LP hash
/// (fingerprint level >= 3) and the run manifest.  The SDDP scene /
/// aperture dispatch stays parallel, so SDDP results are reproducible
/// only within a tolerance (see docs/design/integrity.md).
void apply_deterministic_mode(PlanningOptions& options)
{
  const auto single_thread = [](SolverOptions& so) { so.threads = 1; };
  const auto single_thread_opt = [&](std::optional<SolverOptions>& so)
  {
    if (so) {
      single_thread(*so);
    }
  };
  single_thread(options.solver_options);
  single_thread_opt(options.monolithic_options.solver_options);
  if (options.monolithic_options.mip_start) {
    single_thread_opt(
        options.monolithic_options.mip_start->relax.solver_options);
  }
  single_thread_opt(options.sddp_options.forward_solver_options);
  single_thread_opt(options.sddp_options.backward_solver_options);
  single_thread_opt(
      options.cascade_options.sddp_options.forward_solver_options);
  single_thread_opt(
      options.cascade_options.sddp_options.backward_solver_options);

  auto& integrity = options.integrity_options;
  integrity.fingerprint_level =
      std::max<Int>(integrity.fingerprint_level.value_or(0), 3);
  integrity.manifest = true;
  spdlog::info(
      "deterministic mode: solver threads=1, fingerprint level {}, run "
      "manifest on",
      *integrity.fingerprint_level);
}

/// Signed run policy (`integrity_options.policy_file`, `--policy`):
/// resolve the trusted key, verify the signature, parse the policy and
/// check the rules that can be checked before the LP build (expiry, test
/// hooks, integrity level, options, binary, the inputs read so far).
/// No-op without a policy.  A failure leaves a manifest with status
/// `policy_rejected` and is fatal.
[[nodiscard]] std::expected<void, std::string> activate_run_policy(
    const Planning& planning, const std::string& out_dir)
{
  const auto& integrity = planning.options.integrity_options;
  if (!integrity.has_policy()) {
    return {};
  }
  const auto reject =
      [&out_dir](std::string message) -> std::expected<void, std::string>
  {
    auto& manifest = RunManifest::instance();
    manifest.complete_hashes();
    if (const auto path = manifest.write(out_dir, "policy_rejected");
        !path.empty())
    {
      spdlog::info("  run manifest (policy_rejected): {}", path.string());
    }
    return std::unexpected(std::move(message));
  };

  const auto policy_file = integrity.policy_file.value_or("");
  auto keys = load_trusted_policy_keys();
  if (!keys) {
    return reject(std::format("policy {}: {}", policy_file, keys.error()));
  }
  auto& guard = PolicyGuard::instance();
  if (auto r = guard.activate(
          policy_file, integrity.policy_signature.value_or(""), *keys);
      !r)
  {
    return reject(std::move(r.error()));
  }
  auto state = policy_state_from_manifest();
  const PlanningOptionsLP lp_opts(planning.options);
  state.options_json = planning_options_to_json(planning.options);
  state.fingerprint_level = static_cast<int>(lp_opts.fingerprint_level());
  state.deterministic = integrity.effective_deterministic();
  // The case credential was verified before (activate_case_credential):
  // the input_verify / case_signing_keys rules check its outcome.
  state.input_verify = integrity.input_verify.value_or("warn");
  state.case_credentials = policy_case_credentials();
  if (auto r = guard.check("activation", state); !r) {
    return reject(std::move(r.error()));
  }
  return {};
}

/// Input-case credential (`integrity_options.input_verify`):
/// verify the credential of every planning file read.  A credential that
/// pins an LP fingerprint raises the fingerprint level to what it needs
/// (2 for a value root), compared after the LP build.
[[nodiscard]] std::expected<void, std::string> activate_case_credential(
    Planning& planning)
{
  auto& integrity = planning.options.integrity_options;
  const auto mode =
      cuts::parse_cut_verify_mode(integrity.input_verify.value_or("warn"));
  if (!mode) {
    return std::unexpected(
        std::format("Invalid integrity_options.input_verify '{}': expected "
                    "off, warn or strict",
                    integrity.input_verify.value_or("")));
  }
  if (*mode == cuts::CutVerifyMode::off) {
    return {};
  }
  std::vector<std::string> planning_files;
  for (const auto& e : RunManifest::instance().entries()) {
    if (e.role == manifest_role::planning_json) {
      planning_files.push_back(e.abs_path);
    }
  }
  if (planning_files.empty()) {
    return {};
  }
  auto act = case_cred::CaseCredentialGuard::instance().activate(
      *mode,
      planning_files,
      integrity.case_credential.value_or(""),
      case_cred::resolve_trust_dir(integrity.case_trust_dir.value_or("")),
      integrity.effective_manifest(),
      case_cred::security_checks_full());
  if (!act) {
    return std::unexpected(std::move(act.error()));
  }
  if (act->required_fingerprint_level > 0) {
    // An explicit `fingerprint_level = 0` switches the comparison off: a
    // configuration error under strict, a warning under warn.
    if (integrity.fingerprint_level.has_value()
        && *integrity.fingerprint_level == 0)
    {
      if (*mode == cuts::CutVerifyMode::strict) {
        return std::unexpected(
            "Invalid configuration: the case credential pins the LP "
            "fingerprint but integrity_options.fingerprint_level = 0 under "
            "input_verify = strict");
      }
      spdlog::warn(
          "Case: the credential pins the LP fingerprint but "
          "fingerprint_level = 0: the fingerprint is not compared");
      return {};
    }
    if (integrity.fingerprint_level.value_or(0)
        < act->required_fingerprint_level)
    {
      integrity.fingerprint_level = act->required_fingerprint_level;
      spdlog::info(
          "Case: the credential pins the LP fingerprint: fingerprint level "
          "raised to {}",
          *integrity.fingerprint_level);
    }
  }
  return {};
}

/// Apply --set overrides, CLI flags, codec probing, user constraint
/// loading, demand_fail_cost warning, and planning validation.
///
/// Returns 0 on success, EXIT_FAILURE when --set fails (matching the
/// original behaviour that returns a valid int exit code, not an error
/// string), or an error string for other failures.
[[nodiscard]] std::expected<int, std::string> configure_planning(
    Planning& planning, const MainOptions& opts)
{
  // Precedence (more explicit / closer to the run wins):
  //   CLI flag > --set > planning JSON (last -s wins) > .gtopt.conf >
  //   built-in default.
  // The JSON files are already merged into `planning`; the config-file
  // defaults fill only what the JSON left unset.
  if (opts.config_defaults) {
    apply_config_file_defaults(planning, *opts.config_defaults);
  }

  // Apply --set key=value overrides (before specific CLI flags)
  if (!opts.set_options.empty()
      && !apply_set_options(planning, opts.set_options))
  {
    return EXIT_FAILURE;
  }

  // Specific CLI flags override --set
  apply_cli_options(planning, opts);

  if (planning.options.integrity_options.effective_deterministic()) {
    apply_deterministic_mode(planning.options);
  }

  // Publish the work-pool swap-gate knobs process-wide BEFORE any pool is
  // created: every pool factory default-constructs its `WorkPoolConfig`,
  // which reads these defaults (see `set_default_swap_gate`).
  {
    const PlanningOptionsLP swap_opts(planning.options);
    set_default_swap_gate(swap_opts.pool_max_process_swap_mb(),
                          swap_opts.pool_swap_growth_mb());
  }

  // Fold the deprecated boundary-cut keys (`sddp_options.boundary_*`,
  // `monolithic_options.boundary_*`, `simulation.boundary_cuts_*`) into the
  // FutureCost element — the single source of the FCF boundary cuts for
  // every method.  Runs after every JSON merge, `--set` and CLI override.
  if (auto fc_result = resolve_future_cost_aliases(planning); !fc_result) {
    return std::unexpected(std::move(fc_result.error().message));
  }

  // Probe the Arrow/Parquet runtime once for the best available codec.
  planning.options.output_compression =
      enum_from_name<CompressionCodec>(probe_parquet_codec(
          PlanningOptionsLP(planning.options).output_compression()));

  // Propagate lp_only so the SDDP solver also sees it.
  if (opts.lp_only) {
    planning.options.lp_only = opts.lp_only;
  }

  // `--lp-scales`: ask PlanningLP::write_lp for the JSON sidecar.
  if (opts.lp_scales) {
    planning.options.lp_scales =
        require_enum<LpScalesLevel>("lp-scales", *opts.lp_scales);
  }

  // Load user constraints from external file(s)
  if (auto uc_result = load_user_constraints(planning); !uc_result) {
    return std::unexpected(std::move(uc_result.error()));
  }

  // Reserve-market book tables and the operator δ table (input tables).
  if (auto rm_result = load_reserve_market_tables(planning); !rm_result) {
    return std::unexpected(std::move(rm_result.error()));
  }

  // Warn when there is no demand-shedding penalty anywhere in the
  // model.  See `has_no_shedding_penalty` for the full rule.
  if (has_no_shedding_penalty(planning)) {
    spdlog::warn(
        "demand_fail_cost is 0 and no demand carries a `fcost` "
        "or `ecost` field: unserved load has no penalty.  Set "
        "the global `demand_fail_cost > 0` OR a per-demand "
        "`fcost` to penalize load shedding.");
  }

  // Validate planning (referential integrity, ranges, completeness)
  {
    const auto vresult = validate_planning(planning);
    if (!vresult.ok()) {
      return std::unexpected(
          // "Invalid" maps to exit code 2 (input error) in
          // `classify_error_exit_code`.
          std::format("Invalid planning: validation failed with {} error(s)",
                      vresult.errors.size()));
    }
  }

  return 0;
}

}  // namespace

bool has_no_shedding_penalty(const Planning& planning) noexcept
{
  // Global shedding penalty?
  // Unset resolves to `PlanningOptionsLP::default_demand_fail_cost`
  // (1000 $/MWh), so only an explicit `demand_fail_cost: 0` can leave
  // the model without a global shedding penalty.
  const auto dfc = planning.options.model_options.demand_fail_cost.value_or(
      PlanningOptionsLP::default_demand_fail_cost);
  if (dfc != 0.0) {
    return false;
  }
  // Any per-demand fcost / ecost?
  const auto& demands = planning.system.demand_array;
  const bool any_per_demand_penalty = std::ranges::any_of(
      demands,
      [](const auto& d) { return d.fcost.has_value() || d.ecost.has_value(); });
  return !any_per_demand_penalty;
}

void install_async_default_logger()
{
  ensure_default_logger_async();
}

void switch_to_sync_default_logger()
{
  const auto current = spdlog::default_logger();
  if (!current) {
    return;
  }
  if (current->name() != kAsyncLoggerName) {
    return;  // already synchronous
  }
  // Drain any messages already enqueued on the async wrapper before we
  // detach its sinks.  Otherwise messages "logged" up to this point
  // might never reach disk because we're about to drop the only owner
  // of the async_logger handle.
  try {
    current->flush();
  } catch (...) {
  }
  const auto previous_level = current->level();
  std::vector<spdlog::sink_ptr> sinks;
  {
    const auto& current_sinks = current->sinks();
    sinks.assign(current_sinks.begin(), current_sinks.end());
  }
  const auto sync = std::make_shared<spdlog::logger>(
      "gtopt_sync", sinks.begin(), sinks.end());
  sync->set_level(previous_level);
  spdlog::set_default_logger(sync);
  log_flush_retarget(sync);
}

void setup_file_logging(const MainOptions& opts, bool suppress_stdout)
{
  const auto log_dir = resolve_log_dir(opts);

  // Pick `gtopt_N.log` with the same `N` that `setup_trace_log` will
  // use for `trace_N.log` — so the user can pair the two by suffix.
  const std::string log_path = numbered_log_path(log_dir, "gtopt");

  try {
    sandbox_require_write(log_path, "log file");
    auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        log_path, /*truncate=*/true);
    // Inherit the default logger's level so --verbose / --quiet behave
    // the same on the file as they did on stdout.
    file_sink->set_level(spdlog::default_logger()->level());
    // Match the trace sink: drop source-location, keep date + level.
    file_sink->set_formatter(
        make_log_formatter("[%Y-%m-%d %H:%M:%S.%e] [%l] %v"));

    // Assemble the new sink set, then atomically install a FRESH async
    // logger — never mutate the live default logger's `sinks()` vector
    // in place.  Under async logging the backend thread iterates that
    // same vector inside `spdlog::async_logger::backend_sink_it_` while
    // it drains the queue; an in-place `clear()`/`push_back()` from this
    // (producer) thread is an unsynchronised write racing that read and
    // can free a sink mid-`log()`, crashing the backend thread (observed
    // as an intermittent SIGSEGV when many tests share one process,
    // backtrace `thread_pool::process_next_msg_` → `backend_sink_it_` →
    // `base_sink::log` → null vtable).  Swapping in a new logger is the
    // race-free pattern already used by `ensure_default_logger_async` /
    // `switch_to_sync_default_logger`: the outgoing logger and its sinks
    // stay alive via the queued async messages' `shared_ptr` until the
    // backend drains them, while the new logger owns a freshly-built
    // sink vector that no other thread touches yet.  Forces async, as
    // the previous `ensure_default_logger_async()` call did (this is a
    // public API that may run standalone, e.g. from the webservice).
    ensure_async_thread_pool();
    const auto current = spdlog::default_logger();
    const auto level = current ? current->level() : spdlog::level::info;

    std::vector<spdlog::sink_ptr> sinks;
    if (suppress_stdout) {
      // Drop the stdout console sink, but keep an err-gated stderr sink
      // so an early failure (apply_set_options rejecting an unknown
      // --set key, missing input file, etc.) still surfaces on the
      // terminal without the user having to find the gtopt_N.log.
      auto stderr_sink =
          std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
      stderr_sink->set_level(spdlog::level::err);
      stderr_sink->set_formatter(make_log_formatter("gtopt: [%l] %v"));
      sinks.push_back(std::move(stderr_sink));
    } else if (current) {
      // Preserve the existing sinks (stdout console, any trace sink, …).
      const auto& current_sinks = current->sinks();
      sinks.assign(current_sinks.begin(), current_sinks.end());
    }
    sinks.push_back(std::move(file_sink));

    // Drain the outgoing logger so its queued tail lands before it is
    // replaced (its sinks live on, via the queued messages, until done).
    if (current) {
      try {
        current->flush();
      } catch (...) {
      }
    }

    const auto async = std::make_shared<spdlog::async_logger>(
        std::string {kAsyncLoggerName},
        sinks.begin(),
        sinks.end(),
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
    async->set_level(level);
    spdlog::set_default_logger(async);
    log_flush_retarget(async);
  } catch (const spdlog::spdlog_ex& ex) {
    spdlog::warn("could not open log file '{}': {}", log_path, ex.what());
  } catch (const SandboxViolation& ex) {
    spdlog::error("{}", ex.what());
  }
}

[[nodiscard]] std::filesystem::path resolve_log_directory(
    const MainOptions& opts)
{
  namespace fs = std::filesystem;

  // 1. CLI `--log-directory` (applied last in configure_planning).
  if (opts.log_directory.has_value() && !opts.log_directory->empty()) {
    return {*opts.log_directory};
  }

  // 2. `--set log_directory=...`, else `options.log_directory` from the
  //    planning JSON.  Taken verbatim (relative to the CWD), exactly as
  //    `PlanningOptionsLP::log_directory()` hands it to the SDDP / LP
  //    debug writers.
  const auto peek =
      peek_planning_directories(opts.planning_files, opts.input_directory);
  if (auto set_log = find_set_option(opts.set_options, "log_directory");
      set_log && !set_log->empty())
  {
    return {*set_log};
  }
  if (peek.log_directory && !peek.log_directory->empty()) {
    return {*peek.log_directory};
  }
  // 2b. `.gtopt.conf` `log-directory` (below the JSON, see
  //     MainOptions::config_defaults).
  const auto* conf = opts.config_defaults.get();
  if (conf != nullptr && conf->log_directory && !conf->log_directory->empty()) {
    return {*conf->log_directory};
  }

  // 3. Default: `<output_directory>/logs`, with output_directory
  //    resolved by the same precedence as the solver output
  //    (CLI > --set > JSON > "output").  A command-line value (CLI flag
  //    or --set) is relative to the current directory; a relative JSON
  //    (or default) output_directory is anchored at the first planning
  //    file's parent directory, mirroring the resolution in gtopt_main().
  if (opts.output_directory.has_value()) {
    return fs::path(*opts.output_directory) / "logs";
  }
  if (auto set_out = find_set_option(opts.set_options, "output_directory")) {
    return fs::path(*set_out) / "logs";
  }
  auto json_out = peek.output_directory;
  // A config-file output directory is CWD-relative (like a CLI flag), see
  // apply_config_file_defaults().
  if (!json_out && conf != nullptr && conf->output_directory) {
    return fs::absolute(*conf->output_directory) / "logs";
  }
  fs::path out_dir {
      std::move(json_out).value_or(
          std::string {PlanningOptionsLP::default_output_directory}),
  };
  if (!opts.planning_files.empty() && out_dir.is_relative()) {
    const auto json_dir = fs::path(opts.planning_files.front()).parent_path();
    if (!json_dir.empty() && json_dir != ".") {
      out_dir = json_dir / out_dir;
    }
  }
  return out_dir / "logs";
}

[[nodiscard]] std::expected<int, std::string> gtopt_main(
    const MainOptions& raw_opts)
{
  // Built-in option defaults: a missing or invalid defaults
  // file is an input error of the run, never a silent fallback.
  if (const auto& defaults = try_builtin_defaults(); !defaults) {
    return std::unexpected(defaults.error());
  }

  // Resolve directory arguments and auto-detect CWD context
  auto resolved = resolve_planning_args(raw_opts);
  if (!resolved) {
    return std::unexpected(std::move(resolved.error()));
  }
  const auto& opts = *resolved;

  // Fresh run-manifest scope: drops the inputs of a previous gtopt_main()
  // in this process and draws a new manifest id.  Recording stays cheap
  // (path only) until the planning turns the manifest on.
  RunManifest::instance().begin_run();
  PolicyGuard::instance().reset();
  case_cred::CaseCredentialGuard::instance().reset();
  output_cert::OutputHashRegistry::instance().reset(/*active=*/false);
  // Confidential market mode starts off for every run; the decrypt key
  // FILE comes from --decrypt-key-file, else $GTOPT_DECRYPT_KEY_FILE
  // (the JSON option is offered while the planning files are parsed).
  ConfidentialMode::instance().reset();
  if (opts.decrypt_key_file) {
    ConfidentialMode::instance().offer_key_file(
        *opts.decrypt_key_file, ConfidentialMode::KeySource::cli);
  } else if (const char* env =
                 std::getenv(std::string {kDecryptKeyFileEnv}.c_str());
             env != nullptr && *env != '\0')
  {
    ConfidentialMode::instance().offer_key_file(
        env, ConfidentialMode::KeySource::env);
  }
  ConfidentialMode::instance().offer_signer_policy(
      opts.bidder_keys_dir, std::nullopt, ConfidentialMode::KeySource::cli);

  // Upgrade the default logger to async once, before any sink-attaching
  // helper runs.  All subsequent spdlog::info / warn / trace calls
  // (including the stdout colour sink) dispatch via the background
  // thread pool, so SDDP workers don't block on the sink mutex.
  ensure_default_logger_async();

  // Enable jemalloc's background purge thread once per process (no-op under
  // glibc / when jemalloc isn't linked).  The function-local static runs the
  // helper exactly once even if gtopt_main() is invoked multiple times in one
  // process; placed after the logger upgrade so its confirmation line is async.
  [[maybe_unused]] static const bool jemalloc_bg_enabled =
      enable_jemalloc_background_thread();

  // Every GTOPT_* variable can change behaviour: make them visible.
  log_gtopt_environment();
  if (const auto& defaults = try_builtin_defaults(); defaults) {
    spdlog::info("defaults file: {} (schema {}, sha256 {}{})",
                 defaults->path().string(),
                 defaults->schema_version(),
                 defaults->sha256().substr(0, 16),
                 defaults->hash_verified() ? "" : ", hash NOT verified");
  }

  // Two cases force the default logger back to synchronous:
  //   1. The user explicitly disabled async via `--no-async-logger` /
  //      `--async-logger=false`.
  //   2. Trace mode is enabled (`--trace-log` / `-T`).  The async
  //      wrapper's bounded queue + `overrun_oldest` policy silently
  //      drops trace bursts, which defeats the purpose of trace mode
  //      (we want EVERY trace line on disk for post-mortem analysis).
  //      Sync mode takes a sink mutex per log call — slower under
  //      load but deterministic.
  // Idempotent: no-op when the default logger is already sync.
  const bool async_disabled = !opts.async_logger.value_or(true);
  const bool trace_enabled = opts.trace_log.has_value();
  if (async_disabled || trace_enabled) {
    switch_to_sync_default_logger();
  }

  setup_trace_log(opts);

  // Keep gtopt_N.log on disk during long runs: periodic
  // flush + flush_on(warn) + phase-boundary flushes, all off with
  // `--log-flush-interval 0`.  Configured last, on the final default
  // logger (async or sync, with every sink attached).
  {
    const double flush_interval =
        opts.log_flush_interval.value_or(default_log_flush_interval_s);
    if (!std::isfinite(flush_interval) || flush_interval < 0.0) {
      return std::unexpected(
          std::format("--log-flush-interval must be a number of seconds >= 0 "
                      "(0 = off), got {}",
                      flush_interval));
    }
    configure_log_flush(flush_interval);
  }

  try {
    // Parse planning JSON files.  `opts.naming_dialect` arrives from the
    // CLI flag `--naming-dialect <name>`; when set, the parse-time
    // alias canonicalization emits a once-per-alias warning for any
    // input key whose dialect tag differs.  Empty preserves the silent
    // legacy behaviour.  A dialect set only via JSON (not CLI) is
    // honoured at output rename time but does not trigger this input
    // warn — surfacing that case would require a two-pass parse.
    const std::string_view enforce_dialect = opts.naming_dialect.has_value()
        ? std::string_view {*opts.naming_dialect}
        : std::string_view {};
    // Planning-file fallback lookup dir: CLI --input-directory, else the
    // config-file `input-directory` default.
    auto file_search_dir = opts.input_directory;
    if (!file_search_dir && opts.config_defaults) {
      file_search_dir = opts.config_defaults->input_directory;
    }
    // Opt-in size limit on the planning JSON files themselves.  The case
    // options are not known before the parse, so only the command line
    // (`--set resource_limits.max_input_file_size=BYTES`) can set it here;
    // the same option in the JSON limits the input data files.
    if (auto err =
            check_planning_file_sizes(opts.planning_files, opts.set_options))
    {
      return std::unexpected(std::move(*err));
    }
    auto parse_result = parse_planning_files(
        opts.planning_files, file_search_dir, enforce_dialect);
    if (!parse_result) {
      return std::unexpected(std::move(parse_result.error()));
    }
    Planning my_planning = std::move(*parse_result);

    // A reloaded planning.json sidecar carries the provenance of the run
    // that wrote it: remember it as the parent of this run and drop it, so
    // it never reaches the model input hash.
    if (my_planning.provenance) {
      if (const auto& id = my_planning.provenance->manifest_id;
          id && !id->empty())
      {
        spdlog::info("  input planning was produced by run manifest {}", *id);
        RunManifest::instance().set_parent_manifest_id(*id);
      }
      my_planning.provenance.reset();
    }

    // Apply options, load user constraints, and validate
    auto cfg = configure_planning(my_planning, opts);
    if (!cfg) {
      return std::unexpected(std::move(cfg.error()));
    }
    if (*cfg != 0) {
      return *cfg;
    }

    // Confidential market mode (a sealed input was opened): refuse every
    // option that would write offer data, then set up the sealed outputs.
    if (auto cc = check_confidential_options(my_planning.options,
                                             opts.lp_file.has_value(),
                                             opts.trace_log.has_value());
        !cc)
    {
      return std::unexpected(std::move(cc.error()));
    }
    if (confidential_mode_active()
        || my_planning.options.integrity_options.encrypt_outputs.value_or(
            false))
    {
      if (auto co = ConfidentialMode::instance().configure_outputs(
              my_planning.options,
              my_planning.options.output_directory.value_or(
                  opts.output_directory.value_or(std::string {"output"})));
          !co)
      {
        return std::unexpected(std::move(co.error()));
      }
    }

    // Security-check profile (`integrity_options.security_checks`; the CLI
    // flag and $GTOPT_SECURITY_CHECKS win): set before any solver plugin
    // is loaded, since the costly plugin hashes depend on it.
    {
      const auto& sc = my_planning.options.integrity_options.security_checks;
      std::optional<SecurityChecksMode> option_mode;
      if (sc.has_value() && !sc->empty()) {
        option_mode = parse_security_checks_mode(*sc);
        if (!option_mode) {
          return std::unexpected(std::format(
              "integrity_options.security_checks '{}': expected auto, full "
              "or light",
              *sc));
        }
      }
      set_security_checks_option(option_mode);
      const auto resolved_checks = effective_security_checks();
      spdlog::info("{}", resolved_checks.describe());
      log_security_checks_marker(resolved_checks);
    }

    // Binary pre-flight: the running gtopt and its solver plugins
    // against the install manifest, with --verify-binary or under the full
    // security checks (always for an installed sealed build).  Before any
    // plugin is loaded.
    if (auto r = install_manifest::check_running_binary(
            install_manifest::verify_requested()
                || install_manifest::sealed_default_verify(),
            costly_security_checks_enabled());
        !r)
    {
      return std::unexpected(std::move(r.error()));
    }

    // Input-case credential: signature + planning JSON / PAMPL
    // hashes now (cheap); data tables now (full tier) or against the
    // manifest hashes before the solve.
    if (auto cr = activate_case_credential(my_planning); !cr) {
      return std::unexpected(std::move(cr.error()));
    }

    // Opt-in run manifest: hash what was read so far (planning JSON,
    // PAMPL, config file) and every input read from here on.
    if (my_planning.options.integrity_options.effective_manifest()) {
      RunManifest::instance().enable();
      spdlog::info("  run manifest enabled (id {})",
                   RunManifest::instance().manifest_id());
    }

    // ── Resolve relative input_directory against JSON file location ──
    //
    // When the first planning file resides in a subdirectory (e.g.
    // "subdir/case.json" or "/abs/path/case.json"), relative paths in
    // the JSON—such as input_directory="." or input_directory="data"—
    // must be resolved relative to the JSON file's parent, not CWD.
    // This handles the webservice scenario where a zip is extracted to
    // an input directory and the JSON is in a nested subdirectory.
    //
    // Only applied to directories that come from a planning JSON (or the
    // built-in default).  A directory given on the command line — the
    // CLI flag (`-D` / `-d`) or `--set input_directory=` /
    // `--set output_directory=` — is relative to the current directory,
    // so both spellings resolve the same way.  A `.gtopt.conf` directory
    // is already absolute (see apply_config_file_defaults).
    if (!opts.planning_files.empty()) {
      namespace fs = std::filesystem;
      const auto json_dir = fs::path(opts.planning_files.front()).parent_path();
      if (!json_dir.empty() && json_dir != ".") {
        const auto resolve_if_relative =
            [&](std::optional<std::string>& json_dir_opt,
                const std::optional<std::string>& cli_opt,
                std::string_view set_key,
                const char* default_val)
        {
          if (cli_opt.has_value()
              || find_set_option(opts.set_options, set_key).has_value())
          {
            return;
          }
          const auto effective = json_dir_opt.value_or(default_val);
          if (fs::path(effective).is_relative()) {
            json_dir_opt = (json_dir / effective).string();
          }
        };
        resolve_if_relative(my_planning.options.input_directory,
                            opts.input_directory,
                            "input_directory",
                            "input");
        resolve_if_relative(my_planning.options.output_directory,
                            opts.output_directory,
                            "output_directory",
                            "output");
      }
    }

    // ── Bound-consistency check ──
    //
    // Runs once input_directory is final, so file-backed schedules are
    // read from the right place, and before any LP is built: a bound
    // inversion (pmin > pmax, must-run floor above capacity, ...) is
    // infeasible by construction and costs minutes to hours of LP build
    // to discover otherwise.
    {
      ValidationResult bres;
      const auto inversions = check_bound_consistency(bres, my_planning);
      for (const auto& warn : bres.warnings) {
        spdlog::warn("Validation: {}", warn);
      }
      for (const auto& err : bres.errors) {
        spdlog::error("Validation: {}", err);
      }
      if (!bres.ok()) {
        return std::unexpected(
            // "Invalid" maps to exit code 2 (input error).
            std::format("Invalid planning: bound check failed with {} "
                        "bound inversion(s) (sanity_options.bound_check = "
                        "strict)",
                        inversions));
      }
    }

    // Resolve the solver (pin + [solver.<name>] + solvers/<name>.prm)
    // before the JSON dump and the pre-solve snapshot, so both record the
    // solver and the parameter file the run actually uses.
    resolve_solver_setup(my_planning, opts);

    // Signed run policy: verified and checked before the JSON dump, the
    // snapshot and the LP build; a bad signature or a broken rule stops
    // the run here.
    if (auto pr = activate_run_policy(
            my_planning,
            my_planning.options.output_directory.value_or(
                opts.output_directory.value_or(std::string {"output"})));
        !pr)
    {
      return std::unexpected(std::move(pr.error()));
    }

    // Write JSON output if requested
    if (opts.json_file) {
      auto wr = write_json_output(my_planning, opts.json_file.value());
      if (!wr) {
        return std::unexpected(std::move(wr.error()));
      }
    }

    // Save pre-solve state snapshot:
    // ``<output_directory>/gtopt_state.json``.
    //
    // The ``<tool>_state.json`` naming convention is shared with the
    // Python converters (``plexos2gtopt_state.json``,
    // ``plp2gtopt_state.json``) so the originating tool is obvious
    // from the filename across all output directories.
    //
    // Captures the FULLY-MERGED Planning (all input ``-s`` files
    // unified + every CLI override applied via ``--set``, ``--no-mip``,
    // ``--solver``, ``--no-scale``, ``--method``, etc.) as a single
    // self-contained JSON the solver is about to consume.
    //
    // Reproducibility contract: re-running ``gtopt -s
    // <output_directory>/gtopt_state.json`` with no other CLI flags
    // produces a byte-identical LP and (modulo solver non-determinism)
    // a byte-identical solution.  The snapshot is the canonical
    // "this is what was solved" record — drop it into a bug report,
    // an audit trail, or a regression-test fixture.
    //
    // Always-on; distinct from the user-facing ``--json-file PATH``
    // (which writes the same JSON to an explicit path the operator
    // chooses).  Distinct from the POST-solve ``planning.json`` sidecar
    // written by ``gtopt_lp_runner`` after solving: that one carries
    // the final state as gtopt left it (which may differ from the
    // pre-solve inputs if any auto-defaults were resolved during
    // build).  For replay use the pre-solve snapshot here.
    //
    // Silent on missing output directory: when ``output_directory`` is
    // unset and no default applies (e.g. ``--lp-only`` smoke tests),
    // skip the snapshot — the LP build is the only meaningful artefact.
    {
      // Resolution order — matches what ``PlanningOptionsLP`` does later
      // when actually writing per-class output, so the snapshot lands
      // next to the LP outputs regardless of how the operator
      // configured the directory:
      //   1. ``my_planning.options.output_directory`` (JSON-side)
      //   2. ``opts.output_directory`` (CLI ``--output-directory``)
      //   3. ``"output"`` (built-in default, same as
      //      ``PlanningOptionsLP::output_directory``)
      const std::string out_dir = my_planning.options.output_directory.value_or(
          opts.output_directory.value_or(std::string {"output"}));
      // Under a path sandbox an output directory outside the root is an
      // input error up front, not a stream of refused writes after the
      // solve (the per-file gates stay in place behind this check).
      if (path_sandbox_active()) {
        if (auto ok = sandbox_check(out_dir, SandboxAccess::write); !ok) {
          return std::unexpected(
              std::format("output_directory '{}': {}", out_dir, ok.error()));
        }
        if (const auto& in_dir = my_planning.options.input_directory; in_dir) {
          if (auto ok = sandbox_check(*in_dir, SandboxAccess::read); !ok) {
            return std::unexpected(
                std::format("input_directory '{}': {}", *in_dir, ok.error()));
          }
        }
      }
      const auto snapshot_path =
          (std::filesystem::path(out_dir) / "gtopt_state.json").string();
      // Best-effort: ensure the directory exists (the post-solve
      // write_out will recreate it anyway, but we land HERE first).
      std::error_code ec;
      sandbox_create_directories(out_dir, ec);
      // Snapshot is SELF-CONTAINED: the PAMPL files were already
      // parsed and merged into ``user_constraint_array`` (+
      // ``user_param_array``) before we got here.  Strip the
      // ``user_constraint_file`` / ``user_constraint_files``
      // references so a reload doesn't re-parse them on top of the
      // already-merged constraints (which would trigger gtopt's
      // unique-name guard, e.g. ``non-unique name Campiche_starting
      // or uid 2018``).  Make a copy so the in-memory planning we
      // pass on to ``build_solve_and_output`` keeps the original
      // file refs intact.
      Planning snapshot_planning = my_planning;
      snapshot_planning.system.user_constraint_file.reset();
      snapshot_planning.system.user_constraint_files.clear();
      // A credential may pin the resolved model options: the
      // run-environment members (directories, compression, threads,
      // integrity setup) are left out, so run_gtopt / --set may change
      // them.
      if (auto& guard = case_cred::CaseCredentialGuard::instance();
          guard.active())
      {
        const auto canon = attestation::jcs_model_options(
            planning_options_to_json(snapshot_planning.options));
        if (auto r = guard.check_options(canon ? sha256_hex(*canon)
                                               : std::string {});
            !r)
        {
          return std::unexpected(std::move(r.error()));
        }
      }
      auto snap = write_json_output(snapshot_planning, snapshot_path);
      if (snap) {
        spdlog::info("  pre-solve state snapshot: {}", snapshot_path);
        // The snapshot is the canonical "what was solved": its SHA-256 is
        // the model input hash of the manifest.
        if (auto& manifest = RunManifest::instance(); manifest.enabled()) {
          manifest.set_model_input(
              ConfidentialMode::instance().encrypt_outputs()
                  ? snapshot_path + std::string {seal::file_suffix}
                  : snapshot_path);
          manifest.set_options_json(
              planning_options_to_json(snapshot_planning.options));
        }
      } else {
        spdlog::warn("  failed to save pre-solve state snapshot {}: {}",
                     snapshot_path,
                     snap.error());
      }

      // README.md — self-documenting output-directory guide.  Same
      // ``<tool>_state.json`` convention + reproducibility narrative
      // as the Python converters' READMEs (see
      // ``scripts/gtopt_shared/state_snapshot.py`` ::
      // ``write_gtopt_readme``).  Best-effort; failure to write is a
      // warning, not a fatal.
      const auto readme_path =
          (std::filesystem::path(out_dir) / "README.md").string();
      try {
        auto f = sandbox_ofstream(readme_path, std::ios::trunc);
        f << R"MD(# gtopt output directory

This directory contains the output of a `gtopt` run.

| File / dir | Purpose |
|---|---|
| `planning.json` | Post-solve planning sidecar (Planning as gtopt left it after solving — useful for downstream tooling). |
| `gtopt_state.json` | **Pre-solve state snapshot** — fully-merged Planning (all `-s` inputs unified + every CLI override applied) written immediately BEFORE solve.  See *Reproducing this run* below. |
| `solver_status.json` | One-line solver outcome (status, method, elapsed time, scenes done). |
| `<Class>/` | Per-LP-class output Parquet streams (`Generator/generation_sol.parquet`, `Bus/balance_dual.parquet`, `Line/flowp_sol.parquet`, …).  Which fields appear depends on `--write-out`. |
| `logs/` | Per-(scene, phase) solver logs (`cplex_sc0_ph0.log`, `gtopt_1.log`). |
| `block_time.csv` | Only with point-sampled stages (`Stage.sampling = "point"`): node time of each block — values are samples at `time`, `duration` is a quadrature weight. |
| `README.md` | This file. |

## Reproducing this run

`gtopt` writes a **pre-solve state snapshot** to `gtopt_state.json` at the
START of every run, capturing the fully-merged Planning (all `-s` input
files unified + every CLI override applied — `--set`, `--no-mip`,
`--solver`, `--no-scale`, `--method`, etc.).

### Re-run with the same options

```bash
gtopt -s gtopt_state.json
```

The snapshot is self-contained; PAMPL `user_constraint_file` references
are stripped before write (constraints are inlined into
`user_constraint_array`), so a reload doesn't re-parse them on top of
already-merged constraints.

### Reproducibility contract

Re-running with no other CLI flags produces a **stable** LP across
iterations: snapshot N=2 vs snapshot N=3 written from a snapshot reload
are byte-identical, including the per-block LP coefficients.  Use the
snapshot for bug reports, audit trails, and regression-test fixtures.

### Inspect the snapshot

```bash
jq '.options' gtopt_state.json
jq '.simulation' gtopt_state.json
jq '.system | keys' gtopt_state.json
```
)MD";
        if (f) {
          spdlog::info("  output README: {}", readme_path);
        }
      } catch (const std::exception& ex) {
        spdlog::warn("  failed to write README {}: {}", readme_path, ex.what());
      }

      // block_time.csv — node time of every block when some stage is
      // point-sampled (`Stage.sampling = "point"`): its block values are
      // samples AT `time` (not steps of length `duration`, which is a
      // quadrature weight there).  Join on (stage, block) with the
      // long-format Parquet outputs.
      const auto& sim = my_planning.simulation;
      if (std::ranges::any_of(
              sim.stage_array,
              [](const auto& st)
              { return st.sampling.value_or("block") == "point"; }))
      {
        const auto bt_path =
            (std::filesystem::path(out_dir) / "block_time.csv").string();
        CsvTable table {{
            {.name = "stage", .kind = CsvKind::number},
            {.name = "block", .kind = CsvKind::number},
            {.name = "sampling", .kind = CsvKind::text},
            {.name = "time", .kind = CsvKind::number},
            {.name = "duration", .kind = CsvKind::number},
        }};
        for (const auto& st : sim.stage_array) {
          const auto sampling = st.sampling.value_or("block");
          double clock = 0.0;
          for (std::size_t b = st.first_block;
               b < st.first_block + st.count_block
               && b < sim.block_array.size();
               ++b)
          {
            const auto& blk = sim.block_array[b];
            const double t = blk.time.value_or(clock);
            clock += blk.duration;
            table.add_row({
                std::format("{}", st.uid),
                std::format("{}", blk.uid),
                std::string {sampling},
                std::format("{:.12g}", t),
                std::format("{:.12g}", blk.duration),
            });
          }
        }
        if (auto written = table.write(bt_path); written) {
          spdlog::info("  block times: {}", bt_path);
        } else {
          spdlog::warn("  failed to write block times: {}", written.error());
        }
      }
    }

    // Build, solve, and write output
    return build_solve_and_output(std::move(my_planning), opts);

  } catch (const std::exception& ex) {
    return std::unexpected(
        std::format("Unexpected critical error: {}", ex.what()));
  } catch (...) {
    return std::unexpected("Unknown critical error occurred");
  }
}

}  // namespace gtopt
