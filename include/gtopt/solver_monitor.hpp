/**
 * @file      solver_monitor.hpp
 * @brief     Solver monitoring API: real-time workpool statistics and JSON
 *            status file for SDDP and Monolithic solvers
 * @date      2026-03-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a reusable `SolverMonitor` class that:
 *  - Samples CPU load and active worker-thread count from an
 *    `AdaptiveWorkPool` via a background `std::jthread`.
 *  - Stores the sampled history (a `std::vector<MonitorPoint>`).
 *  - Writes atomic JSON status files for external monitoring tools
 *    (e.g. `scripts/sddp_monitor.py`).
 *
 * The class is used by both `SDDPMethod` (SDDP iteration history +
 * real-time workpool stats) and `MonolithicMethod` (scene-solve progress +
 * real-time workpool stats).
 *
 * ### Indicators monitored by MonolithicMethod
 *
 * The MonolithicMethod adds the following keys to its JSON status file:
 *  - `"total_scenes"`: total number of scenes to process.
 *  - `"scenes_done"`:  scenes solved so far (thread-safe counter).
 *  - `"scene_times"`:  wall-clock time in seconds for each completed scene.
 *  - `"elapsed_s"`:    total wall time since solve() was called.
 *  - `"status"`:       `"running"` while in progress, `"done"` on completion.
 *  - `"realtime"`:     rolling CPU-load and active-worker history
 *                      (same format as the SDDP status file).
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtopt/atomic_file.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/solver_status_document.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

// ─── Work pool factory ───────────────────────────────────────────────────────

/**
 * @brief Create and start an AdaptiveWorkPool configured for solver use.
 *
 * Both MonolithicMethod and SDDPMethod (auxiliary pool) use this factory.
 *
 * @param cpu_factor  Over-commit factor applied to hardware_concurrency.
 *                    Default 2.0 — extra threads compensate for mutex
 *                    contention during LP clone operations.
 * @param cpu_threshold_override  If provided and > 0, use this value as
 *                    the pool's CPU-load dispatch gate instead of the
 *                    default `100 - 50/max_threads` formula.  Useful
 *                    for I/O-bound workloads (e.g. parquet encode) where
 *                    the formula's thread-count-driven cap is too
 *                    conservative.
 * @param scheduler_interval  Period of the pool's scheduler loop
 *                    (dispatch / monitoring tick).  Default 50 ms.
 * @param memory_limit_mb  Process RSS limit in MB enforced by the
 *                    dispatch gate; 0 (default) disables the limit.
 * @param pool_label  Pool name used in logs and statistics.
 * @return A started AdaptiveWorkPool (heap-allocated, non-movable).
 */
[[nodiscard]] inline std::unique_ptr<AdaptiveWorkPool> make_solver_work_pool(
    double cpu_factor = 2.0,
    double cpu_threshold_override = 0.0,
    std::chrono::milliseconds scheduler_interval =
        std::chrono::milliseconds(50),
    double memory_limit_mb = 0.0,
    std::string_view pool_label = "SolverWorkPool")
{
  WorkPoolConfig pool_config {};
  pool_config.name = std::string {pool_label};
  // Use physical cores as the base — hyperthreads add little for
  // compute-bound LP solves and inflate the thread count.  Worker-thread
  // count is DECOUPLED from any memory limit (see `memory_clamp_threads`):
  // the pool always runs at the `cpu_factor × cores` ceiling, and a
  // memory limit is enforced by the live measured-memory DISPATCH gate
  // (`BasicWorkPool::can_dispatch_task`), not by clamping workers.
  const auto clamp =
      memory_clamp_threads(cpu_factor, memory_limit_mb, pool_config.name);
  pool_config.max_threads = clamp.initial_threads;
  pool_config.max_threads_ceiling = clamp.ceiling_threads;
  // CPU saturation threshold is computed from the growth ceiling (the
  // eventual thread count), not the clamped start, so a memory-clamped
  // pool that later grows is not left with an over-tight CPU gate.
  pool_config.max_cpu_threshold = (cpu_threshold_override > 0.0)
      ? cpu_threshold_override
      : static_cast<int>(100.0
                         - (50.0 / static_cast<double>(clamp.ceiling_threads)));
  pool_config.max_process_rss_mb = memory_limit_mb;
  pool_config.scheduler_interval = scheduler_interval;
  pool_config.enable_periodic_stats = false;

  auto pool = std::make_unique<AdaptiveWorkPool>(pool_config);
  pool->start();
  SPDLOG_TRACE(
      "Solver work pool started: max_threads={} cpu_threshold={:.0f}% "
      "(physical_cores={} logical_cores={})",
      pool_config.max_threads,
      pool_config.max_cpu_threshold,
      physical_concurrency(),
      std::thread::hardware_concurrency());
  return pool;
}

