/**
 * @file      solver_status.cpp
 * @brief     Solver monitoring API implementation
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements `write_solver_status()`: builds the solver iteration
 * history and real-time workpool statistics as a `SolverStatusDocument`
 * and writes it as JSON (daw_json_link, `json_solver_status.hpp`) for
 * external monitoring tools.
 *
 * Extracted from SDDPMethod::write_api_status().
 */

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/atomic_file.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/solver_status_document.hpp>
#include <gtopt/utils.hpp>
#include <unistd.h>

namespace gtopt
{

namespace
{

/// Lightweight discovery registry: write
/// ``$XDG_CACHE_HOME/gtopt/runs/<pid>`` (or ``~/.cache/gtopt/runs/<pid>``)
/// containing the absolute path of the output directory the solver is
/// writing to.  This lets ``run_gtopt --list`` enumerate live runs and
/// ``run_gtopt --attach <pid>`` resolve the case dir without scanning
/// the filesystem.  Stale entries (process gone) are skipped by the
/// reader via ``kill(pid, 0)``; we also delete our own entry on
/// graceful exit via std::atexit.  No-op on any I/O error — monitoring
/// must never affect solve correctness.
[[nodiscard]] std::filesystem::path runs_registry_dir()
{
  // ``std::getenv`` is the only portable way to read process env;
  // safe here because the env is never mutated after main() runs.
  const char* xdg = std::getenv("XDG_CACHE_HOME");
  std::filesystem::path base;
  if (xdg != nullptr && *xdg != '\0') {
    base = xdg;
  } else if (const char* home = std::getenv("HOME"); home != nullptr) {
    base = std::filesystem::path {home} / ".cache";
  } else {
    return {};  // Unsupported environment; skip registry.
  }
  return base / "gtopt" / "runs";
}

/// The host name as a file-name component: `[A-Za-z0-9._-]` kept, any
/// other byte replaced by `_`; "" when unknown.  Mirrors
/// `gtopt_shared.status.registry_host()`.
[[nodiscard]] std::string registry_host()
{
  std::string host;
#if GTOPT_PLATFORM_WINDOWS
  if (const char* name = std::getenv("COMPUTERNAME"); name != nullptr) {
    host = name;
  }
#else
  std::array<char, 256> buf {};
  if (::gethostname(buf.data(), buf.size() - 1) == 0) {
    host = buf.data();
  }
#endif
  for (auto& c : host) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
    if (!ok) {
      c = '_';
    }
  }
  return host;
}

void register_run_once(const std::string& filepath)
{
  static std::once_flag once;
  std::call_once(
      once,
      [&filepath] noexcept
      {
        try {
          const auto dir = runs_registry_dir();
          if (dir.empty()) {
            return;
          }
          std::error_code ec;
          sandbox_create_directories(dir, ec);
          if (ec) {
            return;
          }
          // `<pid>@<host>`: the registry lives under $HOME,
          // which may be shared (NFS) by several hosts; the
          // pid alone collided across hosts and let a reader
          // on one host prune another host's live run.
          const auto host = registry_host();
          const auto entry = dir
              / (host.empty() ? std::to_string(::getpid())
                              : std::format("{}@{}", ::getpid(), host));
          // Absolute path to the output directory (parent of the
          // status file) — readers attach to the case via this
          // directory.  Atomic, mode 0600, never through a
          // symlink planted at the entry name.
          const auto out_dir =
              std::filesystem::absolute(std::filesystem::path {filepath})
                  .parent_path();
          if (!write_file_atomic(entry,
                                 out_dir.string() + "\n",
                                 AtomicFileOptions {
                                     .mode = mode_t {0600},
                                     .sync_data = false,
                                 }))
          {
            return;
          }
          // Best-effort cleanup on normal exit.
          static std::filesystem::path entry_to_remove;
          entry_to_remove = entry;
          // atexit returning non-zero just means "could not
          // register" — registry cleanup is best-effort.
          static_cast<void>(std::atexit(
              [] noexcept
              {
                std::error_code ec;
                std::filesystem::remove(entry_to_remove, ec);
              }));
        } catch (...) {
          // Registry is monitoring-only; never propagate.
        }
      });
}

}  // namespace

void register_solver_run(const std::string& filepath)
{
  register_run_once(filepath);
}

std::vector<StatusPluginReport> solver_plugins_status()
{
  std::vector<StatusPluginReport> out;
  for (const auto& rep : SolverRegistry::instance().plugin_reports()) {
    out.push_back(StatusPluginReport {
        .name = rep.plugin_name,
        .path = rep.path.string(),
        .sha256 = rep.sha256,
        .build_id = rep.build_id,
    });
  }
  return out;
}

void fill_status_header(SolverStatusDocument& doc)
{
  const auto build = build_info();
  doc.gtopt_version = std::string {build.version};
  doc.gtopt_revision = std::string {build.git_revision};
  doc.audit = RunManifest::instance().audit_ref();
  if (auto plugins = solver_plugins_status(); !plugins.empty()) {
    doc.solver_plugins = std::move(plugins);
  }
}

namespace
{

[[nodiscard]] StatusHistoryEntry history_entry(const SDDPIterationResult& r)
{
  constexpr int bound_digits = 6;
  constexpr int time_digits = 4;
  StatusHistoryEntry e {
      .iteration = r.iteration_index.value_of(),
      .lower_bound = status_number(r.lower_bound, bound_digits),
      .lower_bound_raw = status_number(r.lower_bound_raw, bound_digits),
      .upper_bound = status_number(r.upper_bound, bound_digits),
      .agreement_rewards = status_number(r.agreement_rewards, bound_digits),
      .upper_bound_net = status_number(r.upper_bound_net, bound_digits),
      .gap = status_number(r.gap, bound_digits),
      .converged = r.converged,
      .cuts_added = r.cuts_added,
      .infeasible_cuts_added = r.infeasible_cuts_added,
      .apertures_dropped = r.apertures_dropped,
      .aperture_fcuts = r.aperture_fcuts,
      .forward_pass_s = status_rounded(r.forward_pass_s, time_digits),
      .backward_pass_s = status_rounded(r.backward_pass_s, time_digits),
      .iteration_s = status_rounded(r.iteration_s, time_digits),
  };
  // Boundary-cut gap accounting (only with boundary cuts loaded):
  // LB - UB -> E[Phi'(v_T)] + over-estimation; `corrected_gap` is the gap
  // the convergence tests read.
  if (const auto& bd = r.boundary; bd.active) {
    e.boundary = StatusBoundary {
        .terminal_future_cost =
            status_number(bd.terminal_future_cost, bound_digits),
        .alpha_offset = status_number(bd.alpha_offset, bound_digits),
        .expected_opex = status_number(bd.expected_opex, bound_digits),
        .expected_abs_opex = status_number(bd.expected_abs_opex, bound_digits),
        .corrected_upper_bound =
            status_number(bd.corrected_upper_bound, bound_digits),
        .corrected_gap = status_number(bd.corrected_gap, bound_digits),
        .overestimation = status_number(bd.overestimation, bound_digits),
        .terminal_in_ub = bd.terminal_in_ub,
    };
  }
  e.scene_upper_bounds.reserve(r.scene_upper_bounds.size());
  for (const auto ub : r.scene_upper_bounds) {
    e.scene_upper_bounds.push_back(status_number(ub, bound_digits));
  }
  e.scene_lower_bounds.reserve(r.scene_lower_bounds.size());
  for (const auto lb : r.scene_lower_bounds) {
    e.scene_lower_bounds.push_back(status_number(lb, bound_digits));
  }
  // Per-scene iteration snapshot (async mode only)
  if (!r.scene_iterations.empty()) {
    e.scene_iterations = r.scene_iterations;
  }
  return e;
}

}  // namespace