// ─── MonitorPoint ────────────────────────────────────────────────────────────

/// A single real-time sample point (CPU load, memory, active workers,
/// timestamp).
struct MonitorPoint
{
  double timestamp {};  ///< Seconds since monitoring started
  double cpu_load {};  ///< CPU load percentage [0–100]
  int active_workers {};  ///< Number of active worker threads
  double memory_percent {};  ///< System memory usage percentage [0–100]
  double process_rss_mb {};  ///< Process RSS in MB
  double available_memory_mb {};  ///< System available (free) memory in MB
};

// ─── SolverMonitor ───────────────────────────────────────────────────────────

/**
 * @class SolverMonitor
 * @brief Background thread that samples workpool statistics and writes JSON.
 *
 * Start by calling `start(pool, thread_name)`.  Stop by calling `stop()` or
 * letting the object go out of scope (RAII — the `std::jthread` destructor
 * automatically requests a stop and joins).
 *
 * The history is collected in `m_history_` under `m_mutex_`.  Call
 * `realtime_status()` / `fill_realtime(doc)` for the `"realtime"` block
 * of a `SolverStatusDocument`, and `write_status(content, path)` for
 * atomic file writes.
 */
class SolverMonitor
{
public:
  /// Update interval for the background sampling thread.
  using Interval = std::chrono::milliseconds;

  /// Maximum number of monitor points to retain.
  /// At 500ms intervals, 7200 points ≈ 1 hour of data.
  static constexpr std::size_t max_history_size {7200};

  explicit SolverMonitor(Interval update_interval = Interval {500}) noexcept
      : m_update_interval_(update_interval)
  {
  }

  // Not copyable; not movable (holds a mutex and jthread).
  SolverMonitor(const SolverMonitor&) = delete;
  SolverMonitor& operator=(const SolverMonitor&) = delete;
  SolverMonitor(SolverMonitor&&) = delete;
  SolverMonitor& operator=(SolverMonitor&&) = delete;

  /// Stop and join the sampling thread *before* any other member is
  /// destroyed.  `m_thread_` is declared ahead of the history / status
  /// members, so the implicit destructor would tear those down while the
  /// sampler could still be inside its loop body (`stop()` only requests a
  /// stop) — a use-after-destroy race reported by ThreadSanitizer.
  ~SolverMonitor()
  {
    if (m_thread_.joinable()) {
      m_thread_.request_stop();
      m_thread_.join();
    }
  }

  /// Start the background sampling thread.
  /// @param pool         The work pool to sample statistics from.
  /// @param start_time   Reference time-point for timestamp computation.
  /// @param thread_name  Name to assign the background thread (Linux, Windows).
  template<typename Pool>
  void start(Pool& pool,
             std::chrono::steady_clock::time_point start_time,
             [[maybe_unused]] const char* thread_name = "SolverMonitor")
  {
    {
      const std::scoped_lock lock(m_mutex_);
      m_history_.clear();
    }
    m_thread_ = std::jthread {
        [this, &pool, start_time, thread_name](const std::stop_token& stoken)
        {
          platform::set_current_thread_name(thread_name);
          while (!stoken.stop_requested()) {
            const auto now = std::chrono::steady_clock::now();
            const double elapsed =
                std::chrono::duration<double>(now - start_time).count();

            const auto stats = pool.get_statistics();
            {
              const std::scoped_lock lck(m_mutex_);
              if (m_history_.size() >= max_history_size) {
                // Drop oldest 25%, keep newest 75%
                const auto keep = max_history_size * 3 / 4;
                m_history_.erase(m_history_.begin(),
                                 m_history_.begin()
                                     + static_cast<std::ptrdiff_t>(
                                         m_history_.size() - keep));
              }
              m_history_.push_back(MonitorPoint {
                  .timestamp = elapsed,
                  .cpu_load = stats.current_cpu_load,
                  .active_workers = stats.active_threads,
                  .memory_percent = stats.current_memory_percent,
                  .process_rss_mb = stats.process_rss_mb,
                  .available_memory_mb = stats.available_memory_mb,
              });
            }
            // Rewrite the status file every tick with the cached iteration
            // data + this fresh ring sample, so the realtime CPU/MEM/Workers
            // numbers refresh on the sampling cadence instead of only once
            // per (multi-second) iteration.  Sole periodic writer.
            do_periodic_write();
            // Interruptible wait: a stop request (destructor) wakes the
            // sampler at once instead of after a full interval.  Members,
            // not locals: only this thread waits, nobody notifies, the
            // stop_token does the wake-up.
            std::unique_lock wait_lock(m_wait_mutex_);
            m_wait_cv_.wait_for(
                wait_lock, stoken, m_update_interval_, [] { return false; });
          }
        },
    };
  }