std::optional<StatusRiskMeasure> sddp_status_risk_measure(
    const SDDPOptions& opts)
{
  if (!opts.risk_averse()) {
    return std::nullopt;
  }
  return StatusRiskMeasure {
      .measure = std::string {enum_name(opts.risk_measure)},
      .alpha = opts.cvar_alpha,
      .weight = opts.cvar_weight,
      .lower_bound = "risk_adjusted",
      .upper_bound = "expected_cost",
      .stop_rule = "stationary_or_max_iterations",
  };
}

SolverStatusDocument build_iteration_status(
    const std::vector<SDDPIterationResult>& results,
    double elapsed_seconds,
    const SolverStatusSnapshot& snapshot)
{
  // The ITERATION portion only: the `pool_*` scalars and the `realtime`
  // block stay empty; the SolverMonitor fills them on its own sampling
  // cadence so the CPU/MEM/Workers numbers stay live between iterations.
  constexpr int bound_digits = 6;
  constexpr int time_digits = 3;
  constexpr int load_digits = 1;

  const auto now_ts = std::chrono::duration<double>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();

  // Determine current state label
  std::string status;
  if (!snapshot.final_status.empty()) {
    status = snapshot.final_status;
  } else if (snapshot.converged) {
    status = "converged";
  } else if (snapshot.iteration_index == IterationIndex {0}) {
    status = "initializing";
  } else {
    status = "running";
  }

  SolverStatusDocument doc {
      .timestamp = status_rounded(now_ts, time_digits),
      .elapsed_s = status_rounded(elapsed_seconds, time_digits),
      // PID lets external tools (run_gtopt --attach, --list) verify the
      // owning process is still alive via `kill(pid, 0)` before trusting
      // any of the bounds / iteration counters below.
      .pid = ::getpid(),
      .status = std::move(status),
      .iteration = snapshot.iteration_index.value_of(),
      .lower_bound = status_number(snapshot.lower_bound, bound_digits),
      .upper_bound = status_number(snapshot.upper_bound, bound_digits),
      .gap = status_number(snapshot.gap, bound_digits),
      .converged = snapshot.converged,
      .simulation_ub_mismatch = snapshot.simulation_ub_mismatch,
      .max_iterations = snapshot.max_iterations,
      .min_iterations = snapshot.min_iterations,
      .current_pass = snapshot.current_pass,
      .scenes_done = snapshot.scenes_done,
  };
  fill_status_header(doc);

  // UB net of the water-rights agreement rewards (latest iteration;
  // 0 / = upper_bound when no right is rewarded).
  if (!results.empty()) {
    doc.lower_bound_raw =
        status_number(results.back().lower_bound_raw, bound_digits);
    doc.agreement_rewards =
        status_number(results.back().agreement_rewards, bound_digits);
    doc.upper_bound_net =
        status_number(results.back().upper_bound_net, bound_digits);
  }
  if (!snapshot.solver.empty()) {
    doc.solver = snapshot.solver;
  }
  if (!snapshot.method.empty()) {
    doc.method = snapshot.method;
  }

  // Async scene execution state (only when max_async_spread > 0)
  if (snapshot.max_async_spread > 0) {
    doc.async = StatusAsync {
        .max_async_spread = snapshot.max_async_spread,
        .converged_scenes = snapshot.converged_scenes,
        .spread = snapshot.spread,
        .pool_tasks_pending = snapshot.pool_tasks_pending,
        .pool_tasks_active = snapshot.pool_tasks_active,
        .pool_cpu_load = status_rounded(snapshot.pool_cpu_load, load_digits),
        .scene_iterations = snapshot.scene_iterations,
        .scene_states = snapshot.scene_states,
    };
  }

  // LP task stats.  The `pool_memory_percent` / `pool_process_rss_mb` /
  // `pool_available_memory_mb` scalars are NOT set here — the monitor
  // fills them (`SolverMonitor::fill_realtime`) so they stay live
  // between iterations.
  if (snapshot.lp_tasks_dispatched > 0) {
    doc.lp_task_stats = StatusLpTaskStats {
        .dispatched = snapshot.lp_tasks_dispatched,
        .avg_cpu_pct =
            status_rounded(snapshot.avg_lp_task_cpu_pct, load_digits),
        .avg_rss_delta_mb =
            status_rounded(snapshot.avg_lp_task_rss_delta_mb, load_digits),
    };
  }

  // Backward-pass aperture totals (SDDP with apertures only)
  if (snapshot.aperture_solves > 0) {
    doc.aperture_summary = StatusApertureSummary {
        .solves = snapshot.aperture_solves,
        .infeasible = snapshot.aperture_infeasible,
        .failed = snapshot.aperture_failed,
        .dropped_last_iteration = snapshot.aperture_dropped_last_iteration,
        .fcuts_last_iteration = snapshot.aperture_fcuts_last_iteration,
        .fcuts = snapshot.aperture_fcuts,
        .fcut_fallbacks = snapshot.aperture_fcut_fallbacks,
        .fcut_switched = snapshot.aperture_fcut_switched,
        .lb_cuts = snapshot.aperture_lb_cuts,
        .skipped_cuts = snapshot.aperture_skipped_cuts,
        .renormalised_cuts = snapshot.aperture_renormalised_cuts,
    };
  }

  // Nested mean-CVaR run: LB risk-adjusted, UB an expected cost — the
  // gap compares two objectives, so it is written as null.
  const bool risk_averse = snapshot.risk_measure.has_value();
  if (risk_averse) {
    doc.risk_measure = snapshot.risk_measure;
    doc.gap = std::nullopt;
  }

  // Iteration history
  std::vector<StatusHistoryEntry> history;
  history.reserve(results.size());
  for (const auto& r : results) {
    history.push_back(history_entry(r));
    if (risk_averse) {
      history.back().gap = std::nullopt;
    }
  }
  doc.history = std::move(history);

  // Phase grid (per-iteration/scene/phase activity)
  if (snapshot.phase_grid != nullptr && !snapshot.phase_grid->empty()) {
    doc.phase_grid = snapshot.phase_grid->to_status();
  }
  return doc;
}

void write_solver_status(const std::string& filepath,
                         const std::vector<SDDPIterationResult>& results,
                         double elapsed_seconds,
                         const SolverStatusSnapshot& snapshot,
                         SolverMonitor& monitor)
{
  // Register this run in the discovery registry on the very first
  // call.  Idempotent (std::call_once); cleaned up at process exit.
  register_run_once(filepath);

  // Build the iteration portion on the SOLVER thread (where `results`
  // and `phase_grid` are stable).
  auto iteration_doc =
      build_iteration_status(results, elapsed_seconds, snapshot);

  // Terminal write: serialised against (and disabling) the monitor's
  // periodic refresh so a stale "running" document can never be renamed
  // over the final status afterwards.
  if (!snapshot.final_status.empty()) {
    monitor.write_final_status(std::move(iteration_doc), filepath);
    return;
  }

  // Hand the prebuilt iteration document + path to the monitor so its
  // background thread keeps refreshing the realtime/pool block every
  // tick between iterations (it copies the document under its own mutex
  // and never touches live solver state).
  monitor.update_status(iteration_doc, filepath);

  // Do one immediate fresh write at the iteration boundary so the file
  // is current the instant the iteration finishes.  It goes through the
  // monitor's write lock: an unserialised write here raced the periodic
  // refresh on the shared `<path>.tmp` file and could leave the status
  // file empty.
  monitor.write_iteration_status(std::move(iteration_doc), filepath);
}

}  // namespace gtopt