  /// Request the background thread to stop (non-blocking).
  void stop() noexcept { m_thread_.request_stop(); }

  /// Access the collected history (caller must hold no other locks).
  [[nodiscard]] std::vector<MonitorPoint> history() const
  {
    const std::scoped_lock lock(m_mutex_);
    return m_history_;
  }

  /// The sampled history as the `"realtime"` block of the status
  /// document.
  [[nodiscard]] StatusRealtime realtime_status() const
  {
    const std::scoped_lock lock(m_mutex_);
    return realtime_status_locked();
  }

  /// Fill the monitor-owned members of a status document: the top-level
  /// `pool_memory_percent` / `pool_process_rss_mb` /
  /// `pool_available_memory_mb` scalars from the most recent sampled
  /// ring point (so they stay live between iterations) and the
  /// `"realtime"` history block.
  void fill_realtime(SolverStatusDocument& doc) const
  {
    const std::scoped_lock lock(m_mutex_);
    double mem_pct = 0.0;
    double rss_mb = 0.0;
    double avail_mb = 0.0;
    if (!m_history_.empty()) {
      const auto& last = m_history_.back();
      mem_pct = last.memory_percent;
      rss_mb = last.process_rss_mb;
      avail_mb = last.available_memory_mb;
    }
    doc.pool_memory_percent = status_rounded(mem_pct, 1);
    doc.pool_process_rss_mb = status_rounded(rss_mb, 0);
    doc.pool_available_memory_mb = status_rounded(avail_mb, 0);
    doc.realtime = realtime_status_locked();
  }

  /// Register the iteration document and target path so the background
  /// sampling thread rewrites the status file every tick with FRESH
  /// realtime/pool numbers (and the last iteration's unchanged
  /// iteration data).  Called on the solver thread once per iteration.
  void update_status(SolverStatusDocument iteration_doc, std::string path)
  {
    const std::scoped_lock lock(m_status_mutex_);
    m_iteration_doc_ = std::move(iteration_doc);
    m_status_path_ = std::move(path);
    m_have_status_.store(true, std::memory_order_release);
  }

  /// Write one non-terminal status document now (the iteration-boundary
  /// write of `write_solver_status()`).
  ///
  /// Serialised with `do_periodic_write()` and `write_final_status()` on
  /// `m_write_mutex_`. Each write has its own unique
  /// temporary (`write_file_atomic`), so writers can no longer corrupt
  /// each other's file; the lock keeps the ORDER: a refresh that copied a
  /// stale ("running") document never lands after the terminal one.
  /// Skipped once the terminal status is on disk.
  void write_iteration_status(SolverStatusDocument iteration_doc,
                              const std::string& path)
  {
    const std::scoped_lock wlock(m_write_mutex_);
    if (m_final_written_) {
      return;
    }
    fill_realtime(iteration_doc);
    write_status(solver_status_to_json(iteration_doc), path, /*durable=*/false);
  }

  /// Write the terminal status document and stop periodic refreshes.
  ///
  /// Fills the realtime block of @p iteration_doc (from
  /// `build_iteration_status()`), writes it, and marks the monitor final
  /// so `do_periodic_write()` never overwrites it — both writers hold
  /// `m_write_mutex_`, so a refresh that already copied the previous
  /// ("running") document cannot land after this one.
  void write_final_status(SolverStatusDocument iteration_doc,
                          const std::string& path)
  {
    const std::scoped_lock wlock(m_write_mutex_);
    m_final_written_ = true;
    fill_realtime(iteration_doc);
    write_status(solver_status_to_json(iteration_doc), path);
  }

  /// Write content atomically to path (`write_file_atomic`: unique
  /// temporary, rename).  Best effort: a failure (unwritable directory,
  /// full disk, sandbox refusal) is logged as a warning and never stops
  /// the solve.  @p durable = false skips the fsync, for the periodic
  /// refreshes rewritten every tick (an fsync there could stall the
  /// sampler and, through `m_write_mutex_`, the solver thread).
  static void write_status(const std::string& content,
                           const std::string& path,
                           bool durable = true) noexcept
  {
    if (path.empty() || content.empty()) {
      return;  // no target, or the document could not be serialised
    }
    if (auto written =
            write_file_atomic(path,
                              content,
                              AtomicFileOptions {
                                  .mode = current_api_status_file_mode(),
                                  .sync_data = durable,
                              });
        !written)
    {
      try {
        SPDLOG_WARN(
            "SolverMonitor: could not write {}: {}", path, written.error());
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // logging itself failed: nothing more to do, keep solving
      }
    }
  }

private:
  /// The `"realtime"` block from the history (caller holds m_mutex_).
  [[nodiscard]] StatusRealtime realtime_status_locked() const
  {
    StatusRealtime rt;
    const auto n = m_history_.size();
    rt.timestamps.reserve(n);
    rt.cpu_loads.reserve(n);
    rt.active_workers.reserve(n);
    rt.memory_percent.reserve(n);
    rt.process_rss_mb.reserve(n);
    rt.available_memory_mb.reserve(n);
    for (const auto& p : m_history_) {
      rt.timestamps.push_back(status_rounded(p.timestamp, 3));
      rt.cpu_loads.push_back(status_rounded(p.cpu_load, 1));
      rt.active_workers.push_back(p.active_workers);
      rt.memory_percent.push_back(status_rounded(p.memory_percent, 1));
      rt.process_rss_mb.push_back(status_rounded(p.process_rss_mb, 0));
      rt.available_memory_mb.push_back(
          status_rounded(p.available_memory_mb, 0));
    }
    return rt;
  }

  /// Rewrite the status file with the cached iteration document plus a
  /// freshly sampled pool/realtime block.  No-op until the solver thread
  /// has called `update_status()` at least once.  Runs on the monitor
  /// sampling thread (the sole periodic writer) — it NEVER touches live
  /// solver state, only the cached iteration document.
  void do_periodic_write()
  {
    if (!m_have_status_.load(std::memory_order_acquire)) {
      return;
    }
    const std::scoped_lock wlock(m_write_mutex_);
    if (m_final_written_) {
      return;  // the terminal status is already on disk; never overwrite
    }
    SolverStatusDocument doc;
    std::string path;
    {
      const std::scoped_lock lock(m_status_mutex_);
      if (m_status_path_.empty()) {
        return;
      }
      doc = m_iteration_doc_;  // copy cached iteration portion
      path = m_status_path_;
    }
    // Fill the fresh pool/realtime block (locks m_mutex_).
    fill_realtime(doc);
    write_status(solver_status_to_json(doc), path, /*durable=*/false);
  }

  Interval m_update_interval_;
  std::jthread m_thread_;
  mutable std::mutex m_mutex_;
  std::vector<MonitorPoint> m_history_;

  // ── Cached iteration document + target path for periodic refresh ──
  // Guarded by m_status_mutex_ (separate from m_mutex_ so the cheap
  // per-iteration setter does not contend with ring sampling).
  mutable std::mutex m_status_mutex_;
  SolverStatusDocument m_iteration_doc_;
  std::string m_status_path_;
  std::atomic<bool> m_have_status_ {false};

  // Serialises the periodic refresh against `write_final_status()`.
  // Lock order: m_write_mutex_ → m_status_mutex_ / m_mutex_.
  std::mutex m_write_mutex_;
  bool m_final_written_ {false};  ///< Guarded by m_write_mutex_

  // The sampler's interruptible sleep (`wait_for` with its stop_token).
  std::mutex m_wait_mutex_;
  std::condition_variable_any m_wait_cv_;
};

}  // namespace gtopt
